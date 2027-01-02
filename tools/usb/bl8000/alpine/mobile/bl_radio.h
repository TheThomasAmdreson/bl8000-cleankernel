/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_NATIVE_RADIO_H
#define BL8000_NATIVE_RADIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Local RIL channel IDs, NOT DLCIs. Both physical slots are one-based. */
enum bl_radio_role {
	BL_RADIO_URC = 0,
	BL_RADIO_NETWORK = 1,
	BL_RADIO_CALL = 2,
	BL_RADIO_COMMON = 3,
	BL_RADIO_DATA = 4,
	BL_RADIO_SS = 5,
	BL_RADIO_RT = 6,
	BL_RADIO_SIM_STATUS = 6,
	BL_RADIO_CALL_CONTROL = 6,
	BL_RADIO_NRT = 7,
	BL_RADIO_SMS_SEND = 7,
	BL_RADIO_POWER = 8,
	BL_RADIO_RAT = 8,
	BL_RADIO_DATA2 = 9,
	BL_RADIO_SIM2 = 10,
};

enum bl_radio_kind {
	BL_RADIO_NONE,
	BL_RADIO_OK, BL_RADIO_ERROR, BL_RADIO_CME, BL_RADIO_CMS,
	BL_RADIO_CONNECT, BL_RADIO_BUSY, BL_RADIO_NO_ANSWER,
	BL_RADIO_NO_CARRIER, BL_RADIO_NO_DIALTONE,
	BL_RADIO_RING, BL_RADIO_CALL_HINT, BL_RADIO_CLCC, BL_RADIO_CLCCS,
	BL_RADIO_ECPI,
	BL_RADIO_CPIN, BL_RADIO_ESIMS, BL_RADIO_ESIMMAP, BL_RADIO_EIND,
	BL_RADIO_EFUN, BL_RADIO_CFUN, BL_RADIO_ESADM,
	BL_RADIO_FEATURE, BL_RADIO_ERAT, BL_RADIO_ERAT_CAPS, BL_RADIO_E5GOPT,
	BL_RADIO_CREG, BL_RADIO_CGREG, BL_RADIO_CEREG, BL_RADIO_C5GREG,
	BL_RADIO_EREG, BL_RADIO_EGREG, BL_RADIO_CIREG,
	BL_RADIO_COPS, BL_RADIO_EOPS, BL_RADIO_PSBEARER,
	BL_RADIO_CSQ, BL_RADIO_ECSQ,
	BL_RADIO_CMGS, BL_RADIO_CMT, BL_RADIO_CDS, BL_RADIO_CMTI,
	BL_RADIO_CGACT, BL_RADIO_PDN_ACT, BL_RADIO_PDN_DEACT,
	BL_RADIO_PDN_HINT, BL_RADIO_ENRCABAND,
	BL_RADIO_CIREGU, BL_RADIO_CIREP, BL_RADIO_CIREPI,
	BL_RADIO_MULTIIMS, BL_RADIO_IMS_TRANSITION, BL_RADIO_IMS_READY,
	BL_RADIO_SRVCC, BL_RADIO_SPEECH, BL_RADIO_IMS_PDN,
	BL_RADIO_APPROVE, BL_RADIO_CPMS, BL_RADIO_EAIC, BL_RADIO_ES3G,
};

enum bl_radio_feature {
	BL_FEATURE_OTHER, BL_FEATURE_REG_REPORT_MODE, BL_FEATURE_5G_SUPPORTED,
	BL_FEATURE_MD_EDALLOW, BL_FEATURE_POWER_WITHOUT_ESIMS,
};

enum bl_radio_sim_state {
	BL_SIM_UNKNOWN, BL_SIM_READY, BL_SIM_ABSENT, BL_SIM_UNAVAILABLE,
	BL_SIM_PIN, BL_SIM_PUK,
};

enum bl_radio_call_state {
	BL_CALL_ACTIVE = 0, BL_CALL_HELD, BL_CALL_DIALING, BL_CALL_ALERTING,
	BL_CALL_INCOMING, BL_CALL_WAITING,
};

struct bl_radio_rat {
	int mode, preference;
	bool includes_nr;
};

/*
 * Sanitised metadata only. No numbers from subscriber/address fields,
 * network/cell identities, message contents or pointers into the input.
 * A missing scalar is -1. Only signal[0..signal_count) are valid.
 */
struct bl_radio_reply {
	enum bl_radio_kind kind;
	bool solicited, terminal;
	int error;
	enum bl_radio_feature feature;
	int version;
	enum bl_radio_sim_state sim;
	int event, detail;
	int mode, status, act, format;
	int preference;
	uint64_t erat_modes;
	int bearer, bearer_extra;
	int nr_ca[3];
	unsigned int signal_count;
	int signal[13];
	int call_index, direction, call_state, call_mode, multiparty;
	bool cs_voice, ims_class;
	int pdn;
	bool ims_caps_valid;
	uint32_t ims_caps;
};

/* EEA +ECSQ combines measurements from different RATs on one channel.
 * One row never proves registration. Powers and ratios are signed, and
 * INT_MAX denotes an unreported metric. CDMA/EVDO values remain raw. */
enum bl_rf_group {
	BL_RF_GSM, BL_RF_UMTS, BL_RF_LTE, BL_RF_NR, BL_RF_CDMA, BL_RF_EVDO,
	BL_RF_GROUPS
};

struct bl_rf {
	int act, strength, power, quality, ratio;
	int csi_power, csi_quality, csi_ratio;
};

int bl_radio_measure(const struct bl_radio_reply *, struct bl_rf *);

/* Pure helpers. No I/O, automatic network selection or capability writes. */
int bl_radio_slot_dlci(unsigned int slot, unsigned int major, int c_id);
int bl_radio_efun_mask(unsigned int major, unsigned int enabled,
		       unsigned int requested, unsigned int *out);
int bl_radio_erat(unsigned int android_mode, bool ordinary_sim,
		  struct bl_radio_rat *out);
int bl_radio_erat_supported(const struct bl_radio_rat *rat,
			    uint64_t live_modes, bool nr_confirmed);
int bl_radio_reg_state(int raw, bool voice);
int bl_radio_data_tech(int first, int second);
int bl_radio_reg_tech(int act, bool voice);
int bl_radio_packet_tech(int status, int act, int first, int second);
bool bl_radio_plmn_valid(const char *code, size_t size);
int bl_radio_operator_matches(const char *line, size_t len, const char *code,
			      size_t size, int act);
const char *bl_radio_tech_name(int tech);

/* Explicit operator survey only. The numeric operator is borrowed until
 * callback return. No names or location identifiers are exposed. */
#define BL_RADIO_SURVEY_LINE 32768U
typedef int (*bl_radio_operator_fn)(void *context, const char *code, size_t size,
				    int state, int act);
int bl_radio_operators(const char *line, size_t len, bl_radio_operator_fn emit,
		       void *context);

/*
 * Give exactly one assembled line (optional CR/LF). Set solicited only
 * for a matched response on its expected slot/channel. Unknown lines
 * return -ENOMSG. A recognised but malformed line returns -EPROTO.
 * The result is cleared on error. A parsed event never commits a pending
 * operation by itself. Discard subscriber-bearing continuations separately.
 */
int bl_radio_parse(const char *line, size_t len, bool solicited,
		   struct bl_radio_reply *out);

#endif
