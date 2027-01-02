/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_ROUTE_H
#define BL8000_ROUTE_H

/* Image +75343c..+753478 writes BIT(0) in LARB +0x380 + port*4.
 * m4u_config_port +b12238..+b12288 also handles the boundary selectors.
 * A translated path requires a domain and a live device mapping. This
 * reserved-memory backend does not own such a domain and never changes
 * the translation on either port. */
static int bl_native_ports(u32 port0, u32 port1)
{
	if (port0 == U32_MAX || port1 == U32_MAX)
		return -EIO;
	if ((port0 | port1) & BIT(0))
		return -EOPNOTSUPP;
	if ((port0 | port1) & GENMASK(15, 8))
		return -ERANGE;
	return 0;
}

/* Compare the entire route, allowing just the previously retired L1
 * and the exact L0 address and XR24 alpha setting for this owner. Slot 1
 * is available only while the separate boot overlay is confirmed off.
 * Never relax known_layers() or main_slot() for fbdev. */
static int bl_native_planes(const struct bl8000_compositor *c,
			    const struct bl8000_route *r,
			    unsigned int home, unsigned int slot,
			    u32 modifier, u32 irq0, u32 irq1)
{
	struct bl8000_route copy = *r;

	if ((home != 0 && home != 2) || c->slots != BIT(home) ||
	    slot >= BL_NATIVE_SLOTS || c->pending || c->error ||
	    !c->moving || !c->first_frame || !c->sampled ||
	    ((c->layers != 2 || !c->retired || !c->written) &&
	     (c->layers != 1 || c->retired || c->written)))
		return -ENOLINK;
	if (modifier == U32_MAX || (modifier & BIT(0)) ||
	    ((irq0 | irq1) & OVL_FRAME_ERRORS))
		return -EIO;
	if (r->aux.src || (r->aux.ext & 7) ||
	    r->main.cfg != (slot == home ? LK_BGRA : 0x20ffU) ||
	    c->boot.main.cfg != LK_BGRA ||
	    r->main.addr != c->base + slot * BL_NATIVE_FRAME ||
	    c->boot.main.addr != c->base + home * BL_NATIVE_FRAME)
		return -ESTALE;
	copy.main.addr = c->boot.main.addr;
	copy.main.cfg = c->boot.main.cfg;
	if (known_layers(&copy, c->base) != 1 ||
	    (copy.ien & FRAME_MASK) != FRAME_MASK ||
	    ((copy.wcg0 & 0x70) | (copy.wcg1 & 0xf0)))
		return -ESTALE;
	if (c->retired)
		copy.aux.src = c->boot.aux.src;
	return memcmp(&copy, &c->boot, sizeof(copy)) ? -ESTALE : 0;
}
#endif
