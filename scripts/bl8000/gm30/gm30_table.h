/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_GM30_TABLE_H
#define BL8000_GM30_TABLE_H

#include "gm30_v.h"

/*
 * The caller constructs the exact active TABLE_V from the battery
 * records. The original row contains +4 OCV u16, +6 R u16, +8 DOD s32,
 * +12 Rchg s32 at a 32-byte stride. Use normal host-order fields here.
 */
struct gm30_v_point {
	int ocv, resistance, dod, charging;
};

enum gm30_v_lookup {
	GM30_OCV_TO_DOD, GM30_DOD_TO_OCV, GM30_DOD_TO_R, GM30_DOD_TO_RCHG,
};

static inline int gm30_v_interpolate(int x0, int y0, int x1, int y1,
				      int x, int *out)
{
	long long dx = (long long)x1 - x0;
	long long dy = (long long)y1 - y0;
	long long pos = (long long)x - x0, num, result;

	if (!out)
		return -EINVAL;
	if (!dx) {
		*out = y0;
		return 0;
	}
	if (!gm30_i32(dx) || !gm30_i32(dy) || !gm30_i32(pos))
		return -ERANGE;
	num = dy * pos;
	if (!gm30_i32(num) || (num == INT_MIN && dx == -1))
		return -ERANGE;
	result = (long long)y0 + (int)num / (int)dx;
	if (!gm30_i32(result))
		return -ERANGE;
	*out = (int)result;
	return 0;
}

static inline int gm30_v_lookup(const struct gm30_v_point *table, int n,
				 enum gm30_v_lookup kind, int input, int *out)
{
	int i, x0 = 0, y0 = 0;

	if (!table || !out || n < 1 || n > 100)
		return -EINVAL;
	for (i = 0; i < n; ++i) {
		const struct gm30_v_point *p = &table[i];
		int x = p->dod, y;
		int end;

		switch (kind) {
		case GM30_OCV_TO_DOD:
			x = p->ocv;
			y = p->dod;
			end = x <= input;
			break;
		case GM30_DOD_TO_OCV:
			y = p->ocv;
			end = x >= input;
			break;
		case GM30_DOD_TO_R:
		case GM30_DOD_TO_RCHG:
			y = kind == GM30_DOD_TO_R ? p->resistance : p->charging;
			end = x > input;
			break;
		default:
			return -EINVAL;
		}
		if (end && i)
			return gm30_v_interpolate(x0, y0, x, y, input, out);
		if (end || i == n - 1) {
			*out = y;
			return 0;
		}
		x0 = x;
		y0 = y;
	}
	return -EINVAL;
}

/*
 * +0x198ec..0x19914, +0x19a78..0x19ada. Use the previous DOD for both
 * resistance lookups, but the original V_D0_OCV for the D0 calculation.
 * Rebuild the effective table first if the temperature bin has changed.
 * The three derived input fields replace the caller's values locally.
 */
static inline int gm30_v_profile_step(struct gm30_v_state *out,
				      const struct gm30_v_input *in,
				      const struct gm30_v_point *table,
				      int count, int v0_ocv, int *v_ocv)
{
	struct gm30_v_input sample;
	struct gm30_v_state v;
	int ret;

	if (!out || !in || !v_ocv || v0_ocv <= 0)
		return -EINVAL;
	v = *out;
	sample = *in;
	ret = gm30_v_lookup(table, count, GM30_DOD_TO_R, v.dod,
			    &sample.r_discharge);
	if (ret)
		return ret;
	ret = gm30_v_lookup(table, count, GM30_DOD_TO_RCHG, v.dod,
			    &sample.r_charge);
	if (ret)
		return ret;
	ret = gm30_v_lookup(table, count, GM30_OCV_TO_DOD, v0_ocv,
			    &sample.d0_dod);
	if (ret)
		return ret;
	ret = gm30_v_step(&v, &sample);
	if (ret)
		return ret;
	ret = gm30_v_lookup(table, count, GM30_DOD_TO_OCV, v.dod, v_ocv);
	if (ret)
		return ret;
	*out = v;
	return 0;
}

#endif /* BL8000_GM30_TABLE_H */
