/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_GM30_V_H
#define BL8000_GM30_V_H

#include <errno.h>
#include <limits.h>

#if INT_MAX != 2147483647 || INT_MIN != -2147483647 - 1 || USHRT_MAX != 65535
#error "The BL8000 GM30 host model needs 32-bit int and 16-bit short"
#endif

/*
 * Signed DOD/SOC and loading factors in 1/100 percent. CAR and Quse use
 * 0.1 mAh units. All voltages use 0.1 mV.
 * No sample here establishes an absolute reference or
 * authorizes a charger. A valid initial anchor must be supplied separately.
 */
struct gm30_v_state {
	int car_v, dod, soc;
	int prev_hw_car, seen_hw_car, resistance;
	int dcr_start, dcr_count, dcr_sum, dcr_car1, dcr_car2, dcr_ratio;
	unsigned int last_event;
};

struct gm30_v_input {
	int d0_dod, quse, hw_car;
	/* Both interpolated using PREVIOUS V DOD and table +0x7f5c. */
	int r_discharge, r_charge;
	int temp_c, table_c;
	int ratio, ratio_mode, temp_threshold, fixed_r;
	int meter_r, shunt_r, period_s;
	/*
	 * Zero = fg_update_v_dod(1). Otherwise a proven unique NAFG
	 * interrupt epoch, never a read of an unchanged accumulation.
	 */
	unsigned int nafg_event;
	int cumulative, nag_vbat, dcr_limit;
};

struct gm30_vc {
	int mode, soc, difference;
};

static inline int gm30_i32(long long v)
{
	return v >= INT_MIN && v <= INT_MAX;
}

/*
 * +0x1af1c..1af82. The caller selects the stock or custom ageing
 * factor from pdata+0x258. Truncation applies after EVERY product.
 */
static inline int gm30_v_quse(int qmax, int age, int lf1, int lf2)
{
	const int factors[] = { age, lf1, lf2 };
	int i;

	if (qmax <= 0)
		return -EINVAL;
	for (i = 0; i < 3; i++) {
		long long product = (long long)qmax * factors[i];

		if (!gm30_i32(product) || product < 10000)
			return -ERANGE;
		qmax = (int)product / 10000;
	}
	return qmax;
}

/*
 * +0x19a6e..0x19ad6. D0 is OCV_to_DOD(V_D0_OCV) on table V, not
 * the live loaded battery voltage. The vendor code clamps negative DOD
 * only. An unphysical returned SOC still needs rejection by the caller.
 */
static inline int gm30_v_calc(int d0, int quse, int *car, int *dod, int *soc)
{
	long long value;

	if (!car || !dod || !soc || quse <= 0 || d0 < 0 || d0 > 10000)
		return -EINVAL;
	if (car == dod || car == soc || soc == dod)
		return -EINVAL;
	value = (long long)*car * 10000;
	if (!gm30_i32(value))
		return -ERANGE;
	value = (long long)d0 - (int)value / quse;
	if (!gm30_i32(value))
		return -ERANGE;
	if (value < 0) {
		if (!gm30_i32((long long)d0 * quse))
			return -ERANGE;
		*car = (d0 * quse) / 10000;
		value = 0;
	}
	*dod = (int)value;
	*soc = 10000 - *dod;
	return 0;
}

/*
 * +0x1db6a..1dbb6, +0x1dc86..1dcbe. The first stream uses
 * effective R and voltage qualification. DCR uses uncorrected R.
 */
static inline int gm30_sw_delta(int accumulated, int battery_r,
				const struct gm30_v_input *in, int *out)
{
	long long r, v;

	if (!in || !out || battery_r <= 0 || in->meter_r < 0 ||
	    in->shunt_r < 0 || in->period_s <= 0)
		return -EINVAL;
	r = (long long)battery_r + in->meter_r + in->shunt_r;
	v = (long long)accumulated * -10000;
	if (!gm30_i32(v) || !gm30_i32(r))
		return -ERANGE;
	v = (long long)((int)v / (int)r) * in->period_s;
	if (!gm30_i32(v))
		return -ERANGE;
	*out = (int)v / 3600;
	return 0;
}

static inline int gm30_v_dcr(struct gm30_v_state *v,
			      const struct gm30_v_input *in, int raw_r)
{
	int inc, ret;
	long long sum, base, end, den, ratio;

	if (!v || !in)
		return -EINVAL;
	if (v->dcr_start != 1) {
		v->dcr_count = 0;
		v->dcr_car1 = 0;
		v->dcr_sum = 0;
		return 0;
	}
	if (v->dcr_count < 0 || in->dcr_limit < 0)
		return -EINVAL;
	ret = gm30_sw_delta(in->cumulative, raw_r, in, &inc);
	if (ret)
		return ret;
	sum = (long long)v->dcr_sum + inc;
	if (!gm30_i32(sum))
		return -ERANGE;
	if (v->dcr_count < in->dcr_limit) {
		v->dcr_sum = (int)sum;
		v->dcr_count++;
		return 0;
	}
	if (v->dcr_car1 == INT_MIN || in->hw_car == INT_MIN)
		return -ERANGE;
	base = v->dcr_car1;
	end = in->hw_car;
	den = (end < 0 ? -end : end) - (base < 0 ? -base : base);
	if (den < 0)
		den = -den;
	sum = (sum < 0 ? -sum : sum) * 100;
	/* The hardware UDIV-by-zero result is not a usable calibration. */
	if (!den || !gm30_i32(den) || sum > UINT_MAX)
		return -ERANGE;
	ratio = (unsigned int)sum / (unsigned int)den;
	if (!gm30_i32(ratio))
		return -ERANGE;
	v->dcr_sum += inc;
	v->dcr_ratio = ratio > 100 ? (int)ratio : 100;
	v->dcr_car2 = in->hw_car;
	v->dcr_start = 0;
	return 0;
}

/*
 * +0x198a8..0x19cd6. Commit only after all arithmetic succeeds.
 * An IRQ sample must come from the current, newly delimited ZCV window.
 * This local event token is a guard, not a physical PMIC counter.
 */
static inline int gm30_v_step(struct gm30_v_state *out,
			       const struct gm30_v_input *in)
{
	struct gm30_v_state v;
	long long value;
	int raw_r, inc, ret;

	if (!out || !in || in->r_charge <= 0 || in->r_discharge <= 0)
		return -EINVAL;
	if (!gm30_i32((long long)in->temp_c - in->table_c))
		return -ERANGE;
	v = *out;
	raw_r = v.seen_hw_car && v.prev_hw_car < in->hw_car ?
			in->r_charge : in->r_discharge;
	v.resistance = raw_r;
	if (in->ratio_mode == 1 ||
	    (!in->ratio_mode && (long long)in->temp_c - in->table_c >
	     in->temp_threshold)) {
		value = (long long)raw_r * in->ratio;
		if (!gm30_i32(value))
			return -ERANGE;
		v.resistance = (int)value / 100;
	} else if (in->ratio_mode == 2) {
		v.resistance = in->fixed_r;
	} else if (in->ratio_mode) {
		return -EINVAL;
	}
	if (v.resistance <= 0)
		return -ERANGE;
	if (in->nafg_event) {
		if (in->nafg_event <= v.last_event)
			return -ESTALE;
		if (v.last_event && in->nafg_event != v.last_event + 1)
			return -ENODATA;
		ret = gm30_v_dcr(&v, in, raw_r);
		if (ret)
			return ret;
		ret = gm30_sw_delta(in->cumulative, v.resistance, in, &inc);
		if (ret)
			return ret;
		value = (long long)v.car_v + (in->nag_vbat >= 26000 ? inc : 0);
		if (!gm30_i32(value))
			return -ERANGE;
		v.car_v = (int)value;
		v.last_event = in->nafg_event;
	}
	ret = gm30_v_calc(in->d0_dod, in->quse, &v.car_v, &v.dod, &v.soc);
	if (ret)
		return ret;
	v.prev_hw_car = in->hw_car;
	v.seen_hw_car = 1;
	*out = v;
	return 0;
}

/*
 * +0x24398..0x243aa applies FORCE_VC_MODE once at startup.
 * 1 means C, 2 forces V, zero leaves the selected bootstrap path.
 */
static inline int gm30_vc_init(int boot_mode, int force_vc)
{
	return force_vc == 1 ? 1 : force_vc == 2 ? 0 : boot_mode;
}

/*
 * +0x19d74..0x19ebe. Default profile from Image +d4a6e8/+d4a700.
 * Equality trips the threshold. V does not auto-return to C here.
 */
static inline int gm30_vc_select(struct gm30_vc *out, int c_soc, int v_soc,
				 int disable_nafg, int low_temp, int force_vc)
{
	long long d = (long long)c_soc - v_soc;
	int limit;

	if (!out)
		return -EINVAL;
	if (!gm30_i32(d) || !gm30_i32(-d))
		return -ERANGE;
	out->difference = (int)d;
	if (out->mode == 1 && !force_vc && disable_nafg != 1 &&
	    low_temp != 1) {
		limit = (c_soc > 7000 || c_soc < 3000) ? 300 : 500;
		if ((d < 0 ? -d : d) >= limit)
			out->mode = 0;
	}
	out->soc = out->mode == 1 ? c_soc : v_soc;
	return 0;
}

#endif /* BL8000_GM30_V_H */
