// SPDX-License-Identifier: GPL-2.0-only
/* A single owner of GSM 07.10. Keep completions, radio notifications
 * and continuations on their own logical channels and SIM generations. */
#define _GNU_SOURCE
#include "session.h"
#include "data.h"
#include "messages.h"
#include "handset.h"
#include "bl_pdn.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void wipe(void *p, size_t n)
{
	volatile unsigned char *b = p;

	while (n--)
		*b++ = 0;
}

int64_t session_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_BOOTTIME, &ts))
		return -1;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int print_reply(struct response *answer, const char *fmt, ...)
{
	size_t left;
	va_list args;
	int n;

	if (answer->size >= sizeof(answer->text))
		return -EOVERFLOW;
	left = sizeof(answer->text) - answer->size;
	va_start(args, fmt);
	n = vsnprintf(answer->text + answer->size, left, fmt, args);
	va_end(args);
	if (n < 0 || (size_t)n >= left)
		return -EOVERFLOW;
	answer->size += (uint32_t)n;
	return 0;
}

bool valid_number(const char *number, size_t capacity)
{
	size_t n = strnlen(number, capacity);
	size_t i = n && number[0] == '+';

	if (n == capacity || n <= i || n - i > 15)
		return false;
	for (; i < n; i++)
		if (number[i] < '0' || number[i] > '9')
			return false;
	return true;
}

bool valid_slot(unsigned int slot)
{
	return slot >= 1 && slot <= SLOTS;
}

static void reset_slot(struct slot_state *p)
{
	unsigned int g = p->generation + 1;
	bool pin_submitted = p->pin_submitted;

	memset(p, 0, sizeof(*p));
	p->generation = g ?: 1;
	p->pin_submitted = pin_submitted;
	p->packet_voice = ims_unknown();
	p->cs = p->ps = p->eps = p->nr = p->ims = -1;
	p->access = p->bearer = p->bearer_extra = p->signal = -1;
	p->cs_act = p->ps_act = -1;
	p->nr_ca[0] = p->nr_ca[1] = p->nr_ca[2] = -1;
	p->power_without_esims = -1;
	p->rat = p->preference = p->radio = -1;
	p->nr_support = p->reg_report = p->md_edallow = -1;
}

static unsigned int slot_for_dlci(const struct session *s, int dlci)
{
	int i;

	for (i = 0; i <= BL_RADIO_SIM2; i++) {
		if (dlci == bl_radio_slot_dlci(1, s->major, i))
			return 1;
		if (dlci == bl_radio_slot_dlci(2, s->major, i))
			return 2;
	}
	return 0;
}

/* No duplicate or prefix match can declare a packet mode. */
static bool field_is(const char *line, const char *key, const char *value)
{
	const char *start = strstr(line, key);
	size_t n = strlen(value);

	if (!start)
		return false;
	start += strlen(key);
	return !strncmp(start, value, n) && start[n] == ' ' && !strstr(start, key);
}

/* Read a single status line, so a new boot cannot donate its mode to
 * another generation. No default to packet service for an unknown ABI.
 */
int md_ready_identity(const char *text, unsigned long *generation, bool *ccif_only)
{
	static const char prefix[] =
		"lk=verified lk_error=0 stage=ready state=4 ready=1 prepared=1 "
		"fs=1 power=1 power_error=0 grant=1 session=";
	const char *mode = strstr(text, " ccif_only=");
	bool only;
	unsigned long current;
	char extra;

	if (strncmp(text, prefix, sizeof(prefix) - 1) ||
	    !strstr(text, " failed_at=none error=0 cleanup=0 "))
		return -ENOLINK;
	if (!mode || (strcmp(mode, " ccif_only=0\n") && strcmp(mode, " ccif_only=1\n")) ||
	    strchr(text, '\n') != text + strlen(text) - 1 ||
	    sscanf(text + sizeof(prefix) - 1, "%lu%c", &current, &extra) != 2 ||
	    extra != ' ' || !current)
		return -EPROTO;
	only = !strcmp(mode, " ccif_only=1\n");
	if (only) {
		if (!field_is(text, " dma_mode=", "ccif"))
			return -EPROTO;
	} else {
		bool eea = field_is(text, " dma_mode=", "eea");

		if (!field_is(text, " lk_dpmaif=", "guarded") ||
		    !field_is(text, " dma_error=", "0") ||
		    !field_is(text, " ccif_probe=", "0") ||
		    (!eea && !field_is(text, " dma_mode=", "strict")) ||
		    (eea && (!field_is(text, " md_profile=", "eea155") ||
			     !field_is(text, " eea_pack=", "1"))) ||
		    (!field_is(text, " dma_check=", "ok") &&
		     !(eea && field_is(text, " dma_check=", "eea-visible"))))
			return -EPROTO;
	}
	if (*generation && (*generation != current || *ccif_only != only))
		return -ESTALE;
	*generation = current;
	*ccif_only = only;
	return 0;
}

static int kernel_session(struct session *s)
{
	char text[1024];
	FILE *f = fopen("/sys/kernel/bl8000_md/state", "re");
	int ret;

	if (!f)
		return -errno;
	ret = fgets(text, sizeof(text), f) && strchr(text, '\n') ?
		md_ready_identity(text, &s->generation, &s->ccif_only) : -ENOLINK;
	if (!ret)
		s->eea_md1 = field_is(text, " md_profile=", "eea155");
	fclose(f);
	return ret;
}

/* EEA +39f318..+39f368 carries the AID before the action. Bind an
 * explicit subscription to its slot and SIM generation. The mux callback
 * only queues metadata. It must never issue a nested command.
 */
static void bearer_event(struct session *s, unsigned int slot,
			 const struct bl_radio_reply *r)
{
	struct slot_state *p = &s->slots[slot - 1];
	struct ims_state *im = &p->packet_voice;
	unsigned int i;
	int64_t now;

	if (!im->listening || im->error || s->ccif_only || !s->eea_md1 ||
	    p->sim != BL_SIM_READY)
		return;
	if (r->event == 2 || r->event == 3) {
		im->epoch++;
		if (r->event == 3)
			im->rejects++;
		im->queued = 0;
		wipe(im->queue, sizeof(im->queue));
		return;
	}
	im->notifications++;
	for (i = 0; i < im->queued; ++i)
		if (im->queue[i].aid == r->pdn && im->queue[i].action == r->event)
			return;
	now = session_now();
	if (im->queued == IMS_EVENTS || now < 0) {
		im->error = now < 0 ? -EIO : -ENOBUFS;
		return;
	}
	im->queue[im->queued++] = (struct ims_update){ r->pdn, r->event, now + QUERY_MS };
}

/* No name, phone number, PLMN, location area or cell identity is kept. */
static void notify(struct session *s, unsigned int slot,
		   const struct bl_radio_reply *r)
{
	struct slot_state *p = &s->slots[slot - 1];

	switch (r->kind) {
	case BL_RADIO_ESIMS:
		sms_invalidate(s, slot);
		reset_slot(p);
		break;
	case BL_RADIO_CMTI:
		sms_stored_hint(s, slot);
		break;
	case BL_RADIO_ESIMMAP:
		/* A new owner must explicitly supply the physical mapping. */
		s->failed = -ESTALE;
		break;
	case BL_RADIO_EIND:
		if (r->event == 1)
			p->sms_ready = true;
		break;
	case BL_RADIO_EREG:
	case BL_RADIO_CREG:
		p->reg_events.cs++;
		p->cs = r->status;
		p->cs_act = r->kind == BL_RADIO_EREG ? r->act : -1;
		break;
	case BL_RADIO_EGREG:
	case BL_RADIO_CGREG:
		p->reg_events.ps++;
		p->ps = r->status;
		p->ps_act = r->kind == BL_RADIO_EGREG ? r->act : -1;
		break;
	case BL_RADIO_CEREG:
		p->reg_events.eps++;
		p->eps = r->status;
		break;
	case BL_RADIO_C5GREG:
		p->reg_events.nr++;
		p->nr = r->status;
		break;
	case BL_RADIO_CIREG:
	case BL_RADIO_CIREGU:
		p->reg_events.ims++;
		p->ims = r->status;
		p->packet_voice.caps = r->ims_caps;
		p->packet_voice.caps_valid = r->ims_caps_valid;
		break;
	case BL_RADIO_CIREPI:
		p->reg_events.vops++;
		p->packet_voice.vops = r->status;
		break;
	case BL_RADIO_SRVCC:
		p->packet_voice.handovers++;
		p->changes++;
		break;
	case BL_RADIO_SPEECH:
		p->packet_voice.speech = r->status;
		break;
	case BL_RADIO_IMS_TRANSITION:
		p->packet_voice.pending = r->status;
		p->packet_voice.transitions++;
		break;
	case BL_RADIO_IMS_READY:
		p->packet_voice.enabled = r->status;
		p->packet_voice.pending = -1;
		p->packet_voice.transitions++;
		if (!r->status) {
			p->packet_voice.epoch++;
			p->packet_voice.speech = -1;
			p->packet_voice.listening = false;
			p->packet_voice.queued = 0;
			wipe(p->packet_voice.queue, sizeof(p->packet_voice.queue));
			p->reg_events.ims++;
			p->ims = 0;
			p->packet_voice.caps_valid = false;
			p->packet_voice.caps = 0;
		}
		break;
	case BL_RADIO_ECSQ:
	case BL_RADIO_CSQ:
		if (r->signal_count) {
			struct bl_rf rf;
			int group = bl_radio_measure(r, &rf);

			p->signal = r->signal[0];
			p->signal_events++;
			if (group >= 0 && s->eea_md1) {
				p->rf[group] = (struct rf_sample) {
					.value = rf, .observed = session_now(),
					.valid = true, .event = true,
				};
				p->rf_events[group]++;
			}
		}
		break;
	case BL_RADIO_EOPS:
		p->access = r->act;
		break;
	case BL_RADIO_ENRCABAND:
		if (r->mode < 0)
			memcpy(p->nr_ca, r->nr_ca, sizeof(p->nr_ca));
		break;
	case BL_RADIO_PSBEARER:
		p->bearer = r->bearer;
		p->bearer_extra = r->bearer_extra;
		break;
	case BL_RADIO_EAIC:
		if (s->eea_md1 && p->watching && p->sim == BL_SIM_READY &&
		    s->subscribed[slot - 1]) {
			struct incoming_offer *a = &p->offer;
			int64_t now = session_now();

			if (a->ticket && a->index == r->call_index &&
			    a->sequence == r->event && a->mode == r->call_mode)
				break;
			p->changes++;
			wipe(a, sizeof(*a));
			if (now < 0 || (r->call_mode != 0 && r->call_mode != 20))
				break;
			a->ticket = ++s->offer_seq ?: ++s->offer_seq;
			a->index = r->call_index;
			a->sequence = r->event;
			a->mode = r->call_mode;
			a->expires = now + 20000;
		}
		break;
	case BL_RADIO_RING:
		p->offer.attempted = true;
		p->incoming++;
		break;
	case BL_RADIO_CALL_HINT:
	case BL_RADIO_ECPI:
	case BL_RADIO_NO_CARRIER:
		if (r->kind == BL_RADIO_NO_CARRIER ||
		    (r->kind == BL_RADIO_ECPI && r->call_index == p->offer.index &&
		     r->event == 133))
			p->offer.attempted = true;
		p->changes++;
		break;
	default:
		s->skipped++;
		break;
	}
}

static bool starts(const char *line, const char *prefix)
{
	return !strncmp(line, prefix, strlen(prefix));
}

/* CMT, CDS and cell broadcast headers reserve precisely the next line.
 * A payload which looks like a terminal result must never complete an AT. */
static int continuation(const char *text)
{
	if (starts(text, "+CMT:") || starts(text, "+EIMSCMT:"))
		return 1;
	if (starts(text, "+CDS:") || starts(text, "+EIMSCDS:"))
		return 2;
	if (starts(text, "+CBM:") || starts(text, "+ECBMWAC:"))
		return 3;
	return 0;
}

static void accept_line(struct session *s, int dlci, struct line *input)
{
	struct bl_radio_reply r;
	struct pending *p = s->pending[dlci];
	unsigned int slot = slot_for_dlci(s, dlci);
	bool response;
	char *text = input->len > LINE_CAP ? s->survey : input->text;
	size_t n = input->len;
	int ret;

	if (dlci == BL_EIF_URC_DLCI) {
		if (!data_event(s, dlci, 0, text, n))
			s->skipped++;
		return;
	}
	if (dlci == BL_EIF_CMD_DLCI)
		slot = p ? p->slot : 0;
	if (!valid_slot(slot)) {
		s->skipped++;
		return;
	}
	if (input->continuation) {
		/* A control notification here cannot be a hex continuation.
		 * Do not swallow a SIM change as a broken PDU. */
		const char *pdu = text;

		while (*pdu == ' ' || *pdu == '\t')
			pdu++;
		if (starts(pdu, "+ESIMS:") || starts(pdu, "+ESIMMAP:")) {
			sms_invalidate(s, slot);
			s->failed = -ESTALE;
			return;
		}
		if (input->continuation != 3 &&
		    dlci == bl_radio_slot_dlci(slot, s->major, BL_RADIO_URC))
			sms_receive(s, slot, input, text, n);
		input->continuation = 0;
		input->discard_at = 0;
		input->tpdu_size = input->sms_generation = 0;
		return;
	}
	while (n && (*text == ' ' || *text == '\t')) {
		text++;
		n--;
	}
	if (!n)
		return;
	input->continuation = continuation(text);
	if (input->continuation) {
		input->discard_at = session_now() + 10000;
		input->sms_generation = s->slots[slot - 1].generation;
		input->tpdu_size = sms_length(text, input->continuation);
		return;
	}
	if (p && p->result->complete)
		p = NULL;
	response = p && p->prefix && starts(text, p->prefix);
	if (!response && starts(text, "+CUSD:")) {
		if (dlci == bl_radio_slot_dlci(slot, s->major, BL_RADIO_URC) ||
		    dlci == bl_radio_slot_dlci(slot, s->major, BL_RADIO_SS))
			ussd_notify(s, slot, text, n);
		else
			s->skipped++;
		return;
	}
	if (!response && data_event(s, dlci, slot, text, n))
		return;
	ret = bl_radio_parse(text, n, response, &r);
	if (ret && (starts(text, "+ESIMS:") || starts(text, "+ESIMMAP:"))) {
		s->failed = -ESTALE;
		return;
	}
	if (!ret && r.terminal) {
		if (!p || (r.kind == BL_RADIO_CMS && !p->sms_result) ||
		    (r.kind != BL_RADIO_OK && r.kind != BL_RADIO_ERROR &&
		     r.kind != BL_RADIO_CME && r.kind != BL_RADIO_CMS &&
		     !p->call_result)) {
			if (r.kind == BL_RADIO_NO_CARRIER)
				notify(s, slot, &r);
			else
				s->stray++;
			return;
		}
		p->result->final = r;
		p->result->complete = true;
		return;
	}
	if (response) {
		if (p->consume)
			ret = p->consume(p->context, text, n);
		if (ret == -ENOMSG && data_event(s, dlci, slot, text, n))
			return;
		if (!ret) {
			if (!p->consume)
				p->result->last = r;
			p->result->seen++;
		} else if (ret != -ENOMSG) {
			p->result->parse_error = ret;
		}
		return;
	}
	if (starts(text, "+EAIC:") && (ret ||
	    dlci != bl_radio_slot_dlci(slot, s->major, BL_RADIO_URC))) {
		s->slots[slot - 1].offer.attempted = true;
		s->malformed++;
		return;
	}
	if (!ret && r.kind == BL_RADIO_IMS_PDN) {
		if (dlci == bl_radio_slot_dlci(slot, s->major, BL_RADIO_URC))
			bearer_event(s, slot, &r);
		else
			s->skipped++;
	} else if (!ret)
		notify(s, slot, &r);
	else if (ret == -ENOMSG)
		s->skipped++;
	else
		s->malformed++;
}

static void receive(void *opaque, int dlci, const unsigned char *b, size_t len)
{
	struct session *s = opaque;
	struct line *input;
	size_t i;

	if (dlci < 1 || dlci >= BL_MUX_DLCIS) {
		s->failed = -EPROTO;
		return;
	}
	input = &s->lines[dlci];
	for (i = 0; !s->failed && i < len; ++i) {
		struct pending *p = s->pending[dlci];

		if (input->drain_survey) {
			if (b[i] == '\r' || b[i] == '\n')
				input->drain_survey = false;
			continue;
		}
		if (b[i] == '\r' || b[i] == '\n') {
			if (input->len) {
				char *text = input->len > LINE_CAP ? s->survey : input->text;

				text[input->len] = '\0';
				accept_line(s, dlci, input);
				wipe(text, input->len);
				input->len = 0;
			}
		} else if (!b[i]) {
			s->failed = -EBADMSG;
		} else if (input->len >= LINE_CAP) {
			/* Extend only the pending COPS survey reply. A long name
			 * must never change the line limit for ordinary AT or SMS.
			 * Drain an oversize response through its delimiter and
			 * wait for its final result to keep the protocol aligned. */
			if (!p || !p->survey || p->result->complete || input->continuation ||
			    (input->len == LINE_CAP && !starts(input->text, "+COPS:"))) {
				s->failed = -EBADMSG;
				break;
			}
			if (input->len == LINE_CAP) {
				memcpy(s->survey, input->text, LINE_CAP);
				wipe(input->text, LINE_CAP);
			}
			if (input->len == BL_RADIO_SURVEY_LINE) {
				wipe(s->survey, input->len);
				input->len = 0;
				input->drain_survey = true;
				p->result->parse_error = -EMSGSIZE;
			} else {
				s->survey[input->len++] = (char)b[i];
			}
		} else if (b[i] == '>' && !input->len && s->pending[dlci] &&
			   s->pending[dlci]->submitting) {
			/* This RIL sends CMGS in one command. Never add Ctrl-Z
			 * or send a second PDU after an unexpected prompt. */
			s->failed = -EPROTO;
		} else {
			input->text[input->len++] = (char)b[i];
		}
	}
}

/* EEA RmcDcImsDataChannel2ReqHandler +39de4c initializes the
 * notification policy to zero. For that mode +39e2f4..+39e3b0
 * acknowledges the AID with zero. The response acknowledges the
 * notification only. No route, PDN ownership or IMS status follows.
 */
static void ims_pump(struct session *s)
{
	unsigned int i;

	if (s->servicing || s->failed || s->exiting || !s->eea_md1 || s->ccif_only)
		return;
	for (i = 0; i < SLOTS; ++i) {
		struct slot_state *p = &s->slots[i];
		struct ims_state *im = &p->packet_voice;
		unsigned int generation = p->generation, epoch = im->epoch;
		int dlci, ret, cme, cms;
		int64_t now;
		char command[56];

		if (!im->listening || im->error || !im->queued)
			continue;
		dlci = bl_radio_slot_dlci(i + 1, s->major, BL_RADIO_DATA2);
		now = session_now();
		if (p->sim != BL_SIM_READY || dlci <= 0 || dlci >= BL_MUX_DLCIS ||
		    now < 0 || now >= im->queue[0].deadline) {
			im->error = -ESTALE;
			continue;
		}
		if (s->pending[dlci])
			continue;
		snprintf(command, sizeof(command), "AT+EIMSPDN= \"confirm\", %d, 0",
			 im->queue[0].aid);
		cme = s->cme;
		cms = s->cms;
		s->servicing = true;
		ret = at_simple(s, i + 1, BL_RADIO_DATA2, command);
		s->servicing = false;
		s->cme = cme;
		s->cms = cms;
		wipe(command, sizeof(command));
		if (generation != p->generation || epoch != im->epoch || !im->queued)
			return;
		if (ret) {
			im->error = ret;
			return;
		}
		im->confirms++;
		im->queued--;
		memmove(im->queue, im->queue + 1, im->queued * sizeof(im->queue[0]));
		wipe(&im->queue[im->queued], sizeof(im->queue[0]));
		return;
	}
}

int session_pump(struct session *s, int milliseconds)
{
	int ret, i;
	int64_t now;

	if (s->failed)
		return s->failed;
	ret = bl_mux_read(&s->mux, speech_wait(s, milliseconds));
	if (ret < 0)
		s->failed = ret;
	now = session_now();
	for (i = 1; !s->failed && i < BL_MUX_DLCIS; i++)
		if (s->lines[i].continuation && now >= s->lines[i].discard_at)
			s->failed = -EPROTO;
	ussd_expire(s, now);
	speech_pump(s);
	if (!s->failed)
		sms_pump(s);
	ims_pump(s);
	if (!s->failed && !s->servicing)
		data_service(s);
	return s->failed;
}

static int mark_session(struct session *s, int fd)
{
	struct stat st;
	unsigned long previous = 0;

	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid ||
	    st.st_nlink != 1 || (st.st_mode & 0077))
		return -EPERM;
	if (st.st_size &&
	    (st.st_size != (off_t)sizeof(previous) ||
	     pread(fd, &previous, sizeof(previous), 0) != (ssize_t)sizeof(previous)))
		return -EBADMSG;
	if (previous == s->generation)
		return -EUCLEAN;
	if (pwrite(fd, &s->generation, sizeof(s->generation), 0) !=
	    (ssize_t)sizeof(s->generation))
		return -EIO;
	s->owner_fd = fd;
	return 0;
}

int session_attach(struct session *s, unsigned int major, int owner_fd)
{
	unsigned int i;
	int ret;

	s->owner_fd = -1;
	if (major && !valid_slot(major))
		return -EINVAL;
	s->epoch = (uint64_t)session_now();
	if (!s->epoch || s->epoch == UINT64_MAX)
		return -EIO;
	/* During discovery the two array positions are physical channel
	 * groups. No client is published until queryMainProtocol resolves
	 * both. URCs remain on their original DLCI across the binding. */
	s->discover_primary = !major;
	s->major = major ?: 1;
	for (i = 0; i < SLOTS; ++i)
		reset_slot(&s->slots[i]);
	ret = kernel_session(s);
	if (ret)
		return ret;
	if (s->discover_primary && !s->eea_md1)
		return -EOPNOTSUPP;
	ret = mark_session(s, owner_fd);
	if (ret)
		return ret;
	ret = bl_mux_start(&s->mux, receive, s);
	for (i = 1; !ret && i <= SLOTS; ++i)
		ret = bl_mux_open(&s->mux, bl_radio_slot_dlci(i, s->major, BL_RADIO_URC));
	if (!ret)
		ret = kernel_session(s);
	if (ret)
		s->failed = ret;
	return s->failed;
}

int session_detach(struct session *s)
{
	int ret, speech_error = speech_finish(s);
	int data_error = data_finish(s);

	sms_finish(s);
	bl_mux_stop(&s->mux);
	/* The daemon might have died after sending CMUX. A silent port does
	 * not prove text mode. Require an acknowledged CLD or a new MD boot. */
	ret = s->mux.error ?: s->failed ?: speech_error ?: data_error;
	if (s->owner_fd >= 3) {
		if (!s->mux.touched || (!s->mux.error && s->mux.cld_ack)) {
			if (ftruncate(s->owner_fd, 0))
				ret = -errno;
		} else if (!ret) {
			ret = -EUCLEAN;
		}
	}
	wipe(s, sizeof(*s));
	return ret;
}

static bool guard_changed(const struct session *s)
{
	unsigned int i;

	if (s->servicing)
		return false;
	for (i = 0; i < SLOTS; ++i)
		if (s->guard[i] && s->guard[i] != s->slots[i].generation)
			return true;
	if (s->changing_network)
		for (i = 0; i < SLOTS; ++i)
			if (s->network_changes[i] != s->slots[i].changes ||
			    s->network_rings[i] != s->slots[i].incoming)
				return true;
	if (valid_slot(s->call_slot)) {
		const struct slot_state *p = &s->slots[s->call_slot - 1];

		if (s->call_changes != p->changes || s->call_rings != p->incoming)
			return true;
	}
	return false;
}

static int terminal_status(struct session *s, const struct bl_radio_reply *r)
{
	switch (r->kind) {
	case BL_RADIO_OK:
		return 0;
	case BL_RADIO_CME:
		s->cme = r->error;
		return -EREMOTEIO;
	case BL_RADIO_CMS:
		s->cms = r->error;
		return -EREMOTEIO;
	case BL_RADIO_BUSY:
		return -EBUSY;
	case BL_RADIO_NO_CARRIER:
	case BL_RADIO_NO_DIALTONE:
	case BL_RADIO_NO_ANSWER:
		return -ENETDOWN;
	default:
		return -EREMOTEIO;
	}
}

int at_request(struct session *s, unsigned int slot, int role, const char *command,
	       const char *prefix, unsigned int timeout, struct at_result *result,
	       payload_fn consume, void *context)
{
	struct pending p = { .prefix = prefix, .consume = consume, .context = context };
	struct at_result scratch = { 0 };
	int dlci, ret;
	char wire[USSD_WIRE_BYTES];
	size_t n, sent = 0;
	int64_t limit;
	unsigned int bearer_epoch = 0;
	bool confirm, dialog, cancel;

	if (!result)
		result = &scratch;
	*result = (struct at_result){ 0 };
	if (!valid_slot(slot) || !command || !timeout || timeout > OPERATOR_MS)
		return -EINVAL;
	dialog = role == BL_RADIO_SS && starts(command, "AT+ECUSD=2,1,\"");
	cancel = role == BL_RADIO_SS && !strcmp(command, "AT+ECUSD=2,2");
	if (role == BL_RADIO_SS && (!s->eea_md1 ||
	    (!dialog && !cancel && strcmp(command, "AT+CUSD=1") &&
	     !starts(command, "AT+EAPPROVE=\""))))
		return -EOPNOTSUPP;
	p.survey = role == BL_RADIO_NRT && !strcmp(command, "AT+COPS=?");
	if (timeout > 600000U && !p.survey &&
	    !(role == BL_RADIO_NETWORK && (starts(command, "AT+COPS=1,") ||
					    !strcmp(command, "AT+EOPS=0"))))
		return -EINVAL;
	if (s->ccif_only && (role == BL_RADIO_DATA || role == BL_RADIO_DATA2 ||
			     role == BL_RADIO_NETAGENT))
		return -EOPNOTSUPP;
	confirm = role == BL_RADIO_DATA2 && starts(command, "AT+EIMSPDN= \"confirm\",");
	if (confirm)
		bearer_epoch = s->slots[slot - 1].packet_voice.epoch;
	p.result = result;
	p.slot = slot;
	p.submitting = starts(command, "AT+CMGS=");
	p.call_result = starts(command, "ATD") || !strcmp(command, "ATA") ||
		!strcmp(command, "ATH") || starts(command, "AT+CHLD=") ||
		starts(command, "AT+VTS=") || starts(command, "AT+EAIC=");
	p.sms_result = starts(command, "AT+CMGS=") || starts(command, "AT+CMGF=") ||
		starts(command, "AT+ECDSCNMA=") || starts(command, "AT+CNMA=") ||
		starts(command, "AT+CNMI") || starts(command, "AT+CSMS") ||
		!strcmp(command, "AT+CPMS?");
	if (role == BL_RADIO_NETAGENT && starts(command, "AT+EIF="))
		dlci = BL_EIF_CMD_DLCI;
	else
		dlci = bl_radio_slot_dlci(slot, s->major, role);
	if (dlci < 0 || role == BL_RADIO_URC)
		return -EINVAL;
	if (s->failed)
		return s->failed;
	limit = session_now() + QUERY_MS;
	while (s->pending[dlci] && s->pending[dlci]->async_ack && !s->failed &&
	       session_now() < limit)
		session_pump(s, 100);
	if (s->failed || s->pending[dlci])
		return s->failed ?: -EBUSY;
	n = strlen(command);
	if (n < 2 || n >= (dialog ? sizeof(wire) : BL_MUX_N1) || strncmp(command, "AT", 2) ||
	    strpbrk(command, "\r\n"))
		return -EINVAL;
	ret = kernel_session(s);
	if (ret)
		return s->failed = ret;
	p.generation = s->slots[slot - 1].generation;
	ret = bl_mux_open(&s->mux, dlci);
	if (ret)
		return s->mux.error ? (s->failed = ret) : ret;
	memcpy(wire, command, n);
	wire[n++] = '\r';
	limit = session_now() + 5000;
	for (;;) {
		if (s->failed || guard_changed(s) ||
		    p.generation != s->slots[slot - 1].generation) {
			ret = s->failed ?: -ESTALE;
			break;
		}
		if (confirm) {
			struct slot_state *state = &s->slots[slot - 1];
			struct ims_state *im = &state->packet_voice;
			int64_t now = session_now();

			if (im->epoch != bearer_epoch || !im->listening || im->error ||
			    !im->queued || now < 0 || now >= im->queue[0].deadline ||
			    state->sim != BL_SIM_READY || !s->eea_md1 || s->ccif_only) {
				ret = -ESTALE;
				break;
			}
		}
		if (role == BL_RADIO_CALL && starts(command, "AT+EAIC=") &&
		    strcmp(command, "AT+EAIC=2")) {
			const struct incoming_offer *a = &s->slots[slot - 1].offer;
			int64_t now = session_now();

			if (!s->offer_expect || s->offer_expect != a->ticket || a->attempted ||
			    now < 0 || now >= a->expires) {
				ret = -ESTALE;
				break;
			}
		}
		if (role == BL_RADIO_SS) {
			struct ussd_dialog *u = &s->slots[slot - 1].ussd;

			if (!s->eea_md1 || s->slots[slot - 1].sim != BL_SIM_READY ||
			    ((dialog || cancel) && s->ussd_expect != u->serial) ||
			    ((cancel || s->ussd_reply) && !u->active)) {
				ret = -ESTALE;
				break;
			}
		}
		if ((role == BL_RADIO_SS || p.submitting || p.call_result || p.survey || starts(command, "AT+EIMS=") ||
		     starts(command, "AT+EIMSPDN= \"onoff\",") ||
		     starts(command, "AT+CPIN=") ||
		     starts(command, "AT+ERAT=") || !strcmp(command, "AT+EOPS=0") ||
		     starts(command, "AT+COPS=1,") || starts(command, "AT+EFUN=") ||
		     starts(command, "AT+ESADM=") || !strcmp(command, "AT+ESIMS") ||
		     starts(command, "AT+EAPNACT=1,")) && !client_connected(s)) {
			ret = -ECANCELED;
			break;
		}
		if (session_now() >= limit) {
			ret = -ETIMEDOUT;
			break;
		}
		/* Never bind a partial old line to the next command. */
		if (!data_can_write(s, slot, role)) {
			ret = -ESTALE;
			break;
		}
		/* EEA permits 182 UCS-2 units. The long form spans two
		 * UIH frames with only one final CR. Never replay a prefix. */
		size_t part = n - sent;

		if (dialog && part > s->mux.n1[dlci])
			part = s->mux.n1[dlci];
		if (!part || part > BL_MUX_N1) {
			ret = -EMSGSIZE;
			break;
		}
		ret = s->pending[dlci] || s->lines[dlci].len || s->lines[dlci].continuation ?
		      -EAGAIN : bl_mux_write(&s->mux, dlci, wire + sent, part);
		if (!ret) {
			sent += part;
			if (sent < n)
				continue;
		}
		if (ret != -EAGAIN)
			break;
		ret = session_pump(s, 20);
		if (ret)
			break;
	}
	wipe(wire, sizeof(wire));
	if (ret && (s->mux.error || sent)) {
		result->sent = true;
		/* A partial line may still be in the modem's parser. Do not
		 * let a later command complete that line. */
		if (sent && !s->failed)
			s->failed = ret;
	}
	if (ret)
		return s->mux.error ? (s->failed = ret) : ret;
	result->sent = true;
	if (dialog) {
		struct ussd_dialog *u = &s->slots[slot - 1].ussd;

		wipe(u, sizeof(*u));
		u->active = u->waiting = true;
		u->status = -1;
		u->serial = ++s->ussd_seq ?: ++s->ussd_seq;
		u->until = session_now() + USSD_TTL;
	}
	s->pending[dlci] = &p;
	limit = session_now() + timeout;
	while (!result->complete && !s->failed) {
		int64_t left = limit - session_now();

		if (left <= 0) {
			/* A late terminal result cannot be identified on this
			 * stream. Do not reuse it or automatically resend. */
			s->failed = -ETIMEDOUT;
			break;
		}
		session_pump(s, left > 100 ? 100 : (int)left);
	}
	s->pending[dlci] = NULL;
	if (!s->failed)
		sms_pump(s);
	if (s->failed)
		return s->failed;
	if (p.generation != s->slots[slot - 1].generation)
		return -ESTALE;
	ret = terminal_status(s, &result->final);
	return ret ?: result->parse_error;
}

int at_simple(struct session *s, unsigned int slot, int role, const char *command)
{
	return at_request(s, slot, role, command, NULL, QUERY_MS, NULL, NULL, NULL);
}
