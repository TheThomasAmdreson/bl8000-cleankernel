// SPDX-License-Identifier: GPL-2.0-only
/* Native counterpart to the BL8000 DSDS handlers. No generic modem
 * console. Each radio, call and SIM change comes from one local request. */
#include "session.h"
#include "data.h"
#include "messages.h"
#include "handset.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static const char *sim_name(enum bl_radio_sim_state state)
{
	switch (state) {
	case BL_SIM_READY: return "ready";
	case BL_SIM_ABSENT: return "absent";
	case BL_SIM_PIN: return "pin-required";
	case BL_SIM_PUK: return "puk-required";
	case BL_SIM_UNAVAILABLE: return "unavailable";
	default: return "unknown";
	}
}

static int query(struct session *s, unsigned int slot, int role,
		 const char *cmd, const char *prefix, enum bl_radio_kind kind,
		 struct bl_radio_reply *out)
{
	struct at_result r = { 0 };
	int ret = at_request(s, slot, role, cmd, prefix, QUERY_MS, &r, NULL, NULL);

	if (ret)
		return ret;
	if (r.seen != 1 || r.last.kind != kind)
		return -ENODATA;
	*out = r.last;
	return 0;
}

static bool optional(int ret)
{
	return ret == -EREMOTEIO || ret == -EOPNOTSUPP || ret == -ENODATA ||
		ret == -ECONNREFUSED || ret == -EPROTO;
}

static int feature_line(void *ptr, const char *text, size_t n)
{
	struct slot_state *features = ptr;
	struct bl_radio_reply r;
	int ret = bl_radio_parse(text, n, true, &r);

	if (ret)
		return ret;
	if (r.feature == BL_FEATURE_REG_REPORT_MODE)
		features->reg_report = r.version;
	else if (r.feature == BL_FEATURE_5G_SUPPORTED)
		features->nr_support = r.version;
	else if (r.feature == BL_FEATURE_MD_EDALLOW)
		features->md_edallow = r.version;
	return 0;
}

static int features(struct session *s, unsigned int slot)
{
	struct slot_state set = { .reg_report = -1, .nr_support = -1, .md_edallow = -1 };
	int ret;

	s->slots[slot - 1].reg_report = -1;
	s->slots[slot - 1].nr_support = -1;
	s->slots[slot - 1].md_edallow = -1;
	ret = at_request(s, slot, BL_RADIO_NETWORK, "AT+EMDVER?", "+EMDVER:",
			 QUERY_MS, NULL, feature_line, &set);

	if (!ret) {
		s->slots[slot - 1].reg_report = set.reg_report;
		s->slots[slot - 1].nr_support = set.nr_support;
		s->slots[slot - 1].md_edallow = set.md_edallow;
	}
	return ret;
}

int sim_status(struct session *s, unsigned int slot)
{
	struct slot_state *p;
	struct at_result r;
	int ret;

	if (!valid_slot(slot))
		return -EINVAL;
	p = &s->slots[slot - 1];
	p->sim = BL_SIM_UNKNOWN;
	ret = at_request(s, slot, BL_RADIO_SIM_STATUS, "AT+CPIN?", "+CPIN:",
			 QUERY_MS, &r, NULL, NULL);
	if (!ret && r.seen == 1 && r.last.kind == BL_RADIO_CPIN) {
		p->sim = r.last.sim;
		return 0;
	}
	if (ret == -EREMOTEIO && !s->failed && !r.parse_error && !r.seen &&
	    r.complete && r.final.kind == BL_RADIO_CME) {
		switch (r.final.error) {
		case 10: p->sim = BL_SIM_ABSENT; return 0;
		case 11: p->sim = BL_SIM_PIN; return 0;
		case 12: p->sim = BL_SIM_PUK; return 0;
		case 14: p->sim = BL_SIM_UNAVAILABLE; return -EAGAIN;
		}
	}
	return ret ?: -ENODATA;
}

int require_sim(struct session *s, unsigned int slot)
{
	int ret = sim_status(s, slot);

	if (ret)
		return ret;
	return s->slots[slot - 1].sim == BL_SIM_READY ? 0 : -EACCES;
}

bool same_card(struct session *s, const struct request *r)
{
	return valid_slot(r->slot) && r->primary == s->major &&
		s->subscribed[r->slot - 1] &&
		r->md_session == s->generation &&
		r->service_epoch == s->epoch &&
		r->card_generation == s->slots[r->slot - 1].generation;
}

/* No codes from argv, remote commands, storage or a retry sequence.
 * This is only the normal SIM PIN prompt, never any other lock state. */
static int submit_pin(struct session *s, const struct request *r)
{
	struct slot_state *p = &s->slots[r->slot - 1];
	char command[32];
	unsigned int i;
	int ret;

	if (r->size < 4 || r->size > 8)
		return -EINVAL;
	for (i = 0; i < r->size; i++)
		if (r->data[i] < '0' || r->data[i] > '9')
			return -EINVAL;
	ret = sim_status(s, r->slot);
	if (ret)
		return ret;
	if (!same_card(s, r) || p->sim != BL_SIM_PIN || p->pin_submitted)
		return -EACCES;
	/* +34dde8, +34df54. One manually supplied value for this card. */
	snprintf(command, sizeof(command), "AT+CPIN=\"%.*s\"", (int)r->size, r->data);
	p->pin_submitted = true;
	ret = at_request(s, r->slot, BL_RADIO_COMMON, command, NULL,
			 RADIO_MS, NULL, NULL, NULL);
	wipe(command, sizeof(command));
	if (ret)
		return ret;
	return require_sim(s, r->slot);
}

static int setup_reports(struct session *s, unsigned int slot)
{
	struct slot_state *p = &s->slots[slot - 1];
	unsigned int generation = p->generation;
	static const char *const messages[] = {
		"AT+EREG=3", "AT+EGREG=3,1", "AT+PSBEARER=1", "AT+ECSQ=1",
	};
	unsigned int i;
	int ret;

	if (p->reports)
		return 0;
	ret = at_simple(s, slot, BL_RADIO_POWER, "AT+CMER=1,0,0,2,0");
	if (ret && !optional(ret))
		return ret;
	if (ret)
		p->unsupported++;
	ret = features(s, slot);
	if (ret && !optional(ret))
		return ret;
	if (p->reg_report != 5) {
		ret = at_simple(s, slot, BL_RADIO_NETWORK, "AT+CEREG=3");
		if (ret && !optional(ret))
			return ret;
		if (ret)
			p->unsupported++;
	}
	for (i = 0; i < sizeof(messages) / sizeof(messages[0]); ++i) {
		ret = at_simple(s, slot, BL_RADIO_NETWORK, messages[i]);
		if (i == 1 && ret == -EREMOTEIO)
			ret = at_simple(s, slot, BL_RADIO_NETWORK, "AT+EGREG=3");
		if (ret && !optional(ret))
			return ret;
		if (ret)
			p->unsupported++;
	}
	ret = at_simple(s, slot, BL_RADIO_CALL, "AT+CCWA=1");
	if (ret && !optional(ret))
		return ret;
	if (ret)
		p->unsupported++;
	ret = at_simple(s, slot, BL_RADIO_CALL, "AT+ECPI=4294967295");
	if (ret && !optional(ret))
		return ret;
	if (ret)
		p->unsupported++;
	if (s->failed || generation != p->generation)
		return s->failed ?: -ESTALE;
	p->reports = true;
	return 0;
}

int radio_initialize(struct session *s)
{
	unsigned int i;
	int ret;

	for (i = 1; i <= SLOTS; ++i) {
		struct at_result sub;

		ret = at_simple(s, i, BL_RADIO_POWER, "ATE0Q0V1");
		if (ret)
			return ret;
		ret = at_simple(s, i, BL_RADIO_POWER, "AT+CMEE=1");
		if (ret && !optional(ret))
			return ret;
		ret = at_request(s, i, BL_RADIO_POWER, "AT+ESIMS=1", NULL,
				 QUERY_MS, &sub, NULL, NULL);
		s->subscribed[i - 1] = !s->failed && sub.complete &&
			!sub.parse_error && sub.final.kind == BL_RADIO_OK;
		if (ret && !optional(ret) && ret != -ESTALE)
			return ret;
	}
	/* A missing card is normal. No EFUN, search, call or SMS at attach. */
	for (i = 1; i <= SLOTS; ++i) {
		ret = sim_status(s, i);
		if (ret && !optional(ret) && ret != -EAGAIN && ret != -ESTALE)
			return ret;
	}
	return s->failed;
}

static int read_registration(struct session *s, unsigned int slot)
{
	struct slot_state *p = &s->slots[slot - 1];
	static const struct {
		const char *cmd, *prefix;
		enum bl_radio_kind type;
	} table[] = {
		{ "AT+EREG?", "+EREG:", BL_RADIO_EREG },
		{ "AT+EGREG?", "+EGREG:", BL_RADIO_EGREG },
		{ "AT+CEREG?", "+CEREG:", BL_RADIO_CEREG },
		{ "AT+C5GREG?", "+C5GREG:", BL_RADIO_C5GREG },
		{ "AT+CIREG?", "+CIREG:", BL_RADIO_CIREG },
		{ "AT+EOPS?", "+EOPS:", BL_RADIO_EOPS },
		{ "AT+PSBEARER?", "+PSBEARER:", BL_RADIO_PSBEARER },
	};
	struct bl_radio_reply v;
	unsigned int i;
	int ret, valid = 0;

	p->cs = p->ps = p->eps = p->nr = p->ims = p->access = p->bearer = -1;
	p->bearer_extra = p->signal = -1;
	for (i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
		if (i == 3 && p->nr_support != 1)
			continue;
		ret = query(s, slot, BL_RADIO_RT, table[i].cmd, table[i].prefix,
			    table[i].type, &v);
		if (ret) {
			if (!optional(ret))
				return ret;
			p->unsupported++;
			continue;
		}
		switch (v.kind) {
		case BL_RADIO_EREG: p->cs = v.status; valid++; break;
		case BL_RADIO_EGREG: p->ps = v.status; valid++; break;
		case BL_RADIO_CEREG: p->eps = v.status; valid++; break;
		case BL_RADIO_C5GREG: p->nr = v.status; valid++; break;
		case BL_RADIO_CIREG: p->ims = v.status; break;
		case BL_RADIO_EOPS: p->access = v.act; break;
		case BL_RADIO_PSBEARER:
			p->bearer = v.bearer;
			p->bearer_extra = v.bearer_extra;
			break;
		default: return -EPROTO;
		}
	}
	ret = query(s, slot, BL_RADIO_NETWORK, "AT+ECSQ", "+ECSQ:", BL_RADIO_ECSQ, &v);
	if (!ret && v.signal_count)
		p->signal = v.signal[0];
	else if (ret && !optional(ret))
		return ret;
	return valid ? 0 : -ENODATA;
}

static int read_mode(struct session *s, unsigned int slot)
{
	struct slot_state *p = &s->slots[slot - 1];
	struct bl_radio_reply v;
	int ret;

	p->rat = p->preference = -1;
	ret = query(s, slot, BL_RADIO_RAT, "AT+ERAT?", "+ERAT:", BL_RADIO_ERAT, &v);
	if (ret)
		return ret;
	p->rat = v.mode;
	p->preference = v.preference;
	return 0;
}

static int probe(struct session *s, unsigned int slot)
{
	struct slot_state *p = &s->slots[slot - 1];
	struct bl_radio_reply v;
	int ret;

	ret = sim_status(s, slot);
	if (ret || p->sim != BL_SIM_READY)
		return ret;
	ret = setup_reports(s, slot);
	if (ret)
		return ret;
	ret = query(s, slot, BL_RADIO_POWER, "AT+CFUN?", "+CFUN:", BL_RADIO_CFUN, &v);
	if (!ret)
		p->radio = v.mode;
	else if (!optional(ret))
		return ret;
	ret = read_mode(s, slot);
	if (ret && !optional(ret))
		return ret;
	return read_registration(s, slot);
}

/* A fresh view with no network selection or report-mode commands. E5GOPT
 * is a local preference. It cannot establish an NR radio connection.
 */
static int access_report(struct session *s, unsigned int slot, struct response *out)
{
	struct slot_state *p = &s->slots[slot - 1];
	unsigned int generation = p->generation;
	struct bl_radio_reply v;
	int ret, opt = -1, tech;
	const char *nsa = "unknown";

	ret = require_sim(s, slot);
	if (ret)
		return ret;
	ret = features(s, slot);
	if (ret && !optional(ret))
		return ret;
	ret = read_mode(s, slot);
	if (ret && !optional(ret))
		return ret;
	if (p->nr_support == 1) {
		/* +323e1c..+323e7c and +3186a8..+3186cc. The full
		 * checkNrCapability additionally needs the PS slot and EN-DC.
		 */
		ret = query(s, slot, BL_RADIO_NETWORK, "AT+E5GOPT?", "+E5GOPT:",
			    BL_RADIO_E5GOPT, &v);
		if (!ret) {
			opt = v.mode;
			nsa = (opt & ~2) == 5 ? "set" : "clear";
		} else if (!optional(ret)) {
			return ret;
		}
	}
	ret = read_registration(s, slot);
	if (s->failed || p->generation != generation || p->sim != BL_SIM_READY)
		return s->failed ?: -ESTALE;
	if (ret && ret != -ENODATA)
		return ret;
	tech = bl_radio_data_tech(p->bearer, p->bearer_extra);
	if (print_reply(out,
			"slot=%u erat=%d preference=%d nr_supported=%d e5gopt=%d "
			"nsa_option=%s\ncs=%d ps=%d eps=%d nr=%d ims=%d act=%d "
			"psbearer=%d extra=%d packet_ril=%d packet=%s\n",
			slot, p->rat, p->preference, p->nr_support, opt, nsa,
			p->cs, p->ps, p->eps, p->nr, p->ims, p->access,
			p->bearer, p->bearer_extra, tech, bl_radio_tech_name(tech)))
		return -EOVERFLOW;
	return ret;
}

static int radio_mask(struct session *s, unsigned int wanted, struct response *out)
{
	struct bl_radio_reply v;
	unsigned int slot, mask;
	char command[24];
	int ret;

	ret = bl_radio_efun_mask(s->major, 3, wanted, &mask);
	if (ret || mask > 3)
		return -EINVAL;
	if (wanted) {
		for (slot = 1; slot <= SLOTS; ++slot) {
			if (!(wanted & (1U << (slot - 1))))
				continue;
			ret = require_sim(s, slot);
			if (ret)
				return ret;
		}
		ret = query(s, s->major, BL_RADIO_POWER, "AT+ESADM?", "+ESADM:",
			    BL_RADIO_ESADM, &v);
		if (ret && !optional(ret))
			return ret;
		if (ret || v.mode != 3) {
			ret = at_simple(s, s->major, BL_RADIO_POWER, "AT+ESADM=3");
			if (ret)
				return ret;
		}
		for (slot = 1; slot <= SLOTS; ++slot) {
			if (!(wanted & (1U << (slot - 1))))
				continue;
			ret = setup_reports(s, slot);
			if (ret)
				return ret;
		}
	}
	snprintf(command, sizeof(command), "AT+EFUN=%u", mask);
	ret = at_request(s, s->major, BL_RADIO_POWER, command, NULL, RADIO_MS,
			 NULL, NULL, NULL);
	if (ret)
		return ret;
	for (slot = 1; slot <= SLOTS; ++slot) {
		struct slot_state *p = &s->slots[slot - 1];

		p->cs = p->ps = p->eps = p->nr = p->ims = -1;
		p->access = p->bearer = p->bearer_extra = p->signal = p->radio = -1;
	}
	ret = query(s, s->major, BL_RADIO_POWER, "AT+EFUN?", "+EFUN:", BL_RADIO_EFUN, &v);
	if (ret || v.mode != (int)mask) {
		print_reply(out, "power_command=accepted power_readback=unconfirmed\n");
		return ret ?: -EIO;
	}
	return print_reply(out, "power_readback=confirmed enabled_slots=%u\n", wanted);
}

static int check_mode(struct session *s, unsigned int slot, unsigned int index,
		      struct bl_radio_rat *rat)
{
	struct slot_state *p = &s->slots[slot - 1];

	/* RIL may collapse different Android values onto a single ERAT.
	 * The secondary protocol does not advertise CDMA2000. */
	/* TD-SCDMA-only combinations cannot be represented by mask 0x7d.
	 * Preserve the stock index 33 as an alias only if the MD offers 30. */
	if ((index >= 13 && index <= 22) || (index >= 28 && index <= 32))
		return -EOPNOTSUPP;
	if (slot != s->major && (index == 4 || index == 5 || index == 6 ||
	    index == 7 || index == 8 || index == 10 || index == 21 ||
	    index == 22 || index == 25 || index == 27 || index == 33))
		return -EOPNOTSUPP;
	if (bl_radio_erat(index, true, rat))
		return -EOPNOTSUPP;
	return bl_radio_erat_supported(rat, p->modes, p->nr_support == 1);
}

static int require_idle_calls(struct session *s, unsigned int target);

static int modes(struct session *s, const struct request *r, struct response *out)
{
	struct slot_state *p = &s->slots[r->slot - 1];
	struct bl_radio_reply v;
	struct bl_radio_rat rat;
	unsigned int i;
	int ret;

	ret = require_sim(s, r->slot);
	if (ret)
		return ret;
	ret = features(s, r->slot);
	if (ret && !optional(ret))
		return ret;
	p->modes = 0;
	ret = query(s, r->slot, BL_RADIO_RAT, "AT+ERAT=?", "+ERAT:", BL_RADIO_ERAT_CAPS, &v);
	if (ret)
		return ret;
	p->modes = v.erat_modes;
	ret = read_mode(s, r->slot);
	if (ret)
		return ret;
	ret = print_reply(out, "slot=%u current_erat=%d preference=%d nr_supported=%d\n",
			  r->slot, p->rat, p->preference, p->nr_support);
	if (ret)
		return ret;
	if (r->op == OP_MODES) {
		for (i = 0; i <= 33; ++i) {
			if (check_mode(s, r->slot, i, &rat))
				continue;
			ret = print_reply(out, "android=%u erat=%d preference=%d\n",
					  i, rat.mode, rat.preference);
			if (ret)
				return ret;
		}
		return 0;
	} else {
		char command[40];

		ret = check_mode(s, r->slot, r->arg, &rat);
		if (ret)
			return ret;
		if (p->rat != rat.mode || p->preference != rat.preference) {
			ret = require_idle_calls(s, r->slot);
			if (ret)
				return ret;
			snprintf(command, sizeof(command), "AT+ERAT=%d,%d", rat.mode,
				 rat.preference);
			ret = at_request(s, r->slot, BL_RADIO_RAT, command, NULL,
					 RADIO_MS, NULL, NULL, NULL);
			if (ret)
				return ret;
		}
		ret = read_mode(s, r->slot);
		if (ret || p->rat != rat.mode || p->preference != rat.preference) {
			print_reply(out, "rat_readback=unconfirmed\n");
			return ret ?: -EIO;
		}
		return print_reply(out, "rat_readback=confirmed erat=%d preference=%d\n",
				   p->rat, p->preference);
	}
}

struct calls {
	unsigned int count;
	struct bl_radio_reply items[MAX_CALLS];
};

static int collect_call(void *ctx, const char *line, size_t n)
{
	struct calls *c = ctx;
	struct bl_radio_reply r;
	unsigned int i;
	int ret = bl_radio_parse(line, n, true, &r);

	if (ret)
		return ret;
	if (c->count >= MAX_CALLS)
		return -EOVERFLOW;
	if (r.kind != BL_RADIO_CLCC && r.kind != BL_RADIO_CLCCS)
		return -EPROTO;
	for (i = 0; i < c->count; ++i)
		if (c->items[i].call_index == r.call_index)
			return -EPROTO;
	c->items[c->count++] = r;
	return 0;
}

static int read_calls(struct session *s, unsigned int slot, struct calls *c)
{
	struct at_result a;
	int ret;

	memset(c, 0, sizeof(*c));
	ret = at_request(s, slot, BL_RADIO_CALL, "AT+CLCCS", "+CLCCS:",
			 QUERY_MS, &a, collect_call, c);
	if (ret == -EREMOTEIO && a.complete) {
		memset(c, 0, sizeof(*c));
		ret = at_request(s, slot, BL_RADIO_CALL, "AT+CLCC", "+CLCC:",
				 QUERY_MS, &a, collect_call, c);
	}
	if (ret)
		memset(c, 0, sizeof(*c));
	return ret;
}

/* A call can exist before the local speech client starts. Check the
 * other protocol first, then recheck the target. Queued RING and ECPI
 * invalidate the decision inside the CMUX sender, including after EAGAIN.
 */
static int require_idle_calls(struct session *s, unsigned int target)
{
	struct calls c;
	unsigned int i, other = 3 - target;
	int ret;

	for (i = 0; i < SLOTS; ++i) {
		s->guard[i] = s->slots[i].generation;
		s->network_changes[i] = s->slots[i].changes;
		s->network_rings[i] = s->slots[i].incoming;
	}
	s->changing_network = true;
	if (s->slots[other - 1].sim != BL_SIM_ABSENT &&
	    s->slots[other - 1].radio != 0) {
		ret = read_calls(s, other, &c);
		if (ret || c.count)
			return ret ?: -EBUSY;
	}
	ret = read_calls(s, target, &c);
	if (ret || c.count)
		return ret ?: -EBUSY;
	return 0;
}

/* One shared MD1 speech path, not one path per physical slot. Require a
 * single unambiguous circuit-switched call on both fresh call lists. */
int active_voice_call(struct session *s, unsigned int slot, unsigned int index)
{
	struct calls c;
	const struct bl_radio_reply *call;
	unsigned int other;
	int ret;

	if (!valid_slot(slot) || !index || index > 255)
		return -EINVAL;
	other = 3 - slot;
	if (s->slots[other - 1].sim != BL_SIM_ABSENT && s->slots[other - 1].radio != 0) {
		ret = read_calls(s, other, &c);
		if (ret || c.count)
			return ret ?: -EBUSY;
	}
	ret = read_calls(s, slot, &c);
	if (ret || c.count != 1)
		return ret ?: -ENOTCONN;
	call = &c.items[0];
	if (!call->cs_voice || call->ims_class || call->multiparty ||
	    call->call_index != (int)index || call->call_state != BL_CALL_ACTIVE)
		return -ENOTCONN;
	/* An undifferentiated legacy CLCC voice call on an IMS registered
	 * slot cannot establish that this is the ordinary CS audio path. */
	if (call->kind == BL_RADIO_CLCC && (s->slots[slot - 1].ims == 1 ||
					   s->slots[slot - 1].ims == 5))
		return -EOPNOTSUPP;
	return 0;
}

static int call_control(struct session *s, const struct request *r,
			struct response *out)
{
	static const char *const states[] = {
		"active", "held", "dialing", "alerting", "incoming", "waiting",
	};
	struct calls c;
	struct at_result a;
	char command[48];
	int role = BL_RADIO_CALL;
	int ret;
	unsigned int i, incoming = 0;
	bool found = false;

	if (r->op == OP_DIAL) {
		if (!valid_number(r->address, sizeof(r->address)))
			return -EINVAL;
		ret = require_sim(s, r->slot);
		if (ret)
			return ret;
	}
	s->call_slot = r->slot;
	s->call_changes = s->slots[r->slot - 1].changes;
	s->call_rings = s->slots[r->slot - 1].incoming;
	ret = read_calls(s, r->slot, &c);
	if (ret)
		return ret;
	if (r->op == OP_CALLS) {
		ret = print_reply(out, "slot=%u calls=%u\n", r->slot, c.count);
		if (ret)
			return ret;
	}
	for (i = 0; i < c.count; ++i) {
		const struct bl_radio_reply *v = &c.items[i];

		if (v->cs_voice && v->direction == 1 && !v->multiparty &&
		    (v->call_state == BL_CALL_INCOMING ||
				    v->call_state == BL_CALL_WAITING))
			incoming++;
		if (v->cs_voice && !v->multiparty && v->call_index == (int)r->arg)
			found = true;
		if (r->op == OP_CALLS) {
			ret = print_reply(out, "index=%d state=%s kind=%s direction=%d group=%d\n",
					  v->call_index, states[v->call_state],
					  v->cs_voice ? "voice" : v->ims_class ? "ims" : "other",
					  v->direction, v->multiparty);
			if (ret)
				return ret;
		}
	}
	switch (r->op) {
	case OP_CALLS:
		return 0;
	case OP_DIAL:
		/* Normal single call only, no supplementary codes or automatic
		 * redial. An OK means the request was accepted, not answered. */
		if (c.count)
			return -EBUSY;
		if (!same_card(s, r))
			return -ESTALE;
		snprintf(command, sizeof(command), "ATD%s;", r->address);
		break;
	case OP_ANSWER:
	case OP_REJECT:
		if (incoming != 1 || c.count != 1)
			return -ENOTCONN;
		strcpy(command, r->op == OP_ANSWER ? "ATA" : "ATH");
		break;
	case OP_HANGUP:
		if (!found || r->arg > 255)
			return -ENOENT;
		/* +3070e0 branches on the actual voice RAT. Never substitute
		 * a group CDMA operation for indexed release. */
		{
			struct bl_radio_reply reg;

			ret = query(s, r->slot, BL_RADIO_RT, "AT+CREG?", "+CREG:",
				    BL_RADIO_CREG, &reg);
			if ((ret && optional(ret)) || (!ret && reg.act < 0))
				ret = query(s, r->slot, BL_RADIO_RT, "AT+EREG?", "+EREG:",
					    BL_RADIO_EREG, &reg);
			if (ret || (reg.status != 1 && reg.status != 5) ||
			    reg.act < 0 || reg.act > 7)
				return ret ?: -EOPNOTSUPP;
		}
		role = BL_RADIO_CALL_CONTROL;
		/* Failed audio teardown must never veto a requested hangup. */
		if (speech_busy(s))
			(void)speech_quiet(s);
		snprintf(command, sizeof(command), "AT+CHLD=1%u", r->arg);
		break;
	default:
		return -EINVAL;
	}
	ret = at_request(s, r->slot, role, command, NULL, RADIO_MS, &a, NULL, NULL);
	wipe(command, sizeof(command));
	if (ret) {
		if (a.sent && !a.complete)
			print_reply(out, "call_result=unknown do_not_repeat=1\n");
		return ret;
	}
	return print_reply(out, "slot=%u call_command=accepted\n", r->slot);
}

static int status(struct session *s, unsigned int which, struct response *out)
{
	unsigned int i;
	int ret;

	ret = print_reply(out, "radio=attached primary=%u session=%lu malformed=%u stray=%u "
			  "ccif_only=%u\n", s->major, s->generation, s->malformed,
			  s->stray, s->ccif_only ? 1U : 0U);
	if (ret)
		return ret;
	for (i = 1; i <= SLOTS; ++i) {
		const struct slot_state *p = &s->slots[i - 1];

		if (which && i != which)
			continue;
		ret = print_reply(out,
			"slot=%u card=%s generation=%u cfun=%d cs=%d ps=%d eps=%d "
			"nr=%d ims=%d act=%d psbearer=%d signal0=%d erat=%d pref=%d "
			"nr_supported=%d rings=%u call_events=%u skipped_queries=%u sim_events=%d\n",
			i, sim_name(p->sim), p->generation, p->radio, p->cs,
			p->ps, p->eps, p->nr, p->ims, p->access, p->bearer, p->signal,
			p->rat, p->preference, p->nr_support, p->incoming,
			p->changes, p->unsupported, s->subscribed[i - 1]);
		if (ret)
			return ret;
	}
	return 0;
}

int radio_dispatch(struct session *s, const struct request *r, struct response *out)
{
	unsigned int i;
	int ret = 0, rc;

	if (r->magic != IPC_MAGIC || !r->op || r->op >= OP_LAST ||
	    r->slot > SLOTS || r->size > sizeof(r->data))
		return -EINVAL;
	s->cme = s->cms = -1;
	for (i = 0; i < SLOTS; i++)
		s->guard[i] = (r->op == OP_ENABLE || r->slot == i + 1) ?
			      s->slots[i].generation : 0;
	if (r->op >= OP_VOICE_STATUS && r->op <= OP_VOICE_QUIET)
		return speech_dispatch(s, r, out);
	if (speech_busy(s) &&
	    (r->op == OP_ENABLE || r->op == OP_DISABLE || r->op == OP_SET_MODE ||
	     r->op == OP_AUTO || r->op == OP_PROBE || r->op == OP_ACCESS ||
	     r->op == OP_PIN ||
	     r->op == OP_DIAL || r->op == OP_ANSWER))
		return -EBUSY;
	if (r->op >= OP_SMS_STATUS && r->op <= OP_SMS_FORGET)
		return valid_slot(r->slot) ? sms_dispatch(s, r, out) : -EINVAL;
	if ((r->op == OP_STOP || r->op == OP_DISABLE ||
	     r->op == OP_ENABLE) && sms_busy(s))
		return -EBUSY;
	if (r->op >= OP_DATA_STATUS && r->op <= OP_DATA_DISALLOW) {
		if (r->op != OP_DATA_STATUS && !valid_slot(r->slot))
			return -EINVAL;
		/* Before features(), EDALLOW, APN, network and DNS changes. */
		if (s->ccif_only) {
			rc = print_reply(out, "data=unavailable reason=ccif-only\n");
			return rc ?: (r->op == OP_DATA_STATUS ? 0 : -EOPNOTSUPP);
		}
		if (r->op == OP_DATA_ALLOW) {
			rc = features(s, r->slot);
			if (rc && !optional(rc))
				return rc;
		}
		return data_dispatch(s, r, out);
	}
	if ((r->op == OP_ENABLE || r->op == OP_DISABLE || r->op == OP_SET_MODE ||
	     r->op == OP_AUTO || r->op == OP_STOP) && data_busy(s))
		return -EBUSY;
	switch (r->op) {
	case OP_STATUS:
		return status(s, r->slot, out);
	case OP_PROBE:
		for (i = 1; !s->failed && i <= SLOTS; ++i) {
			if (r->slot && i != r->slot)
				continue;
			rc = probe(s, i);
			if (!ret)
				ret = rc;
		}
		rc = status(s, r->slot, out);
		return ret ?: rc;
	case OP_ENABLE:
		return r->arg >= 1 && r->arg <= 3 ?
		       radio_mask(s, r->arg, out) : -EINVAL;
	case OP_DISABLE:
		return radio_mask(s, 0, out);
	case OP_STOP:
		s->exiting = true;
		return 0;
	}
	if (!valid_slot(r->slot))
		return -EINVAL;
	switch (r->op) {
	case OP_GUARD:
		if (!s->subscribed[r->slot - 1])
			return -EOPNOTSUPP;
		ret = sim_status(s, r->slot);
		if (ret)
			return ret;
		if (s->slots[r->slot - 1].sim != (r->arg ? BL_SIM_PIN : BL_SIM_READY) ||
		    (r->arg && s->slots[r->slot - 1].pin_submitted))
			return -EACCES;
		out->md_session = s->generation;
		out->service_epoch = s->epoch;
		out->card_generation = s->slots[r->slot - 1].generation;
		out->primary = s->major;
		return 0;
	case OP_PIN:
		ret = submit_pin(s, r);
		rc = status(s, r->slot, out);
		return ret ?: rc;
	case OP_AUTO:
		ret = require_sim(s, r->slot);
		if (!ret)
			ret = require_idle_calls(s, r->slot);
		if (!ret)
			ret = at_request(s, r->slot, BL_RADIO_NETWORK, "AT+EOPS=0",
					 NULL, 180000, NULL, NULL, NULL);
		if (!ret)
			ret = print_reply(out, "automatic_selection=accepted\n");
		return ret;
	case OP_MODES:
	case OP_SET_MODE:
		return modes(s, r, out);
	case OP_ACCESS:
		return (r->size || r->arg) ? -EINVAL : access_report(s, r->slot, out);
	case OP_CALLS:
	case OP_DIAL:
	case OP_ANSWER:
	case OP_REJECT:
	case OP_HANGUP:
		return call_control(s, r, out);
	default:
		return -EINVAL;
	}
}
