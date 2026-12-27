/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_CHARGE_PMU_H
#define _BL8000_CHARGE_PMU_H

/* PMU operations on the already validated charger. The TCPC at 0x4e
 * has its own register space and is never accessed through this path.
 */
#define BP_DEV_ID	0x00
#define BP_OP		0x11
#define BP_CHG_REG	0x12
#define BP_AICR		0x13
#define BP_CV		0x14
#define BP_VOBST	0x15
#define BP_MIVR		0x16
#define BP_ICHG		0x17
#define BP_BOOST_OC	0x1a
#define BP_TIMER	0x1c
#define BP_WDT		0x1d
#define BP_BC12		0x22
#define BP_STATUS	0x4a
#define BP_SDI		0x66
#define BP_CHRDET	0xe7
#define BP_HZ		BIT(2)
#define BP_OPA		BIT(0)
#define BP_EN		BIT(0)
#define BP_WDT_EN	BIT(7)
#define BP_FIELD	GENMASK(7, 2)

struct bp_path {
	bool boost_attempt, boost_off, source_maybe;
	bool sw_saved, sw_touched, hz_attempt, off_unknown;
	u8 old_wdt, old_oc, old_ichg, old_aicr;
	u8 held_ichg, held_aicr;
};

static int bp_reg(struct mt6360_pmu *pmu, u8 reg, u8 *value)
{
	int val = mt6360_pmu_reg_read(pmu, reg);

	if (val < 0)
		return val;
	if (val == 0xff)
		return -EIO;
	*value = val;
	return 0;
}

static int bp_read_pmu(struct mt6360_pmu *pmu, struct bp_reading *r)
{
	int ret;

	ret = bp_reg(pmu, BP_AICR, &r->aicr);
	if (!ret)
		ret = bp_reg(pmu, BP_ICHG, &r->ichg);
	if (!ret)
		ret = bp_reg(pmu, BP_CV, &r->cv);
	if (!ret)
		ret = bp_reg(pmu, BP_MIVR, &r->mivr);
	if (!ret)
		ret = bp_reg(pmu, BP_CHG_REG, &r->sw);
	if (!ret)
		ret = bp_reg(pmu, BP_TIMER, &r->timer);
	if (!ret)
		ret = bp_reg(pmu, BP_STATUS, &r->status);
	if (!ret)
		ret = bp_reg(pmu, 0xe0, &r->stat1);
	if (!ret)
		ret = bp_reg(pmu, 0xe1, &r->stat2);
	if (!ret)
		ret = bp_reg(pmu, 0xe3, &r->stat4);
	if (!ret)
		ret = bp_reg(pmu, BP_WDT, &r->watchdog);
	if (!ret)
		ret = bp_reg(pmu, BP_SDI, &r->sdi);
	if (!ret)
		ret = bp_reg(pmu, BP_VOBST, &r->vboost);
	if (!ret)
		ret = bp_reg(pmu, BP_BOOST_OC, &r->oc);
	return ret;
}

#ifdef CONFIG_BL8000_POWER_LAB
static int bp_chrdet(struct mt6360_pmu *pmu)
{
	u8 v;
	int ret = bp_reg(pmu, BP_CHRDET, &v);

	return ret ?: !!(v & BIT(4));
}

static int bp_match(struct mt6360_pmu *pmu, u8 reg, u8 mask, u8 want)
{
	u8 val;
	int ret = bp_reg(pmu, reg, &val);

	return ret ?: ((val & mask) == want ? 0 : -EPROTO);
}

static int bp_update(struct mt6360_pmu *pmu, u8 reg, u8 mask, u8 want)
{
	int ret = mt6360_pmu_reg_update_bits(pmu, reg, mask, want);

	return ret ?: bp_match(pmu, reg, mask, want);
}

/* The factory OTG path keeps the prior boost voltage. Do not attempt to
 * correct a non-5 V selector. The DT range is 4425..5825 mV in 25 mV
 * steps (see the independent VOBST reference in charging-06.rst).
 */
static int bp_vbus_profile(struct mt6360_pmu *pmu)
{
	u8 selector;
	int ret;

	ret = bp_match(pmu, BP_DEV_ID, 0xff, 0x53);
	if (ret)
		return ret;
	ret = bp_match(pmu, BP_BC12, BIT(7), 0);
	if (ret)
		return ret;
	ret = bp_reg(pmu, BP_VOBST, &selector);
	if (ret)
		return ret;
	selector >>= 2;
	if (selector < 23 || selector > 25)
		return -ERANGE;
	/* Stock +86f8d0 touches bits 2:0. Reject the unowned high bit. */
	return bp_match(pmu, BP_BOOST_OC, BIT(3), 0);
}

static int bp_faults(struct mt6360_pmu *pmu)
{
	u8 state;
	int ret;

	ret = bp_match(pmu, 0xe0, BIT(4), 0);
	if (!ret)
		ret = bp_match(pmu, 0xe1, BIT(1) | GENMASK(7, 4), 0);
	if (!ret)
		ret = bp_match(pmu, 0xe3, BIT(3), 0);
	if (!ret)
		ret = bp_reg(pmu, BP_STATUS, &state);
	if (!ret && (!(state & BIT(1)) || (state >> 6) == 3))
		ret = -EIO;
	return ret;
}

static int bp_no_input(struct mt6360_pmu *pmu)
{
	int ret = bp_chrdet(pmu);

	return ret < 0 ? ret : ret ? -EBUSY : 0;
}

static int bp_boost_preflight(struct mt6360_pmu *pmu)
{
	int ret = bp_vbus_profile(pmu);

	if (!ret)
		ret = bp_no_input(pmu);
	if (!ret)
		ret = bp_faults(pmu);
	if (!ret)
		ret = bp_match(pmu, BP_OP, BP_HZ | BP_OPA, 0);
	return ret;
}

/* Image +86f588..f670, +86f80c..f8dc. The charger watchdog is enabled
 * before OPA. The bench uses selector 0 (500 mA) before enabling.
 * The factory requests 2 A after enabling. Only the TCPC calls
 * this after confirming one Rd, a stable orientation and vSafe0V.
 */
static int bp_boost_on(struct mt6360_pmu *pmu, struct bp_path *p)
{
	int ret = bp_boost_preflight(pmu);

	if (ret)
		return ret;
	ret = bp_reg(pmu, BP_WDT, &p->old_wdt);
	if (ret)
		return ret;
	ret = bp_reg(pmu, BP_BOOST_OC, &p->old_oc);
	if (ret)
		return ret;
	p->boost_attempt = true;
	ret = bp_update(pmu, BP_BOOST_OC, 7, 0);
	if (ret)
		return ret;
	ret = bp_update(pmu, BP_WDT, BP_WDT_EN, BP_WDT_EN);
	if (ret)
		return ret;
	ret = bp_match(pmu, BP_BOOST_OC, 0xf, 0);
	if (ret)
		return ret;
	ret = bp_no_input(pmu);
	if (ret)
		return ret;
	p->source_maybe = true;
	return bp_update(pmu, BP_OP, BP_OPA, BP_OPA);
}

/* Stop before restoring the two mode settings. Never let a failed
 * current-limit or watchdog write prevent a shutdown attempt. Keep
 * ownership until OPA=0 has been read back and the TCPC reports safe.
 */
static int bp_boost_off(struct mt6360_pmu *pmu, struct bp_path *p)
{
	int ret, n;

	if (!p->boost_attempt || p->boost_off)
		return 0;

	if (p->source_maybe) {
		for (n = 0; n < 2; n++) {
			ret = bp_update(pmu, BP_OP, BP_OPA, 0);
			if (!ret)
				break;
		}
		if (ret)
			return ret;
		p->source_maybe = false;
	}
	ret = bp_update(pmu, BP_BOOST_OC, 7, p->old_oc & 7);
	if (!ret)
		ret = bp_update(pmu, BP_WDT, BP_WDT_EN,
				p->old_wdt & BP_WDT_EN);
	if (!ret)
		p->boost_off = true;
	return ret;
}

static int bp_boost_check(struct mt6360_pmu *pmu)
{
	int ret = bp_vbus_profile(pmu);

	if (!ret)
		ret = bp_faults(pmu);
	if (!ret)
		ret = bp_match(pmu, BP_BOOST_OC, 0xf, 0);
	if (!ret)
		ret = bp_match(pmu, BP_WDT, BP_WDT_EN, BP_WDT_EN);
	if (!ret)
		ret = bp_match(pmu, BP_OP, BP_OPA | BP_HZ, BP_OPA);
	return ret;
}

/* Image +86e6b0..e734, +86ea64..ebf8: use only the preverified
 * AICC_ONCE / no SDI branch. No hidden-mode CV writes or OVP changes.
 * On this bench a reduced input ceiling never rebounds on cleanup.
 */
static int bp_switch_cap(struct mt6360_pmu *pmu, struct bp_path *p,
			 const struct bp_reading *r, unsigned int ma)
{
	u8 code, ichg, aicr;
	int ret;

	if (ma < 100 || ma > BP_SW_MAX_MA)
		return -EINVAL;
	if (p->sw_touched)
		return -EALREADY;
	ret = bp_match(pmu, BP_DEV_ID, 0xff, 0x53);
	if (!ret)
		ret = bp_match(pmu, BP_OP, BP_HZ | BP_OPA, 0);
	if (!ret)
		ret = bp_match(pmu, BP_CHG_REG, GENMASK(3, 2) | BIT(4),
			       BIT(3) | BIT(4));
	if (!ret)
		ret = bp_match(pmu, BP_AICR, BIT(0), 0);
	if (!ret)
		ret = bp_match(pmu, BP_SDI, BIT(1), 0);
	if (!ret)
		ret = bp_match(pmu, BP_TIMER, BIT(1), BIT(1));
	if (!ret)
		ret = bp_faults(pmu);
	if (!ret)
		ret = bp_match(pmu, BP_CHRDET, BIT(4), BIT(4));
	if (ret)
		return ret;
	if (!p->sw_saved) {
		p->old_ichg = r->ichg & BP_FIELD;
		p->old_aicr = r->aicr & BP_FIELD;
		p->sw_saved = true;
	}
	code = ((ma - 100) / 50) << 2;
	aicr = min_t(u8, code, p->old_aicr);
	code = ((ma - 100) / 100) << 2;
	ichg = min_t(u8, code, p->old_ichg);
	p->sw_touched = true;
	if ((r->aicr & BP_FIELD) != aicr) {
		ret = bp_update(pmu, BP_AICR, BP_FIELD, aicr);
		if (ret)
			return ret;
	}
	if ((r->ichg & BP_FIELD) != ichg) {
		ret = bp_update(pmu, BP_ICHG, BP_FIELD, ichg);
		if (ret)
			return ret;
	}
	ret = bp_match(pmu, BP_AICR, BP_FIELD, aicr);
	if (!ret)
		ret = bp_match(pmu, BP_ICHG, BP_FIELD, ichg);
	if (!ret)
		ret = bp_update(pmu, BP_WDT, BP_WDT_EN, BP_WDT_EN);
	if (!ret)
		ret = bp_match(pmu, BP_CHRDET, BIT(4), BIT(4));
	if (!ret)
		ret = bp_update(pmu, BP_CHG_REG, BP_EN, BP_EN);
	if (!ret) {
		p->held_ichg = ichg;
		p->held_aicr = aicr;
	}
	return ret;
}

/* A new source PS_RDY is not permission to restore a limit lowered
 * by the hardware, or to re-enable an independently stopped charger.
 */
static int bp_switch_held(const struct bp_path *p,
			  const struct bp_reading *r, enum bp_jeita zone)
{
	int ret = bp_switch_check(r, zone);

	if (ret)
		return ret;
	if (!p->sw_touched || p->off_unknown || p->hz_attempt ||
	    !(r->sw & BP_EN) || !(r->watchdog & BP_WDT_EN) ||
	    (r->sw & GENMASK(3, 2)) != BIT(3) ||
	    (r->aicr & BIT(0)) || (r->sdi & BIT(1)) ||
	    (r->aicr & BP_FIELD) != p->held_aicr ||
	    (r->ichg & BP_FIELD) != p->held_ichg ||
	    bp_ichg_ma(r) > BP_SW_MAX_MA || bp_aicr_ma(r) > BP_SW_MAX_MA)
		return -ESTALE;
	return 0;
}

static int bp_switch_off(struct mt6360_pmu *pmu, struct bp_path *p)
{
	int ret;

	if (!p->sw_touched)
		return 0;
	ret = bp_update(pmu, BP_CHG_REG, BP_EN, 0);
	if (ret)
		ret = bp_update(pmu, BP_CHG_REG, BP_EN, 0);
	/* Includes a lost ACK or failed readback. Retain this across
	 * release retries until CHG_EN=0 has actually been verified.
	 */
	p->off_unknown = !!ret;
	return ret;
}

static int bp_switch_hz(struct mt6360_pmu *pmu, struct bp_path *p,
			bool isolate)
{
	int ret;

	if (!p->sw_touched)
		return -EPERM;
	if (isolate) {
		/* Only the teardown path may retry. A lost acknowledgment
		 * here invalidates the in-flight PPS transition.
		 */
		ret = bp_update(pmu, BP_CHG_REG, BP_EN, 0);
		if (ret)
			return ret;
		p->hz_attempt = true;
	} else if (!p->hz_attempt) {
		return 0;
	}
	ret = bp_update(pmu, BP_OP, BP_HZ, isolate ? BP_HZ : 0);
	if (!isolate && !ret)
		p->hz_attempt = false;
	return ret;
}

/* End an explicitly managed session with CHG_EN verified off, even if
 * inherited from LK. Never reconnect the path before that confirmation.
 */
static int bp_switch_release(struct mt6360_pmu *pmu, struct bp_path *p)
{
	int ret;

	if (!p->sw_touched)
		return 0;
	ret = bp_switch_off(pmu, p);
	if (!ret && p->hz_attempt)
		ret = bp_switch_hz(pmu, p, false);
	return ret;
}
#endif
#endif
