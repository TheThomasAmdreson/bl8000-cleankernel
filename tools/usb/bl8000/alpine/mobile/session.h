/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_NATIVE_SESSION_H
#define BL8000_NATIVE_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "bl_mux.h"
#include "bl_radio.h"
#include "bl_sms.h"

#define SLOTS		2U
#define LINE_CAP	4096U
#define USSD_MAX_DIGITS 182U
#define USSD_WIRE_BYTES (4U * USSD_MAX_DIGITS + 32U)
#define USSD_TTL 120000
#define MAX_CALLS	8U
#define QUERY_MS	15000
#define RADIO_MS	60000
/* EEA RfxSender +0x1fcc6c, +0x1fcd14, +0x1fcd80. Table entries
 * +0x46eb08 and +0x46eb68 are both 15 minutes. */
#define OPERATOR_MS	900000U
#define OPERATOR_CLIENT_MS 1200000U
#define IPC_MAGIC	0x42384d32U
#define IPC_DATA	8192U
#define IPC_TEXT	16384U

enum operation {
	OP_STATUS = 1, OP_PROBE, OP_ENABLE, OP_DISABLE, OP_AUTO,
	OP_MODES, OP_SET_MODE, OP_STOP, OP_PIN, OP_GUARD,
	OP_CALLS, OP_DIAL, OP_ANSWER, OP_REJECT, OP_HANGUP,
	OP_DATA_STATUS, OP_DATA_UP, OP_DATA_DOWN, OP_DATA_ALLOW, OP_DATA_DISALLOW,
	OP_SMS_STATUS, OP_SMS_ON, OP_SMS_OFF, OP_SMS_SEND, OP_SMS_LIST,
	OP_SMS_READ, OP_SMS_FORGET,
	OP_VOICE_STATUS, OP_VOICE_PREPARE, OP_VOICE_START,
	OP_VOICE_MUTE, OP_VOICE_QUIET,
	OP_ACCESS, OP_MANUAL, OP_SCAN, OP_VOICE_GROUP,
	OP_TONE, OP_HOLD, OP_RESUME, OP_SWAP, OP_TAKE, OP_DISMISS,
	OP_MERGE, OP_PRIVATE, OP_TRANSFER, OP_SECOND, OP_REPLACE,
	OP_IMS_STATUS, OP_IMS_PROBE, OP_IMS_WATCH, OP_IMS_ON, OP_IMS_OFF,
	OP_VOICE_IMS, OP_SMS_STORAGE,
	OP_USSD_STATUS, OP_USSD_START, OP_USSD_REPLY, OP_USSD_READ, OP_USSD_CANCEL,
	OP_CELL_REPORT, OP_CALL_WATCH, OP_ADMIT, OP_DECLINE,
	OP_LAST
};

/* Fixed operations only. The transport never accepts a modem command
 * string from a client. No identifiers are placed in argv or log files. */
struct request {
	uint32_t magic, op, slot, arg, flags, size;
	uint64_t md_session, service_epoch;
	uint32_t card_generation, primary;
	uint32_t changes, rings;
	char address[24];
	char data[IPC_DATA];
};

struct response {
	uint32_t magic, size;
	int32_t result;
	uint64_t md_session, service_epoch;
	uint32_t card_generation, primary;
	uint32_t changes, rings;
	char text[IPC_TEXT];
};

/* A nonzero counter marks a live unsolicited registration sample.
 * A successful matching query clears it unless an event intervened. */
struct reg_events {
	unsigned int cs, ps, eps, nr, ims, vops;
};

#define IMS_EVENTS 4U
struct ims_update {
	int aid, action;
	int64_t deadline;
};

struct ims_state {
	struct ims_update queue[IMS_EVENTS];
	unsigned int queued, notifications, confirms, rejects, epoch;
	bool listening;
	int error;
	int instances, reporting, vops_reporting, vops, pending, enabled, speech;
	bool caps_valid;
	uint32_t caps;
	unsigned int handovers, transitions;
};

static inline struct ims_state ims_unknown(void)
{
	return (struct ims_state){ .instances = -1, .reporting = -1,
		.vops_reporting = -1, .vops = -1, .pending = -1, .enabled = -1, .speech = -1 };
}

struct ussd_dialog {
	uint32_t serial;
	int64_t until;
	int error, status;
	bool active, waiting, unread;
	char text[BL_USSD_TEXT];
};

struct incoming_offer {
	uint32_t ticket;
	int index, sequence, mode;
	int64_t expires;
	bool attempted;
};

struct rf_sample {
	struct bl_rf value;
	int64_t observed;
	bool valid, event;
};

struct slot_state {
	struct rf_sample rf[BL_RF_GROUPS];
	unsigned int rf_events[BL_RF_GROUPS], signal_events;
	struct incoming_offer offer;
	bool watching;
	struct ussd_dialog ussd;
	struct ims_state packet_voice;
	struct reg_events reg_events;
	unsigned int generation;
	enum bl_radio_sim_state sim;
	int cs, ps, eps, nr, ims, access, bearer, signal;
	int bearer_extra, cs_act, ps_act, nr_ca[3];
	int rat, preference, radio, nr_support, reg_report, md_edallow;
	uint64_t modes;
	unsigned int incoming, changes, unsupported;
	int power_without_esims;
	bool reports, sms_ready, pin_submitted;
};

struct pending;
struct line {
	char text[LINE_CAP + 1];
	size_t len;
	int continuation;
	unsigned int sms_generation, tpdu_size;
	int64_t discard_at;
	bool drain_survey;
};

struct session {
	struct bl_mux mux;
	struct mobile_data *data;
	struct sms_service *sms;
	struct handset *speech;
	struct slot_state slots[SLOTS];
	struct pending *pending[BL_MUX_DLCIS];
	struct line lines[BL_MUX_DLCIS];
	/* A single explicit survey can be outstanding. Keep every ordinary
	 * channel at its original size. The owner wipes this after use. */
	char survey[BL_RADIO_SURVEY_LINE + 1];
	unsigned int major, primary_reports;
	bool discover_primary;
	uint32_t ussd_seq, ussd_expect, offer_seq, offer_expect;
	bool ussd_reply;
	unsigned long generation;
	bool ccif_only, eea_md1;
	uint64_t epoch;
	int owner_fd;
	int client_fd;
	unsigned int guard[SLOTS];
	bool subscribed[SLOTS], esims_initialized[SLOTS];
	unsigned int call_slot, call_changes, call_rings;
	unsigned int network_changes[SLOTS], network_rings[SLOTS];
	bool changing_network;
	int failed, cme, cms;
	unsigned int skipped, malformed, stray;
	bool exiting, servicing;
};

struct at_result {
	struct bl_radio_reply last, final;
	unsigned int seen;
	int parse_error;
	bool sent, complete;
};

typedef int (*payload_fn)(void *arg, const char *line, size_t len);
struct pending {
	const char *prefix;
	struct at_result *result;
	payload_fn consume;
	void *context;
	unsigned int generation, slot;
	bool call_result, sms_result, async_ack, submitting, survey;
};
int64_t session_now(void);
void wipe(void *p, size_t n);
int print_reply(struct response *answer, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
bool valid_number(const char *number, size_t capacity);
bool valid_slot(unsigned int slot);
bool client_connected(const struct session *s);
int md_ready_identity(const char *text, unsigned long *generation, bool *ccif_only);
int session_attach(struct session *s, unsigned int major, int owner_fd);
int ensure_standard_fds(void);
void ussd_expire(struct session *s, int64_t now);
void ussd_notify(struct session *s, unsigned int slot, const char *line, size_t len);
int ussd_dispatch(struct session *s, const struct request *r, struct response *out);
int session_pump(struct session *s, int milliseconds);
int session_detach(struct session *s);
int at_request(struct session *s, unsigned int slot, int role, const char *command,
	       const char *prefix, unsigned int timeout, struct at_result *result,
	       payload_fn consume, void *context);
int at_simple(struct session *s, unsigned int slot, int role, const char *command);
int sim_status(struct session *s, unsigned int slot);
int require_sim(struct session *s, unsigned int slot);
int radio_initialize(struct session *s);
int radio_dispatch(struct session *s, const struct request *r,
		   struct response *answer);
int radio_command(int argc, char **argv);
int radio_exchange(struct request *request, unsigned int timeout);
int check_card_before_input(struct request *r, bool pin);
bool same_card(struct session *s, const struct request *r);
int read_line_private(char *s, size_t size, const char *prompt, bool hidden);
int read_uint(const char *text, unsigned int maximum, uint32_t *result);
#endif
