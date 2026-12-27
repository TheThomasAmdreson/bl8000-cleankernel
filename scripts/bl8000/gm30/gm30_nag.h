/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_GM30_NAG_H
#define BL8000_GM30_NAG_H

#include "gm30_v.h"

/*
 * Decoder only. Caller supplies two matching samples, using the same
 * MT6359P regmap, and the original unquantized reference if known. None
 * of these reads on its own proves a fresh, closed integration interval.
 */
struct gm30_nag_raw {
	unsigned short ctrl, zcv, thr_lo, thr_hi; /* 11be, 11c0, 11c2, 11c4 */
	unsigned short cnt_lo, cnt_hi, delta;    /* 11c6, 11c8, 11ca */
	unsigned short cum_lo, cum_hi, vbat;     /* 11cc, 11ce, 11d2 */
};

struct gm30_nag {
	int enabled, irq, period_code, ref, threshold;
	int count, delta, cumulative, vbat, corner;
};

static inline long long gm30_nag_scale(int raw)
{
	return (long long)raw * 63000 / 32768;
}

static inline int gm30_nag_decode(struct gm30_nag *out,
				  const struct gm30_nag_raw *r,
				  int reference)
{
	struct gm30_nag n;
	int raw;

	if (!out || !r)
		return -EINVAL;
	if (!(r->vbat & 0x8000))
		return -ENODATA;
	if (r->ctrl == 0xffff || r->vbat == 0xffff ||
	    r->cnt_hi > 0x3ff || r->cum_hi > 0x7ff || r->thr_hi > 0x7ff ||
	    r->zcv > 0x7fff)
		return -ERANGE;

	n.enabled = r->ctrl & 1;
	n.irq = (r->ctrl >> 10) & 1;
	n.period_code = (r->ctrl >> 3) & 3;
	n.count = r->cnt_lo + ((int)r->cnt_hi << 16);
	n.ref = gm30_nag_scale(r->zcv);
	n.threshold = gm30_nag_scale(r->thr_lo + ((int)r->thr_hi << 16));
	n.delta = gm30_nag_scale(r->delta);
	n.vbat = gm30_nag_scale(r->vbat & 0x7fff);
	n.corner = 0;
	if (reference <= 0 || reference > 63000 ||
	    (long long)reference * 32768 / 63000 != r->zcv)
		return -ESTALE;

	/* Image +8517bc..851814 and +852d44..852e60. */
	if (reference > 31500 && n.vbat < 31500) {
		n.corner = 1;
		raw = r->cum_lo & 0x7fff;
	} else if (reference < 31500 && n.vbat > 31500) {
		n.corner = 2;
		raw = (int)r->cum_lo - 32768;
	} else {
		raw = r->cum_lo + ((int)r->cum_hi << 16);
		if (raw & (1 << 26))
			raw -= 1 << 27;
	}
	n.cumulative = gm30_nag_scale(raw);
	*out = n;
	return 0;
}

/*
 * Diagnostic-only decoder when the unquantized programmed ZCV is
 * unavailable. Compute the entire integer preimage of the register and
 * accept the corner only if both ends select exactly the same branch.
 * A stable repetition is not proof of a new interrupt, or a timestamp.
 */
static inline int gm30_nag_verified(struct gm30_nag *out,
				    const struct gm30_nag_raw *a)
{
	struct gm30_nag lo, hi;
	int low, high, ret;

	if (!a || !out)
		return -EINVAL;
	if ((a->ctrl & 0x41d) != 0x411 || !(a->cnt_hi || a->cnt_lo) ||
	    !a->zcv || a->zcv > 0x7fff || !a->thr_lo ||
	    a->thr_lo > 0x7fff || a->thr_hi)
		return -ENODATA;
	low = ((long long)a->zcv * 63000 + 32767) / 32768;
	high = ((long long)(a->zcv + 1) * 63000 + 32767) / 32768 - 1;
	ret = gm30_nag_decode(&lo, a, low);
	if (ret)
		return ret;
	ret = gm30_nag_decode(&hi, a, high);
	if (ret)
		return ret;
	if (lo.corner != hi.corner)
		return -ENODATA;
	*out = lo;
	return 0;
}

/* The kernel exports one copy after comparing the two. A caller with
 * two unverified samples must perform the same comparison here.
 */
static inline int gm30_nag_passive(struct gm30_nag *out,
				   const struct gm30_nag_raw *a,
				   const struct gm30_nag_raw *b)
{
	if (!a || !b || !out)
		return -EINVAL;
	if (a->ctrl != b->ctrl || a->zcv != b->zcv ||
	    a->thr_lo != b->thr_lo || a->thr_hi != b->thr_hi ||
	    a->cnt_lo != b->cnt_lo || a->cnt_hi != b->cnt_hi ||
	    a->delta != b->delta || a->cum_lo != b->cum_lo ||
	    a->cum_hi != b->cum_hi || a->vbat != b->vbat)
		return -EAGAIN;
	return gm30_nag_verified(out, a);
}

/*
 * +25abc..25b1c. The daemon computes an unquantized cumulative
 * threshold. The PMIC path then converts and caps it at 0x7fff.
 */
static inline int gm30_nag_threshold(int quse, int diff_soc, int period,
				     int r_bat, int meter_r, int shunt_r)
{
	long long n, den;

	if (quse <= 0 || diff_soc <= 0 || period <= 0 || r_bat <= 0 ||
	    meter_r < 0 || shunt_r < 0)
		return -EINVAL;
	n = (long long)quse * diff_soc;
	den = (long long)r_bat + meter_r + shunt_r;
	if (!gm30_i32(n) || !gm30_i32(n * 36) || !gm30_i32(den))
		return -ERANGE;
	n = (int)(n * 36) / 10000 / period;
	n *= den;
	if (!gm30_i32(n))
		return -ERANGE;
	return (int)n / 100;
}

#endif /* BL8000_GM30_NAG_H */
