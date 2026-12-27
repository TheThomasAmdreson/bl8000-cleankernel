// SPDX-License-Identifier: GPL-2.0-only
#include "gm30_initial.h"
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#ifdef NDEBUG
#error "Checks require assertions"
#endif
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

static const struct gm30_point v[] = {
	{ 44000, 925, 0 }, { 39000, 925, 5000 }, { 34000, 925, 10000 },
};
static const struct gm30_point c[] = {
	{ 44200, 905, 0 }, { 39200, 910, 5000 }, { 34200, 950, 10000 },
};
static unsigned char nv[216];
static unsigned int checks;

static void put(unsigned int off, int val)
{
	unsigned int i;

	for (i = 0; i < 4; ++i)
		nv[off + i] = (unsigned char)((unsigned int)val >> (8 * i));
}

static struct gm30_initial fixture(void)
{
	struct gm30_initial in = {
		.facts = (1U << 15) - 1,
		.v = v, .c = c, .count = 3, .temperature = 25,
		.nv = GM30_NV_READY, .record = nv, .record_bytes = sizeof(nv),
		.ptim_v = 39000, .ptim_i = 0, .rac = 1750,
		.con0_again = 55, .shutdown_seconds = 1000,
		.charger = 0, .hw_version = 2000,
		.init_car = 100, .shutdown_car_diff = 145, .qmax_0ma = 50000,
		.hw_ocv = 39000, .hw_unreliable = 0,
	};

	memset(nv, 0, sizeof(nv));
	put(0x00, 0x58); put(0x04, 0x2fc); put(0x08, 0xd8); put(0x0c, 1);
	put(0x10, 25); put(0x1c, 10000); put(0x2c, 5000);
	put(0x30, 5100); put(0x34, 39321); put(0x38, 4800);
	put(0x3c, 38555); put(0x40, 5000); put(0x44, 1);
	put(0x4c, 100); put(0x78, -800); put(0xcc, 39013);
	assert(gm30_decode_boot(0x5920, 0x2300, 0xb200, 55U << 9 | 2U, 1,
				&in.snap) == 0);
	return in;
}

static struct gm30_seed expect(const struct gm30_initial *in, int path)
{
	struct gm30_seed r;
	int ret = gm30_initial_seed(in, &r);

	if (ret || r.path != path)
		fprintf(stderr, "wanted path %d, got %d, ret %d, route %d\n",
			path, r.path, ret, r.route);
	assert(!ret && r.path == path);
	assert(r.c_soc == 10000 - r.c_dod && r.v_soc == 10000 - r.v_dod);
	assert(r.ui_seed >= 0 && r.ui_seed <= 10000);
	assert(r.c_ocv > 0 && r.v_ocv > 0);
	++checks;
	return r;
}

static struct gm30_seed refuse(const struct gm30_initial *in, int error)
{
	struct gm30_seed r;
	int ret;

	memset(&r, 0x5a, sizeof(r));
	ret = gm30_initial_seed(in, &r);
	if (ret != -error)
		fprintf(stderr, "wanted error %d, got %d, path %d\n",
			-error, ret, r.path);
	assert(ret == -error);
	assert(!r.path && !r.c_soc && !r.v_soc && !r.ui_seed && !r.car_v);
	assert(!r.c_ocv && !r.v_ocv && !r.reset_adc && !r.reset_aging);
	++checks;
	return r;
}

static void missing(const struct gm30_initial *in, unsigned int bits)
{
	struct gm30_initial x;
	unsigned int b;

	for (b = 1; b; b <<= 1)
		if (bits & b) {
			x = *in;
			x.facts &= ~b;
			refuse(&x, ENODATA);
		}
}

static void registers_and_nv(void)
{
	struct gm30_initial in = fixture();
	struct gm30_snapshot s = in.snap;
	struct gm30_old o;
	unsigned int id, a, b;

	assert(!s.rtc_invalid && s.rtc_percent == 50 && !s.removed);
	assert(s.plug_time == 3 && !s.nv_fail && s.con0_percent == 55);
	assert(s.fg_initialized == 1);
	for (a = 0; a < 4; ++a) {
		assert(!gm30_decode_boot(0x5920, 0x2000, 0x8100, a, 1, &s));
		assert(s.pl_charger == (int)(a >> 1));
		assert(s.two_sec_reboot == (a == 1));
	}
	for (id = 0; id < 2; ++id)
		for (a = 0; a < 256; ++a)
			for (b = 0; b < 256; ++b) {
				int out = id ? !(a & 32) : !!(a & 32);

				assert(!gm30_decode_boot(id ? 0x5920 : 0x3500,
						(a << 8) | 0x55,
						(b << 8) | 0xaa,
						(a << 8) | 0x10, b, &s));
				assert(s.rtc_invalid == !(b & 128));
				assert(s.rtc_percent == (int)(b % 128));
				assert(s.removed == (b < 128 || out));
				assert(s.plug_time ==
				       (b < 128 ? 31 : (int)a % 32));
				assert(s.nv_fail == 1);
				assert(s.con0_percent == (int)a / 2);
				assert(s.fg_initialized == (int)b % 2);
			}
	assert(gm30_decode_boot(0x5920, 0, 0, UINT_MAX, 0, &s) == -ERANGE);
	assert(!gm30_decode_nv(nv, sizeof(nv), &o));
	assert(o.soc == 5000 && o.ui_soc == 5000 && o.car_v == -800);
	assert(o.c_soc == 5100 && o.v_soc == 4800 && o.c_ocv == 39321);
	assert(o.v_ocv == 38555 && o.ui_ocv == 39013 && o.car == 100);
	put(0x78, INT_MIN);
	assert(!gm30_decode_nv(nv, sizeof(nv), &o) && o.car_v == INT_MIN);
	for (a = 0; a < 16; ++a) {
		nv[a] ^= 1U;
		refuse(&in, EBADMSG);
		nv[a] ^= 1U;
	}
	for (a = 0; a < 216; ++a) {
		in.record_bytes = a;
		refuse(&in, ENODATA);
	}
	in.record_bytes = 217;
	refuse(&in, ENODATA);
}

static void compensation(void)
{
	static const int vectors[][3] = {
		{ 39000, 0, 39005 }, { 39000, 1000, 38905 },
		{ 39000, -1000, 39104 }, { 38995, 0, 39000 },
		{ 38995, -15, 39001 }, { 39000, 4, 39005 },
		{ 39000, 5, 39004 }, { 50000, 0, 43999 }, { 29000, 0, 34001 },
	};
	struct gm30_point p[3];
	unsigned int j;
	int r;

	for (j = 0; j < ARRAY_SIZE(vectors); ++j) {
		assert(!gm30_swocv(v, 3, vectors[j][0], vectors[j][1], &r));
		assert(r == vectors[j][2]);
	}
	memcpy(p, v, sizeof(p));
	p[1].dod = 0;
	assert(!gm30_swocv(p, 3, 45000, 0, &r) && r == 39000);
	p[1].dod = -1;
	assert(gm30_swocv(p, 3, 39000, 0, &r) == -ERANGE && !r);
	assert(gm30_swocv(v, 101, 39000, 0, &r) == -ENODATA && !r);
	assert(gm30_swocv(v, 3, 0, 0, &r) == -ERANGE && !r);
	assert(gm30_swocv(v, 3, 39000, INT_MIN, &r) == -ERANGE && !r);
}

static void startup_without_record(void)
{
	struct gm30_initial in = fixture();
	struct gm30_seed s;

	in.nv = GM30_NV_UNKNOWN;
	refuse(&in, ENODATA);
	in.nv = GM30_NV_UNAVAILABLE;
	in.record = NULL;
	in.facts = GM30_BOOT | GM30_PROFILES | GM30_PTIM;
	s = expect(&in, 12);
	assert(s.route == GM30_FLOW_SW_RTC && s.ui_seed == 5000);
	assert(s.c_ocv == 39005 && s.v_ocv == 39005);
	assert(s.c_soc == 4805 && s.v_soc == 5005);
	assert(s.reset_adc && s.reset_aging && !s.vc && !s.ui_opt && !s.car_v);
	missing(&in, in.facts);
	in.snap.rtc_percent = 0;
	assert(expect(&in, 12).ui_seed == 0);
	in.snap.rtc_percent = 101;
	refuse(&in, ERANGE);
	in.snap.rtc_percent = 50;
	in.snap.removed = 1;
	refuse(&in, ENODATA);
	in.facts |= GM30_TWO_SEC;
	assert(refuse(&in, ENODATA).route == GM30_FLOW_RELOCATION);
	in.snap.pl_charger = 0;
	in.snap.two_sec_reboot = 1;
	in.ptim_v = 37995;
	assert(refuse(&in, ENODATA).route == GM30_FLOW_RELOCATION);
	in.ptim_v = 37997;
	assert(refuse(&in, ENODATA).route == GM30_FLOW_SW_RTC);
	in.snap.rtc_invalid = 1;
	assert(refuse(&in, ENODATA).route == GM30_FLOW_RELOCATION);

	in = fixture();
	in.snap.nv_fail = 1;
	in.facts = GM30_BOOT | GM30_PROFILES | GM30_CON0_CURRENT;
	in.nv = GM30_NV_UNKNOWN;
	s = expect(&in, 13);
	assert(s.route == GM30_FLOW_CON0);
	assert(s.c_ocv == 39500 && s.v_ocv == 39500);
	assert(s.c_soc == 5300 && s.v_soc == 5500 && s.ui_seed == 5000);
	assert(!s.ui_opt && s.reset_aging && s.reset_adc && !s.vc);
	missing(&in, in.facts);
	in.con0_again = 54;
	refuse(&in, ENODATA);
	in.con0_again = 55;
	in.snap.removed = 1;
	assert(refuse(&in, ENODATA).route == GM30_FLOW_CON0);
	in.snap.rtc_invalid = 1;
	assert(refuse(&in, ENODATA).route == GM30_FLOW_RELOCATION);
}

static void trusted_record(void)
{
	struct gm30_initial in = fixture();
	struct gm30_seed s;

	in.snap.removed = 1;
	assert(refuse(&in, ENODATA).route == GM30_FLOW_EMBEDDED);
	in.snap.removed = 0;
	put(0x40, 5199);
	assert(expect(&in, 9).ui_seed == 5199);
	put(0x40, 5200);
	s = expect(&in, 12);
	assert(s.adjustments == GM30_NV_UI_MISMATCH && s.ui_seed == 5000);
	missing(&in, GM30_OLD_CURRENT);
	put(0x40, 4800);
	assert(expect(&in, 12).adjustments == GM30_NV_UI_MISMATCH);
	put(0x40, 4801);
	assert(expect(&in, 9).ui_seed == 4801);
	put(0x40, 5000);
	in.snap.nv_fail = 1;
	in.snap.con0_percent = 0;
	refuse(&in, ENODATA);
	in.snap.nv_fail = 0;
	in.temperature = 40;
	in.snap.fg_initialized = 0;
	s = expect(&in, 8);
	assert(s.car_v == 250 && s.ui_seed == 5050 && s.vc == 1);
	assert(s.c_ocv == 39130 && s.v_ocv == 38800);
	assert(!s.reset_adc && !s.reset_aging);
	missing(&in, GM30_SHUTDOWN_CAR | GM30_INIT_CAR | GM30_PL_CHARGER |
		GM30_OLD_CURRENT | GM30_PTIM | GM30_RAC | GM30_QMAX);
	in.facts &= ~(unsigned int)GM30_SHUTDOWN_CAR;
	assert(refuse(&in, ENODATA).adjustments == GM30_NO_SHUTDOWN_CAR);
	in.facts |= GM30_SHUTDOWN_CAR;
	in.snap.pl_charger = 0;
	in.shutdown_car_diff = -499;
	assert(expect(&in, 8).car_v == -434);
	in.shutdown_car_diff = -500;
	s = expect(&in, 8);
	assert(s.car_v == 565 && s.adjustments == GM30_CAR_LIMITED);
	in.shutdown_car_diff = INT_MIN;
	assert(expect(&in, 8).adjustments == GM30_CAR_LIMITED);
	in.init_car = INT_MAX;
	refuse(&in, ERANGE);
	in.temperature = 41;
	s = expect(&in, 16);
	assert(s.c_ocv == 39100 && s.v_ocv == 38800 && s.ui_seed == 5013);
	assert(s.reset_adc && !s.reset_aging && s.vc == 1 && !s.car_v);
	in = fixture();
	in.temperature = 9;
	assert(expect(&in, 16).ui_seed == 5013);
	in.temperature = 10;
	in.shutdown_seconds = 1800;
	in.init_car = 1100;
	s = expect(&in, 9);
	assert(s.car_v == 0 && s.adjustments == GM30_CAR_GAP_DROPPED);
	in.charger = 1;
	s = expect(&in, 9);
	assert(s.car_v == 1000 && s.ui_seed == 5200 && s.c_ocv == 39321);
	assert(s.v_ocv == 38800 && !s.reset_adc && !s.reset_aging && s.vc == 1);
	missing(&in, GM30_SHUTDOWN_TIME | GM30_INIT_CAR | GM30_CHARGER |
		GM30_OLD_CURRENT | GM30_PTIM | GM30_RAC | GM30_QMAX);
	in.init_car = 1105;
	assert(expect(&in, 9).adjustments == GM30_CAR_GAP_DROPPED);
	in.charger = 0;
	in.init_car = -900;
	assert(expect(&in, 9).car_v == -1000);
	in.init_car = -905;
	assert(expect(&in, 9).adjustments == GM30_CAR_GAP_DROPPED);
	in.init_car = -350;
	put(0x1c, 8000);
	assert(expect(&in, 9).ui_seed == 4900);
	put(0x1c, 10000);
	in.shutdown_seconds = 0;
	assert(expect(&in, 9).ui_seed == 4910);
	in.shutdown_seconds = -1;
	refuse(&in, ERANGE);
	in.shutdown_seconds = 1801;
	assert(expect(&in, 10).car_v == -1);
	in.shutdown_seconds = 3600000;
	in.hw_ocv = 38500;
	s = expect(&in, 10);
	assert(s.car_v == -2000 && s.ui_seed == 4600 && s.c_ocv == 38500);
	assert(s.v_ocv == 38500 && !s.reset_adc && !s.reset_aging && s.vc == 1);
	missing(&in, GM30_SHUTDOWN_TIME | GM30_HW_OCV | GM30_QMAX);
	in.hw_unreliable = 1;
	refuse(&in, ENODATA);
	in.hw_unreliable = 0;
	in.shutdown_seconds = INT_MAX;
	refuse(&in, ERANGE);
	in.shutdown_seconds = 3600000;
	in.qmax_0ma = INT_MAX;
	refuse(&in, ERANGE);
	in.qmax_0ma = 0;
	refuse(&in, ERANGE);
}

static void relocation(void)
{
	struct gm30_initial in = fixture();
	struct gm30_seed s;

	in.ptim_i = 10000;
	in.rac = 10000;
	assert(expect(&in, 9).route == GM30_FLOW_EMBEDDED);
	in.rac = 10001;
	assert(expect(&in, 4).route == GM30_FLOW_RELOCATION);
	in.ptim_i = 600;
	in.rac = 200000;
	s = expect(&in, 1);
	assert(s.car_v == 250 && s.ui_seed == 5050 && s.c_ocv == 39130);
	missing(&in, GM30_HW_VERSION | GM30_HW_OCV | GM30_SHUTDOWN_CAR);
	in.ptim_v = 38500;
	s = expect(&in, 2);
	assert(s.ui_seed == 5000 && s.v_ocv == 38445 && s.c_ocv == 38445);
	assert(!s.vc && s.reset_aging && !s.reset_adc && !s.ui_opt);
	in.hw_version = 1000;
	refuse(&in, EOPNOTSUPP);
	in.hw_version = 2000;
	in.ptim_v = 38000;
	in.hw_ocv = 38245;
	s = expect(&in, 3);
	assert(s.v_ocv == 38245 && s.ui_seed == 4245 && s.ui_opt && !s.vc);
	in.hw_ocv = 38246;
	s = expect(&in, 4);
	assert(s.v_ocv == 37945 && s.ui_seed == 3945 && s.ui_opt && !s.vc);
	in.temperature = 30;
	expect(&in, 4);
	in.temperature = 31;
	s = expect(&in, 5);
	assert(s.vc == 1 && s.v_ocv == 38246 && s.ui_seed == 4246 && s.ui_opt);
	in.hw_unreliable = 1;
	refuse(&in, ENODATA);
	in.hw_unreliable = 0;
	in.temperature = 5;
	put(0x10, 5);
	in.hw_ocv = 39000;
	expect(&in, 3);
	in.temperature = 6;
	expect(&in, 4);
	in.snap.plug_time = 32;
	refuse(&in, ERANGE);
}

static void initial_ui(void)
{
	struct gm30_initial in = fixture();
	struct gm30_ui_input x = {
		.valid = 1, .ps1 = 100, .ps100 = 9500,
		.soc_after_vc = 9001, .charger = 1, .kpoc = 0,
	};
	struct gm30_ui_result ui;
	struct gm30_seed s = expect(&in, 9);

	assert(!gm30_initial_ui(&s, &x, &ui) && ui.ui_soc == 5000);
	s.ui_seed = 0;
	assert(!gm30_initial_ui(&s, &x, &ui) && ui.ui_soc == 100);
	x.kpoc = 1;
	assert(!gm30_initial_ui(&s, &x, &ui) && ui.ui_soc == 0);
	s.ui_opt = 1;
	assert(!gm30_initial_ui(&s, &x, &ui) && ui.ui_soc == 0);
	s.ui_seed = 4800;
	assert(!gm30_initial_ui(&s, &x, &ui) && ui.ui_soc == 5000);
	s.ui_seed = 9600;
	assert(!gm30_initial_ui(&s, &x, &ui) && ui.ui_soc == 10000);
	assert(ui.request_keep_100 && ui.soc_100 == 9001);
	s.ui_opt = 0;
	s.ui_seed = 9949;
	assert(!gm30_initial_ui(&s, &x, &ui) && !ui.request_keep_100);
	s.ui_seed = 9950;
	assert(!gm30_initial_ui(&s, &x, &ui) && ui.request_keep_100);
	x.soc_after_vc = 9000;
	assert(!gm30_initial_ui(&s, &x, &ui) && !ui.request_keep_100);
	x.soc_after_vc = 9001;
	x.charger = 0;
	assert(!gm30_initial_ui(&s, &x, &ui) && !ui.request_keep_100);
	x.valid = 0;
	assert(gm30_initial_ui(&s, &x, &ui) == -ENODATA && ui.ui_soc == 0);
	x.valid = 1;
	x.ps1 = x.ps100;
	assert(gm30_initial_ui(&s, &x, &ui) == -ERANGE && ui.ui_soc == 0);
	s.path = 0;
	assert(gm30_initial_ui(&s, &x, &ui) == -ENODATA);
}

int main(void)
{
	registers_and_nv();
	compensation();
	startup_without_record();
	trusted_record();
	relocation();
	initial_ui();
	printf("OK: %u seed checks, paths 1-5, 8-10, 12, 13, 16\n", checks);
	puts("OK: 131072 RTC vectors, SWOCV and UI boundaries");
	return 0;
}
