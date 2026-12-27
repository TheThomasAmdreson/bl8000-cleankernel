/* SPDX-License-Identifier: GPL-2.0-only */
/* Pure, read-only reconstruction of the BL8000 GM30 boot seed. */
#ifndef BL8000_GM30_INITIAL_H
#define BL8000_GM30_INITIAL_H

/* All values are signed 32-bit unless noted. OCV/VBAT in 0.1 mV, current
 * in 0.1 mA, CAR and Qmax in 0.1 mAh, SOC/DOD in 0.01%, temperature in C.
 * Each table must already have been generated for this boot and temperature.
 * The raw battery-profile mAh columns are NOT the DOD columns.
 */
struct gm30_point {
	int voltage;
	int resistance;
	int dod;
};

struct gm30_old {
	int temperature, aging;
	int soc, c_soc, c_ocv, v_soc, v_ocv, ui_soc, vc;
	int car, car_v, ui_ocv, dlpt;
};

struct gm30_snapshot {
	int rtc_invalid, rtc_percent, removed, plug_time;
	int con0_percent, nv_fail, fg_initialized;
	int pl_charger, two_sec_reboot;
};

enum gm30_nv_state {
	GM30_NV_UNKNOWN,
	GM30_NV_UNAVAILABLE,	/* confirmed absence or read failure */
	GM30_NV_READY,		/* payload available, still needs provenance */
};

/* Caller-attested facts for one boot, never implied by a nonzero value.
 * BOOT covers battery presence, PMIC/RTC snapshot before writes and the
 * stock BL8000 configuration. PROFILES includes the current temperature.
 */
enum gm30_fact {
	GM30_BOOT = 1U << 0,
	GM30_PROFILES = 1U << 1,
	GM30_PTIM = 1U << 2,		/* coherent original LK V and I pair */
	GM30_RAC = 1U << 3,
	GM30_OLD_CURRENT = 1U << 4,	/* verified for this battery and boot */
	GM30_CON0_CURRENT = 1U << 5,	/* independent evidence plus reread */
	GM30_TWO_SEC = 1U << 6,
	GM30_SHUTDOWN_TIME = 1U << 7,
	GM30_CHARGER = 1U << 8,
	GM30_PL_CHARGER = 1U << 9,
	GM30_INIT_CAR = 1U << 10,
	GM30_SHUTDOWN_CAR = 1U << 11,	/* independent of BMD 85.1 */
	GM30_HW_OCV = 1U << 12,		/* fresh, hardware backed */
	GM30_HW_VERSION = 1U << 13,
	GM30_QMAX = 1U << 14,
};

struct gm30_initial {
	unsigned int facts;
	struct gm30_snapshot snap;
	enum gm30_nv_state nv;
	const unsigned char *record;
	unsigned int record_bytes;
	const struct gm30_point *v, *c;
	unsigned int count;
	int temperature, ptim_v, ptim_i, rac;
	int con0_again, shutdown_seconds;
	int charger, hw_version;
	int init_car, shutdown_car_diff, qmax_0ma;
	int hw_ocv, hw_unreliable;
};

/* Route is diagnostic. The vendor can take a route which the strict
 * reconstruction rejects, in particular when battery removal is indicated.
 */
enum gm30_flow {
	GM30_FLOW_UNKNOWN,
	GM30_FLOW_CON0,
	GM30_FLOW_SW_RTC,
	GM30_FLOW_EMBEDDED,
	GM30_FLOW_RELOCATION,
};

enum gm30_adjustment {
	GM30_CAR_LIMITED = 1U << 0,
	GM30_CAR_GAP_DROPPED = 1U << 1,
	GM30_NV_UI_MISMATCH = 1U << 2,
	GM30_NO_SHUTDOWN_CAR = 1U << 3,
};

struct gm30_seed {
	enum gm30_flow route;
	unsigned int adjustments;
	int path;	/* zero on error, even if route is known */
	int c_ocv, v_ocv, c_dod, v_dod, c_soc, v_soc;
	int ui_seed, ui_opt, vc, car_v;
	int reset_adc, reset_aging;	/* reported, never done */
};

/* Optional UI stage, only after the C/V updates and VC selection. */
struct gm30_ui_input {
	int valid;	/* caller verified all inputs belong to this boot */
	int ps1, ps100, soc_after_vc;
	int charger, kpoc;
};

struct gm30_ui_result {
	int ui_soc;
	int request_keep_100;
	int soc_100;	/* set only when request_keep_100 is true */
};

/* Input words are unshifted 16-bit registers. Always verify each read. */
int gm30_decode_boot(unsigned int swcid, unsigned int spare0_05a4,
		     unsigned int ui_05aa, unsigned int con0_0d9a,
		     unsigned int init_0d14, struct gm30_snapshot *out);
int gm30_decode_nv(const unsigned char *data, unsigned int len,
		   struct gm30_old *out);
int gm30_swocv(const struct gm30_point *v, unsigned int count,
	       int ptim_v, int ptim_i, int *ocv);
/* Return zero only for a reconstructed D0. The D0 is neither a live SOC nor
 * permission to source VBUS, charge or write PMIC state. On error only
 * route and adjustments may be used, for diagnostics.
 */
int gm30_initial_seed(const struct gm30_initial *in, struct gm30_seed *out);
int gm30_initial_ui(const struct gm30_seed *seed,
		    const struct gm30_ui_input *in,
		    struct gm30_ui_result *out);
#endif
