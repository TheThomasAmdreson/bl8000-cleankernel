/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_NATIVE_SMS_H
#define BL8000_NATIVE_SMS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Local limits. Sizes exclude the C terminator, PDU size is in octets. */
#define BL_SMS_PARTS_MAX 16U
#define BL_SMS_PDU_MAX 192U
#define BL_SMS_TEXT_MAX 480U
#define BL_SMS_ADDR_MAX 48U
#define BL_SMS_JOIN_MAX (BL_SMS_PARTS_MAX * BL_SMS_TEXT_MAX)

enum bl_sms_alphabet { BL_SMS_GSM7, BL_SMS_UCS2 };
enum bl_sms_kind { BL_SMS_DELIVER, BL_SMS_STATUS_REPORT };

struct bl_sms_submit {
	char hex[2 * BL_SMS_PDU_MAX + 1];
	size_t hex_len, tpdu_len;
	unsigned int index, total;
	enum bl_sms_alphabet alphabet;
};

/* Raw two-digit year from the network. No century or local zone is assumed. */
struct bl_sms_time {
	uint8_t year, month, day, hour, minute, second;
	int offset_minutes;
};

struct bl_sms_message {
	enum bl_sms_kind kind;
	enum bl_sms_alphabet alphabet;
	uint8_t toa;
	int pid, dcs, mr, status; /* -1 for absent optional fields */
	bool has_ud, concat, ref16, srq;
	unsigned int ref, index, total; /* multipart index starts at 1 */
	struct bl_sms_time scts, discharge;
	char address[BL_SMS_ADDR_MAX + 1], text[BL_SMS_TEXT_MAX + 1];
	size_t address_len, text_len;
};

/*
 * Pure functions. Input/output must not overlap. No sockets, logs or state.
 * All lengths are explicit. Outputs containing text, addresses or hex are
 * private to the caller. Escape control characters before terminal display.
 *
 * Destination is 1..20 ASCII digits with an optional leading '+'. Input is
 * strict UTF-8 from the UCS-2 repertoire. 8-bit references must fit in 255.
 * The caller assigns a distinct reference to each active multipart message.
 * Capacity counts array entries. On -ENOSPC *count is required capacity,
 * no PDU is emitted. A NULL array with capacity 0 can be used for sizing.
 * hex includes "00" (default SMSC), tpdu_len excludes it and counts octets.
 */
int bl_sms_encode(const char *to, size_t to_len, const char *utf8, size_t len,
		  uint16_t reference, bool ref16, bool request_report,
		  struct bl_sms_submit *out, size_t capacity, size_t *count);

/*
 * Exactly one hex line without CR/LF, including the SMSC length octet.
 * expected_tpdu_len is the +CMT/+CDS length in octets (0 if unavailable).
 * Caller must match kind to URC and keep the actual SIM/channel binding.
 */
int bl_sms_decode(const char *hex, size_t hex_len, size_t expected_tpdu_len,
		  struct bl_sms_message *out);

/*
 * Unordered decoded DELIVERs from ONE slot, generation and expiry window.
 * Caller must discard ambiguous/reused references. No partial deliveries.
 * cap includes room for the terminator. *len excludes it, also on -ENOSPC.
 */
int bl_sms_join(const struct bl_sms_message *parts, size_t count,
		char *dst, size_t cap, size_t *len);

/* The MediaTek +CUSD field contains hex octets, unlike a packed
 * SMS TP-UD. The output is single-line, free of terminal controls. */
#define BL_USSD_TEXT 768U
int bl_ussd_decode(const char *hex, size_t n, int dcs, char text[BL_USSD_TEXT]);

#endif /* BL8000_NATIVE_SMS_H */
