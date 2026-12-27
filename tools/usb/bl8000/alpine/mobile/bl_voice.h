/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_MOBILE_VOICE_H
#define BL8000_MOBILE_VOICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BL_VOICE_PROFILE_FILE "bl8000-voice-rcv.bin"
#define BL_VOICE_PROFILE_BYTES 0xc000U
#define BL_VOICE_MUTE_UL 1U
#define BL_VOICE_MUTE_DL 2U
#define BL_VOICE_INFO_BYTES 128U
#define BL_VOICE_TX_MAX 150U
#define BL_VOICE_RX_MAX 3456U

/* Private interface to the trusted owner of the generation-bound fd.
 * status(initialize=true) can issue INITIALIZE, not a repeated reformat.
 * No pointers to MD memory, PCM buffers or modem diagnostics are needed.
 * The owner rejects a bad transport or ambiguous kernel status flags.
 */
struct bl_voice_hw {
	uint32_t epoch, ap_ready, md_ready, md_version;
	uint32_t usip_size, raw_size, max_payload, flags;
};

struct bl_voice_ops {
	int (*status)(void *arg, bool initialize, struct bl_voice_hw *out);
	int (*params)(void *arg, uint32_t epoch, const void *data,
		      size_t bytes, uint32_t *offset);
	int (*send)(void *arg, uint32_t epoch, const void *frame, size_t bytes);
	int (*quiet)(void *arg);
};

struct bl_voice_profile {
	uint8_t bytes[BL_VOICE_PROFILE_BYTES];
};

enum bl_voice_phase {
	BL_VOICE_IDLE,
	BL_VOICE_STARTING,
	BL_VOICE_TALKING,
	BL_VOICE_STOPPING,
	BL_VOICE_STOPPED,
	BL_VOICE_FAILED
};

struct bl_voice_summary {
	enum bl_voice_phase phase;
	uint32_t epoch;
	unsigned int mute_mask, ignored;
	bool ready, pending, delayed, on_confirmed, off_confirmed, quiet;
	bool uncertain;
	int error, cleanup;
};

/* Internal state for a single call. Initialize to zero. Do not log or
 * copy live objects. Use bl_voice_summary() for non-payload status.
 */
struct bl_voice {
	struct bl_voice_ops ops;
	void *arg;
	struct bl_voice_summary summary;
	uint64_t last_ms, sent_ms, queued_ms, control_ms;
	uint32_t md_version;
	unsigned int wanted;
	uint16_t pending_id, queued_id, control_id;
	uint16_t queued_arg, pending_arg;
	uint8_t parser_count;
	uint8_t info[BL_VOICE_INFO_BYTES];
	bool opened, requested, stopping, quiet_attempted, epof;
};

/* All timestamps use the same monotonic clock in milliseconds.
 * Serialized, non-reentrant callbacks return zero or negative errno.
 * Only a send with -EAGAIN unambiguously sent zero bytes. Other errors
 * must never be retried. quiet synchronously isolates local sound and
 * mic. It must work after modem loss and before an ACK arrives.
 */
int bl_voice_load(struct bl_voice_profile *profile, int fd);
int bl_voice_open(struct bl_voice *v, const struct bl_voice_ops *ops, void *arg);
/* Call start only after binding the ordinary call and both PCM directions.
 * A zero result queues work. Only a matching real ACK confirms SpeechOn.
 */
int bl_voice_start(struct bl_voice *v, const struct bl_voice_profile *profile,
		   unsigned int mute_mask, uint64_t now_ms);
int bl_voice_mute(struct bl_voice *v, unsigned int mute_mask, uint64_t now_ms);
int bl_voice_receive(struct bl_voice *v, const void *frame, size_t bytes,
		     uint64_t now_ms);
int bl_voice_step(struct bl_voice *v, uint64_t now_ms, bool call_active);
int bl_voice_stop(struct bl_voice *v, uint64_t now_ms);
void bl_voice_summary(const struct bl_voice *v, struct bl_voice_summary *out);
int bl_voice_close(struct bl_voice *v);

#endif
