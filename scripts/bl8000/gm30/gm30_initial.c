// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000, libfgauge_gm30.so, normal EMBEDDED_SEL=1 startup only.
 * Pure integer model, no device operations, file calls, or synthetic SOC.
 * Addresses are Thumb VAs in the pinned vendor ELF. See initial.rst.
 */
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif
#include "gm30_initial.h"

#define GM30_MAX32 2147483647
#define GM30_MIN32 (-GM30_MAX32 - 1)
#define GM30_NV_BYTES 216U
#define GM30_FULL 10000
#define GM30_ROWS 100U

_Static_assert(sizeof(int) == 4, "GM30 needs 32-bit int");

static int narrowed(long long x, int *out)
{
	if (x < GM30_MIN32 || x > GM30_MAX32)
		return -ERANGE;
	*out = (int)x;
	return 0;
}

static int bound(int x, int low, int high)
{
	return x < low ? low : x > high ? high : x;
}

static int binary(int x)
{
	return x == 0 || x == 1;
}

static int valid_soc(int x)
{
	return x >= 0 && x <= GM30_FULL;
}

static int valid_ocv(int x)
{
	return x > 0 && x <= 65535;
}

static long long distance(int a, int b)
{
	long long d = (long long)a - b;

	return d < 0 ? -d : d;
}

static int known(const struct gm30_initial *in, unsigned int mask)
{
	return (in->facts & mask) == mask;
}

/* Factory Image +0x851510..0x85158c. RTC-invalid forces removal and 31. */
int gm30_decode_boot(unsigned int swcid, unsigned int spare0_05a4,
		     unsigned int ui_05aa, unsigned int con0_0d9a,
		     unsigned int init_0d14, struct gm30_snapshot *out)
{
	unsigned int spare0 = spare0_05a4 >> 8;
	unsigned int spare = ui_05aa >> 8;

	if (!out)
		return -EINVAL;
	*out = (struct gm30_snapshot){ .rtc_invalid = 1, .removed = 1 };
	if (!swcid || swcid == 65535 ||
	    (swcid | spare0_05a4 | ui_05aa | con0_0d9a | init_0d14) > 65535)
		return -ERANGE;

	out->rtc_invalid = !(spare & 128);
	out->rtc_percent = spare & 127;
	out->removed = out->rtc_invalid ||
		(((spare0 >> 5) & 1) ^ ((swcid & 0xff00) != 0x3500));
	out->plug_time = out->rtc_invalid ? 31 : (int)(spare0 & 31);
	out->con0_percent = (int)(con0_0d9a >> 9);
	out->nv_fail = (con0_0d9a >> 4) & 1;
	out->fg_initialized = init_0d14 & 1;
	/* +0x851bf4..0x851c44 clears bit 0 if bit 1 is set, before
	 * +0xd56b24..0xd56b40 snapshots info(0) and clears it.
	 */
	out->pl_charger = (con0_0d9a >> 1) & 1;
	out->two_sec_reboot = !out->pl_charger && (con0_0d9a & 1);
	return 0;
}

static int le32(const unsigned char *p)
{
	unsigned int u = p[0] | ((unsigned int)p[1] << 8) |
		((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);

	return u <= GM30_MAX32 ? (int)u : -1 - (int)~u;
}

/* +0x237b8. Only a structural check. No implicit currency or integrity. */
int gm30_decode_nv(const unsigned char *data, unsigned int len,
		   struct gm30_old *out)
{
	if (!out)
		return -EINVAL;
	*out = (struct gm30_old){ 0 };
	if (!data || len != GM30_NV_BYTES)
		return -ENODATA;
	if (le32(data) != 0x58 || le32(data + 4) != 0x2fc ||
	    le32(data + 8) != 0xd8 || le32(data + 12) != 1)
		return -EBADMSG;
	out->temperature = le32(data + 0x10);
	out->aging = le32(data + 0x1c);
	out->soc = le32(data + 0x2c);
	out->c_soc = le32(data + 0x30);
	out->c_ocv = le32(data + 0x34);
	out->v_soc = le32(data + 0x38);
	out->v_ocv = le32(data + 0x3c);
	out->ui_soc = le32(data + 0x40);
	out->vc = le32(data + 0x44);
	out->car = le32(data + 0x4c);
	out->car_v = le32(data + 0x78);
	out->ui_ocv = le32(data + 0xcc);
	out->dlpt = le32(data + 0xd4);
	return 0;
}

/* Check all possible signed interpolation products up front. Do not
 * reorder voltages or discard repeated DOD rows in a generated profile.
 */
static int check_profile(const struct gm30_point *p, unsigned int n, int use_r)
{
	unsigned int i;
	long long delta;

	if (!p || n < 2 || n > GM30_ROWS)
		return -ENODATA;
	for (i = 0; i < n; ++i) {
		if (!valid_ocv(p[i].voltage))
			return -ERANGE;
		if (use_r && (p[i].resistance <= 0 ||
			      p[i].resistance > 65535))
			return -ERANGE;
		if (p[i].dod < -32768 || p[i].dod > 32767)
			return -ERANGE;
		if (i == 0)
			continue;
		delta = (long long)p[i].dod - p[i - 1].dod;
		if (delta < 0 || delta * distance(p[i - 1].voltage,
						 p[i].voltage) > GM30_MAX32 ||
		    (use_r && delta * distance(p[i - 1].resistance,
					      p[i].resistance) > GM30_MAX32))
			return -ERANGE;
	}
	if (p[0].dod == p[n - 1].dod)
		return -ERANGE;
	return 0;
}

/* +0x19134. Every call brackets x between x1 and x2. */
static int interp(int x1, int y1, int x2, int y2, int x)
{
	return x1 == x2 ? y1 : y1 + (x - x1) * (y2 - y1) / (x2 - x1);
}

/* SOC_to_OCV +0x1ab64 uses >=. fg_read_[vr]_by_d uses >. */
static int by_dod(const struct gm30_point *p, unsigned int n, int d,
		  int strict, int resistance)
{
	unsigned int i;
	int prev, next;

	for (i = 0; i < n; ++i)
		if (strict ? p[i].dod > d : p[i].dod >= d)
			break;
	if (i == n)
		return resistance ? p[n - 1].resistance : p[n - 1].voltage;
	next = resistance ? p[i].resistance : p[i].voltage;
	if (i == 0)
		return next;
	prev = resistance ? p[i - 1].resistance : p[i - 1].voltage;
	return interp(p[i - 1].dod, prev, p[i].dod, next, d);
}

static int ocv_for_soc(const struct gm30_initial *in, int soc)
{
	return by_dod(in->v, in->count, GM30_FULL - soc, 0, 0);
}

/* OCV_to_DOD and OCV_to_DOD_c, +0x1a594 and +0x1a394. */
static int dod_for_ocv(const struct gm30_point *p, unsigned int n, int ocv)
{
	unsigned int i;

	for (i = 0; i < n; ++i)
		if (p[i].voltage <= ocv)
			break;
	if (!i)
		return p[0].dod;
	if (i == n)
		return p[n - 1].dod;
	return interp(p[i - 1].voltage, p[i - 1].dod,
		      p[i].voltage, p[i].dod, ocv);
}

/* +0x1dab4, +0x1d798. Different rounding constants are intentional.
 * Neither RAC nor HWOCV is used in the binary search.
 */
int gm30_swocv(const struct gm30_point *v, unsigned int count,
	       int ptim_v, int ptim_i, int *ocv)
{
	int probe = 50000, step = 50000;
	int d, r, vbat, prod, ret;

	if (!ocv)
		return -EINVAL;
	*ocv = 0;
	ret = check_profile(v, count, 1);
	if (ret)
		return ret;
	if (!valid_ocv(ptim_v))
		return -ERANGE;
	for (;;) {
		d = (probe + 50) / 10;
		vbat = by_dod(v, count, d, 1, 0);
		r = by_dod(v, count, d, 1, 1) + 75;
		if (narrowed((long long)ptim_i * r, &prod))
			return -ERANGE;
		vbat += (prod / 1000 + 5) / 10;
		if (step < 6 || vbat == ptim_v)
			break;
		step /= 2;
		probe += vbat > ptim_v ? step : -step;
	}
	*ocv = by_dod(v, count, (probe + 5) / 10, 1, 0);
	return 0;
}

static int effective_capacity(const struct gm30_initial *in,
			      const struct gm30_old *old, int *cap)
{
	int product, aging;

	if (!known(in, GM30_QMAX))
		return -ENODATA;
	if (in->qmax_0ma <= 0 || old->aging <= 0 || old->aging > GM30_FULL)
		return -ERANGE;
	aging = old->aging < 9000 ? 9000 : old->aging;
	if (narrowed((long long)in->qmax_0ma * aging, &product))
		return -ERANGE;
	*cap = product / GM30_FULL;
	return *cap > 0 ? 0 : -ERANGE;
}

static int car_gap(int car, int cap, int *gap)
{
	int product;

	if (narrowed((long long)car * GM30_FULL, &product))
		return -ERANGE;
	*gap = product / cap;
	return 0;
}

/* +0x2287c. The vendor replaces BOTH signs of an out-of-limit delta
 * with the positive limit. Report that substitution to the caller.
 */
static int gap_seed(const struct gm30_initial *in, const struct gm30_old *old,
		    int path, struct gm30_seed *s)
{
	int cap, limit, delta, gap_c, gap_ui, ret;

	/* cmd 85.1 passes info(7) to an implementation supporting 0..6.
	 * A zero response is not proof of a measured shutdown delta.
	 */
	if (!known(in, GM30_SHUTDOWN_CAR)) {
		s->adjustments |= GM30_NO_SHUTDOWN_CAR;
		return -ENODATA;
	}
	if (!known(in, GM30_INIT_CAR | GM30_PL_CHARGER))
		return -ENODATA;
	if (!binary(in->snap.pl_charger))
		return -ERANGE;
	ret = effective_capacity(in, old, &cap);
	if (ret)
		return ret;
	limit = 2 * (in->qmax_0ma * 50 / GM30_FULL);
	if (limit <= 0)
		return -ERANGE;
	delta = in->shutdown_car_diff;
	if (distance(delta, 0) >= limit) {
		delta = limit;
		s->adjustments |= GM30_CAR_LIMITED;
	}
	delta += in->snap.pl_charger ? 5 : -35;
	if (narrowed((long long)delta + in->init_car, &s->car_v) ||
	    car_gap(delta, cap, &gap_c) || car_gap(s->car_v, cap, &gap_ui))
		return -ERANGE;
	s->path = path;
	s->c_ocv = ocv_for_soc(in, old->c_soc + bound(gap_c, -200, 200));
	s->v_ocv = ocv_for_soc(in, old->v_soc);
	s->ui_seed = old->ui_soc + bound(gap_ui, -200, 200);
	s->vc = old->vc;
	return 0;
}

static int check_hw(const struct gm30_initial *in)
{
	if (!known(in, GM30_HW_OCV) || in->hw_unreliable)
		return -ENODATA;
	return valid_ocv(in->hw_ocv) ? 0 : -ERANGE;
}

static int soc_for_ocv(const struct gm30_initial *in, int ocv)
{
	return GM30_FULL - dod_for_ocv(in->v, in->count, ocv);
}

/* +0x23080. Temperature takes priority over gauge initialization. */
static int embedded(const struct gm30_initial *in, const struct gm30_old *old,
		    struct gm30_seed *s)
{
	int ret, gap, product, cap;

	if (distance(in->temperature, old->temperature) > 15) {
		if (!valid_ocv(old->ui_ocv))
			return -ERANGE;
		s->path = 16;
		s->c_ocv = ocv_for_soc(in, old->c_soc);
		s->v_ocv = ocv_for_soc(in, old->v_soc);
		s->ui_seed = soc_for_ocv(in, old->ui_ocv);
		s->vc = old->vc;
		s->reset_adc = 1;
		return 0;
	}
	if (!in->snap.fg_initialized)
		return gap_seed(in, old, 8, s);
	if (!known(in, GM30_SHUTDOWN_TIME))
		return -ENODATA;
	if (in->shutdown_seconds < 0)
		return -ERANGE;
	ret = effective_capacity(in, old, &cap);
	if (ret)
		return ret;
	if (in->shutdown_seconds <= 1800) {
		if (!known(in, GM30_INIT_CAR | GM30_CHARGER))
			return -ENODATA;
		if (!binary(in->charger) || !valid_ocv(old->c_ocv))
			return -ERANGE;
		if (narrowed((long long)in->init_car - old->car, &s->car_v) ||
		    car_gap(s->car_v, cap, &gap))
			return -ERANGE;
		if (gap < -200 || gap > (in->charger ? 200 : 0)) {
			gap = 0;
			s->car_v = 0;
			s->adjustments |= GM30_CAR_GAP_DROPPED;
		}
		s->path = 9;
		s->c_ocv = old->c_ocv;
		s->v_ocv = ocv_for_soc(in, old->v_soc);
		s->ui_seed = old->ui_soc + gap;
		s->vc = old->vc;
		return 0;
	}
	ret = check_hw(in);
	if (ret)
		return ret;
	if (narrowed((long long)in->shutdown_seconds * 20, &product))
		return -ERANGE;
	s->car_v = -product / 36000;
	if (car_gap(s->car_v, cap, &gap) ||
	    narrowed((long long)old->ui_soc + gap, &s->ui_seed))
		return -ERANGE;
	s->path = 10;
	s->c_ocv = in->hw_ocv;
	s->v_ocv = in->hw_ocv;
	s->vc = 1;
	return 0;
}

/* +0x234c4, +0x22fe0, +0x22c50, +0x22ae8. Only a validated old
 * record is accepted here. The RTC plug time has five bits, so stock
 * paths 6 and 7 (time > 32) are unreachable with this PMIC.
 */
static int relocate(const struct gm30_initial *in, const struct gm30_old *old,
		    int prev, int sw, struct gm30_seed *s)
{
	int ret, sw_old, sw_hw, hw_old;

	ret = check_hw(in);
	if (ret)
		return ret;
	if (!known(in, GM30_HW_VERSION))
		return -ENODATA;
	/* Image +0x853be0 returns 2000. The 800 threshold in GM30 is
	 * only for version 1000 when a preloader charger is present.
	 */
	if (in->hw_version != 2000)
		return -EOPNOTSUPP;
	sw_old = (int)distance(sw, prev);
	sw_hw = (int)distance(sw, in->hw_ocv);
	hw_old = (int)distance(in->hw_ocv, prev);
	if (hw_old > 300 &&
	    distance(in->temperature, old->temperature) > 5) {
		s->path = 5;
		s->c_ocv = in->hw_ocv;
		s->v_ocv = in->hw_ocv;
		s->vc = 1; /* unreliable HWOCV was rejected above */
		s->ui_opt = 1;
		s->ui_seed = soc_for_ocv(in, in->hw_ocv);
		s->reset_aging = 1;
		return 0;
	}
	if (hw_old <= 300 || sw_hw >= sw_old) {
		if (sw_old <= 300)
			return gap_seed(in, old, 1, s);
		if (prev > in->ptim_v && prev - in->ptim_v < 1000) {
			s->path = 2;
			s->c_ocv = sw;
			s->v_ocv = sw;
			s->ui_seed = old->ui_soc;
			s->reset_aging = 1;
			return 0;
		}
	}
	s->path = sw_hw > (in->temperature > 5 ? 300 : 1500) ? 4 : 3;
	s->c_ocv = s->path == 4 ? sw : in->hw_ocv;
	s->v_ocv = s->c_ocv;
	s->ui_seed = soc_for_ocv(in, s->v_ocv);
	s->ui_opt = 1;
	s->reset_aging = 1;
	return 0;
}


static int choose(const struct gm30_initial *in, struct gm30_seed *s)
{
	const struct gm30_snapshot *snap = &in->snap;
	struct gm30_old old = { 0 };
	int mismatch = 0, sw, ret, prev, product, boot, rtc;

	rtc = snap->rtc_percent * 100;
	if (snap->rtc_invalid) {
		s->route = GM30_FLOW_RELOCATION;
		return -ENODATA;
	}
	if (snap->nv_fail && snap->con0_percent) {
		/* +0x23e88 computes a temporary C value. At +0x23ed0 both
		 * arguments to dod_init_result are the V-table conversion.
		 */
		s->route = GM30_FLOW_CON0;
		if (snap->removed || !known(in, GM30_CON0_CURRENT) ||
		    in->con0_again != snap->con0_percent)
			return -ENODATA;
		if (snap->con0_percent > 100)
			return -ERANGE;
		s->path = 13;
		s->c_ocv = ocv_for_soc(in, snap->con0_percent * 100);
		s->v_ocv = s->c_ocv;
		s->ui_seed = rtc;
		s->reset_adc = 1;
		s->reset_aging = 1;
		return 0;
	}
	if (in->nv == GM30_NV_READY) {
		ret = gm30_decode_nv(in->record, in->record_bytes, &old);
		if (ret)
			return ret;
		if (!valid_soc(old.ui_soc))
			return -ERANGE;
		mismatch = distance(rtc, old.ui_soc) >= 200;
		if (mismatch)
			s->adjustments |= GM30_NV_UI_MISMATCH;
	} else if (in->nv != GM30_NV_UNAVAILABLE) {
		return -ENODATA;
	}
	if (!known(in, GM30_PTIM))
		return -ENODATA;
	ret = gm30_swocv(in->v, in->count, in->ptim_v, in->ptim_i, &sw);
	if (ret)
		return ret;
	if (in->nv == GM30_NV_UNAVAILABLE || mismatch) {
		if (snap->removed) {
			if (!known(in, GM30_TWO_SEC) ||
			    !binary(snap->two_sec_reboot) ||
			    (snap->two_sec_reboot && snap->pl_charger))
				return -ENODATA;
			s->route = snap->two_sec_reboot &&
				distance(sw, ocv_for_soc(in, rtc)) < 1000 ?
				GM30_FLOW_SW_RTC : GM30_FLOW_RELOCATION;
			return -ENODATA;
		}
		s->route = GM30_FLOW_SW_RTC;
		if (snap->nv_fail || (mismatch && !known(in, GM30_OLD_CURRENT)))
			return -ENODATA;
		s->path = 12;
		s->c_ocv = sw;
		s->v_ocv = sw;
		s->ui_seed = rtc;
		s->reset_adc = 1;
		s->reset_aging = 1;
		return 0;
	}

	/* +0x23c50 bypasses the plug-out branch on EMBEDDED_SEL=1.
	 * The strict gate below still refuses to trust such an estimate.
	 */
	if (!known(in, GM30_RAC))
		return -ENODATA;
	if (!valid_soc(old.soc) || in->rac <= 0 ||
	    narrowed((long long)in->ptim_i * in->rac, &product) ||
	    product == GM30_MIN32)
		return -ERANGE;
	boot = in->ptim_v + (-product) / GM30_FULL;
	prev = ocv_for_soc(in, old.soc);
	s->route = distance(boot, prev) > 10000 ?
		GM30_FLOW_RELOCATION : GM30_FLOW_EMBEDDED;
	if (snap->removed || snap->nv_fail || !known(in, GM30_OLD_CURRENT))
		return -ENODATA;
	if (!valid_soc(old.c_soc) || !valid_soc(old.v_soc) ||
	    !binary(old.vc) || old.temperature == -100)
		return -ERANGE;
	if (s->route == GM30_FLOW_RELOCATION)
		return relocate(in, &old, prev, sw, s);
	return embedded(in, &old, s);
}

int gm30_initial_seed(const struct gm30_initial *in, struct gm30_seed *out)
{
	const struct gm30_snapshot *snap;
	struct gm30_seed seed = { 0 };
	int ret;

	if (!out)
		return -EINVAL;
	*out = seed;
	if (!in)
		return -EINVAL;
	if (!known(in, GM30_BOOT | GM30_PROFILES))
		return -ENODATA;
	snap = &in->snap;
	if (!binary(snap->rtc_invalid) || !binary(snap->removed) ||
	    !binary(snap->nv_fail) || !binary(snap->fg_initialized) ||
	    snap->plug_time < 0 || snap->plug_time > 31 ||
	    snap->rtc_percent < 0 || snap->rtc_percent > 100 ||
	    snap->con0_percent < 0 || snap->con0_percent > 127 ||
	    in->temperature == -100)
		return -ERANGE;
	ret = check_profile(in->v, in->count, 1);
	if (ret)
		return ret;
	ret = check_profile(in->c, in->count, 0);
	if (ret)
		return ret;
	ret = choose(in, &seed);
	out->route = seed.route;
	out->adjustments = seed.adjustments;
	if (ret)
		return ret;

	/* +0x225d4. The ADC resets and post-init C/V updates are deliberately
	 * outside this pure model. Only UI is clamped at this point in GM30.
	 */
	seed.ui_seed = bound(seed.ui_seed, 0, GM30_FULL);
	seed.c_dod = dod_for_ocv(in->c, in->count, seed.c_ocv);
	seed.v_dod = dod_for_ocv(in->v, in->count, seed.v_ocv);
	seed.c_soc = GM30_FULL - seed.c_dod;
	seed.v_soc = GM30_FULL - seed.v_dod;
	*out = seed;
	return 0;
}


/* +0x24848..0x24904. Report the keep request, without publishing SOC
 * or assuming the previous state of either keep_100 or soc_100.
 */
int gm30_initial_ui(const struct gm30_seed *seed,
		    const struct gm30_ui_input *in,
		    struct gm30_ui_result *out)
{
	int ui, span;

	if (!out)
		return -EINVAL;
	*out = (struct gm30_ui_result){ 0 };
	if (!seed || !in)
		return -EINVAL;
	if (seed->path <= 0 || in->valid != 1)
		return -ENODATA;
	if (!binary(seed->ui_opt) || !binary(in->charger) ||
	    !binary(in->kpoc) || !valid_soc(in->soc_after_vc) ||
	    !valid_soc(seed->ui_seed) || !valid_soc(in->ps1) ||
	    !valid_soc(in->ps100) || in->ps100 <= in->ps1)
		return -ERANGE;

	ui = seed->ui_seed;
	if (seed->ui_opt) {
		span = in->ps100 - in->ps1;
		ui = ((ui - in->ps1) * GM30_FULL + span / 2) / span;
	}
	out->ui_soc = bound(ui, in->kpoc ? 0 : 100, GM30_FULL);
	if (out->ui_soc >= 9950 && in->charger && in->soc_after_vc > 9000) {
		out->request_keep_100 = 1;
		out->soc_100 = in->soc_after_vc;
	}
	return 0;
}
