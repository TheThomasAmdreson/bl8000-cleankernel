/* SPDX-License-Identifier: GPL-2.0-only */
/* DSI0 video VFP. Included in bl8000-dsi.c so the same locks, handoff,
 * frame measurements and recovery policy are used by the two backends. */
static int rate_gce_write(struct bl8000_link *l,
			  const struct bl8000_panel_mode *old,
			  const struct bl8000_panel_mode *next, bool undo)
{
	bool submitted = false;
	u32 latched;
	int ret, close;

	lockdep_assert_held(&refresh_lock);
	lockdep_assert_held(&link_lock);
	if (!rate.submitted)
		rate.stage = "gce-open";
	/* Do not pass a register or raw VFP through the command API. The
	 * packet template checks the three rates a second time. */
	if (old == next || bl8000_panel_get_mode(l->panel, next->hz) != next ||
	    (next->hz != 60 && next->hz != 90 && next->hz != 120) ||
	    next->vfp != (next->hz == 60 ? 2584 : next->hz == 90 ? 889 : 40))
		return -EINVAL;
	ret = bl8000_gce_vfp_begin(bl8000_rate_bank());
	if (ret)
		goto out;

	/* The first, write-free SOF drained any cached event. Recheck the
	 * live link and memory vote before a second, freshly cleared SOF.
	 * Idle gates, route, rails and command ownership are pinned here. */
	if (!rate.submitted)
		rate.stage = "bandwidth-final";
	ret = bl8000_rate_bandwidth(next);
	if (!ret)
		ret = rate_guard(l, old, undo);
	if (!ret) {
		if (!rate.submitted) {
			rate.stage = "gce-vfp";
			rate.allowed = true;
		}
		ret = bl8000_gce_vfp_write(next->hz, &submitted);
		if (submitted) {
			rate.submitted = true;
			rate.measured_mhz = 0;
			rate.at_ns = 0;
		}
		if (!ret && !submitted)
			ret = -EPROTO;
	}
	close = bl8000_gce_exit();
	if (close && !ret)
		ret = close;
	if (ret)
		goto out;

	/* EOC proves execution, not latch. A shadowed value may remain
	 * visible until the next frame. rate_confirm() checks the actual
	 * VFP and four independent wraps after the frame in progress. */
	ret = bl8000_display_clocked();
	if (!ret) {
		latched = readl(l->dsi + DSI_VFP);
		if (latched != old->vfp && latched != next->vfp)
			ret = -EIO;
	}
out:
	/* A pinned command may still be fetched, even if the timeout
	 * belonged only to the ordering probe. Do not start rollback, PM
	 * or another DRM owner. Only the GCE driver can release the DMA. */
	if (!bl8000_gce_idle()) {
		rate.held = true;
		return ret ?: -EBUSY;
	}
	return ret;
}
