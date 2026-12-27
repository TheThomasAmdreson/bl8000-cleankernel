// SPDX-License-Identifier: GPL-2.0-only
/* Synthetic GM30 voltage and NAG tests. No device or runtime library. */
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "gm30_nag.h"
#include "gm30_table.h"

#ifdef NDEBUG
#error "GM30 tests must run with assertions enabled"
#endif

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static void test_switch(void)
{
	static const int offs[] = {
		-501, -500, -499, -301, -300, -299, 0,
		299, 300, 301, 499, 500, 501,
	};
	struct gm30_vc vc;
	unsigned int j, probes = 0;
	int c, mask;

	for (c = 0; c <= 10000; c++) {
		int th = c >= 3000 && c <= 7000 ? 500 : 300;

		for (j = 0; j < COUNT(offs); j++) {
			int d = offs[j], v = c - d;

			for (mask = 0; mask < 16; mask++) {
				int stay = (mask & 14) || (d < th && d > -th);
				int want_c = (mask & 1) && stay;

				vc.mode = mask & 1;
				assert(!gm30_vc_select(&vc, c, v, !!(mask & 2),
						       !!(mask & 4),
						       !!(mask & 8)));
				assert(vc.mode == want_c);
				assert(vc.soc == (want_c ? c : v));
				assert(vc.difference == d);
				probes++;
			}
		}
	}
	assert(gm30_vc_init(0, 1) == 1 && gm30_vc_init(1, 2) == 0);
	assert(gm30_vc_init(0, 0) == 0 && gm30_vc_init(1, 0) == 1);
	vc.mode = 1;
	assert(!gm30_vc_select(&vc, 3000, 2500, 0, 0, 0) && vc.mode == 0);
	assert(!gm30_vc_select(&vc, 3000, 2999, 0, 0, 0) && vc.mode == 0);
	assert(gm30_vc_select(&vc, INT_MAX, INT_MIN, 0, 0, 0) == -ERANGE);
	assert(gm30_vc_select(&vc, 0, INT_MIN, 0, 0, 0) == -ERANGE);
	printf("VC threshold and gating probes: %u\n", probes);
}

static const struct gm30_v_input fixture = {
	.quse = 81089, .d0_dod = 5000, .hw_car = 200,
	.r_charge = 500, .r_discharge = 1000, .ratio = 100,
	.temp_c = 25, .table_c = 25, .temp_threshold = 1, .period_s = 10,
	.fixed_r = 1500, .meter_r = 75, .nag_vbat = 39600, .cumulative = 1075,
};

/* A failing operation must not consume the event or any other state. */
static void expect_error(struct gm30_v_state *s,
			 const struct gm30_v_input *in, int error)
{
	struct gm30_v_state copy;

	memcpy(&copy, s, sizeof(copy));
	assert(gm30_v_step(s, in) == error);
	assert(!memcmp(s, &copy, sizeof(copy)));
}

static void test_arithmetic(void)
{
	struct gm30_v_state s = { 0 };
	struct gm30_v_input i = fixture;
	int before;

	assert(gm30_v_quse(81089, 9701, 9899, 9811) ==
	       ((81089 * 9701 / 10000) * 9899 / 10000) * 9811 / 10000);
	assert(gm30_v_quse(81089, 10000, 10000, 10000) == 81089);
	assert(!gm30_v_step(&s, &i));
	assert(s.soc == 5000 && s.dod == 5000 && s.car_v == 0);
	assert(s.resistance == 1000);
	i.nafg_event = 7;
	assert(!gm30_v_step(&s, &i));
	assert(s.car_v == -27 && s.soc == 4997 && s.dod == 5003);
	assert(s.last_event == 7);
	expect_error(&s, &i, -ESTALE);
	i.nafg_event = 9;
	expect_error(&s, &i, -ENODATA);

	i.nafg_event = 0;
	i.hw_car = 201;
	assert(!gm30_v_step(&s, &i));
	assert(s.resistance == 500 && s.car_v == -27 && s.soc == 4997);
	i.nafg_event = 8;
	i.hw_car = 202;
	i.ratio = 110;
	i.temp_c = 26;
	i.cumulative = -575;
	assert(!gm30_v_step(&s, &i));
	assert(s.resistance == 500 && s.car_v == 0 && s.soc == 5000);
	i.nafg_event = 9;
	i.temp_c = 27;
	i.hw_car = 203;
	assert(!gm30_v_step(&s, &i));
	assert(s.resistance == 550 && s.car_v == 25);
	i.nafg_event = 10;
	i.temp_c = -2;
	i.ratio_mode = 1;
	assert(!gm30_v_step(&s, &i));
	assert(s.resistance == 1100);
	i.nafg_event = 11;
	i.ratio_mode = 2;
	i.nag_vbat = 25999;
	i.cumulative = 1575;
	before = s.car_v;
	assert(!gm30_v_step(&s, &i));
	assert(s.car_v == before && s.resistance == 1500);
	i.nafg_event = 12;
	i.nag_vbat = 26000;
	assert(!gm30_v_step(&s, &i));
	assert(s.car_v == before - 27);

	/* DCR uses raw R, even if the main stream drops the low VBAT. */
	s.dcr_start = 1;
	s.dcr_car1 = -202;
	i.nafg_event = 13;
	i.cumulative = -1075;
	i.nag_vbat = 25999;
	assert(!gm30_v_step(&s, &i));
	assert(s.dcr_car2 == 203 && s.dcr_ratio == 2700 && !s.dcr_start);
	assert(s.car_v == before - 27);
	i.nafg_event = 14;
	i.dcr_limit = 1;
	s.dcr_start = 1;
	s.dcr_count = 0;
	assert(!gm30_v_step(&s, &i));
	assert(s.dcr_start == 1 && s.dcr_count == 1);
	i.nafg_event = 15;
	s.dcr_car1 = 203;
	expect_error(&s, &i, -ERANGE);
	s.dcr_car1 = INT_MIN;
	expect_error(&s, &i, -ERANGE);
	s.dcr_car1 = 1000;
	assert(!gm30_v_step(&s, &i));
	assert(s.dcr_ratio == 100 && !s.dcr_start);
	i.nafg_event = 0;
	i.quse = 0;
	expect_error(&s, &i, -EINVAL);

	s.car_v = 88100;
	assert(!gm30_v_calc(5001, 81089, &s.car_v, &s.dod, &s.soc));
	assert(!s.dod && s.soc == 10000 && s.car_v == 5001 * 81089 / 10000);
	s.car_v = -10000;
	assert(!gm30_v_calc(10000, 81089, &s.car_v, &s.dod, &s.soc));
	assert(s.soc < 0 && s.dod > 10000);
	puts("V: event selection, resistance, DCR, VBAT and DOD passed.");
}

static void test_limits(void)
{
	struct gm30_v_input i = fixture;
	struct gm30_v_state s = { 0 };
	int value = 42;

	assert(gm30_v_quse(INT_MAX, 10000, 10000, 10000) == -ERANGE);
	assert(gm30_v_quse(1, 9999, 10000, 10000) == -ERANGE);
	assert(gm30_sw_delta(INT_MIN, 1000, &i, &value) == -ERANGE);
	assert(gm30_sw_delta(1, INT_MAX, &i, &value) == -ERANGE);
	assert(gm30_nag_threshold(INT_MAX, INT_MAX, 1, 1, 1, 1) == -ERANGE);
	assert(gm30_nag_threshold(100, 100, 1, INT_MAX, 0, 0) == -ERANGE);
	assert(gm30_nag_threshold(100, 100, 0, 1, 0, 0) == -EINVAL);
	assert(gm30_v_interpolate(0, INT_MAX, 1, INT_MIN, 1, &value) ==
	       -ERANGE);
	assert(gm30_v_interpolate(0, 0, -1, INT_MIN, 1, &value) == -ERANGE);
	assert(gm30_v_interpolate(0, INT_MAX, 1, INT_MAX - 1, -1, &value) ==
	       -ERANGE);
	assert(value == 42);

	i.nafg_event = 1;
	s.car_v = INT_MIN;
	expect_error(&s, &i, -ERANGE);
	s.car_v = INT_MAX;
	i.nafg_event = 0;
	expect_error(&s, &i, -ERANGE);
	s.car_v = 0;
	i.temp_c = INT_MIN;
	expect_error(&s, &i, -ERANGE);
	i.temp_c = 27;
	i.ratio = INT_MAX;
	expect_error(&s, &i, -ERANGE);
	i.ratio = 0;
	expect_error(&s, &i, -ERANGE);
	i.ratio_mode = 3;
	expect_error(&s, &i, -EINVAL);
	i.ratio_mode = 2;
	i.period_s = INT_MAX;
	i.nafg_event = 1;
	expect_error(&s, &i, -ERANGE);
	s.last_event = UINT_MAX;
	expect_error(&s, &i, -ESTALE);
	puts("V: checked products, divisions, extrema and failed updates.");
}

static void test_regs(void)
{
	static const unsigned int hi[] = { 0, 0x3ff, 0x400, 0x7ff };
	struct gm30_nag_raw raw = {
		.ctrl = 0x411, .zcv = 0x4000, .cnt_lo = 10, .cnt_hi = 1023,
		.delta = 100, .cum_lo = 0xffff, .cum_hi = 0x7ff, .vbat = 0xc000,
	};
	struct gm30_nag_raw copy;
	struct gm30_nag val, exact;
	unsigned int i, j;
	int v, ret;

	assert(!gm30_nag_decode(&val, &raw, 31500));
	assert(!val.corner && val.cumulative == -1 && val.count == 67043338);
	assert(val.delta == 192 && val.enabled && val.irq);
	assert(val.period_code == 2);
	for (i = 0; i < 65536; i++) {
		raw.cum_lo = i;
		for (j = 0; j < COUNT(hi); j++) {
			int n = (int)((hi[j] << 16) | i);

			raw.cum_hi = hi[j];
			if (hi[j] >= 0x400)
				n -= 1 << 27;
			assert(!gm30_nag_decode(&val, &raw, 31500));
			assert(val.cumulative == (long long)n * 63000 / 32768);
		}
	}
	raw.vbat = 0xbfff;
	raw.cum_lo = 0xfffe;
	assert(!gm30_nag_decode(&val, &raw, 31501));
	assert(val.corner == 1 && val.cumulative == gm30_nag_scale(32766));
	raw.vbat = 0xc001;
	raw.zcv = 0x3fff;
	raw.cum_lo = 0x7ffd;
	assert(!gm30_nag_decode(&val, &raw, 31499));
	assert(val.corner == 2 && val.cumulative == gm30_nag_scale(-3));
	assert(gm30_nag_decode(&val, &raw, 31500) == -ESTALE);
	raw.vbat = 123;
	assert(gm30_nag_decode(&val, &raw, 31499) == -ENODATA);
	raw.vbat = 0xc001;
	raw.cum_hi = 0x800;
	assert(gm30_nag_decode(&val, &raw, 31499) == -ERANGE);
	raw.cum_hi = 1;
	raw.vbat = 0xbfff;
	raw.zcv = 0x4000;
	raw.thr_lo = 7;
	assert(gm30_nag_passive(&val, &raw, &raw) == -ENODATA);
	raw.zcv = 0x4800;
	assert(!gm30_nag_passive(&val, &raw, &raw) && val.corner == 1);
	for (v = 26000; v < 50000; v++) {
		raw.zcv = (unsigned short)((long long)v * 32768 / 63000);
		assert(!gm30_nag_decode(&exact, &raw, v));
		ret = gm30_nag_passive(&val, &raw, &raw);
		if (raw.zcv == 0x4000) {
			assert(ret == -ENODATA);
		} else {
			assert(!ret && exact.cumulative == val.cumulative);
			assert(exact.corner == val.corner);
		}
	}
	copy = raw;
	copy.cnt_lo++;
	assert(gm30_nag_passive(&val, &raw, &copy) == -EAGAIN);
	raw.ctrl = 0;
	assert(gm30_nag_passive(&val, &raw, &raw) == -ENODATA);
	assert(gm30_nag_threshold(81089, 50, 10, 1500, 75, 0) == 22979);
	puts("NAG: 262144 signed and carry cases, 24000 ZCV probes passed.");
}

static void test_profile(void)
{
	const struct gm30_v_point t[] = {
		{ 43200, 500, 0, 600 },
		{ 40000, 600, 2000, 710 },
		{ 38000, 750, 7000, 800 },
		{ 34000, 800, 10000, 910 },
	};
	const struct gm30_v_point duplicate[] = {
		{ 42000, 500, 0, 600 },
		{ 41000, 600, 2000, 700 },
		{ 40500, 605, 2000, 711 },
		{ 40000, 620, 3000, 730 },
	};
	struct gm30_v_state s = { .dod = 2000 };
	struct gm30_v_input i = fixture;
	int v;

	assert(!gm30_v_lookup(t, 4, GM30_OCV_TO_DOD, 39000, &v) && v == 4500);
	assert(!gm30_v_lookup(t, 4, GM30_DOD_TO_OCV, 4500, &v) && v == 39000);
	assert(!gm30_v_lookup(t, 4, GM30_DOD_TO_R, 4500, &v) && v == 675);
	assert(!gm30_v_lookup(t, 4, GM30_DOD_TO_RCHG, 4500, &v) && v == 755);
	assert(!gm30_v_lookup(t, 4, GM30_OCV_TO_DOD, 45000, &v) && v == 0);
	assert(!gm30_v_lookup(t, 4, GM30_OCV_TO_DOD, 30000, &v) && v == 10000);
	assert(!gm30_v_interpolate(1, 8, 1, 9, 1, &v) && v == 8);
	assert(!gm30_v_lookup(duplicate, 4, GM30_DOD_TO_OCV, 2000, &v));
	assert(v == 41000);
	assert(!gm30_v_lookup(duplicate, 4, GM30_DOD_TO_R, 2000, &v));
	assert(v == 605);
	assert(!gm30_v_lookup(duplicate, 4, GM30_DOD_TO_RCHG, 2000, &v));
	assert(v == 711);
	assert(gm30_v_lookup(t, 101, GM30_DOD_TO_OCV, 2000, &v) == -EINVAL);

	/* Table lookups supersede fixture resistance and D0. */
	assert(!gm30_v_profile_step(&s, &i, t, 4, 39000, &v));
	assert(s.dod == 4500 && s.resistance == 600 && v == 39000);
	i.hw_car++;
	i.cumulative = 830;
	i.nafg_event = 1;
	assert(!gm30_v_profile_step(&s, &i, t, 4, 39000, &v));
	assert(s.resistance == 755 && s.car_v == -27);
	assert(s.dod == 4503 && s.soc == 5497 && v == 38999);
	assert(gm30_v_profile_step(&s, &i, t, 4, 39000, &v) == -ESTALE);
	puts("V profile: previous DOD, endpoint and equality rules passed.");
}

int main(void)
{
	test_switch();
	test_arithmetic();
	test_limits();
	test_regs();
	test_profile();
	return 0;
}
