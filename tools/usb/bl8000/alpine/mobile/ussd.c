// SPDX-License-Identifier: GPL-2.0-only
/* EEA V09, one explicit CS supplementary-service dialogue per SIM.
 * No MMI dispatcher, generic AT path or network-initiated submissions.
 */
#include "session.h"
#include "handset.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static void invalidate(struct ussd_dialog *u, int error)
{
	uint32_t serial = u->serial;

	wipe(u, sizeof(*u));
	u->serial = serial;
	u->status = -1;
	u->error = error;
}

void ussd_expire(struct session *s, int64_t now)
{
	unsigned int i;

	for (i = 0; i < SLOTS; ++i) {
		struct ussd_dialog *u = &s->slots[i].ussd;

		if (u->until && (now < 0 || now >= u->until))
			invalidate(u, -ETIMEDOUT);
	}
}

/* +CUSD: <status>[,"<hex>"[,<dcs>]]. Never log the payload, or
 * a prefix from a malformed message. The local user decides on a reply.
 */
static int parse_cusd(const char *line, size_t len, struct ussd_dialog *u)
{
	const char *p = line, *end = line + len, *body = NULL;
	size_t bytes = 0;
	int dcs = -1;

	if (len < 7 || memcmp(p, "+CUSD:", 6))
		return -EPROTO;
	p += 6;
	while (p < end && (*p == ' ' || *p == '\t'))
		++p;
	if (p == end || *p < '0' || *p > '5')
		return -EPROTO;
	u->status = *p++ - '0';
	while (p < end && (*p == ' ' || *p == '\t'))
		++p;
	if (p == end)
		return 0;
	if (*p++ != ',')
		return -EPROTO;
	while (p < end && (*p == ' ' || *p == '\t'))
		++p;
	if (p == end || *p++ != '"')
		return -EPROTO;
	body = p;
	while (p < end && *p != '"')
		++p;
	if (p == end)
		return -EPROTO;
	bytes = (size_t)(p - body);
	++p;
	while (p < end && (*p == ' ' || *p == '\t'))
		++p;
	if (p != end) {
		if (*p++ != ',')
			return -EPROTO;
		while (p < end && (*p == ' ' || *p == '\t'))
			++p;
		if (p == end || *p < '0' || *p > '9')
			return -EPROTO;
		dcs = 0;
		while (p < end && *p >= '0' && *p <= '9') {
			dcs = dcs * 10 + *p++ - '0';
			if (dcs > 255)
				return -EPROTO;
		}
		while (p < end && (*p == ' ' || *p == '\t'))
			++p;
		if (p != end)
			return -EPROTO;
	}
	return bytes ? bl_ussd_decode(body, bytes, dcs, u->text) : 0;
}

void ussd_notify(struct session *s, unsigned int slot, const char *line, size_t n)
{
	struct slot_state *p;
	struct ussd_dialog *u;
	int64_t now = session_now();
	int ret;

	if (!valid_slot(slot))
		return;
	ussd_expire(s, now);
	p = &s->slots[slot - 1];
	u = &p->ussd;
	if (!u->active || !s->subscribed[slot - 1] || p->sim != BL_SIM_READY ||
	    !s->eea_md1 || now < 0)
		return;
	wipe(u->text, sizeof(u->text));
	ret = parse_cusd(line, n, u);
	if (ret) {
		s->malformed++;
		invalidate(u, ret);
		return;
	}
	u->serial = ++s->ussd_seq ?: ++s->ussd_seq;
	u->unread = u->text[0] != 0;
	u->active = u->status == 1;
	u->waiting = false;
	u->until = now + USSD_TTL;
}

static int describe_dialog(const struct ussd_dialog *u, unsigned int slot, struct response *out)
{
	return print_reply(out, "ussd_slot=%u id=%u active=%u pending=%u unread=%u status=%d error=%d\n",
			   slot, u->serial, u->active, u->waiting, u->unread,
			   u->serial ? u->status : -1, u->error);
}

/* Dial characters only. EEA convertToUCS2 +3c81b0, +3ca6f0; the
 * hexadecimal form is fragmented at the negotiated UIH boundary.
 */
static int encode_request(const struct request *r, char command[USSD_WIRE_BYTES])
{
	static const char hex[] = "0123456789ABCDEF";
	static const char prefix[] = "AT+ECUSD=2,1,\"";
	static const char suffix[] = "\",72";
	unsigned int i, at = sizeof(prefix) - 1;

	if (!r->size || r->size > USSD_MAX_DIGITS || r->size > (USSD_WIRE_BYTES - at - sizeof(suffix)) / 4)
		return -EMSGSIZE;
	if (r->op == OP_USSD_START &&
	    (r->size < 3 || (r->data[0] != '*' && r->data[0] != '#') ||
	     r->data[r->size - 1] != '#'))
		return -EINVAL;
	memcpy(command, prefix, at);
	for (i = 0; i < r->size; i++) {
		unsigned char c = r->data[i];

		if ((c < '0' || c > '9') && c != '#' && c != '*')
			return -EINVAL;
		command[at++] = '0';
		command[at++] = '0';
		command[at++] = hex[c >> 4];
		command[at++] = hex[c & 15];
	}
	memcpy(command + at, suffix, sizeof(suffix));
	return 0;
}

static int approve_string(struct session *s, const struct request *r)
{
	struct at_result reply;
	char cmd[224];
	int ret;

	snprintf(cmd, sizeof(cmd), "AT+EAPPROVE=\"%.*s\"", (int)r->size, r->data);
	ret = at_request(s, r->slot, BL_RADIO_SS, cmd, "+EAPPROVE:", QUERY_MS,
			 &reply, NULL, NULL);
	wipe(cmd, sizeof(cmd));
	if (ret)
		return ret;
	if (reply.seen != 1 || reply.last.kind != BL_RADIO_APPROVE ||
	    reply.last.status != 1 || reply.last.detail != 0)
		return -EACCES;
	return 0;
}

int ussd_dispatch(struct session *s, const struct request *r, struct response *out)
{
	struct slot_state *p;
	struct ussd_dialog *u;
	struct at_result ack;
	char cmd[USSD_WIRE_BYTES] = {};
	bool cancel = r->op == OP_USSD_CANCEL;
	uint32_t serial;
	int64_t now = session_now();
	int ret;

	if (!valid_slot(r->slot) || r->flags || r->address[0])
		return -EINVAL;
	p = &s->slots[r->slot - 1];
	u = &p->ussd;
	ussd_expire(s, now);
	if (r->op == OP_USSD_STATUS)
		return describe_dialog(u, r->slot, out);
	if (!s->eea_md1 || !same_card(s, r) || p->sim != BL_SIM_READY || now < 0)
		return -ESTALE;
	if (r->op == OP_USSD_READ) {
		if (r->size || r->arg != u->serial || !u->unread)
			return -ENODATA;
		ret = print_reply(out, "USSD SIM %u [%u] %s\n", r->slot, u->serial, u->text);
		if (!ret) {
			u->unread = false;
			wipe(u->text, sizeof(u->text));
		}
		return ret;
	}
	if (speech_busy(s))
		return -EBUSY;
	if (r->op == OP_USSD_START) {
		if (u->active || u->unread || r->arg)
			return -EBUSY;
	} else if (cancel || r->op == OP_USSD_REPLY) {
		if (!u->active || !r->arg || r->arg != u->serial)
			return -ESTALE;
		if (!cancel && (u->waiting || u->unread || u->status != 1))
			return -EBUSY;
	} else {
		return -EINVAL;
	}
	if (cancel) {
		if (r->size)
			return -EINVAL;
		strcpy(cmd, "AT+ECUSD=2,2");
	} else {
		ret = encode_request(r, cmd);
		if (!ret && r->op == OP_USSD_START)
			ret = at_simple(s, r->slot, BL_RADIO_SS, "AT+CUSD=1");
		if (!ret)
			ret = approve_string(s, r);
		if (ret)
			goto done;
	}
	now = session_now();
	ussd_expire(s, now);
	if (!same_card(s, r) || now < 0 || !client_connected(s) ||
	    (r->op != OP_USSD_START && (!u->active || u->serial != r->arg))) {
		ret = -ESTALE;
		goto done;
	}
	serial = u->serial;
	s->ussd_reply = r->op == OP_USSD_REPLY;
	s->ussd_expect = serial;
	ret = at_request(s, r->slot, BL_RADIO_SS, cmd, NULL, RADIO_MS, &ack, NULL, NULL);
	s->ussd_expect = 0;
	s->ussd_reply = false;
	if (!same_card(s, r))
		ret = -ESTALE;
	else if (ret) {
		if (ack.sent && !ack.complete)
			print_reply(out, "ussd_request=unknown do_not_repeat=1\n");
		if (ack.sent && !cancel)
			invalidate(u, ret);
	} else if (cancel && serial == u->serial) {
		invalidate(u, 0);
		u->status = 2;
	}
	if (!ret)
		ret = describe_dialog(u, r->slot, out);
done:
	wipe(cmd, sizeof(cmd));
	return ret;
}
