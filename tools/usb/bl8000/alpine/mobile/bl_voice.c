// SPDX-License-Identifier: GPL-2.0-only
/*
 * Blackview BL8000, ordinary MD1 handset speech control.
 * Reconstructed from the stock AArch64 HAL and speech parameter parser.
 * One serialized owner, one outstanding AP operation, no voice data path.
 * See md-voice.rst for offset references and the independent call guard.
 */
#include "bl_voice.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
	AP_UL_MUTE = 0x2f02, AP_DL_MUTE = 0x2f03,
	AP_ON = 0x2f20, AP_OFF = 0x2f21,
	AP_EPOF_RESPONSE = 0x2f78, AP_ALIVE_RESPONSE = 0x2fa0,
	MD_EPOF = 0xaf78, MD_ALIVE = 0xafa0,
	MD_ACK_BIT = 0x8000,
	AP_CHANNEL = 5, MD_CHANNEL = 4, MAILBOX = 16,
	AP_HEADER = 22, MD_HEADER = 26, AP_MAGIC = 0xa2a2, MD_MAGIC = 0x1234,
	INFO_TYPE = 0x19, ALIVE_TYPE = 0x1a, ALIVE_BYTES = 32,
	RAW_BYTES = 0xd000, USIP_BYTES = 0x30000,
	PARAM_BASE = 0x4000, PARAM_END = 0x2ffe0,
	PROFILE_VERSION = 0x3000,
	MUTE_BITS = BL_VOICE_MUTE_UL | BL_VOICE_MUTE_DL,
	WAIT_CALL_MS = 500, WAIT_MUTE_MS = 50, WAIT_ACK_MS = 60000,
};

_Static_assert(BL_VOICE_INFO_BYTES + AP_HEADER == BL_VOICE_TX_MAX,
	       "CCCI speech payload size");
_Static_assert(sizeof(struct bl_voice_profile) == BL_VOICE_PROFILE_BYTES,
	       "USIP profile size");

static uint16_t get16(const uint8_t *p)
{
	return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)get16(p) | (uint32_t)get16(p + 2) << 16;
}

static void put16(uint8_t *p, uint16_t x)
{
	p[0] = (uint8_t)x;
	p[1] = (uint8_t)(x >> 8);
}

static void put32(uint8_t *p, uint32_t x)
{
	put16(p, (uint16_t)x);
	put16(p + 2, (uint16_t)(x >> 16));
}

static void erase(void *ptr, size_t n)
{
	volatile uint8_t *p = ptr;

	while (n--)
		*p++ = 0;
}

static bool zeroes(const uint8_t *p, size_t n)
{
	while (n--)
		if (*p++)
			return false;
	return true;
}

static bool section(const uint8_t *p, uint16_t type)
{
	return get16(p) == 1 && get16(p + 2) == type &&
	       get16(p + 4) == 0x1010 && zeroes(p + 6, 6);
}

/* Validate the exact parser layout and reject diagnostic, different
 * board, truncated or structurally empty input. Source digests belong
 * to the offline exporter. No substitutable default coefficient array.
 */
static int profile_format(const struct bl_voice_profile *profile)
{
	static const unsigned int dmnr[] = { 44, 76, 120 };
	static const unsigned int speech[] = { 64, 90, 90, 20, 20, 42, 42, 162 };
	const uint8_t *b;
	unsigned int i, j, k, pos;
	bool nonzero = false;

	if (!profile)
		return -EINVAL;
	b = profile->bytes;
	if (!zeroes(b, 0xc00) || !section(b + 0xc00, 11) ||
	    get16(b + 0xc0c) != 1 || get16(b + 0xc0e) != 3 ||
	    get16(b + 0xc10) != 12 || get16(b + 0xc2a) != 16 ||
	    !zeroes(b + 0xc2c, 32 + 60) || get16(b + 0xc88) != 0x0b0b ||
	    !section(b + 0xc90, 12))
		return -EBADMSG;
	pos = 0xca0;
	for (i = 0; i < 3; i++) {
		for (j = 0; j < 2; j++) {
			if (get16(b + pos) != ((0x1000U << i) | (j + 1)) ||
			    get16(b + pos + 2) != dmnr[i])
				return -EBADMSG;
			pos += 4 + 2 * dmnr[i];
			if (!zeroes(b + pos, 2 * dmnr[i]))
				return -EBADMSG;
			pos += 2 * dmnr[i];
		}
	}
	if (pos != 0x1438 || !zeroes(b + pos, 0x3c8) ||
	    get16(b + 0x1800) != 0x0c0c || !section(b + 0x1808, 13) ||
	    get16(b + 0x1818) != 32 || get16(b + 0x1896) != 0x0d0d ||
	    !section(b + 0x189e, 10))
		return -EBADMSG;

	pos = 0x18ae;
	for (i = 0; i < 8; i++) {
		if (i == 2)
			pos = 0x4c00;
		else if (i == 5)
			pos = 0x8c00;
		for (j = 0; j < 3; j++) {
			unsigned int first = pos;

			if (pos > BL_VOICE_PROFILE_BYTES - 0x438 ||
			    get16(b + pos) != (((j + 1) << 12) | 1))
				return -EBADMSG;
			pos += 2;
			for (k = 0; k < sizeof(speech) / sizeof(speech[0]); k++) {
				if (get16(b + pos) != speech[k])
					return -EBADMSG;
				pos += 2;
				if (!zeroes(b + pos, 2 * speech[k]))
					nonzero = true;
				pos += 2 * speech[k];
			}
			if (pos != first + 0x436 || get16(b + pos))
				return -EBADMSG;
			pos += 2;
			if (i && memcmp(b + first, b + 0x18ae + j * 0x438, 0x438))
				return -EBADMSG;
		}
		if (!zeroes(b + pos, 0x438))
			return -EBADMSG;
		pos += 0x438;
	}
	if (!nonzero || pos != 0xbea0 || get16(b + pos) != 0x0a0a ||
	    !zeroes(b + pos + 2, BL_VOICE_PROFILE_BYTES - pos - 2))
		return -EBADMSG;
	return 0;
}

int bl_voice_load(struct bl_voice_profile *profile, int fd)
{
	struct stat st;
	size_t pos = 0;
	int ret;

	if (!profile)
		return -EINVAL;
	erase(profile, sizeof(*profile));
	if (fstat(fd, &st))
		return -errno;
	if (!S_ISREG(st.st_mode) || st.st_uid || (st.st_mode & 0022) ||
	    st.st_nlink != 1 || st.st_size != (off_t)sizeof(*profile))
		return -EINVAL;
	while (pos < sizeof(*profile)) {
		ssize_t n = pread(fd, profile->bytes + pos, sizeof(*profile) - pos,
				  (off_t)pos);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			ret = n ? -errno : -EIO;
			goto fail;
		}
		pos += (size_t)n;
	}
	ret = profile_format(profile);
	if (!ret)
		return 0;
fail:
	erase(profile, sizeof(*profile));
	return ret;
}

static int status_code(int code)
{
	return code > 0 ? -EPROTO : code;
}

static int quiet(struct bl_voice *v)
{
	int ret;

	if (v->quiet_attempted)
		return v->summary.cleanup;
	v->quiet_attempted = true;
	ret = status_code(v->ops.quiet(v->arg));
	v->summary.quiet = !ret;
	if (ret)
		v->summary.cleanup = ret;
	return ret;
}

static int fail(struct bl_voice *v, int error)
{
	if (v->requested)
		quiet(v);
	if (v->pending_id || (v->summary.on_confirmed && !v->summary.off_confirmed))
		v->summary.uncertain = true;
	v->summary.phase = BL_VOICE_FAILED;
	v->summary.ready = false;
	if (!v->summary.error)
		v->summary.error = error;
	v->queued_id = 0;
	v->pending_id = 0;
	v->control_id = 0;
	erase(v->info, sizeof(v->info));
	return error;
}

static int clock_step(struct bl_voice *v, uint64_t now)
{
	if (!v || !v->opened)
		return -ENODEV;
	if (now < v->last_ms)
		return fail(v, -ESTALE);
	v->last_ms = now;
	return 0;
}

static int refresh(struct bl_voice *v, bool initialize)
{
	struct bl_voice_hw hw = { 0 };
	int ret = status_code(v->ops.status(v->arg, initialize, &hw));

	if (ret)
		return ret;
	if (!hw.epoch || (v->summary.epoch && hw.epoch != v->summary.epoch))
		return -ESTALE;
	if (hw.ap_ready != 1 || hw.md_ready > 1 || hw.md_version > UINT16_MAX ||
	    hw.usip_size < USIP_BYTES || hw.raw_size != RAW_BYTES ||
	    hw.max_payload < BL_VOICE_INFO_BYTES)
		return -EPROTO;
	if (hw.md_version && (hw.md_version & 0xff00) != PROFILE_VERSION)
		return -EPROTONOSUPPORT;
	if (v->md_version && hw.md_version && v->md_version != hw.md_version)
		return -ESTALE;
	v->summary.epoch = hw.epoch;
	v->md_version = hw.md_version;
	v->summary.ready = hw.md_ready && hw.md_version && !v->epof;
	return 0;
}

int bl_voice_open(struct bl_voice *v, const struct bl_voice_ops *ops, void *arg)
{
	int ret;

	if (!v || !ops || !ops->status || !ops->params || !ops->send || !ops->quiet)
		return -EINVAL;
	if (v->opened)
		return -EBUSY;
	*v = (struct bl_voice){ .ops = *ops, .arg = arg };
	ret = refresh(v, true);
	if (ret) {
		v->summary.error = ret;
		v->summary.phase = BL_VOICE_FAILED;
		return ret;
	}
	v->opened = true;
	v->summary.quiet = true;
	return 0;
}

/* configSpeechInfo +100438. Earpiece, one analog microphone, no
 * external echo reference. Versions and unused bytes are not pointers.
 * Twelve common words and sixteen debug words come from this same
 * checked stock SpeechGeneral/Common profile.
 */
static void config_info(struct bl_voice *v, const struct bl_voice_profile *p,
			uint32_t offset, unsigned int mute)
{
	uint8_t *b = v->info;

	memset(b, 0, sizeof(v->info));
	b[0] = 0;       /* SpeechOnByApplication, ordinary call */
	b[2] = 3;       /* +1489ac: 48 kHz interface */
	b[4] = 2;       /* +1149fc: Gen95 USIP */
	b[5] = 1;       /* set only after the real parameter placement */
	b[0x11] = (uint8_t)mute;
	put16(b + 0x12, 2);  /* +14323c and +10a4ac, stock one-mic path */
	put32(b + 0x14, BL_VOICE_PROFILE_BYTES);
	put32(b + 0x18, offset);
	memcpy(b + 0x1c, p->bytes + 0xc12, 24);
	memcpy(b + 0x34, p->bytes + 0xc2c, 32);
	b[0x54] = 1;    /* +1004c0, one PA in the device configuration */
}

static size_t packet(struct bl_voice *v, uint16_t id, uint16_t arg,
		     uint8_t wire[BL_VOICE_TX_MAX])
{
	memset(wire, 0, BL_VOICE_TX_MAX);
	put16(wire + 8, AP_CHANNEL);
	if (id != AP_ON) {
		/* +1104b4. Never supply an address or use a generic opcode. */
		put32(wire, UINT32_MAX);
		put16(wire + 4, arg);
		put16(wire + 6, id);
		return MAILBOX;
	}
	/* +110510. The character port replaces data[1] with total length.
	 * The two lengths here specify the HAL-to-kernel ABI.
	 */
	put32(wire + 4, BL_VOICE_INFO_BYTES + 6);
	put16(wire + 12, BL_VOICE_INFO_BYTES + 6);
	put16(wire + 14, AP_ON);
	put16(wire + 16, AP_MAGIC);
	put16(wire + 18, INFO_TYPE);
	put16(wire + 20, BL_VOICE_INFO_BYTES);
	memcpy(wire + AP_HEADER, v->info, sizeof(v->info));
	return BL_VOICE_TX_MAX;
}

static unsigned int wait_for(uint16_t id)
{
	return id == AP_UL_MUTE || id == AP_DL_MUTE ? WAIT_MUTE_MS : WAIT_CALL_MS;
}

static int send_frame(struct bl_voice *v, uint16_t id, uint16_t arg)
{
	uint8_t buf[BL_VOICE_TX_MAX];
	size_t size;
	int ret;

	switch (id) {
	case AP_ON:
	case AP_OFF:
	case AP_ALIVE_RESPONSE:
	case AP_EPOF_RESPONSE:
		if (arg)
			return -EINVAL;
		break;
	case AP_UL_MUTE:
	case AP_DL_MUTE:
		if (arg > 1)
			return -EINVAL;
		break;
	default:
		return -EOPNOTSUPP;
	}
	size = packet(v, id, arg, buf);
	ret = status_code(v->ops.send(v->arg, v->summary.epoch, buf, size));
	erase(buf, sizeof(buf));
	if (ret && ret != -EAGAIN)
		v->summary.uncertain = true;
	return ret;
}

static void queue_frame(struct bl_voice *v, uint16_t id, uint16_t arg)
{
	v->queued_id = id;
	v->queued_arg = arg;
	v->queued_ms = v->last_ms;
}

static void stopping(struct bl_voice *v)
{
	if (!v->requested)
		return;
	/* Never leave the microphone up for the duration of a modem wait. */
	quiet(v);
	v->stopping = true;
	v->summary.phase = BL_VOICE_STOPPING;
	if (v->queued_id != AP_OFF) {
		v->queued_id = 0;
		erase(v->info, sizeof(v->info));
	}
}

static void advance(struct bl_voice *v)
{
	unsigned int diff;

	if (!v->requested || v->pending_id || v->queued_id)
		return;
	if (v->stopping) {
		if (v->summary.on_confirmed && !v->summary.off_confirmed) {
			queue_frame(v, AP_OFF, 0);
		} else {
			v->requested = false;
			v->stopping = false;
			v->summary.phase = BL_VOICE_STOPPED;
		}
		return;
	}
	if (!v->summary.on_confirmed)
		return;
	diff = v->summary.mute_mask ^ v->wanted;
	if (diff & BL_VOICE_MUTE_UL)
		queue_frame(v, AP_UL_MUTE, !!(v->wanted & BL_VOICE_MUTE_UL));
	else if (diff & BL_VOICE_MUTE_DL)
		queue_frame(v, AP_DL_MUTE, !!(v->wanted & BL_VOICE_MUTE_DL));
}

static int expire(struct bl_voice *v)
{
	uint64_t now = v->last_ms;

	if (v->control_id && now - v->control_ms >= WAIT_CALL_MS)
		return fail(v, -ETIMEDOUT);
	if (v->queued_id && now - v->queued_ms >= wait_for(v->queued_id))
		return fail(v, -ETIMEDOUT);
	if (v->pending_id) {
		uint64_t age = now - v->sent_ms;

		if (age >= WAIT_ACK_MS)
			return fail(v, -ETIMEDOUT);
		if (age >= wait_for(v->pending_id)) {
			/* +1490d0 caller budget vs +10e54c actual queue wait.
			 * Drain a late ACK without reviving a quieted route.
			 */
			v->summary.delayed = true;
			if (!v->summary.error)
				v->summary.error = -ETIMEDOUT;
			stopping(v);
		}
	}
	return 0;
}

static int dispatch(struct bl_voice *v)
{
	int ret;

	if (v->summary.phase == BL_VOICE_FAILED)
		return v->summary.error;
	ret = expire(v);
	if (ret)
		return ret;
	ret = refresh(v, false);
	if (ret)
		return fail(v, ret);
	if (v->control_id) {
		/* A reply to a validated MD indication is not a new request.
		 * The pair table marks these as 0x11, not 0x01. */
		ret = send_frame(v, v->control_id, 0);
		if (ret == -EAGAIN)
			return 0;
		if (ret)
			return fail(v, ret);
		v->control_id = 0;
		if (v->epof)
			return fail(v, -ECONNRESET);
	}
	if (v->requested && !v->summary.ready)
		return fail(v, -ENOLINK);
	advance(v);
	if (!v->queued_id || v->pending_id)
		return 0;
	ret = send_frame(v, v->queued_id, v->queued_arg);
	if (ret == -EAGAIN)
		return 0;
	if (ret)
		return fail(v, ret);
	v->pending_id = v->queued_id;
	v->pending_arg = v->queued_id == AP_ON ? v->info[0x11] : v->queued_arg;
	v->queued_id = 0;
	v->sent_ms = v->last_ms;
	erase(v->info, sizeof(v->info));
	return 0;
}

static int place_profile(struct bl_voice *v, const struct bl_voice_profile *p,
			 uint32_t *offset)
{
	struct bl_voice_profile *copy;
	int ret;

	ret = profile_format(p);
	if (ret)
		return ret;
	copy = malloc(sizeof(*copy));
	if (!copy)
		return -ENOMEM;
	memcpy(copy, p, sizeof(*copy));
	/* libspeechparser_vendor +7780..+77c8 uses an 8-bit wrapping
	 * invocation count in the lower byte of the header word at c0a.
	 */
	put16(copy->bytes + 0xc0a, v->parser_count++);
	ret = status_code(v->ops.params(v->arg, v->summary.epoch,
					copy->bytes, sizeof(*copy), offset));
	erase(copy, sizeof(*copy));
	free(copy);
	if (ret)
		return ret;
	if (*offset > PARAM_END - PARAM_BASE - BL_VOICE_PROFILE_BYTES ||
	    *offset % BL_VOICE_PROFILE_BYTES)
		return -ERANGE;
	return 0;
}

int bl_voice_start(struct bl_voice *v, const struct bl_voice_profile *profile,
		   unsigned int mute_mask, uint64_t now_ms)
{
	uint32_t offset = 0;
	int ret = clock_step(v, now_ms);

	if (ret)
		return ret;
	if (v->summary.phase != BL_VOICE_IDLE && v->summary.phase != BL_VOICE_STOPPED)
		return -EBUSY;
	if (v->summary.error || v->summary.cleanup || v->summary.uncertain ||
	    v->control_id || v->requested || v->epof)
		return -ESTALE;
	v->requested = true;
	v->quiet_attempted = false;
	v->summary.quiet = false;
	v->summary.on_confirmed = false;
	v->summary.off_confirmed = false;
	v->summary.phase = BL_VOICE_STARTING;
	if (mute_mask & ~MUTE_BITS)
		return fail(v, -EINVAL);
	ret = refresh(v, false);
	if (ret || !v->summary.ready)
		return fail(v, ret ?: -ENOLINK);
	ret = place_profile(v, profile, &offset);
	if (ret)
		return fail(v, ret);
	v->wanted = mute_mask;
	config_info(v, profile, offset, mute_mask);
	/* SetSpeechMode +1061cc skips 2f2b for the idle application (ff).
	 * A cold normal handset call actually starts with 2f20.
	 */
	queue_frame(v, AP_ON, 0);
	return dispatch(v);
}

int bl_voice_mute(struct bl_voice *v, unsigned int mute_mask, uint64_t now_ms)
{
	int ret = clock_step(v, now_ms);

	if (ret)
		return ret;
	if (mute_mask & ~MUTE_BITS)
		return -EINVAL;
	if (v->stopping || v->summary.phase != BL_VOICE_TALKING)
		return -ENOTCONN;
	/* A blocked, unsent unmute must not escape after cancellation.
	 * In-flight operations, in contrast, require their own real ACK. */
	if (mute_mask != v->wanted &&
	    (v->queued_id == AP_UL_MUTE || v->queued_id == AP_DL_MUTE))
		v->queued_id = 0;
	v->wanted = mute_mask;
	return dispatch(v);
}

static int indication(struct bl_voice *v, uint16_t id,
		      const uint8_t *wire, size_t n)
{
	uint16_t reply;
	int ret;

	if (id == MD_EPOF) {
		/* +102b24. Stop hardware before acknowledging the transition. */
		stopping(v);
		v->epof = true;
		reply = AP_EPOF_RESPONSE;
	} else {
		/* +102d08..+102d58. A mailbox AFA0 references a 42-byte
		 * ring entry. The trusted adapter must validate and consume
		 * that record before delivery. No ring mapping in this process.
		 */
		if (n == MAILBOX) {
			if (get16(wire + 4) != 42 || get32(wire + 12) >= 0x7f60)
				return fail(v, -EBADMSG);
		} else if (n != MD_HEADER + ALIVE_BYTES ||
			   get16(wire + 18) != ALIVE_TYPE) {
			return fail(v, -EBADMSG);
		}
		ret = refresh(v, false);
		if (ret)
			return fail(v, ret);
		if (!v->md_version || (n != MAILBOX &&
		    get16(wire + MD_HEADER + 2) != v->md_version))
			return fail(v, -ESTALE);
		if (v->requested) {
			/* A restarted speech task cannot validate the old call. */
			stopping(v);
			v->epof = true;
		}
		reply = AP_ALIVE_RESPONSE;
	}
	if (v->control_id)
		return fail(v, -EOVERFLOW);
	v->control_id = reply;
	v->control_ms = v->last_ms;
	return dispatch(v);
}

int bl_voice_receive(struct bl_voice *v, const void *frame, size_t n,
		     uint64_t now_ms)
{
	const uint8_t *b = frame;
	uint16_t id, request;
	unsigned int bit;
	int ret = clock_step(v, now_ms);

	if (ret)
		return ret;
	if (v->summary.phase == BL_VOICE_FAILED)
		return v->summary.error;
	ret = expire(v);
	if (ret)
		return ret;
	if (!b || n < MAILBOX || n > BL_VOICE_RX_MAX || get16(b + 8) != MD_CHANNEL)
		return fail(v, -EBADMSG);
	if (get32(b) == UINT32_MAX) {
		if (n != MAILBOX)
			return fail(v, -EMSGSIZE);
		id = get16(b + 6);
	} else {
		if (n < MD_HEADER || get32(b + 4) != n ||
		    (size_t)get16(b + 20) != n - MD_HEADER ||
		    get16(b + 16) != MD_MAGIC || get16(b + 22) != get16(b + 24))
			return fail(v, -EBADMSG);
		id = get16(b + 14);
	}
	if (id == MD_ALIVE || id == MD_EPOF)
		return indication(v, id, b, n);
	request = v->pending_id;
	if (!request || id != (uint16_t)(request | MD_ACK_BIT)) {
		/* No operation is completed by an unrelated notification. */
		v->summary.ignored++;
		return 0;
	}
	ret = refresh(v, false);
	if (ret || !v->summary.ready)
		return fail(v, ret ?: -ENOLINK);
	v->pending_id = 0;
	switch (request) {
	case AP_ON:
		v->summary.on_confirmed = true;
		v->summary.mute_mask = v->pending_arg;
		if (!v->stopping)
			v->summary.phase = BL_VOICE_TALKING;
		break;
	case AP_UL_MUTE:
	case AP_DL_MUTE:
		bit = request == AP_UL_MUTE ? BL_VOICE_MUTE_UL : BL_VOICE_MUTE_DL;
		if (v->pending_arg)
			v->summary.mute_mask |= bit;
		else
			v->summary.mute_mask &= ~bit;
		break;
	case AP_OFF:
		v->summary.off_confirmed = true;
		v->summary.mute_mask = 0;
		break;
	default:
		return fail(v, -EPROTO);
	}
	return dispatch(v);
}

int bl_voice_step(struct bl_voice *v, uint64_t now_ms, bool call_active)
{
	int ret = clock_step(v, now_ms);

	if (ret)
		return ret;
	if (v->summary.phase == BL_VOICE_FAILED)
		return v->summary.error;
	if (!call_active && v->requested)
		stopping(v);
	return dispatch(v);
}

int bl_voice_stop(struct bl_voice *v, uint64_t now_ms)
{
	int ret = clock_step(v, now_ms);

	if (ret)
		return ret;
	if (v->summary.phase == BL_VOICE_FAILED)
		return v->summary.error;
	stopping(v);
	return dispatch(v);
}

void bl_voice_summary(const struct bl_voice *v, struct bl_voice_summary *out)
{
	if (!out)
		return;
	if (!v) {
		*out = (struct bl_voice_summary){ .error = -EINVAL };
		return;
	}
	*out = v->summary;
	out->pending = v->control_id || v->pending_id || v->queued_id;
	if (out->pending || out->error || out->cleanup || out->uncertain)
		out->ready = false;
}

int bl_voice_close(struct bl_voice *v)
{
	int ret;

	if (!v)
		return -EINVAL;
	if (!v->opened)
		return 0;
	if (v->summary.phase != BL_VOICE_FAILED &&
	    (v->requested || v->pending_id || v->queued_id || v->control_id)) {
		stopping(v);
		return -EBUSY;
	}
	ret = v->summary.cleanup ?: v->summary.error;
	erase(v->info, sizeof(v->info));
	v->opened = false;
	v->arg = NULL;
	v->ops = (struct bl_voice_ops){ 0 };
	return ret;
}
