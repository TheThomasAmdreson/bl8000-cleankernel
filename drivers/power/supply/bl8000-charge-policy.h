/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_CHARGE_POLICY_H
#define _BL8000_CHARGE_POLICY_H

/*
 * MT6877 /charger + MT6360 + single SC8541. Positive decisions use
 * only fresh samples. All integer comparisons are in the units in
 * the variable names. See Documentation/bl8000/charging-06.rst.
 */
#define BP_MIN_BAT_UV		3495000	/* highest g_QMAX_SYS_VOL */
#define BP_BAT_CV_UV		4450000
#define BP_START_MAX_UV		4300000
#define BP_INPUT_MAX_UV		11400000
#define BP_TA_MIN_MV		6800
#define BP_TA_MAX_MV		11000
#define BP_TA_MIN_MA		1000
#define BP_TA_MAX_MA		3000
#define BP_TA_STEP_MV		20
#define BP_TA_STEP_MA		50
#define BP_IR_MOHM		40
#define BP_RCABLE_MAX_MOHM	500
#define BP_SW_MAX_MA		500
#define BP_CHECK_MIN_UV		4750000
#define BP_CHECK_MAX_UV		5250000
#define BP_SAFE0_UV		800000

enum bp_jeita {
	BP_COLD, BP_FROST, BP_COOL, BP_NORMAL, BP_WARM, BP_HOT,
	BP_TEMP_UNKNOWN
};

/* Image +d5ae7c, +d5af3c. T0=T1=0 on this board. Use an entire
 * deci-degree for comparison instead of rounding past a boundary.
 */
static enum bp_jeita bp_jeita_next(enum bp_jeita prior, int decic)
{
	if (decic >= 500)
		return BP_HOT;
	if (decic > 450)
		return prior == BP_HOT && decic >= 470 ? BP_HOT : BP_WARM;
	if (decic >= 100) {
		if (prior == BP_WARM && decic >= 390)
			return BP_WARM;
		if (prior == BP_COOL && decic <= 160)
			return BP_COOL;
		return BP_NORMAL;
	}
	if (decic >= 0)
		return prior <= BP_FROST && decic <= 60 ? prior : BP_COOL;
	return BP_COLD;
}

/* The normal factory branch supplies zero as the CV override, leaving the
 * normal battery profile in charge. No write to the hidden CV path here.
 */
static inline int bp_jeita_limit(enum bp_jeita zone)
{
	switch (zone) {
	case BP_WARM:
	case BP_COOL:
		return 4240000;
	case BP_NORMAL:
		return BP_BAT_CV_UV;
	default:
		return 0;
	}
}

struct bp_reading {
	struct bl8000_input_reading in;
	struct bl8000_battery_reading bat;
	u64 at_ns, soc_ns;
	int soc, soc_error;
	int input_error, battery_error, divider_error;
	int div_die_c, div_vbus_mv, div_ibus_ma, div_vbat_mv;
	u8 div_ctrl, div_stat, div_temp, div_timer;
	u8 vbat_ovp, ibat_ocp, vbus_ovp, ibus_ocp;
	u8 vbat_alarm, ibat_alarm, vbus_alarm, range, vout;
	u8 aicr, ichg, cv, mivr, sw, timer, status;
	u8 stat1, stat2, stat4;
	u8 watchdog, sdi, vboost, oc;
	bool pump_adc;
};

static inline int bp_aicr_ma(const struct bp_reading *r)
{
	return 100 + (r->aicr >> 2) * 50;
}

static inline int bp_ichg_ma(const struct bp_reading *r)
{
	return 100 + (r->ichg >> 2) * 100;
}

static inline int bp_cv_uv(const struct bp_reading *r)
{
	return 3900000 + (r->cv >> 1) * 10000;
}

/* Table in /charger. This is the requested source limit before the
 * additional bench cap. An SDP host with unknown configuration cannot
 * be assumed to permit 500 mA. The unconfigured 70 mA request is below
 * the MT6360 AICR floor, so we never program the next larger value.
 */
static inline int bp_input_budget_ma(int source)
{
	switch (source) {
	case MT6360_STANDARD_HOST:
		return 70;
	case MT6360_CHARGING_HOST:
		return 1500;
	case MT6360_NONSTANDARD_CHARGER:
	case MT6360_STANDARD_CHARGER:
		return 2000;
	default:
		return 0;
	}
}

/* Dynamic MIVR table. Linux inherits MIVR from LK and checks it before
 * a supervised session. No lowering of the trip threshold is needed.
 */
static inline int bp_mivr_uv(int bat_uv)
{
	if (bat_uv < 4200000 - 200000)
		return 4200000;
	if (bat_uv < 4400000 - 200000)
		return 4400000;
	return 4500000;
}

static inline bool bp_input_5v(int uv)
{
	return uv >= BP_CHECK_MIN_UV && uv <= BP_CHECK_MAX_UV;
}

static inline int bp_thermal(const struct bp_reading *r, enum bp_jeita zone)
{
	if (r->input_error || r->battery_error || r->divider_error)
		return r->input_error ?: r->battery_error ?: r->divider_error;
	/* Narrow bench admission window, inside the stock JEITA band.
	 * None of these sensors measures the USB connector.
	 */
	if (zone != BP_NORMAL || r->bat.decic < 160 || r->bat.decic >= 390 ||
	    r->bat.uv < BP_MIN_BAT_UV || r->bat.uv >= BP_BAT_CV_UV ||
	    r->in.die_c < 0 || r->in.die_c >= 65)
		return -ERANGE;
	if (r->status >> 6 == 3 || (r->stat1 & BIT(4)) ||
	    (r->stat2 & (BIT(1) | GENMASK(7, 4))) ||
	    (r->stat4 & BIT(3)))
		return -EIO;
	return 0;
}

static inline int bp_switch_check(const struct bp_reading *r,
				  enum bp_jeita zone)
{
	int ret = bp_thermal(r, zone);

	if (ret)
		return ret;
	if (!r->in.online || !bp_input_5v(r->in.vbus_uv))
		return -ENOLINK;
	if ((r->div_stat & BIT(6)) || (r->div_ctrl & BIT(4)))
		return -EBUSY;
	if ((r->stat1 & BIT(6)) || !(r->sw & BIT(4)) ||
	    !(r->timer & BIT(1)) || !(r->status & BIT(1)) ||
	    (r->ichg >> 2) > 49 || (r->cv >> 1) > 81 ||
	    (r->mivr >> 1) < 3 || (r->mivr >> 1) > 6)
		return -EPROTO;
	if (bp_cv_uv(r) > bp_jeita_limit(zone) || r->bat.uv >= bp_cv_uv(r))
		return -ERANGE;
	if ((bp_aicr_ma(r) <= BP_SW_MAX_MA && r->in.ibus_ua > 500000) ||
	    (bp_ichg_ma(r) <= BP_SW_MAX_MA && r->bat.ua > 500000))
		return -EOVERFLOW;
	return 0;
}

/* Registers in sc8541_reg_fields +1aa4990, not inferred from an
 * Android device-tree "*-dis" label. Never set or clear their masks.
 */
static u32 bp_missing_protections(const struct bp_reading *r)
{
	return (!!(r->div_temp & BIT(7)) << 0) |
	       (!!(r->div_temp & BIT(3)) << 1) |
	       (!!(r->div_temp & BIT(2)) << 2) |
	       (!!(r->div_timer & BIT(2)) << 3) |
	       (!!(r->vbat_ovp & BIT(7)) << 4) |
	       (!!(r->ibat_ocp & BIT(7)) << 5) |
	       (!!(r->range & BIT(7)) << 6) |
	       (!!(r->ibus_ocp & BIT(7)) << 7) |
	       (!!(r->range & BIT(2)) << 8) |
	       (!!(r->vout & BIT(7)) << 9) |
	       (!!(r->vbat_alarm & BIT(7)) << 10) |
	       (!!(r->ibat_alarm & BIT(7)) << 11) |
	       (!!(r->vbus_alarm & BIT(7)) << 12);
}

/* Image +bb574..bb648. One divider is fitted on BL8000. A value
 * above the last cable band is an error, never an unlimited source.
 */
static inline int bp_cable_limit_ma(unsigned int mohm)
{
	static const u16 resistance[] = { 275, 300, 375, 500 };
	static const u16 limit[] = { 3000, 2500, 2000, 1500 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(limit); i++)
		if (mohm <= resistance[i])
			return limit[i];
	return 0;
}

/* Verified discrete ADC model. +d733cc..d73420, +1aa5058/+1aa5080. */
static inline int bp_div_adc(unsigned int channel, u16 raw)
{
	static const u16 mul[] = { 25, 375, 5, 5, 125, 125, 3125,
				    9766, 9766, 5 };
	static const u32 div[] = { 10, 100, 1, 1, 100, 100, 1000,
				    100000, 100000, 10 };

	if (channel >= ARRAY_SIZE(mul) || raw == 0xffff)
		return -EINVAL;
	return (u32)raw * mul[channel] / div[channel];
}

/* Hard conditions before any voltage above the 5 V contract. */
static inline int bp_pe_ready(const struct bp_reading *r, enum bp_jeita zone,
		       bool starting)
{
	int ret = bp_thermal(r, zone);

	if (ret)
		return ret;
	if (r->soc_error || !r->soc_ns || r->soc < 0)
		return r->soc_error ?: -ENODATA;
	if (!r->soc || r->soc >= 80 || r->bat.uv >= BP_START_MAX_UV)
		return -ERANGE;
	if (!r->in.online || r->in.vbus_uv > BP_INPUT_MAX_UV)
		return -ENOLINK;
	if (bp_missing_protections(r) || (r->vbus_ovp & BIT(7)))
		return -EACCES;
	if (starting && ((r->div_stat & BIT(6)) || (r->div_ctrl & BIT(4))))
		return -EBUSY;
	if (!r->pump_adc || r->div_die_c <= 0 || r->div_die_c >= 90)
		return -ENODATA;
	return 0;
}

/* +bb820..bb8cc. The unloaded divider uses the factory 210% factor.
 * Charge-current headroom is never inferred from VBUS alone.
 */
static inline int bp_div_bus_mv(int bat_mv, bool loaded)
{
	return (bat_mv * (loaded ? 202 : 210) + 50) / 100;
}

static inline int bp_soft_step_ma(int bat_uv)
{
	if (bat_uv >= 4200000)
		return 50;
	if (bat_uv >= 4000000)
		return 100;
	return 250;
}

#endif
