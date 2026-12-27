/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_GM30_C_H
#define BL8000_GM30_C_H

#include "gm30_initial.h"
#include "gm30_table.h"

#define GM30_N 100
#define GM30_T 5

struct gm30_curve {
	int temp, min_v, iboot; /* °C, 0.1 mV, 0.1 mA */
	struct gm30_row {
		int q, v, r;
	} row[GM30_N];
};

struct gm30_profile {
	int temp, min_v, iboot, vboot[2], qmax[2];
	int capacity[GM30_N];
	struct gm30_point active[GM30_N];
};

struct gm30_c {
	int d0, dod, soc, quse;
};

/* +1cf54..1d11c. The inverse interpolation starts from the LOWER
 * voltage and stops at the first row strictly below Vboot. Reversing
 * the endpoints here changes integer truncation near a table knot.
 */
static inline int gm30_rebase(struct gm30_profile *p, int pass, int vboot)
{
	int j, qmax, ret;

	if (!p || pass < 0 || pass > 1)
		return -EINVAL;
	for (j = 0; j < GM30_N; j++)
		if (p->active[j].voltage < vboot)
			break;
	if (!j)
		return -ERANGE;
	if (j == GM30_N) {
		qmax = p->capacity[j - 1];
	} else {
		ret = gm30_v_interpolate(p->active[j].voltage, p->capacity[j],
					 p->active[j - 1].voltage, p->capacity[j - 1],
					 vboot, &qmax);
		if (ret)
			return ret;
	}
	/* 0x1d0ba..0x1d102 logs a diagnostic outside 3000..50000.
	 * It does not clamp this pack's 0.1 mAh values to 50000.
	 */
	if (qmax < 3000 || qmax > 100000)
		return -ERANGE;
	for (j = 0; j < GM30_N; j++) {
		if (p->capacity[j] < 0 || p->capacity[j] > 100000)
			return -ERANGE;
		p->active[j].dod = p->capacity[j] * 10000 / qmax;
	}
	p->vboot[pass] = vboot;
	p->qmax[pass] = qmax;
	return 0;
}

/* +1d9e2..1da24, +1d91c..1d95c. The factory adds 5 even when
 * applying negative discharge current. Each SDIV truncates to zero.
 */
static inline int gm30_drop(int iboot, int resistance, int *drop)
{
	long long value;

	if (!drop || iboot <= 0 || iboot > 200000 ||
	    resistance <= 0 || resistance > 65535)
		return -ERANGE;
	value = -(long long)iboot * (resistance + 75);
	if (!gm30_i32(value))
		return -ERANGE;
	*drop = ((int)value / 1000 + 5) / 10;
	return 0;
}

static inline int gm30_compensate(struct gm30_profile *p)
{
	const struct gm30_point *a, *b;
	int j, d, drop, r, v, ret;

	/* +1d89a starts at (size - 2). Keep a valid upper neighbour. */
	for (j = GM30_N - 2; j >= 0; j--) {
		a = p->active + j;
		if (a->dod >= 10000)
			continue;
		ret = gm30_drop(p->iboot, a->resistance, &drop);
		if (ret)
			return ret;
		if (a->voltage + drop > p->min_v)
			break;
	}
	if (j < 0)
		return -ENODATA;
	a = p->active + j;
	b = a + 1;
	/* +1da46, +1d8ec..1d964. A failed bracket is not evidence for
	 * an endpoint. Keep the diagnostic fail-closed on the error path.
	 */
	for (d = b->dod; d >= a->dod; d -= 10) {
		ret = gm30_v_interpolate(a->dod, a->voltage, b->dod,
					 b->voltage, d, &v);
		if (!ret)
			ret = gm30_v_interpolate(a->dod, a->resistance,
						 b->dod, b->resistance, d, &r);
		if (!ret)
			ret = gm30_drop(p->iboot, r, &drop);
		if (ret)
			return ret;
		if (v + drop > p->min_v)
			return gm30_rebase(p, 1, v);
	}
	return -ENODATA;
}

/*
 * +1b440, +1e388. Only the five battery0 tables, QMAX_SEL=1,
 * IBOOT_SEL=0, LOW_TEMP_MODE=0. Data are checked against both DTS
 * copies before the program receives them. No out-of-range extrapolation.
 * daemon_get_rac(+17a32) scales BMD 11 milliohms by ten.
 */
static inline int gm30_construct(const struct gm30_curve *base, int temp,
				 int rac_mohm, struct gm30_profile *p)
{
	const struct gm30_curve *lo, *hi;
	int j, ret, vboot;
	long long product;

	if (!base || !p || rac_mohm < 1 || rac_mohm > 10000)
		return -EINVAL;
	for (j = 1; j < GM30_T; j++)
		if (base[j].temp <= temp && temp <= base[j - 1].temp)
			break;
	if (j == GM30_T)
		return -ERANGE;
	lo = base + j;
	hi = lo - 1;
	*p = (struct gm30_profile){ .temp = temp };
	ret = gm30_v_interpolate(lo->temp, lo->min_v, hi->temp,
				 hi->min_v, temp, &p->min_v);
	if (!ret)
		ret = gm30_v_interpolate(lo->temp, lo->iboot, hi->temp,
					 hi->iboot, temp, &p->iboot);
	if (ret || p->iboot != 5000 || p->min_v < 31000 || p->min_v > 34000)
		return -ERANGE;
	for (j = 0; j < GM30_N; j++) {
		struct gm30_point *pt = p->active + j;

		if (lo->row[j].q != hi->row[j].q)
			return -EINVAL;
		p->capacity[j] = lo->row[j].q;
		ret = gm30_v_interpolate(lo->temp, lo->row[j].v, hi->temp,
					 hi->row[j].v, temp, &pt->voltage);
		if (!ret)
			ret = gm30_v_interpolate(lo->temp, lo->row[j].r,
						 hi->temp, hi->row[j].r,
						 temp, &pt->resistance);
		if (ret || pt->voltage < 20000 || pt->voltage > 50000 ||
		    pt->resistance <= 0 || pt->resistance > 65535 ||
		    (j && (p->capacity[j] <= p->capacity[j - 1] ||
			   pt->voltage > p->active[j - 1].voltage)))
			return -ERANGE;
	}
	product = (long long)p->iboot * (rac_mohm * 10);
	if (!gm30_i32(product))
		return -ERANGE;
	vboot = p->min_v + (int)product / 10000;
	ret = gm30_rebase(p, 0, vboot);
	if (ret)
		return ret;
	return gm30_compensate(p);
}

/* +197d0..1984a, +1a394 and +1ae46..1aeda. The C path does not share
 * the negative-DOD clamp of V. A software user must reject out-of-range
 * SOC. CAR is relative to the same D0, never arbitrary lifetime charge.
 */
static inline int gm30_c_update(const struct gm30_profile *p, int d0_ocv,
				int car, int age, int lf1, int lf2,
				struct gm30_c *out)
{
	struct gm30_c v = { 0 };
	int i, ret;
	long long product;

	if (!p || !out || d0_ocv <= 0 || d0_ocv > 63000 ||
	    age <= 0 || lf1 <= 0 || lf2 <= 0)
		return -EINVAL;
	v.quse = gm30_v_quse(p->qmax[1], age, lf1, lf2);
	if (v.quse <= 0)
		return -ERANGE;
	for (i = 0; i < GM30_N; i++)
		if (p->active[i].voltage <= d0_ocv)
			break;
	if (!i || i == GM30_N) {
		v.d0 = p->active[i ? i - 1 : i].dod;
	} else {
		const struct gm30_point *a = p->active + i - 1;

		ret = gm30_v_interpolate(a->voltage, a->dod, a[1].voltage,
					 a[1].dod, d0_ocv, &v.d0);
		if (ret)
			return ret;
	}
	product = (long long)car * 10000;
	if (!gm30_i32(product) || v.d0 < 0 || v.d0 > 32767)
		return -ERANGE;
	product = (long long)v.d0 - (int)product / v.quse;
	if (!gm30_i32(product) || !gm30_i32(10000 - product))
		return -ERANGE;
	v.dod = (int)product;
	v.soc = 10000 - v.dod;
	*out = v;
	return 0;
}
#endif /* BL8000_GM30_C_H */
