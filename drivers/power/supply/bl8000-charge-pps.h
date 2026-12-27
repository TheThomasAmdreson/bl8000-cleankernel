/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_CHARGE_PPS_H
#define _BL8000_CHARGE_PPS_H
#ifdef CONFIG_BL8000_POWER_LAB

/*
 * PE5 single-divider CV operation. Refer to charging-06.rst for the
 * reconstruction and differences from the factory Android service.
 * This file never sends PD requests and cannot program the TCPC.
 */
struct bp_pps {
	u32 requested_mv, requested_ma;
	u32 actual_mv, actual_ma;
	u32 target_mv, target_ma;
	u32 cap_mv, cap_ma;
	u32 cable_mohm, limit_ma;
	u64 request_ns, status_ns, enabled_ns;
	u8 flags;
	bool preparing, accepted, pending, status_ok, authorized;
};

static int bp_pe_temperature(const struct bp_reading *r, enum bp_jeita zone,
			     u64 now, bool startup)
{
	int ret = bp_pe_ready(r, zone, startup);

	if (ret)
		return ret;
	if (r->soc_ns > now || now - r->soc_ns > 2 * NSEC_PER_SEC)
		return -ESTALE;
	if (!r->div_vbat_mv ||
	    abs(r->div_vbat_mv - r->bat.uv / 1000) > 200 ||
	    abs(r->div_vbus_mv - r->in.vbus_uv / 1000) > 150)
		return -ERANGE;
	return 0;
}

static int bp_plan_offer(struct bp_pps *p, const struct bp_reading *r,
			 unsigned int min_mv, unsigned int max_mv,
			 unsigned int max_ma)
{
	unsigned int mv;

	/* The APDO must cover the *whole* DT range. A higher maximum
	 * does not grant permission to exceed the board limit.
	 */
	if (!min_mv || min_mv > BP_TA_MIN_MV || max_mv < BP_TA_MAX_MV ||
	    max_ma < BP_TA_MIN_MA || max_ma > BP_TA_MAX_MA)
		return -ERANGE;
	if (!bp_input_5v(r->in.vbus_uv) || !r->in.online)
		return -ENOLINK;
	/* The divider is off during 5 V preflight. Reject unexplained
	 * input current (DT ifod_threshold) on its own bus sensor.
	 */
	if (r->div_ibus_ma < 0 || r->div_ibus_ma > 200)
		return -ERANGE;
	mv = bp_div_bus_mv(r->bat.uv / 1000, false);
	mv = DIV_ROUND_UP(mv, BP_TA_STEP_MV) * BP_TA_STEP_MV;
	if (mv < BP_TA_MIN_MV || mv > BP_TA_MAX_MV)
		return -ERANGE;
	p->cap_mv = BP_TA_MAX_MV;
	p->cap_ma = rounddown(max_ma, BP_TA_STEP_MA);
	p->target_mv = mv;
	p->target_ma = BP_TA_MIN_MA;
	return 0;
}

static int bp_report_adapter(struct bp_pps *p, u32 mv, u32 ma, u8 flags,
			     u64 now)
{
	/* PPS_Status output flags at +b3b234. No response, unknown
	 * output, active OMF, thermal warning, or stale measurements:
	 * never infer an acceptable output from a requested setpoint.
	 */
	if ((flags & ~0x02U) || mv < BP_TA_MIN_MV || mv > p->cap_mv ||
	    ma > p->cap_ma)
		return -ERANGE;
	p->actual_mv = mv;
	p->actual_ma = ma;
	p->flags = flags;
	p->status_ns = now;
	p->status_ok = true;
	return 0;
}

static int bp_pe_measurement(const struct bp_pump *chip, struct bp_pps *p,
			     const struct bp_reading *r, u32 mv, u32 ma,
			     bool loaded, u64 now)
{
	int line_mv, drop_mv;

	if (!p->status_ok || now < p->status_ns ||
	    now - p->status_ns > 2 * NSEC_PER_SEC)
		return -ESTALE;
	p->status_ok = false;
	if (!chip->armed || !bp_div_match(chip, r))
		return -EPROTO;
	if (mv < BP_TA_MIN_MV || mv > p->cap_mv || ma < BP_TA_MIN_MA ||
	    ma > p->cap_ma || mv % BP_TA_STEP_MV || ma % BP_TA_STEP_MA)
		return -EINVAL;
	if (p->actual_ma > ma || abs((int)mv - (int)p->actual_mv) > 150 ||
	    (int)p->actual_mv >= chip->ov_bus_mv || (int)mv >= chip->ov_bus_mv)
		return -ERANGE;
	line_mv = r->in.vbus_uv / 1000;
	drop_mv = (int)p->actual_mv - line_mv;
	if (line_mv < BP_TA_MIN_MV || line_mv >= chip->ov_bus_mv ||
	    drop_mv < -150 ||
	    drop_mv > (int)p->actual_ma * BP_RCABLE_MAX_MOHM / 1000 + 150 ||
	    r->div_ibus_ma < 0 || r->div_ibus_ma >= chip->oc_bus_ma ||
	    r->div_vbat_mv >= chip->ov_bat_mv ||
	    r->bat.ua / 1000 >= chip->oc_bat_ma)
		return -ERANGE;
	if (r->div_stat & BP_DIV_HIGH)
		return -EOVERFLOW;
	if (loaded) {
		if (!(r->div_stat & BP_DIV_SWITCHING) ||
		    !(r->div_ctrl & BP_DIV_CHARGE) ||
		    (r->div_stat & BP_DIV_LOW))
			return -EIO;
		if (!r->div_ibus_ma || !p->actual_ma ||
		    r->div_ibus_ma > (int)ma + 150 || r->bat.ua <= 0)
			return -ERANGE;
	} else if ((r->div_stat & (BP_DIV_LOW | BP_DIV_SWITCHING)) ||
		   (r->div_ctrl & BP_DIV_CHARGE) ||
		   r->div_ibus_ma > 200 || p->actual_ma > 200) {
		return -EIO;
	}
	return 0;
}

/*
 * Single-leg soft start, full supervision at each point. Keep the most
 * conservative cable band seen since start. Never increase voltage or
 * current on a missing measurement or after entering the taper region.
 */
static int bp_pe_next(struct bp_pps *p, const struct bp_pump *chip,
		      const struct bp_reading *r)
{
	int limit, mv, ma, line_mv, drop_mv, cable, step, need_mv;

	line_mv = r->in.vbus_uv / 1000;
	drop_mv = (int)p->actual_mv - line_mv;
	if (!p->actual_ma || !r->div_ibus_ma || drop_mv < 0)
		return -ERANGE;
	/* The downstream current is sampled separately. Use the smaller
	 * value so an unexplained discrepancy cannot improve the class.
	 */
	cable = DIV_ROUND_UP(1000 * drop_mv,
			     min_t(u32, p->actual_ma, r->div_ibus_ma));
	p->cable_mohm = max_t(u32, p->cable_mohm, cable);
	limit = bp_cable_limit_ma(p->cable_mohm);
	limit = min_t(int, limit, p->cap_ma);
	limit = min(limit, chip->oc_bus_ma * 100 / 110);
	limit = min(limit, chip->oc_bat_ma * 100 / 220);
	limit = rounddown(limit, BP_TA_STEP_MA);
	if (limit < BP_TA_MIN_MA)
		return -ERANGE;
	p->limit_ma = limit;
	ma = p->requested_ma;
	mv = p->requested_mv;
	step = bp_soft_step_ma(r->bat.uv);
	/* Firm ceilings from the board and the stricter measured cutoffs.
	 * Limit voltage movement to a single 20 mV step per fresh sample.
	 */
	need_mv = bp_div_bus_mv(r->bat.uv / 1000, true) +
		DIV_ROUND_UP(ma * p->cable_mohm, 1000);
	need_mv = min(need_mv, chip->ov_bus_mv - BP_TA_STEP_MV);
	need_mv = min_t(int, need_mv, p->cap_mv);
	if (ma > limit) {
		ma = limit;
		mv -= BP_TA_STEP_MV;
	} else if (r->div_ibus_ma + 100 >= ma && ma < limit) {
		ma = min(limit, ma + step);
	} else if (mv + BP_TA_STEP_MV <= need_mv) {
		mv += BP_TA_STEP_MV;
	} else if (mv > need_mv + BP_TA_STEP_MV) {
		mv -= BP_TA_STEP_MV;
	}
	if (mv < BP_TA_MIN_MV || mv > (int)p->cap_mv ||
	    mv >= chip->ov_bus_mv ||
	    ma > (int)p->cap_ma || ma < BP_TA_MIN_MA)
		return -ERANGE;
	p->target_mv = mv;
	p->target_ma = ma;
	return 0;
}
#endif
#endif
