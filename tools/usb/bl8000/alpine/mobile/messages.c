// SPDX-License-Identifier: GPL-2.0-only
/* BL8000 native SMS service. Uses ordinary 3GPP PDU messages only, two
 * independent DSDS slots. Nothing is written to SIM, UFS or logs here.
 * Incoming text can be read only by the local, authenticated root peer. */
#include "messages.h"
#include "bl_sms.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define INBOX 24U
#define OUTBOX 24U
#define REPORTS 64U
#define QUEUE 8U
#define GROUP_TTL (24LL * 3600000LL)
#define REPORT_TTL (48LL * 3600000LL)
#define ACK_ISSUE_MS 10000
#define ACK_RESULT_MS 300000
#define SUBMIT_MS 600000

struct incoming {
	uint32_t id;
	unsigned int count;
	bool complete, conflicted;
	int64_t first;
	struct bl_sms_message part[BL_SMS_PARTS_MAX];
};

struct outgoing {
	uint32_t id;
	char dest[24];
	int64_t created;
	unsigned int count, accepted;
	int mr[BL_SMS_PARTS_MAX], status[BL_SMS_PARTS_MAX];
	uint16_t reference;
	bool reports, pending, ambiguous, refused;
};

struct report {
	int64_t received;
	char address[24];
	int mr, status;
};

enum ack_kind {
	ACK_SMS, ACK_STATUS, ACK_INVALID, ACK_STATUS_INVALID, ACK_MEMORY, ACK_STATUS_MEMORY,
};

struct ack {
	enum ack_kind kind;
	int64_t due;
};

struct mailbox {
	unsigned int generation;
	bool listening, configured, receive, send, failed, uncertain;
	bool ack_inflight;
	unsigned int saved_on_sim, rejected, duplicates, ack_errors, accepted;
	uint16_t next_ref;
	uint32_t current_id;
	struct incoming received[INBOX];
	struct outgoing sent[OUTBOX];
	struct report reports[REPORTS];
	struct ack queue[QUEUE];
	unsigned int head, count;
	int64_t ack_deadline;
	struct pending ack;
	struct at_result result;
};

struct sms_service {
	struct mailbox slots[SLOTS];
};

struct numbers {
	const char *prefix;
	unsigned int values[5], count;
	bool ranges;
};

static struct mailbox *mailbox(struct session *s, unsigned int slot)
{
	if (!s->sms || !valid_slot(slot))
		return NULL;
	return &s->sms->slots[slot - 1];
}

static void skip_spaces(const char **p)
{
	while (**p == ' ' || **p == '\t')
		(*p)++;
}

static int value(const char **p, unsigned int maximum, unsigned int *n)
{
	unsigned int v = 0;

	skip_spaces(p);
	if (**p < '0' || **p > '9')
		return -EBADMSG;
	while (**p >= '0' && **p <= '9') {
		unsigned int d = (unsigned int)(*(*p)++ - '0');

		if (d > maximum || v > (maximum - d) / 10)
			return -EBADMSG;
		v = v * 10 + d;
	}
	*n = v;
	skip_spaces(p);
	return 0;
}

static int range_mask(const char **cursor, unsigned int *mask)
{
	const char *p = *cursor;
	unsigned int lo, hi, i;

	skip_spaces(&p);
	if (*p++ != '(')
		return -EBADMSG;
	*mask = 0;
	for (;;) {
		if (value(&p, 31, &lo))
			return -EBADMSG;
		hi = lo;
		if (*p == '-') {
			p++;
			if (value(&p, 31, &hi) || hi < lo)
				return -EBADMSG;
		}
		for (i = lo; i <= hi; i++)
			*mask |= 1U << i;
		if (*p == ')')
			break;
		if (*p++ != ',')
			return -EBADMSG;
	}
	p++;
	skip_spaces(&p);
	*cursor = p;
	return 0;
}

static int numeric_line(void *context, const char *line, size_t len)
{
	struct numbers *a = context;
	const char *p = line + strlen(a->prefix);
	unsigned int i;

	if (strlen(line) != len || strncmp(line, a->prefix, strlen(a->prefix)))
		return -EBADMSG;
	for (i = 0; i < a->count; ++i) {
		int ret;

		if (i && *p++ != ',')
			return -EBADMSG;
		ret = a->ranges ? range_mask(&p, &a->values[i]) :
				  value(&p, 255, &a->values[i]);
		if (ret)
			return ret;
	}
	return *p ? -EBADMSG : 0;
}

static int numeric(struct session *s, unsigned int slot, const char *command,
		   const char *prefix, unsigned int count, bool ranges,
		   unsigned int *values)
{
	struct numbers n = { .prefix = prefix, .count = count, .ranges = ranges };
	struct at_result answer;
	int ret;

	if (!count || count > 5)
		return -EINVAL;
	ret = at_request(s, slot, BL_RADIO_COMMON, command, prefix, QUERY_MS,
			 &answer, numeric_line, &n);
	if (ret)
		return ret;
	if (answer.seen != 1)
		return -EBADMSG;
	memcpy(values, n.values, count * sizeof(*values));
	return 0;
}

/* +CMT and +EIMSCMT use the second field. The first field may be empty.
 * The corresponding delivery reports use a single numeric length. */
unsigned int sms_length(const char *text, int kind)
{
	const char *p = strchr(text, ':');
	unsigned int n;

	if (!p || (kind != 1 && kind != 2))
		return 0;
	p++;
	if (kind == 1) {
		p = strrchr(p, ',');
		if (!p)
			return 0;
		p++;
	}
	if (value(&p, BL_SMS_PDU_MAX - 1, &n) || *p)
		return 0;
	return n;
}

static bool sender_matches(const struct bl_sms_message *a, const struct bl_sms_message *b)
{
	return a->address_len == b->address_len && a->toa == b->toa &&
	       !memcmp(a->address, b->address, a->address_len);
}

static bool same_piece(const struct bl_sms_message *a, const struct bl_sms_message *b)
{
	return a->index == b->index && a->total == b->total &&
	       a->pid == b->pid && a->dcs == b->dcs && a->text_len == b->text_len &&
	       !memcmp(a->text, b->text, a->text_len) &&
	       a->scts.year == b->scts.year && a->scts.month == b->scts.month &&
	       a->scts.day == b->scts.day && a->scts.hour == b->scts.hour &&
	       a->scts.minute == b->scts.minute && a->scts.second == b->scts.second &&
	       a->scts.offset_minutes == b->scts.offset_minutes;
}

static int store_piece(struct mailbox *b, const struct bl_sms_message *m, int64_t now)
{
	struct incoming *free_item = NULL, *g = NULL;
	unsigned int i, j;

	for (i = 0; i < INBOX; i++) {
		struct incoming *in = &b->received[i];
		struct bl_sms_message *first = in->part;

		if (!in->id) {
			free_item = free_item ?: in;
			continue;
		}
		if (!sender_matches(first, m) || m->concat != first->concat)
			continue;
		if (!m->concat) {
			if (now - in->first <= 2000 && same_piece(first, m)) {
				b->duplicates++;
				return 0;
			}
			continue;
		}
		if (m->ref != first->ref || m->ref16 != first->ref16 ||
		    now - in->first > GROUP_TTL)
			continue;
		if (in->conflicted || first->total != m->total ||
		    first->pid != m->pid || first->dcs != m->dcs)
			return -EEXIST;
		for (j = 0; j < in->count; ++j) {
			if (in->part[j].index != m->index)
				continue;
			if (!same_piece(&in->part[j], m)) {
				if (!in->complete)
					in->conflicted = true;
				return -EEXIST;
			}
			b->duplicates++;
			return 0;
		}
		if (in->complete || g)
			return -EEXIST;
		g = in;
	}
	if (!g) {
		if (!free_item || b->current_id == UINT32_MAX)
			return -ENOSPC;
		g = free_item;
		g->id = ++b->current_id;
		g->first = now;
	}
	if (g->count >= BL_SMS_PARTS_MAX)
		return -ENOSPC;
	g->part[g->count++] = *m;
	if (g->count == m->total) {
		size_t size = 0;
		int ret = bl_sms_join(g->part, g->count, NULL, 0, &size);

		/* A NULL destination asks for the required length. */
		if (ret != -ENOSPC || size > BL_SMS_JOIN_MAX) {
			g->conflicted = true;
			return -EBADMSG;
		}
		g->complete = true;
	}
	return 0;
}

/* A network report can precede the final CMGS OK on a different DLCI.
 * Match only after acceptance, across this card's own live references.
 * Never equate a successful command with a successful delivery. */
static bool resolve_report(struct mailbox *b, const struct report *r)
{
	struct outgoing *match = NULL;
	unsigned int i, j, part = 0, matches = 0;
	bool pending = false;

	for (i = 0; i < OUTBOX; ++i) {
		struct outgoing *o = &b->sent[i];

		if (!o->id || !o->reports || r->received < o->created ||
		    r->received - o->created > REPORT_TTL || strcmp(o->dest, r->address))
			continue;
		if (o->ambiguous)
			return true;
		if (o->pending)
			pending = true;
		for (j = 0; j < o->accepted; ++j) {
			if (o->mr[j] != r->mr)
				continue;
			match = o;
			part = j;
			matches++;
		}
	}
	/* Never turn an ambiguous report into evidence by forgetting an
	 * older submission later. Only defer while a matching CMGS runs. */
	if (matches > 1)
		return true;
	if (pending)
		return false;
	if (matches == 1 && match->status[part] != 0)
		match->status[part] = r->status;
	return true;
}

static void match_reports(struct mailbox *b, int64_t now)
{
	unsigned int i;

	for (i = 0; i < REPORTS; i++) {
		struct report *r = &b->reports[i];

		if (r->received && (now - r->received > REPORT_TTL ||
				   resolve_report(b, r)))
			wipe(r, sizeof(*r));
	}
}

static int store_report(struct mailbox *b, const struct bl_sms_message *m, int64_t now)
{
	struct report r = { .received = now, .mr = m->mr, .status = m->status };
	unsigned int i;
	int ret = 0;

	/* Require the numeric TON and NPI used by the submitted destination.
	 * An alphanumeric TP-RA may itself consist entirely of digits. */
	if (m->srq || !m->address_len || m->address_len >= sizeof(r.address) ||
	    m->toa != (m->address[0] == '+' ? 0x91 : 0x81))
		return 0;
	memcpy(r.address, m->address, m->address_len + 1);
	if (!resolve_report(b, &r)) {
		match_reports(b, now);
		ret = -ENOSPC;
		for (i = 0; i < REPORTS; ++i) {
			if (!b->reports[i].received) {
				b->reports[i] = r;
				ret = 0;
				break;
			}
		}
	}
	wipe(&r, sizeof(r));
	return ret;
}

static void retire_ack(struct session *s, unsigned int slot, struct mailbox *b)
{
	int dlci = bl_radio_slot_dlci(slot, s->major, BL_RADIO_COMMON);

	if (!b->ack_inflight || !b->result.complete)
		return;
	if (dlci < 1 || s->pending[dlci] != &b->ack) {
		s->failed = -EPROTO;
		return;
	}
	s->pending[dlci] = NULL;
	b->ack_inflight = false;
	if (b->result.final.kind != BL_RADIO_OK) {
		b->failed = true;
		b->ack_errors++;
	}
}

void sms_receive(struct session *s, unsigned int slot, const struct line *line,
		 const char *hex, size_t len)
{
	struct mailbox *b = mailbox(s, slot);
	struct bl_sms_message m = {};
	int64_t now = session_now();
	struct ack *a;
	int ret;

	if (!b || !b->listening || b->failed || b->generation != line->sms_generation ||
	    b->generation != s->slots[slot - 1].generation)
		return;
	/* A terminal ACK result and the next PDU can share one kernel read. */
	retire_ack(s, slot, b);
	if (s->failed || b->failed)
		return;
	if (b->count >= QUEUE) {
		b->rejected++;
		b->failed = true;
		return;
	}
	a = &b->queue[(b->head + b->count) % QUEUE];
	a->due = now + ACK_ISSUE_MS;
	/* Select the ACK family from the URC even on a malformed PDU.
	 * EEA +0x416bbc..+0x416c24 distinguishes negative CDS replies. */
	a->kind = line->continuation == 2 ? ACK_STATUS_INVALID : ACK_INVALID;
	if (b->count || b->ack_inflight || !line->tpdu_size) {
		b->rejected++;
		b->count++;
		return;
	}
	ret = bl_sms_decode(hex, len, line->tpdu_size, &m);
	if (!ret && ((line->continuation == 1) != (m.kind == BL_SMS_DELIVER)))
		ret = -EPROTO;
	if (!ret) {
		if (m.kind == BL_SMS_DELIVER)
			ret = store_piece(b, &m, now);
		else
			ret = store_report(b, &m, now);
	}
	if (!ret) {
		a->kind = m.kind == BL_SMS_DELIVER ? ACK_SMS : ACK_STATUS;
		b->accepted++;
	} else {
		if (ret == -ENOSPC)
			a->kind = m.kind == BL_SMS_DELIVER ? ACK_MEMORY : ACK_STATUS_MEMORY;
		b->rejected++;
	}
	b->count++;
	wipe(&m, sizeof(m));
}

void sms_stored_hint(struct session *s, unsigned int slot)
{
	struct mailbox *b = mailbox(s, slot);

	if (b && b->configured)
		b->saved_on_sim++;
}

/* Called only outside the mux callback. An ACK uses the common SMS
 * channel, independent of the pending submit and either DATA stream. */
static void pump_slot(struct session *s, unsigned int slot, int64_t now)
{
	static const char *const commands[] = {
		[ACK_SMS] = "AT+CNMA=1, 2, \"0000\"\r",
		[ACK_STATUS] = "AT+ECDSCNMA=1, 2, \"0000\"\r",
		[ACK_INVALID] = "AT+CNMA=2, 3, \"00FF00\"\r",
		[ACK_STATUS_INVALID] = "AT+ECDSCNMA=2, 3, \"00FF00\"\r",
		[ACK_STATUS_MEMORY] = "AT+ECDSCNMA=2, 3, \"00D300\"\r",
		[ACK_MEMORY] = "AT+CNMA=2, 3, \"00D300\"\r",
	};
	struct mailbox *b = mailbox(s, slot);
	int dlci = bl_radio_slot_dlci(slot, s->major, BL_RADIO_COMMON);
	struct ack *a;
	const char *command;
	int ret;

	if (!b || dlci < 1 || !b->generation)
		return;
	if (b->ack_inflight) {
		if (s->pending[dlci] != &b->ack || now >= b->ack_deadline) {
			s->failed = -ETIMEDOUT;
			return;
		}
		if (!b->result.complete)
			return;
		retire_ack(s, slot, b);
		if (s->failed || b->failed)
			return;
	}
	if (!b->configured || !b->count || s->pending[dlci])
		return;
	a = &b->queue[b->head];
	if (now > a->due) {
		b->ack_errors++;
		b->count = 0;
		b->failed = true;
		return;
	}
	if (s->lines[dlci].len || s->lines[dlci].continuation)
		return;
	command = commands[a->kind];
	ret = bl_mux_write(&s->mux, dlci, command, strlen(command));
	if (ret == -EAGAIN)
		return;
	if (ret) {
		s->failed = ret;
		return;
	}
	b->head = (b->head + 1) % QUEUE;
	b->count--;
	b->ack_inflight = true;
	b->ack_deadline = now + ACK_RESULT_MS;
	b->result = (struct at_result){ .sent = true };
	b->ack = (struct pending){
		.result = &b->result, .generation = b->generation, .slot = slot,
		.sms_result = true, .async_ack = true,
	};
	s->pending[dlci] = &b->ack;
}

void sms_pump(struct session *s)
{
	unsigned int slot;

	if (!s->sms)
		return;
	for (slot = 1; slot <= SLOTS && !s->failed; ++slot)
		pump_slot(s, slot, session_now());
}

void sms_invalidate(struct session *s, unsigned int slot)
{
	struct mailbox *b = mailbox(s, slot);
	uint32_t next;
	bool uncertain;
	int dlci;

	if (!b)
		return;
	dlci = bl_radio_slot_dlci(slot, s->major, BL_RADIO_COMMON);
	if (b->ack_inflight && dlci > 0 && s->pending[dlci] == &b->ack) {
		s->pending[dlci] = NULL;
		s->failed = -ESTALE;
	}
	/* The radio generation changed. No data or pending acknowledgement
	 * from this slot can be associated with the next card. */
	next = b->current_id;
	uncertain = b->listening || b->configured || b->uncertain;
	wipe(b, sizeof(*b));
	b->current_id = next;
	b->uncertain = uncertain;
}

void sms_finish(struct session *s)
{
	if (s->sms) {
		wipe(s->sms, sizeof(*s->sms));
		free(s->sms);
		s->sms = NULL;
	}
}

bool sms_busy(struct session *s)
{
	unsigned int i;

	if (s->sms)
		for (i = 0; i < SLOTS; i++) {
			struct mailbox *b = &s->sms->slots[i];

			if (b->listening || b->uncertain || b->ack_inflight || b->count)
				return true;
		}
	return false;
}

/* The factory uses bfr=1. In the lab a pre-existing queue must not be
 * discarded, so check that the MD explicitly advertises bfr=0. No
 * broadcast subscription, SIM storage selection or SMSC changes. */
static int configure_delivery(struct session *s, unsigned int slot, bool on)
{
	static const unsigned int direct[] = { 1, 2, 0, 1, 0 };
	static const unsigned int muted[] = { 0, 0, 0, 0, 0 };
	const unsigned int *want = on ? direct : muted;
	struct mailbox *b;
	unsigned int before[5], after[5], cap[5], available[4], i, generation;
	int ret;

	if (!slot || slot > SLOTS)
		return -EINVAL;
	b = mailbox(s, slot);
	generation = s->slots[slot - 1].generation;
	if (!s->subscribed[slot - 1])
		return -EOPNOTSUPP;
	if (b && (b->ack_inflight || b->count))
		return -EBUSY;
	if (!on && (!b || (!b->listening && !b->configured && !b->uncertain)))
		return 0;
	if (on && b && b->configured && b->generation == generation && !b->failed)
		return 0;
	if (on) {
		ret = require_sim(s, slot);
		if (ret)
			return ret;
		if (!s->sms) {
			s->sms = calloc(1, sizeof(*s->sms));
			if (!s->sms)
				return -ENOMEM;
		}
		b = mailbox(s, slot);
		if (b->failed || b->uncertain)
			return -EUCLEAN;
		b->generation = generation;
		if (!b->current_id)
			b->current_id = (uint32_t)((s->epoch * 65537U + slot) & 0x7fffffffU);
		if (!b->next_ref)
			b->next_ref = (uint16_t)((s->epoch + slot * 32749U) | 1U);
		/* EIND:1 may precede our attachment. In that case require a
		 * successful read, not the mere passage of the ready timer. */
		if (!s->slots[slot - 1].sms_ready) {
			ret = numeric(s, slot, "AT+CSMS?", "+CSMS:", 4, false, available);
			if (ret)
				return ret;
		}
	}
	if (!on && b && b->uncertain && !b->generation)
		b->generation = generation;
	if (!b || generation != b->generation)
		return -ESTALE;
	ret = numeric(s, slot, "AT+CNMI=?", "+CNMI:", 5, true, cap);
	if (!ret)
		ret = numeric(s, slot, "AT+CNMI?", "+CNMI:", 5, false, before);
	if (ret)
		return ret;
	for (i = 0; i < 5; ++i)
		if (!(cap[i] & (1U << want[i])))
			return -EOPNOTSUPP;
	if (on) {
		ret = at_simple(s, slot, BL_RADIO_COMMON, "AT+CMGF=0");
		if (!ret)
			ret = numeric(s, slot, "AT+CSMS=1", "+CSMS:", 3, false, available);
		if (ret)
			return ret;
		if (available[0] != 1)
			return -EOPNOTSUPP;
		b->receive = true;
		b->send = available[1] == 1;
		/* Buffered CMT can follow the final OK in the same read. */
		b->listening = true;
	}
	/* Accept buffered parts into RAM during setup, but withhold the
	 * ACK and all submissions until the exact mode is read back. */
	b->uncertain = true;
	b->configured = false;
	if (!on)
		b->listening = b->receive = b->send = false;
	if (memcmp(before, want, sizeof(before))) {
		ret = at_simple(s, slot, BL_RADIO_COMMON, on ? "AT+CNMI=1,2,0,1,0" :
								   "AT+CNMI=0,0,0,0,0");
		if (ret)
			goto uncertain;
	}
	ret = numeric(s, slot, "AT+CNMI?", "+CNMI:", 5, false, after);
	if (ret || memcmp(after, want, sizeof(after)))
		goto uncertain;
	if (b->generation != generation || generation != s->slots[slot - 1].generation)
		return -ESTALE;
	b->configured = b->listening = on;
	b->uncertain = false;
	if (!on) {
		b->send = b->receive = false;
		b->failed = false;
	}
	sms_pump(s);
	return 0;
uncertain:
	b->listening = b->configured = b->receive = b->send = false;
	b->uncertain = true;
	b->count = b->head = 0;
	return ret ?: -EIO;
}

int sms_cached(const struct session *s, unsigned int slot, struct response *out)
{
	const struct mailbox *b;

	if (!s->sms)
		return print_reply(out, "slot=%u enabled=0 event_ready=%u\n", slot,
				   (unsigned)s->slots[slot - 1].sms_ready);
	b = &s->sms->slots[slot - 1];

	return print_reply(out, "slot=%u enabled=%u event_ready=%u mt=%u mo=%u "
			  "accepted_parts=%u rejected=%u duplicates=%u stored_hints=%u "
			  "ack_pending=%u ack_errors=%u failure=%u mode_unknown=%u\n",
			  slot, (unsigned)b->configured,
			  (unsigned)s->slots[slot - 1].sms_ready, (unsigned)b->receive,
			  (unsigned)b->send, b->accepted, b->rejected, b->duplicates,
			  b->saved_on_sim, b->count + (unsigned)b->ack_inflight,
			  b->ack_errors, (unsigned)b->failed, (unsigned)b->uncertain);
}

static int send_message(struct session *s, const struct request *r, struct response *out)
{
	struct mailbox *b = mailbox(s, r->slot);
	struct bl_sms_submit parts[BL_SMS_PARTS_MAX];
	struct outgoing *o = NULL;
	char cmd[BL_MUX_N1];
	size_t count = 0, i;
	int ret;

	if (!b || !b->configured || !b->send || b->failed)
		return -ENOTCONN;
	if (!same_card(s, r) || b->generation != r->card_generation)
		return -ESTALE;
	if (r->flags > 1 || !r->size || r->size > BL_SMS_JOIN_MAX ||
	    strnlen(r->data, sizeof(r->data)) != r->size ||
	    !valid_number(r->address, sizeof(r->address)))
		return -EINVAL;
	for (i = 0; i < OUTBOX; ++i)
		if (!b->sent[i].id) {
			o = &b->sent[i];
			break;
		}
	if (!o || b->current_id == UINT32_MAX)
		return -ENOSPC;
	ret = require_sim(s, r->slot);
	if (ret || !same_card(s, r))
		return ret ?: -ESTALE;
	ret = bl_sms_encode(r->address, strlen(r->address), r->data, r->size,
			    b->next_ref, true, r->flags != 0, parts, BL_SMS_PARTS_MAX, &count);
	if (ret || !count || count != r->arg) {
		ret = ret ?: -EINVAL;
		goto done;
	}
	o->id = ++b->current_id;
	o->reference = b->next_ref++;
	o->created = session_now();
	o->reports = r->flags != 0;
	o->count = (unsigned int)count;
	memcpy(o->dest, r->address, strlen(r->address) + 1);
	for (i = 0; i < count; ++i)
		o->mr[i] = o->status[i] = -1;
	for (i = 0; i < count; ++i) {
		struct at_result a;
		int len;

		if (!same_card(s, r) || b->failed) {
			ret = -ESTALE;
			break;
		}
		len = snprintf(cmd, sizeof(cmd), "AT+CMGS=%zu, \"%s\"",
			       parts[i].tpdu_len, parts[i].hex);
		if (len < 1 || (size_t)len + 1 > sizeof(cmd)) {
			ret = -EMSGSIZE;
			break;
		}
		o->pending = true;
		ret = at_request(s, r->slot, BL_RADIO_SMS_SEND, cmd, "+CMGS:",
				 SUBMIT_MS, &a, NULL, NULL);
		wipe(cmd, sizeof(cmd));
		if (!same_card(s, r)) {
			print_reply(out, "send=uncertain prior_parts=%zu do_not_repeat=1\n", i);
			ret = -ESTALE;
			goto done;
		}
		o->pending = false;
		if (ret || a.seen != 1 || a.last.kind != BL_RADIO_CMGS ||
		    a.last.event < 0 || a.last.event > 255) {
			o->refused = a.complete && (a.final.kind == BL_RADIO_ERROR ||
				a.final.kind == BL_RADIO_CME || a.final.kind == BL_RADIO_CMS);
			o->ambiguous = a.sent && !o->refused;
			match_reports(b, session_now());
			ret = ret ?: -EPROTO;
			break;
		}
		o->mr[i] = a.last.event;
		o->accepted++;
		match_reports(b, session_now());
	}
	print_reply(out, "id=%u accepted=%u total=%u send=%s reports=%u\n",
		    o->id, o->accepted, o->count, o->ambiguous ? "uncertain" :
		    o->refused ? "refused" : ret ? "stopped" : "accepted",
		    (unsigned)o->reports);
done:
	wipe(parts, sizeof(parts));
	wipe(cmd, sizeof(cmd));
	return ret;
}

static int list_messages(struct mailbox *b, struct response *out)
{
	unsigned int i, j;
	int ret;

	match_reports(b, session_now());
	for (i = 0; i < INBOX; ++i) {
		struct incoming *in = &b->received[i];

		if (!in->id)
			continue;
		ret = print_reply(out, "id=%u direction=in parts=%u total=%u state=%s\n",
				  in->id, in->count, in->part[0].total,
				  in->conflicted ? "conflict" : in->complete ? "ready" :
				  session_now() - in->first > GROUP_TTL ? "expired" : "waiting");
		if (ret)
			return ret;
	}
	for (i = 0; i < OUTBOX; ++i) {
		struct outgoing *o = &b->sent[i];
		unsigned int delivered = 0, reports = 0;

		if (!o->id)
			continue;
		for (j = 0; j < o->accepted; ++j) {
			if (o->status[j] >= 0)
				reports++;
			if (!o->status[j])
				delivered++;
		}
		ret = print_reply(out,
			"id=%u direction=out accepted=%u total=%u reports=%u "
			"delivered_parts=%u state=%s\n", o->id, o->accepted, o->count,
			reports, delivered, o->ambiguous ? "uncertain" :
			o->refused ? "refused" : o->accepted != o->count ? "partial" :
			o->reports && delivered == o->count ? "delivered" : "accepted");
		if (ret)
			return ret;
	}
	if (!out->size)
		return print_reply(out, "messages=empty\n");
	return 0;
}

/* Keep printable UTF-8. Escape control characters and direction-changing
 * Unicode so neither the address nor the body can drive a terminal. */
static int quote(struct response *out, const char *buf, size_t len)
{
	size_t i;
	int ret = print_reply(out, "\"");

	for (i = 0; !ret && i < len; ++i) {
		const unsigned char *p = (const unsigned char *)buf + i;

		if (*p < ' ' || *p == 0x7f)
			ret = print_reply(out, "\\x%02x", (unsigned int)*p);
		else if (*p == '"' || *p == '\\')
			ret = print_reply(out, "\\%c", *p);
		else if (len - i >= 3 && *p == 0xe2 &&
			 ((p[1] == 0x80 && ((p[2] >= 0x8e && p[2] <= 0x8f) ||
					    (p[2] >= 0xa8 && p[2] <= 0xae))) ||
			  (p[1] == 0x81 && p[2] >= 0xa6 && p[2] <= 0xa9))) {
			unsigned int code = 0x2000U + (p[1] - 0x80U) * 64U + (p[2] & 63U);

			ret = print_reply(out, "\\u%04x", code);
			i += 2;
		} else {
			ret = print_reply(out, "%c", *p);
		}
	}
	return ret ?: print_reply(out, "\"");
}

static int read_or_forget(struct mailbox *b, uint32_t id, bool forget, struct response *out)
{
	unsigned int i;

	if (!id)
		return -EINVAL;
	for (i = 0; i < INBOX; ++i) {
		struct incoming *in = &b->received[i];
		char joined[BL_SMS_JOIN_MAX + 1];
		size_t size;
		int ret;

		if (in->id != id)
			continue;
		if (forget) {
			wipe(in, sizeof(*in));
			return print_reply(out, "forgotten=%u scope=ram\n", id);
		}
		if (!in->complete || in->conflicted)
			return -ENODATA;
		ret = bl_sms_join(in->part, in->count, joined, sizeof(joined), &size);
		if (!ret)
			ret = print_reply(out, "id=%u from=", id);
		if (!ret)
			ret = quote(out, in->part[0].address, in->part[0].address_len);
		if (!ret)
			ret = print_reply(out, " text=");
		if (!ret)
			ret = quote(out, joined, size);
		wipe(joined, sizeof(joined));
		return ret ?: print_reply(out, "\n");
	}
	if (forget)
		for (i = 0; i < OUTBOX; ++i)
			if (b->sent[i].id == id) {
				wipe(&b->sent[i], sizeof(b->sent[i]));
				return print_reply(out, "forgotten=%u scope=ram\n", id);
			}
	return -ENOENT;
}

int sms_dispatch(struct session *s, const struct request *r, struct response *out)
{
	struct mailbox *b;
	int ret, rc;

	if (!r->slot || r->slot > SLOTS)
		return -EINVAL;
	b = mailbox(s, r->slot);
	switch (r->op) {
	case OP_SMS_STATUS:
		return sms_cached(s, r->slot, out);
	case OP_SMS_ON:
	case OP_SMS_OFF:
		ret = configure_delivery(s, r->slot, r->op == OP_SMS_ON);
		rc = sms_cached(s, r->slot, out);
		return ret ?: rc;
	case OP_SMS_SEND:
		return send_message(s, r, out);
	}
	if (!b || b->generation != s->slots[r->slot - 1].generation)
		return -ENODATA;
	if (r->op == OP_SMS_LIST)
		return list_messages(b, out);
	if (r->op == OP_SMS_READ || r->op == OP_SMS_FORGET)
		return read_or_forget(b, r->arg, r->op == OP_SMS_FORGET, out);
	return -EINVAL;
}

static int prepare_send(struct request *r)
{
	char confirmation[16], prompt[128];
	size_t parts = 0;
	int ret;

	if (!isatty(STDIN_FILENO))
		return -ENOTTY;
	ret = check_card_before_input(r, false);
	if (!ret)
		ret = read_line_private(r->address, sizeof(r->address), "Destination", false);
	if (!ret)
		ret = read_line_private(r->data, BL_SMS_JOIN_MAX + 1, "Text (one UTF-8 line)", false);
	if (ret)
		return ret;
	if (!valid_number(r->address, sizeof(r->address)))
		return -EINVAL;
	r->size = (uint32_t)strlen(r->data);
	ret = bl_sms_encode(r->address, strlen(r->address), r->data, r->size,
			    1, true, r->flags != 0, NULL, 0, &parts);
	if (ret != -ENOSPC || !parts || parts > BL_SMS_PARTS_MAX)
		return ret ?: -EINVAL;
	r->arg = (uint32_t)parts;
	snprintf(prompt, sizeof(prompt),
		 "SIM %u, %u SMS part(s), carrier rates may apply. Type SEND to confirm",
		 r->slot, r->arg);
	ret = read_line_private(confirmation, sizeof(confirmation), prompt, false);
	if (!ret && strcmp(confirmation, "SEND"))
		ret = -ECANCELED;
	wipe(confirmation, sizeof(confirmation));
	return ret;
}

int sms_command(int argc, char **argv)
{
	struct request r = {};
	unsigned int timeout = 120000;
	int ret;

	if (argc < 4 || argc > 5 || read_uint(argv[3], 2, &r.slot) || !valid_slot(r.slot))
		return 2;
	if (argc == 4 && !strcmp(argv[2], "status"))
		r.op = OP_SMS_STATUS;
	else if (argc == 4 && !strcmp(argv[2], "storage"))
		r.op = OP_SMS_STORAGE;
	else if (argc == 4 && !strcmp(argv[2], "on"))
		r.op = OP_SMS_ON;
	else if (argc == 4 && !strcmp(argv[2], "off"))
		r.op = OP_SMS_OFF;
	else if (argc == 4 && !strcmp(argv[2], "list"))
		r.op = OP_SMS_LIST;
	else if (argc == 5 && (!strcmp(argv[2], "read") || !strcmp(argv[2], "forget"))) {
		r.op = !strcmp(argv[2], "read") ? OP_SMS_READ : OP_SMS_FORGET;
		if (read_uint(argv[4], UINT32_MAX, &r.arg) || !r.arg)
			return 2;
	} else if (!strcmp(argv[2], "send") && (argc == 4 || !strcmp(argv[4], "report"))) {
		r.op = OP_SMS_SEND;
		r.flags = argc == 5;
		ret = prepare_send(&r);
		if (ret)
			goto done;
		timeout += r.arg * (SUBMIT_MS + 5000U);
	} else {
		return 2;
	}
	ret = radio_exchange(&r, timeout);
done:
	wipe(&r, sizeof(r));
	if (ret)
		fprintf(stderr, "SMS operation failed (%d)\n", ret);
	return ret ? 1 : 0;
}
