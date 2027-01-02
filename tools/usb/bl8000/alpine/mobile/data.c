// SPDX-License-Identifier: GPL-2.0-only
/* Native BL8000 ordinary packet service. One explicit APN transaction
 * may acquire more than one dedicated address context. This is the sole
 * component allowed to match an ordinary context to a local route. */
#include "data.h"
#include "bl_pdn.h"
#include "bl_link.h"
#include "resolver.h"
#include "../wlan/wlan.h"
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_LEGS 8U
#define MAX_EIF 24U
#define MAX_ROWS 64U
#define EVIDENCE_MS 30000

struct leg {
	struct bl_pdn_context ctx;
	struct bl_link link;
	unsigned int epdn_addresses;
	bool owned, configured, deactivation_sent;
	bool lost, down, down_pending, ack_up, ack_down, disputed;
	int error;
};

struct event {
	struct bl_eif_event value;
	int64_t expires;
};

struct mobile_data {
	unsigned int slot, card, count;
	struct leg leg[MAX_LEGS];
	struct leg shared;
	int eif_mtu;
	struct event events[MAX_EIF];
	struct resolver dns;
	struct leg *release_target, *confirm_target;
	enum bl_eif_kind confirm_kind;
	int revoked[MAX_ROWS], down_error;
	unsigned int revoked_count;
	bool active, activating, closing, changing, uncertain;
	bool recheck;
	int error, cleanup;
	unsigned int ignored;
	int64_t recheck_at;
};

struct lines {
	enum bl_pdn_op op;
	int aid;
	struct bl_pdn_reply row[MAX_ROWS];
	unsigned int count;
};

static int collect(void *ctx, const char *line, size_t size)
{
	struct lines *list = ctx;
	struct bl_pdn_reply r;
	int ret;

	ret = bl_pdn_parse(list->op, line, size, &r);
	if (ret == -EOPNOTSUPP && list->op == BL_PDN_LIMITS)
		return -ENOMSG; /* e.g. a PPP entry in addition to IP */
	if (ret)
		return ret;
	if (list->op == BL_PDN_DEACTIVATE && r.aid != list->aid)
		return -ENOMSG;
	if (list->count >= MAX_ROWS)
		return -EOVERFLOW;
	list->row[list->count++] = r;
	return 0;
}

static const char *prefix(enum bl_pdn_op op)
{
	switch (op) {
	case BL_PDN_LIMITS: return "+CGDCONT:";
	case BL_PDN_LIST: return "+CGACT:";
	case BL_PDN_ACTIVATE:
	case BL_PDN_DEACTIVATE: return "+CGEV:";
	case BL_PDN_IFST:
	case BL_PDN_ADDR:
	case BL_PDN_MTU: return "+EPDN:";
	case BL_PDN_BEARER: return "+CGCONTRDP:";
	default: return NULL;
	}
}

static int transaction(struct session *s, unsigned int slot, enum bl_pdn_op op,
		       int aid, const char *apn, struct lines *batch, bool *ambiguous)
{
	char cmd[BL_PDN_COMMAND_MAX];
	struct at_result a;
	const char *tag = prefix(op);
	unsigned int timeout = op == BL_PDN_ACTIVATE || op == BL_PDN_DEACTIVATE ?
		180000 : QUERY_MS;
	int ret;

	if (ambiguous)
		*ambiguous = false;
	if (tag && !batch)
		return -EINVAL;
	if (batch) {
		memset(batch, 0, sizeof(*batch));
		batch->op = op;
		batch->aid = aid;
	}
	ret = bl_pdn_command(cmd, sizeof(cmd), op, aid, apn);
	if (!ret) {
		ret = at_request(s, slot, bl_pdn_role(op), cmd, tag, timeout,
				 &a, tag ? collect : NULL, batch);
		if (ambiguous && a.sent && (!a.complete || (ret && a.final.kind == BL_RADIO_OK)))
			*ambiguous = true;
	}
	wipe(cmd, sizeof(cmd));
	if (ret && batch)
		wipe(batch, sizeof(*batch));
	return ret;
}

static int listed(const struct lines *list, int aid)
{
	unsigned int i;
	int active = -1;

	for (i = 0; i < list->count; i++) {
		const struct bl_pdn_reply *r = &list->row[i];

		if (r->kind != BL_PDN_CGACT || r->aid != aid)
			continue;
		if (active != -1)
			return -EBADMSG;
		active = r->active;
	}
	return active;
}

static bool listed_range(const struct lines *limits, int aid)
{
	unsigned int i;

	for (i = 0; i < limits->count; i++)
		if (aid >= limits->row[i].first_aid && aid <= limits->row[i].last_aid)
			return true;
	return false;
}

static struct leg *by_aid(struct mobile_data *d, int aid)
{
	unsigned int i;

	for (i = 0; i < d->count; i++)
		if (d->leg[i].ctx.aid == aid)
			return &d->leg[i];
	return NULL;
}

/* One default APN owns one local interface, including a split v4/v6
 * result. Never infer common ownership from the numeric suffix alone. */
static struct leg *endpoint(struct mobile_data *d)
{
	return d->count > 1 ? &d->shared : &d->leg[0];
}

static struct leg *by_trans(struct mobile_data *d, int trans)
{
	struct leg *path = endpoint(d);

	/* finish() clears have_ifst, but retains the full ID for a late down. */
	if (!d->count || !path->ctx.candidate || trans < 0 || path->ctx.trans_id != trans)
		return NULL;
	return path;
}

static int sync_path(struct mobile_data *d)
{
	struct leg *path = endpoint(d);
	unsigned int i;
	int ret;

	if (d->count == 1)
		return 0;
	if (d->count != 2)
		return -EOPNOTSUPP;
	for (i = 0; i < d->count; ++i)
		if (!d->leg[i].owned || d->leg[i].lost || d->leg[i].disputed ||
		    d->leg[i].ctx.released)
			return -ESTALE;
	if (path->down || path->lost || path->disputed)
		return -ENOLINK;
	ret = bl_pdn_shared_link(&path->ctx, &d->leg[0].ctx, &d->leg[1].ctx);
	if (ret)
		return ret;
	path->epdn_addresses = d->leg[0].epdn_addresses | d->leg[1].epdn_addresses;
	path->owned = true;
	if (d->eif_mtu) {
		path->ctx.mtu = d->eif_mtu;
		path->ctx.mtu4 = path->ctx.mtu6 = -1;
	}
	return 0;
}

static bool revoked(const struct mobile_data *d, int aid)
{
	unsigned int i;

	for (i = 0; i < d->revoked_count; ++i)
		if (d->revoked[i] == aid)
			return true;
	return false;
}

/* A DEACT can arrive on the URC path before the DATA parser receives
 * the final OK. Do not take ownership of that AID even if it is reused. */
static void revoke_aid(struct mobile_data *d, int aid)
{
	if (aid < 0 || revoked(d, aid))
		return;
	if (d->revoked_count == MAX_ROWS) {
		d->error = -EOVERFLOW;
		d->uncertain = true;
		return;
	}
	d->revoked[d->revoked_count++] = aid;
}

/* Called inside the mux decoder: enqueue values, never write to the modem
 * or perform blocking netlink operations here. */
bool data_event(struct session *s, int dlci, unsigned int slot, const char *text, size_t n)
{
	struct mobile_data *d = s->data;
	struct bl_pdn_reply r;
	struct leg *leg;
	int ret;

	if (!d || !d->slot)
		return false;
	if (dlci == BL_EIF_URC_DLCI) {
		struct bl_eif_event e;
		unsigned int i;

		ret = bl_eif_parse(text, n, &e);
		if (ret) {
			if (ret != -ENOMSG)
				d->ignored++;
			return true;
		}
		leg = by_trans(d, e.trans_id);
		if (!leg && !d->activating) {
			d->ignored++;
			return true;
		}
		if (leg && e.kind == BL_EIF_IFDOWN)
			leg->down_pending = true;
		if (leg && (e.kind == BL_EIF_IFCHG ||
		    (e.kind == BL_EIF_IFUP && (leg->down || leg->lost)))) {
			leg->disputed = true;
			leg->owned = false;
			for (i = 0; i < d->count; ++i) {
				d->leg[i].owned = false;
				d->leg[i].disputed = true;
			}
			d->uncertain = true;
			d->error = -ESTALE;
		}
		for (i = 0; i < MAX_EIF; ++i) {
			if (!d->events[i].expires) {
				d->events[i].value = e;
				d->events[i].expires = session_now() + EVIDENCE_MS;
				return true;
			}
		}
		d->error = -ENOBUFS;
		return true;
	}
	if (slot != d->slot ||
	    (dlci != bl_radio_slot_dlci(slot, s->major, BL_RADIO_URC) &&
	     dlci != bl_radio_slot_dlci(slot, s->major, BL_RADIO_DATA)))
		return false;
	ret = bl_pdn_parse(BL_PDN_URC, text, n, &r);
	if (ret)
		return false;
	leg = by_aid(d, r.aid);
	if (r.kind == BL_PDN_ME_DEACT || r.kind == BL_PDN_NW_DEACT) {
		/* Never transfer the current ownership to a later re-use. */
		revoke_aid(d, r.aid);
		if (leg) {
			leg->lost = true;
			leg->owned = false;
			endpoint(d)->lost = true;
			endpoint(d)->owned = false;
		}
	} else if (r.kind == BL_PDN_RECHECK) {
		d->recheck = true;
	} else if (r.kind == BL_PDN_NW_ACT || r.kind == BL_PDN_ME_ACT) {
		if (leg && (!d->activating || r.kind == BL_PDN_NW_ACT || leg->lost)) {
			leg->disputed = true;
			leg->owned = false;
			endpoint(d)->disputed = true;
			endpoint(d)->owned = false;
			d->error = -ESTALE;
			d->uncertain = true;
		} else if (!leg && (!d->activating || r.kind == BL_PDN_NW_ACT ||
			   !s->pending[bl_radio_slot_dlci(slot, s->major, BL_RADIO_DATA)])) {
			revoke_aid(d, r.aid);
		}
		/* An unsolicited activation is not a reply to our request. */
	}
	return true;
}

static int unlink_local(struct mobile_data *d)
{
	struct bl_eif_link verified = {};
	struct leg *path = endpoint(d);
	int ret = resolver_clear(&d->dns);
	int rc = path->link.cleared ? 0 : bl_link_clear(&path->link, &verified);

	if (!rc)
		path->configured = false;
	d->active = false;
	d->cleanup = ret ?: rc;
	return d->cleanup;
}

static bool bound(const struct session *s, const struct mobile_data *d)
{
	return valid_slot(d->slot) && s->slots[d->slot - 1].generation == d->card &&
		s->subscribed[d->slot - 1] && !s->failed;
}

/* Called after draining input and again for every unsent EAGAIN. */
bool data_can_write(struct session *s, unsigned int slot, int role)
{
	struct mobile_data *d = s->data;
	struct leg *leg;

	if (!d || !d->slot || (role != BL_RADIO_NETAGENT && role != BL_RADIO_DATA))
		return true;
	if (d->slot != slot || !bound(s, d))
		return false;
	if (role == BL_RADIO_DATA) {
		leg = d->release_target;
		return !leg || (leg->owned && !leg->lost && !leg->disputed &&
			!leg->deactivation_sent && !revoked(d, leg->ctx.aid));
	}
	leg = d->confirm_target;
	if (!leg || leg->disputed)
		return false;
	if (d->confirm_kind == BL_EIF_IFDOWN)
		return leg->down && !leg->configured && !d->cleanup;
	return d->confirm_kind == BL_EIF_IFUP && leg->owned && leg->configured &&
		!leg->lost && !leg->down && !leg->down_pending && !d->closing;
}

static int apply_leg(struct leg *leg)
{
	struct bl_eif_link seen = {};
	int ret;

	if (leg->lost || leg->down || leg->ctx.released)
		return -ENOLINK;
	if (!leg->ctx.have_ifst)
		return -EAGAIN;
	ret = bl_link_apply(&leg->link, &leg->ctx, &seen);
	if (!ret && (!seen.up || !seen.verified || seen.net_if != leg->ctx.net_if))
		ret = -EIO;
	if (!ret)
		leg->configured = true;
	return ret;
}

/* An EIF notification can add a link-local address missing from the
 * first EPDN reply. Require the full identifier and family, then enforce
 * equality for every address reported by both independent sources. */
static int complement(struct leg *leg, const struct bl_eif_event *e)
{
	struct bl_pdn_context c = leg->ctx;
	bool changed = false, routable = false;

	if (!c.have_ifst || c.trans_id != e->trans_id ||
	    (c.family & e->family) != e->family)
		return -EXDEV;
	if (e->ip.have_v4) {
		if (c.ip.have_v4 && c.ip.v4.s_addr != e->ip.v4.s_addr)
			return -EADDRNOTAVAIL;
		if (!c.ip.have_v4)
			routable = changed = true;
		c.ip.v4 = e->ip.v4;
		c.ip.have_v4 = true;
	}
	if (e->ip.have_v6) {
		if (c.ip.have_v6 && memcmp(&c.ip.v6, &e->ip.v6, sizeof(c.ip.v6)))
			return -EADDRNOTAVAIL;
		if (!c.ip.have_v6)
			routable = changed = true;
		c.ip.v6 = e->ip.v6;
		c.ip.have_v6 = true;
	}
	if (e->ip.have_ll6) {
		if (c.ip.have_ll6 && memcmp(&c.ip.ll6, &e->ip.ll6, sizeof(c.ip.ll6)))
			return -EADDRNOTAVAIL;
		if (!c.ip.have_ll6)
			changed = true;
		c.ip.ll6 = e->ip.ll6;
		c.ip.have_ll6 = true;
	}
	if (!changed)
		return 0;
	if (leg->link.routes && routable)
		return -ESTALE;
	leg->ctx = c;
	return apply_leg(leg);
}

static int process_event(struct session *s, struct mobile_data *d,
			 struct leg *leg, const struct bl_eif_event *e)
{
	struct bl_eif_link observed = {};
	char cmd[BL_PDN_COMMAND_MAX];
	int ret;

	if (leg->ctx.net_if != e->net_if)
		return -EXDEV;
	switch (e->kind) {
	case BL_EIF_IFUP:
		if (d->closing || leg->lost || leg->down || leg->ctx.released)
			return -ESTALE;
		ret = complement(leg, e);
		if (ret)
			return ret;
		if (!leg->configured)
			return -EAGAIN;
		ret = bl_link_verify(&leg->link, &observed);
		break;
	case BL_EIF_IFDOWN:
		leg->down = true;
		leg->down_pending = false;
		ret = unlink_local(d);
		if (!ret)
			ret = bl_link_clear(&leg->link, &observed);
		break;
	case BL_EIF_MTU:
		if (d->closing || leg->lost || leg->down)
			return -ESTALE;
		d->eif_mtu = e->mtu;
		leg->ctx.mtu = e->mtu;
		leg->ctx.mtu4 = leg->ctx.mtu6 = -1;
		return apply_leg(leg);
	case BL_EIF_IFCHG:
		/* IPUPDATE is distinct from IFST. Drop stale routes on a new
		 * binding instead of acknowledging the old address. */
		return -ESTALE;
	default:
		return -EOPNOTSUPP;
	}
	if (ret)
		return ret;
	ret = bl_eif_ifst(cmd, sizeof(cmd), e, &leg->ctx, &observed);
	if (ret)
		return ret;
	if (!bound(s, d))
		return -ESTALE;
	d->confirm_target = leg;
	d->confirm_kind = e->kind;
	ret = at_request(s, d->slot, BL_RADIO_NETAGENT, cmd, NULL, QUERY_MS,
			 NULL, NULL, NULL);
	d->confirm_target = NULL;
	d->confirm_kind = BL_EIF_NONE;
	if (!ret) {
		if (e->kind == BL_EIF_IFDOWN)
			leg->ack_down = true;
		else
			leg->ack_up = true;
	}
	return ret;
}

/* The independent 44/45 exchange can occur before the DATA command
 * completes. Do not make a DATA response wait on itself. */
static void events(struct session *s, struct mobile_data *d)
{
	unsigned int i;
	bool was_servicing = s->servicing;

	s->servicing = true;
	for (i = 0; i < MAX_EIF && bound(s, d); i++) {
		struct event *entry = &d->events[i];
		struct leg *leg;
		int ret;

		if (!entry->expires)
			continue;
		leg = by_trans(d, entry->value.trans_id);
		if (!leg) {
			if (!d->activating || session_now() >= entry->expires) {
				entry->expires = 0;
				d->ignored++;
			}
			continue;
		}
		ret = session_now() >= entry->expires ? -ETIMEDOUT :
		      process_event(s, d, leg, &entry->value);
		if (ret == -EAGAIN && session_now() < entry->expires)
			continue;
		entry->expires = 0;
		if (!ret && leg->down && !d->closing)
			d->error = -ENOLINK;
		if (ret && entry->value.kind == BL_EIF_IFDOWN)
			d->down_error = ret;
		if (ret && !(ret == -ESTALE && d->closing &&
			     entry->value.kind != BL_EIF_IFDOWN)) {
			leg->error = ret;
			d->error = ret;
			break;
		}
	}
	s->servicing = was_servicing;
}

static int refresh_list(struct session *s, struct mobile_data *d)
{
	struct lines list;
	unsigned int i;
	int ret;

	ret = transaction(s, d->slot, BL_PDN_LIST, -1, NULL, &list, NULL);
	if (ret)
		return ret;
	for (i = 0; i < d->count; i++) {
		struct leg *leg = &d->leg[i];
		int active;

		if (!leg->owned)
			continue;
		active = listed(&list, leg->ctx.aid);
		if (active < -1)
			return active;
		if (active != 1) {
			leg->lost = true;
			leg->owned = false;
			return -ENOLINK;
		}
		leg->ctx.active = true;
	}
	return 0;
}

void data_service(struct session *s)
{
	struct mobile_data *d = s->data;
	unsigned int i;

	if (!d || !d->slot)
		return;
	if (!bound(s, d)) {
		d->error = -ESTALE;
		d->uncertain = true;
	} else {
		events(s, d);
		if (d->recheck && d->active && !d->changing &&
		    session_now() >= d->recheck_at &&
		    !s->pending[bl_radio_slot_dlci(d->slot, s->major, BL_RADIO_DATA)]) {
			bool was_servicing = s->servicing;
			int ret;

			s->servicing = true;
			d->recheck = false;
			d->recheck_at = session_now() + 3000;
			ret = refresh_list(s, d);
			if (ret)
				d->error = ret;
			s->servicing = was_servicing;
		}
	}
	for (i = 0; i < d->count; i++)
		if ((d->leg[i].lost || endpoint(d)->down) && !d->closing && !d->error)
			d->error = -ENOLINK;
	if (d->error && !d->closing && d->active)
		unlink_local(d);
}

static int refine(struct session *s, struct mobile_data *d, struct leg *leg,
		  enum bl_pdn_op op)
{
	struct bl_pdn_context next;
	unsigned int confirmed = leg->epdn_addresses;
	struct lines list;
	unsigned int i, matched = 0;
	int ret;

	if (!bound(s, d) || !leg->owned || leg->lost || endpoint(d)->down)
		return -ESTALE;
	ret = transaction(s, d->slot, op, leg->ctx.aid, NULL, &list, NULL);
	if (ret)
		return ret;
	if (!bound(s, d) || !leg->owned || leg->lost || endpoint(d)->down)
		return -ESTALE;
	if (d->error)
		return d->error;
	/* An independent EIF may have arrived while waiting for OK. */
	next = leg->ctx;
	for (i = 0; i < list.count; ++i) {
		if (list.row[i].aid != leg->ctx.aid)
			continue;
		ret = bl_pdn_merge(&next, &list.row[i]);
		if (ret)
			return ret;
		if (op == BL_PDN_IFST || op == BL_PDN_ADDR) {
			if (list.row[i].ip.have_v4)
				confirmed |= BL_PDN_V4;
			if (list.row[i].ip.have_v6)
				confirmed |= BL_PDN_V6;
		}
		matched++;
	}
	if (!matched)
		return -ENODATA;
	leg->ctx = next;
	leg->epdn_addresses = confirmed;
	return 0;
}

static int provision_path(struct session *s, struct mobile_data *d)
{
	int ret = sync_path(d);

	if (!ret)
		ret = apply_leg(endpoint(d));
	if (ret && ret != -EAGAIN)
		return ret;
	events(s, d);
	return d->error;
}

static int configure_leg(struct session *s, struct mobile_data *d, struct leg *leg)
{
	int ret;

	if (!endpoint(d)->configured ||
	    (leg->epdn_addresses & leg->ctx.family) != (unsigned int)leg->ctx.family) {
		ret = refine(s, d, leg, BL_PDN_ADDR);
		if (ret && ret != -EREMOTEIO && ret != -ENODATA)
			return ret;
		ret = provision_path(s, d);
		if (ret)
			return ret;
	}
	ret = refine(s, d, leg, BL_PDN_BEARER);
	if (ret)
		return ret;
	if (leg->ctx.mtu <= 0) {
		ret = refine(s, d, leg, BL_PDN_MTU);
		if (ret)
			return ret;
	}
	return provision_path(s, d);
}

static int teardown(struct session *s, struct mobile_data *d)
{
	struct lines list;
	unsigned int i;
	int ret = 0, err;
	int64_t limit;

	d->closing = true;
	d->changing = true;
	d->activating = false;
	ret = unlink_local(d);
	for (i = 0; i < d->count; i++) {
		struct leg *leg = &d->leg[i];
		bool ambiguous = false;
		unsigned int j;
		int ack = 0;

		if (!leg->owned || leg->lost)
			continue;
		if (!bound(s, d)) {
			d->uncertain = true;
			ret = ret ?: -ESTALE;
			break;
		}
		/* An old release may have completed. Never issue it twice. */
		if (leg->deactivation_sent) {
			ret = ret ?: -EALREADY;
			continue;
		}
		d->release_target = leg;
		err = transaction(s, d->slot, BL_PDN_DEACTIVATE, leg->ctx.aid,
				  NULL, &list, &ambiguous);
		d->release_target = NULL;
		if (err) {
			if (ambiguous) {
				leg->deactivation_sent = true;
				d->uncertain = true;
			}
			ret = ret ?: err;
			continue;
		}
		leg->deactivation_sent = true;
		for (j = 0; j < list.count; ++j)
			if (list.row[j].kind == BL_PDN_ME_DEACT &&
			    list.row[j].aid == leg->ctx.aid &&
			    !bl_pdn_merge(&leg->ctx, &list.row[j]))
				ack++;
		if (ack != 1 && !leg->lost)
			ret = ret ?: -ENOMSG;
		events(s, d);
	}
	if (bound(s, d) && d->count) {
		err = transaction(s, d->slot, BL_PDN_LIST, -1, NULL, &list, NULL);
		if (err)
			ret = ret ?: err;
		else
			for (i = 0; i < d->count; ++i) {
				struct leg *leg = &d->leg[i];
				int active = listed(&list, leg->ctx.aid);

				if (active == 0 || active == -1)
					leg->owned = false;
				else if (leg->owned)
					ret = ret ?: -EBUSY;
			}
	}
	/* Keep the complete binding briefly for independent late ifdown.
	 * No unsolicited EIF confirmation is sent in its absence. */
	limit = session_now() + 1500;
	while (bound(s, d) && session_now() < limit) {
		bool wait;

		events(s, d);
		wait = endpoint(d)->ack_up && !endpoint(d)->ack_down;
		if (!wait || session_pump(s, 100))
			break;
	}
	for (i = 0; i < MAX_EIF; i++) {
		const struct event *e = &d->events[i];

		if (e->expires && e->value.kind == BL_EIF_IFDOWN &&
		    by_trans(d, e->value.trans_id))
			d->down_error = d->down_error ?: -EINPROGRESS;
	}
	ret = ret ?: d->down_error;
	d->changing = d->closing = false;
	d->cleanup = d->cleanup ?: ret;
	if (!bound(s, d))
		d->uncertain = true;
	if (d->uncertain)
		return ret ?: -ESTALE;
	return ret;
}

static int add_dns(struct mobile_data *d, const struct bl_pdn_context *c)
{
	unsigned int i;
	int ret = 0;

	for (i = 0; !ret && c->ip.have_v4 && i < c->ip.dns4_count; i++)
		ret = resolver_add(&d->dns, AF_INET, &c->ip.dns4[i]);
	for (i = 0; !ret && c->ip.have_v6 && i < c->ip.dns6_count; i++)
		ret = resolver_add(&d->dns, AF_INET6, &c->ip.dns6[i]);
	return ret;
}

static int install_routes(struct session *s, struct mobile_data *d,
			  enum bl_pdn_family wanted)
{
	struct leg *path = endpoint(d);
	struct bl_eif_link observed = {};
	unsigned int i, families = 0;
	int ret, netlock;

	ret = refresh_list(s, d);
	if (!ret)
		ret = sync_path(d);
	if (ret)
		return ret;
	if (path->down || path->lost || path->disputed || !path->configured)
		return -ENOLINK;
	for (i = 0; i < d->count; ++i) {
		const struct leg *leg = &d->leg[i];
		const struct bl_pdn_context *c = &leg->ctx;
		unsigned int got;

		if (!leg->owned || leg->lost || leg->disputed)
			return -ENOLINK;
		ret = bl_pdn_ready(c, BL_PDN_ANY);
		if (ret)
			return ret;
		got = (c->ip.have_v4 ? BL_PDN_V4 : 0) | (c->ip.have_v6 ? BL_PDN_V6 : 0);
		/* An early EIF may prompt IFST. Only the matching EPDN on
		 * the solicited slot can authorize a routable address. */
		if ((leg->epdn_addresses & got) != got)
			return -EADDRNOTAVAIL;
		if (families & got)
			return -EEXIST;
		families |= got;
	}
	if ((families & wanted) != (unsigned int)wanted)
		return -EAFNOSUPPORT;
	if (families != ((path->ctx.ip.have_v4 ? BL_PDN_V4 : 0U) |
			 (path->ctx.ip.have_v6 ? BL_PDN_V6 : 0U)))
		return -EADDRNOTAVAIL;
	ret = bl_pdn_ready(&path->ctx, wanted);
	if (!ret)
		ret = add_dns(d, &path->ctx);
	if (ret)
		return ret;
	if (!bound(s, d) || d->error || path->down_pending)
		return d->error ?: -ESTALE;
	/* Serialize route ownership and the resolver install, never
	 * a radio round trip, DHCP or supplicant wait. */
	netlock = wl_network_lock();
	if (netlock < 0)
		return netlock;
	ret = bl_link_routes(&path->link, &path->ctx);
	if (!ret)
		ret = bl_link_verify(&path->link, &observed);
	if (!ret && (!observed.up || !observed.verified))
		ret = -EIO;
	if (!ret)
		ret = resolver_install(&d->dns);
	close(netlock);
	if (ret)
		return ret;
	events(s, d);
	if (s->failed || d->error || !bound(s, d))
		return s->failed ?: d->error ?: -ESTALE;
	for (i = 0; i < d->count; ++i)
		if (!d->leg[i].owned || d->leg[i].lost || d->leg[i].disputed)
			return -ENOLINK;
	if (!path->configured || !path->link.routes || path->down || path->down_pending)
		return -ENOLINK;
	d->active = true;
	return 0;
}

static int activate(struct session *s, const struct request *r, struct mobile_data *d)
{
	struct lines limits, before, results;
	unsigned int i;
	int ret;
	bool ambiguous;

	if (!same_card(s, r))
		return -ESTALE;
	if (!r->size || r->size > BL_PDN_APN_MAX ||
	    strnlen(r->data, sizeof(r->data)) != r->size || r->arg > BL_PDN_V4V6)
		return -EINVAL;
	d->slot = r->slot;
	d->card = r->card_generation;
	d->changing = true;
	ret = require_sim(s, r->slot);
	if (!ret)
		ret = bl_mux_open(&s->mux, BL_EIF_URC_DLCI);
	if (!ret)
		ret = bl_mux_open(&s->mux, BL_EIF_CMD_DLCI);
	if (!ret)
		ret = transaction(s, d->slot, BL_PDN_LIMITS, -1, NULL, &limits, NULL);
	if (ret || !limits.count)
		return ret ?: -ENODATA;
	ret = transaction(s, d->slot, BL_PDN_EIAREG, -1, NULL, NULL, NULL);
	if (ret && ret != -EREMOTEIO)
		return ret;
	ret = transaction(s, d->slot, BL_PDN_ECCAUSE, -1, NULL, NULL, NULL);
	if (ret && ret != -EREMOTEIO)
		return ret;
	ret = transaction(s, d->slot, BL_PDN_LIST, -1, NULL, &before, NULL);
	if (ret)
		return ret;
	if (!same_card(s, r) || !bound(s, d))
		return -ESTALE;
	d->activating = true;
	ret = transaction(s, d->slot, BL_PDN_ACTIVATE, -1, r->data, &results, &ambiguous);
	if (ret) {
		d->uncertain |= ambiguous;
		return ret;
	}
	if (!bound(s, d) || !results.count || d->uncertain || d->error) {
		d->uncertain = true;
		return -ENODATA;
	}
	for (i = 0; i < results.count; ++i) {
		const struct bl_pdn_reply *p = &results.row[i];
		struct leg *leg;
		int active = listed(&before, p->aid);

		if (p->kind != BL_PDN_ME_ACT || active == 1 || revoked(d, p->aid) ||
		    active < -1 || p->emergency > 0 ||
		    !listed_range(&limits, p->aid) || by_aid(d, p->aid) ||
		    d->count >= MAX_LEGS) {
			d->uncertain = true;
			return -EPROTO;
		}
		leg = &d->leg[d->count];
		ret = bl_pdn_merge(&leg->ctx, p);
		if (ret) {
			d->uncertain = true;
			return ret;
		}
		leg->owned = true;
		d->count++;
	}
	/* Bind each full trans_id before extra queries for any one AID.
	 * An early EIF for the second leg must not wait for bearer/MTU
	 * exchanges for the first. */
	for (i = 0; i < d->count; ++i) {
		ret = refine(s, d, &d->leg[i], BL_PDN_IFST);
		if (ret)
			return ret;
	}
	ret = provision_path(s, d);
	if (ret)
		return ret;
	for (i = 0; i < d->count; ++i) {
		ret = configure_leg(s, d, &d->leg[i]);
		if (ret)
			return ret;
	}
	d->activating = false;
	ret = install_routes(s, d, (enum bl_pdn_family)r->arg);
	d->changing = false;
	return ret;
}

static int describe(struct mobile_data *d, struct response *out)
{
	unsigned int i;
	int ret;

	if (!d)
		return print_reply(out, "data=off\n");
	ret = print_reply(out, "data=%s slot=%u contexts=%u dns=%s error=%d cleanup=%d "
			  "uncertain=%u ignored=%u\n", d->active ? "configured" : "inactive",
			  d->slot, d->count, d->dns.owned ? "operator" :
			  d->dns.existing ? "existing" : "none", d->error, d->cleanup,
			  d->uncertain ? 1U : 0U, d->ignored);
	for (i = 0; !ret && i < d->count; ++i) {
		const struct leg *leg = &d->leg[i], *path = endpoint(d);

		ret = print_reply(out, "context=%u owned=%u net_if=%d up=%u mtu=%d "
				  "v4=%u v6=%u routes=%u ifup_ack=%u ifdown_ack=%u error=%d\n",
				  i, leg->owned ? 1U : 0U, leg->ctx.net_if,
				  path->configured ? 1U : 0U, path->link.mtu,
				  leg->ctx.ip.have_v4 ? 1U : 0U,
				  leg->ctx.ip.have_v6 ? 1U : 0U, path->link.routes &
				  ((leg->ctx.ip.have_v4 ? BL_PDN_V4 : 0U) |
				   (leg->ctx.ip.have_v6 ? BL_PDN_V6 : 0U)),
				  path->ack_up ? 1U : 0U, path->ack_down ? 1U : 0U,
				  leg->error ?: path->error);
	}
	return ret;
}

/* One cached receipt for phone-check. Never query addresses, DNS or
 * the kernel here, even if an APN is currently active. */
int data_cached(struct session *s, struct response *out)
{
	struct mobile_data *d = s->data;
	struct leg *path;

	if (!d)
		return print_reply(out, "cell_data=%s\n", s->ccif_only ? "ccif-only" : "idle");
	path = endpoint(d);
	return print_reply(out, "cell_data=%s slot=%u contexts=%u routes=%u "
		"ifst_up=%u ifst_down=%u resolver=%u error=%d cleanup=%d uncertain=%u\n",
		d->active ? "configured" : "inactive", d->slot, d->count, path->link.routes,
		(unsigned int)path->ack_up, (unsigned int)path->ack_down,
		(unsigned int)(d->dns.owned || d->dns.existing), d->error, d->cleanup,
		(unsigned int)d->uncertain);
}

bool data_busy(struct session *s)
{
	struct mobile_data *d = s->data;
	unsigned int i;

	if (!d)
		return false;
	if (d->active || d->activating || d->cleanup || d->uncertain || d->changing)
		return true;
	for (i = 0; i < d->count; ++i)
		if (d->leg[i].owned || endpoint(d)->configured)
			return true;
	return false;
}

/* On loss of CMUX, a different session may already own the same AID.
 * Local receipts are sufficient to undo our own routes and DNS only. */
int data_finish(struct session *s)
{
	struct mobile_data *d = s->data;
	int ret;

	if (!d)
		return 0;
	ret = unlink_local(d);
	wipe(d, sizeof(*d));
	free(d);
	s->data = NULL;
	return ret;
}

int data_dispatch(struct session *s, const struct request *r, struct response *out)
{
	struct mobile_data *d = s->data;
	int ret, rc;

	if (r->op == OP_DATA_STATUS) {
		if (d && d->active) {
			struct bl_eif_link v = {};

			ret = resolver_verify(&d->dns);
			if (ret) {
				print_reply(out, "data=unverified dns=changed\n");
				return ret;
			}
			ret = bl_link_verify(&endpoint(d)->link, &v);
			if (ret || !v.verified || !v.up) {
				/* A status read must never change the network. */
				print_reply(out, "data=unverified slot=%u context=0\n", d->slot);
				return ret ?: -EIO;
			}
		}
		rc = describe(d, out);
		return rc ?: (d ? d->error : 0);
	}
	if (r->op == OP_DATA_DOWN) {
		if (!d || d->slot != r->slot)
			return -ENOENT;
		ret = teardown(s, d);
		rc = describe(d, out);
		if (!data_busy(s))
			data_finish(s);
		return ret ?: rc;
	}
	if (data_busy(s))
		return -EBUSY;
	if (d) {
		ret = data_finish(s);
		if (ret)
			return ret;
	}
	if (r->op == OP_DATA_ALLOW || r->op == OP_DATA_DISALLOW) {
		bool enable = r->op == OP_DATA_ALLOW;

		if (enable) {
			ret = require_sim(s, r->slot);
			if (ret)
				return ret;
			if (s->slots[r->slot - 1].md_edallow == 1)
				return print_reply(out, "data_permission=managed_by_modem\n");
		}
		ret = transaction(s, r->slot, enable ? BL_PDN_ALLOW : BL_PDN_DISALLOW,
				  -1, NULL, NULL, NULL);
		if (!ret)
			ret = print_reply(out, "slot=%u data_permission=accepted readback=unknown\n",
					  r->slot);
		return ret;
	}
	if (r->op != OP_DATA_UP)
		return -EINVAL;
	d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	s->data = d;
	ret = activate(s, r, d);
	if (ret) {
		d->error = ret;
		if (d->count)
			teardown(s, d);
		else
			d->activating = d->changing = false;
	}
	rc = describe(d, out);
	if (ret && !data_busy(s))
		data_finish(s);
	return ret ?: rc;
}

int data_command(int argc, char **argv)
{
	struct request r = {};
	int ret;

	if (argc == 2 || (argc == 3 && !strcmp(argv[2], "status"))) {
		r.op = OP_DATA_STATUS;
	} else {
		if (argc < 4 || argc > 5 || read_uint(argv[3], 2, &r.slot) || !valid_slot(r.slot))
			return 2;
		if (!strcmp(argv[2], "up")) {
			r.op = OP_DATA_UP;
			if (argc == 5) {
				if (!strcmp(argv[4], "v4"))
					r.arg = BL_PDN_V4;
				else if (!strcmp(argv[4], "v6"))
					r.arg = BL_PDN_V6;
				else if (!strcmp(argv[4], "dual"))
					r.arg = BL_PDN_V4V6;
				else if (strcmp(argv[4], "auto"))
					return 2;
			}
			ret = check_card_before_input(&r, false);
			if (!ret)
				ret = read_line_private(r.data, BL_PDN_APN_MAX + 1, "APN", false);
			if (ret) {
				wipe(&r, sizeof(r));
				return 1;
			}
			r.size = (uint32_t)strlen(r.data);
		} else if (argc == 4 && !strcmp(argv[2], "down"))
			r.op = OP_DATA_DOWN;
		else if (argc == 4 && !strcmp(argv[2], "allow"))
			r.op = OP_DATA_ALLOW;
		else if (argc == 4 && !strcmp(argv[2], "disallow"))
			r.op = OP_DATA_DISALLOW;
		else
			return 2;
	}
	ret = radio_exchange(&r, 600000);
	wipe(&r, sizeof(r));
	if (ret)
		fprintf(stderr, "Packet data request failed (%d)\n", ret);
	return ret ? 1 : 0;
}
