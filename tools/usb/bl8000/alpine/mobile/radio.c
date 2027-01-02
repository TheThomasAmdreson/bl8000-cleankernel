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
	int *target;
	int ret = bl_radio_parse(text, n, true, &r);

	if (ret)
		return ret;
	switch (r.feature) {
	case BL_FEATURE_REG_REPORT_MODE: target = &features->reg_report; break;
	case BL_FEATURE_5G_SUPPORTED: target = &features->nr_support; break;
	case BL_FEATURE_MD_EDALLOW: target = &features->md_edallow; break;
	case BL_FEATURE_POWER_WITHOUT_ESIMS: target = &features->power_without_esims; break;
	default: return -ENOMSG;
	}
	if (*target != -1 && *target != r.version)
		return -EPROTO;
	*target = r.version;
	return 0;
}

static int features(struct session *s, unsigned int slot)
{
	struct slot_state set = {
		.reg_report = -1, .nr_support = -1, .md_edallow = -1, .power_without_esims = -1,
	};
	int ret;

	s->slots[slot - 1].reg_report = -1;
	s->slots[slot - 1].nr_support = -1;
	s->slots[slot - 1].md_edallow = -1;
	s->slots[slot - 1].power_without_esims = -1;
	ret = at_request(s, slot, BL_RADIO_NETWORK, "AT+EMDVER?", "+EMDVER:",
			 QUERY_MS, NULL, feature_line, &set);

	if (!ret) {
		s->slots[slot - 1].reg_report = set.reg_report;
		s->slots[slot - 1].nr_support = set.nr_support;
		s->slots[slot - 1].md_edallow = set.md_edallow;
		s->slots[slot - 1].power_without_esims = set.power_without_esims;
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

/* Set a report format or enable URCs. Unsupported optional reports
 * must not abort discovery of the independent channels on that slot. */
static int network_report(struct session *s, unsigned int slot, const char *cmd)
{
	int ret = at_simple(s, slot, BL_RADIO_NETWORK, cmd);

	if (!optional(ret))
		return ret;
	s->slots[slot - 1].unsupported++;
	return 0;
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
	/* +0x32dac4, +0x32dce0, +0x32dd30. Numeric operator format
	 * before operator URCs, with the stock fallback on command error. */
	ret = network_report(s, slot, "AT+EOPS=3,2");
	if (ret)
		return ret;
	ret = at_simple(s, slot, BL_RADIO_NETWORK, "AT+EOPS=6,1");
	if (ret == -EREMOTEIO)
		ret = network_report(s, slot, "AT+EOPS=3,2");
	if (ret && !optional(ret))
		return ret;
	/* EEA +0x32deec..+0x32df08. ENRSCS additionally requires
	 * isUrcNrSysInfoConfigured, false at libmtkrilutils +0x241f4. */
	if (p->nr_support == 1) {
		ret = network_report(s, slot, "AT+ENRCABAND=1");
		if (ret)
			return ret;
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

/* EEA RmcRadioRequestHandler +313c24, +314384 and +3178c4.
 * Called once before subscriptions and publication of the IPC socket.
 * Ask each power DLCI, not one arbitrary SIM. This reads the existing
 * protocol without changing ESIMMAP, EFUN, boot policy or NV. */
static int bind_primary(struct session *s)
{
	unsigned int count = 0, primary = 0;
	unsigned int generation[SLOTS];

	if (!s->eea_md1)
		return s->discover_primary ? -EOPNOTSUPP : 0;
	if (s->primary_reports || s->sms || s->data || s->speech)
		return -EBUSY;
	for (unsigned int i = 0; i < SLOTS; ++i) {
		if (s->subscribed[i] || s->esims_initialized[i] || s->guard[i])
			return -EBUSY;
		generation[i] = s->slots[i].generation;
	}
	for (unsigned int i = 0; i < SLOTS; ++i) {
		struct at_result ar;
		unsigned int slot = i ? 3 - s->major : s->major;
		int ret = at_request(s, slot, BL_RADIO_POWER, "AT+ES3G?", "+ES3G:",
				     QUERY_MS, &ar, NULL, NULL);

		if (s->failed)
			return s->failed;
		for (unsigned int j = 0; j < SLOTS; ++j)
			if (generation[j] != s->slots[j].generation)
				return -ESTALE;
		/* A caller who explicitly knows the mapping may retain it
		 * if the query itself is unsupported. Never infer a slot from
		 * ERROR, failed parsing, stale input or a missing reply. */
		if (ret == -EREMOTEIO && ar.complete && !ar.seen && !ar.parse_error &&
		    (ar.final.kind == BL_RADIO_ERROR || ar.final.kind == BL_RADIO_CME))
			continue;
		if (ret)
			return ret;
		if (ar.seen != 1 || ar.last.kind != BL_RADIO_ES3G ||
		    !valid_slot(ar.last.mode))
			return -EPROTO;
		if ((count && primary != (unsigned int)ar.last.mode) ||
		    (!s->discover_primary && s->major != (unsigned int)ar.last.mode))
			return -EXDEV;
		primary = ar.last.mode;
		count++;
	}
	if (s->discover_primary) {
		if (count != SLOTS)
			return -ENODATA;
		if (primary != s->major) {
			struct slot_state tmp = s->slots[0];

			s->slots[0] = s->slots[1];
			s->slots[1] = tmp;
			wipe(&tmp, sizeof(tmp));
			s->major = primary;
		}
		s->discover_primary = false;
	}
	s->primary_reports = count;
	return 0;
}

int radio_initialize(struct session *s)
{
	unsigned int i;
	int ret = bind_primary(s);

	if (ret)
		return ret;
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

static void clear_registration(struct slot_state *p)
{
	p->reg_events = (struct reg_events){ 0 };
	memset(p->rf, 0, sizeof(p->rf));
	memset(p->rf_events, 0, sizeof(p->rf_events));
	p->signal_events = 0;
	p->packet_voice = ims_unknown();
	wipe(&p->offer, sizeof(p->offer));
	wipe(&p->ussd, sizeof(p->ussd));
	p->cs = p->ps = p->eps = p->nr = p->ims = p->access = p->bearer = -1;
	p->bearer_extra = p->signal = p->cs_act = p->ps_act = -1;
	p->nr_ca[0] = p->nr_ca[1] = p->nr_ca[2] = -1;
}

/* EEA requestSignalStrength +32e6e8 issues one multiline request.
 * +32e878..+32e88c processes every row. Keep the last row of each
 * group pending until OK. A concurrent URC wins for its group. */
struct rf_query {
	struct rf_sample rows[BL_RF_GROUPS];
	int raw;
	bool seen;
};

static int signal_line(void *opaque, const char *line, size_t len)
{
	struct rf_query *q = opaque;
	struct bl_radio_reply r;
	struct bl_rf rf;
	int group;

	if (bl_radio_parse(line, len, true, &r) || r.kind != BL_RADIO_ECSQ ||
	    !r.signal_count)
		return -ENOMSG;
	group = bl_radio_measure(&r, &rf);
	if (group == -EPROTO || group == -ERANGE)
		return -ENOMSG;
	q->seen = true;
	q->raw = r.signal[0];
	if (group >= 0)
		q->rows[group] = (struct rf_sample) {
			.value = rf, .observed = session_now(), .valid = true,
		};
	return 0;
}

static int read_signals(struct session *s, unsigned int slot)
{
	struct slot_state *p = &s->slots[slot - 1];
	unsigned int events[BL_RF_GROUPS], raw_before = p->signal_events;
	struct rf_query q = { 0 };
	int ret;

	memcpy(events, p->rf_events, sizeof(events));
	for (unsigned int i = 0; i < BL_RF_GROUPS; ++i)
		if (!p->rf[i].event)
			p->rf[i].valid = false;
	ret = at_request(s, slot, BL_RADIO_NETWORK, "AT+ECSQ", "+ECSQ:",
			 QUERY_MS, NULL, signal_line, &q);
	if (ret || !q.seen)
		return ret ?: -ENODATA;
	if (raw_before == p->signal_events)
		p->signal = q.raw;
	if (s->eea_md1)
		for (unsigned int i = 0; i < BL_RF_GROUPS; ++i)
			if (q.rows[i].valid && events[i] == p->rf_events[i])
				p->rf[i] = q.rows[i];
	return 0;
}

static int rf_value(struct response *out, const char *name, int v)
{
	if (v == INT_MAX)
		return print_reply(out, " %s=na", name);
	return print_reply(out, " %s=%d", name, v);
}

static int rf_status(const struct slot_state *p, struct response *out)
{
	static const char *const labels[] = { "gsm", "umts", "lte", "nr", "cdma", "evdo" };
	int64_t now = session_now();

	for (unsigned int i = 0; i < BL_RF_GROUPS; ++i) {
		const struct rf_sample *row = &p->rf[i];
		const struct bl_rf *v = &row->value;
		int64_t age;

		if (!row->valid)
			continue;
		age = row->observed >= 0 && now >= row->observed ? now - row->observed : -1;
		if (print_reply(out, "rf=%s source=%s age_ms=%lld rf_act=%d",
				labels[i], row->event ? "event" : "query",
				(long long)age, v->act))
			return -EOVERFLOW;
		switch (i) {
		case BL_RF_GSM:
		case BL_RF_UMTS:
			if (rf_value(out, i == BL_RF_GSM ? "rssi_dbm" : "rscp_dbm", v->power) ||
			    rf_value(out, "asu", v->strength) ||
			    rf_value(out, i == BL_RF_GSM ? "ber" : "ecno_index", v->quality))
				return -EOVERFLOW;
			break;
		case BL_RF_LTE:
			if (rf_value(out, "rsrp_dbm", v->power) ||
			    rf_value(out, "rsrq_db", v->quality) ||
			    rf_value(out, "rssnr_tenth_db", v->ratio) ||
			    rf_value(out, "strength", v->strength))
				return -EOVERFLOW;
			break;
		case BL_RF_NR:
			if (rf_value(out, "ss_rsrp_dbm", v->power) ||
			    rf_value(out, "ss_rsrq_db", v->quality) ||
			    rf_value(out, "ss_sinr_db", v->ratio) ||
			    rf_value(out, "csi_rsrp_dbm", v->csi_power) ||
			    rf_value(out, "csi_rsrq_db", v->csi_quality) ||
			    rf_value(out, "csi_sinr_db", v->csi_ratio))
				return -EOVERFLOW;
			break;
		default:
			if (rf_value(out, "raw0", v->strength) || rf_value(out, "raw1", v->quality))
				return -EOVERFLOW;
		}
		if (print_reply(out, "\n"))
			return -EOVERFLOW;
	}
	return 0;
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
	struct reg_events before;
	unsigned int i;
	int ret;

	/* EEA +0x34f890, +0x3501f4 read the per-slot event caches.
	 * Preserve same-generation URCs if optional queries are absent.
	 * Do not replay stale query values as newly observed events. */
	if (!p->reg_events.cs)
		p->cs = p->cs_act = -1;
	if (!p->reg_events.ps)
		p->ps = p->ps_act = -1;
	if (!p->reg_events.eps)
		p->eps = -1;
	if (!p->reg_events.nr)
		p->nr = -1;
	if (!p->reg_events.ims) {
		p->ims = -1;
		p->packet_voice.caps_valid = false;
		p->packet_voice.caps = 0;
	}
	p->access = p->bearer = p->bearer_extra = p->signal = -1;
	p->nr_ca[0] = p->nr_ca[1] = p->nr_ca[2] = -1;
	for (i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
		if (table[i].type == BL_RADIO_C5GREG && p->nr_support != 1)
			continue;
		before = p->reg_events;
		ret = query(s, slot, BL_RADIO_RT, table[i].cmd, table[i].prefix,
			    table[i].type, &v);
		if (ret) {
			if (!optional(ret))
				return ret;
			p->unsupported++;
			continue;
		}
		switch (v.kind) {
		case BL_RADIO_EREG:
			if (before.cs == p->reg_events.cs) {
				p->cs = v.status;
				p->cs_act = v.act;
				p->reg_events.cs = 0;
			}
			break;
		case BL_RADIO_EGREG:
			if (before.ps == p->reg_events.ps) {
				p->ps = v.status;
				p->ps_act = v.act;
				p->reg_events.ps = 0;
			}
			break;
		case BL_RADIO_CEREG:
			if (before.eps == p->reg_events.eps) {
				p->eps = v.status;
				p->reg_events.eps = 0;
			}
			break;
		case BL_RADIO_C5GREG:
			if (before.nr == p->reg_events.nr) {
				p->nr = v.status;
				p->reg_events.nr = 0;
			}
			break;
		case BL_RADIO_CIREG:
			if (before.ims == p->reg_events.ims) {
				p->ims = v.status;
				p->packet_voice.caps = v.ims_caps;
				p->packet_voice.caps_valid = v.ims_caps_valid;
				p->packet_voice.reporting = v.mode;
				p->reg_events.ims = 0;
			}
			break;
		case BL_RADIO_EOPS: p->access = v.act; break;
		case BL_RADIO_PSBEARER:
			p->bearer = v.bearer;
			p->bearer_extra = v.bearer_extra;
			break;
		default: return -EPROTO;
		}
	}
	if (p->nr_support == 1) {
		ret = query(s, slot, BL_RADIO_NETWORK, "AT+ENRCABAND?", "+ENRCABAND:",
			    BL_RADIO_ENRCABAND, &v);
		if (!ret && v.mode < 0)
			memcpy(p->nr_ca, v.nr_ca, sizeof(p->nr_ca));
		else if (ret && !optional(ret))
			return ret;
		else if (ret)
			p->unsupported++;
	}
	ret = read_signals(s, slot);
	if (ret && !optional(ret))
		return ret;
	return p->cs >= 0 || p->ps >= 0 || p->eps >= 0 || p->nr >= 0 ? 0 : -ENODATA;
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

/* Live queries plus same-generation URCs, without network selection. E5GOPT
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
	tech = bl_radio_packet_tech(p->ps, p->ps_act, p->bearer, p->bearer_extra);
	if (print_reply(out,
			"slot=%u erat=%d preference=%d nr_supported=%d e5gopt=%d "
			"nsa_option=%s\ncs=%d ps=%d eps=%d nr=%d ims=%d act=%d "
			"psbearer=%d extra=%d packet_ril=%d packet=%s\n",
			slot, p->rat, p->preference, p->nr_support, opt, nsa,
			p->cs, p->ps, p->eps, p->nr, p->ims, p->access,
			p->bearer, p->bearer_extra, tech, bl_radio_tech_name(tech)))
		return -EOVERFLOW;
	/* Raw registration fields stay separate from their derived values.
	 * Preserve the first two output lines for existing status readers. */
	{
		int cs = bl_radio_reg_state(p->cs, true);
		int ps = bl_radio_reg_state(p->ps, false);
		int voice = cs == 1 || cs == 5 ? bl_radio_reg_tech(p->cs_act, true) : 0;

		if (print_reply(out, "cs_reg=%d ps_reg=%d cs_act=%d ps_act=%d "
				"voice_ril=%d voice=%s nr_ca=%d,%d,%d\n",
				cs < 0 ? -1 : cs, ps < 0 ? -1 : ps, p->cs_act, p->ps_act,
				voice, bl_radio_tech_name(voice),
				p->nr_ca[0], p->nr_ca[1], p->nr_ca[2]))
			return -EOVERFLOW;
		if (print_reply(out, "cs_urc=%d ps_urc=%d eps_urc=%d nr_urc=%d\n",
				!!p->reg_events.cs, !!p->reg_events.ps,
				!!p->reg_events.eps, !!p->reg_events.nr))
			return -EOVERFLOW;
	}
	if (s->eea_md1 && rf_status(p, out))
		return -EOVERFLOW;
	return ret;
}

/* EEA +0x3140a4..+0x3140e4. ESIMS=1 subscribes to events. A
 * distinct AT+ESIMS starts SIM handling on versions without the
 * POWER_ON_WITHOUT_ESIMS feature. Defer the latter to explicit enable.
 * Do not retry it on every probe or after receiving its own SIM event. */
static int prepare_slot(struct session *s, unsigned int slot)
{
	struct slot_state *p = &s->slots[slot - 1];
	struct at_result a;
	int ret;

	if (!s->esims_initialized[slot - 1]) {
		ret = features(s, slot);
		if (ret && !optional(ret))
			return ret;
		if (!ret && p->power_without_esims == 0) {
			ret = at_request(s, slot, BL_RADIO_POWER, "AT+ESIMS", NULL,
					 QUERY_MS, &a, NULL, NULL);
			if (a.complete && !a.parse_error && a.final.kind == BL_RADIO_OK)
				s->esims_initialized[slot - 1] = true;
			if (ret)
				return ret;
		} else if (!ret && p->power_without_esims == 1) {
			s->esims_initialized[slot - 1] = true;
		}
	}
	return require_sim(s, slot);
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
			ret = prepare_slot(s, slot);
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
	for (slot = 1; slot <= SLOTS; ++slot) {
		struct slot_state *p = &s->slots[slot - 1];

		clear_registration(p);
		p->radio = -1;
	}
	snprintf(command, sizeof(command), "AT+EFUN=%u", mask);
	ret = at_request(s, s->major, BL_RADIO_POWER, command, NULL, RADIO_MS,
			 NULL, NULL, NULL);
	if (ret)
		return ret;
	ret = query(s, s->major, BL_RADIO_POWER, "AT+EFUN?", "+EFUN:", BL_RADIO_EFUN, &v);
	if (ret || v.mode != (int)mask) {
		print_reply(out, "power_command=accepted power_readback=unconfirmed\n");
		return ret ?: -EIO;
	}
	return print_reply(out, "power_readback=confirmed enabled_slots=%u\n", wanted);
}

/* The only ERAT test reply in this EEA MD (+0x194e524) predates NR.
 * The stock RIL uses +0x15d2cb and +0x32c208, without AT+ERAT=?.
 * Accept the exact legacy list plus live evidence of this slot's NR
 * support. Never enlarge an arbitrary capability list or cache it as
 * an advertised mode. The modem still decides and we verify readback. */
static int nr_legacy_modes(struct session *s, unsigned int slot, bool *allowed)
{
	const struct slot_state *p = &s->slots[slot - 1];
	struct bl_radio_reply opt;
	int ret;

	*allowed = false;
	if (p->modes != UINT64_C(0x5dff) || p->nr_support != 1)
		return 0;
	switch (p->rat) {
	case 15: case 19: case 21: case 22: case 27: case 30:
		*allowed = true;
		return 0;
	}
	ret = query(s, slot, BL_RADIO_NETWORK, "AT+E5GOPT?", "+E5GOPT:",
		    BL_RADIO_E5GOPT, &opt);
	if (ret)
		return optional(ret) ? 0 : ret;
	*allowed = (opt.mode & ~2) == 5;
	return 0;
}

static int check_mode(struct session *s, unsigned int slot, unsigned int index,
		      bool legacy_nr, struct bl_radio_rat *rat)
{
	struct slot_state *p = &s->slots[slot - 1];

	/* EEA +0x15d2cb aliases multiple Android indices to the same
	 * physical mode. Filter the resulting ERAT, never infer TD-SCDMA
	 * support from an alias. N/L/W/G on the secondary excludes C2K. */
	if (bl_radio_erat(index, true, rat))
		return -EOPNOTSUPP;
	if (slot != s->major && (rat->mode == 7 || rat->mode == 10 ||
	    rat->mode == 11 || rat->mode == 14 || rat->mode == 27 || rat->mode == 30))
		return -EOPNOTSUPP;
	if (legacy_nr && rat->includes_nr && p->nr_support == 1)
		return 0;
	return bl_radio_erat_supported(rat, p->modes, p->nr_support == 1);
}

static int require_idle_calls(struct session *s, unsigned int target);

static int modes(struct session *s, const struct request *r, struct response *out)
{
	struct slot_state *p = &s->slots[r->slot - 1];
	struct bl_radio_reply v;
	struct bl_radio_rat rat;
	bool legacy_nr;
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
	ret = nr_legacy_modes(s, r->slot, &legacy_nr);
	if (ret)
		return ret;
	ret = print_reply(out, "slot=%u current_erat=%d preference=%d nr_supported=%d\n",
			  r->slot, p->rat, p->preference, p->nr_support);
	if (ret)
		return ret;
	if (legacy_nr && print_reply(out, "nr_modes=eea_ril_table legacy_erat_list=1\n"))
		return -EOVERFLOW;
	if (r->op == OP_MODES) {
		for (i = 0; i <= 33; ++i) {
			if (check_mode(s, r->slot, i, legacy_nr, &rat))
				continue;
			ret = print_reply(out, "android=%u erat=%d preference=%d\n",
					  i, rat.mode, rat.preference);
			if (ret)
				return ret;
		}
		return 0;
	} else {
		char command[40];

		ret = check_mode(s, r->slot, r->arg, legacy_nr, &rat);
		if (ret)
			return ret;
		if (p->rat != rat.mode || p->preference != rat.preference) {
			ret = require_idle_calls(s, r->slot);
			if (ret)
				return ret;
			snprintf(command, sizeof(command), "AT+ERAT=%d,%d", rat.mode,
				 rat.preference);
			/* A fresh network event may arrive before the final OK.
			 * Drop only the old state, never events inside this command. */
			clear_registration(p);
			p->rat = p->preference = -1;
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

/* EEA +0x32ec94..+0x32ed8c and +0x32f478..+0x32f49c,
 * +0x32f62c..+0x32f66c. This is explicit manual selection. The
 * separate Android semi-automatic branch (EOPS=5) is not a fallback. */
struct operator_check {
	const struct request *request;
	int act;
};

static int check_operator(void *ctx, const char *line, size_t len)
{
	const struct operator_check *check = ctx;
	const struct request *r = check->request;

	return bl_radio_operator_matches(line, len, r->data, r->size, check->act);
}

static int select_operator(struct session *s, const struct request *r, struct response *out)
{
	struct operator_check check = { .request = r, .act = -1 };
	struct slot_state *p = &s->slots[r->slot - 1];
	struct at_result result;
	struct bl_radio_reply current;
	bool manual = r->op == OP_MANUAL;
	char command[48];
	int ret;

	if (manual) {
		if (!bl_radio_plmn_valid(r->data, r->size) || r->flags > 1 ||
		    (!r->flags && r->arg) || r->arg > 11 || !(0x885U & (1U << r->arg)))
			return -EINVAL;
		if (!same_card(s, r))
			return -ESTALE;
		if (r->flags)
			check.act = (int)r->arg;
	} else if (r->size || r->arg || r->flags) {
		return -EINVAL;
	}
	ret = require_sim(s, r->slot);
	if (ret)
		return ret;
	if (check.act == 11) {
		ret = features(s, r->slot);
		if (ret || p->nr_support != 1)
			return ret ?: -EOPNOTSUPP;
	}
	if (manual) {
		ret = at_simple(s, r->slot, BL_RADIO_NETWORK, "AT+EOPS=3,2");
		if (ret)
			return ret;
	}
	ret = require_idle_calls(s, r->slot);
	if (ret || (manual && !same_card(s, r)))
		return ret ?: -ESTALE;
	if (!manual)
		strcpy(command, "AT+EOPS=0");
	else if (check.act < 0)
		snprintf(command, sizeof(command), "AT+COPS=1, 2, \"%.*s\"",
			 (int)r->size, r->data);
	else
		snprintf(command, sizeof(command), "AT+COPS=1, 2, \"%.*s\", %d",
			 (int)r->size, r->data, check.act);
	clear_registration(p);
	ret = at_request(s, r->slot, BL_RADIO_NETWORK, command, NULL, OPERATOR_MS,
			 &result, NULL, NULL);
	wipe(command, sizeof(command));
	if (ret) {
		if (result.sent && (!result.complete || result.final.kind == BL_RADIO_OK))
			print_reply(out, "selection=unknown do_not_repeat=1\n");
		return ret;
	}
	if (manual) {
		ret = at_request(s, r->slot, BL_RADIO_RT, "AT+EOPS?", "+EOPS:",
				 QUERY_MS, &result, check_operator, &check);
		if (!ret && result.seen != 1)
			ret = -ENODATA;
	} else {
		ret = query(s, r->slot, BL_RADIO_RT, "AT+EOPS?", "+EOPS:",
			    BL_RADIO_EOPS, &current);
		if (!ret && current.mode != 0)
			ret = -ENODATA;
	}
	if (ret) {
		print_reply(out, "selection=accepted operator_readback=unconfirmed do_not_repeat=1\n");
		return ret;
	}
	return print_reply(out, "%s_selection=accepted\noperator_readback=confirmed\n",
			   manual ? "manual" : "automatic");
}

struct operator_survey {
	struct response *out;
	unsigned int count;
};

static int emit_operator(void *opaque, const char *code, size_t size, int state, int act)
{
	static const char *const states[] = { "unknown", "available", "current", "forbidden" };
	struct operator_survey *list = opaque;
	const char *rat;
	int ret;

	/* EEA +0x15d210 and +0x15d214. AcT 12 and 13 are labelled
	 * 5G by the survey; do not turn them into manual selection flags. */
	switch (act) {
	case 0: rat = "2G"; break;
	case 2: rat = "3G"; break;
	case 7: rat = "4G"; break;
	case 11: case 12: case 13: rat = "5G"; break;
	default: return -EPROTO;
	}
	if (state < 0 || state > 3 || !bl_radio_plmn_valid(code, size))
		return -EPROTO;
	ret = print_reply(list->out, "plmn=%.*s state=%s act=%d rat=%s\n",
			  (int)size, code, states[state], act, rat);
	if (!ret)
		++list->count;
	return ret;
}

static int survey_line(void *context, const char *line, size_t len)
{
	return bl_radio_operators(line, len, emit_operator, context);
}

/* Local, foreground, explicit operation only. Never run this from
 * initialization, status, probe, an automatic fallback or diagnostics.
 * +0x327734..+0x32774c sends COPS=? once on the NRT channel. Accept
 * both stock layouts without requesting optional location metadata. */
static int scan_operators(struct session *s, const struct request *r, struct response *out)
{
	struct operator_survey list = { .out = out };
	struct at_result response;
	unsigned int i;
	int ret;

	if (r->arg || r->flags || r->size)
		return -EINVAL;
	if (!same_card(s, r))
		return -ESTALE;
	ret = require_sim(s, r->slot);
	if (!ret)
		ret = require_idle_calls(s, r->slot);
	if (ret || !same_card(s, r))
		return ret ?: -ESTALE;
	ret = at_request(s, r->slot, BL_RADIO_NRT, "AT+COPS=?", "+COPS:",
			 OPERATOR_MS, &response, survey_line, &list);
	wipe(s->survey, sizeof(s->survey));
	if (!ret && response.seen != 1)
		ret = -ENODATA;
	if (!ret && (!same_card(s, r) || !client_connected(s)))
		ret = -ESTALE;
	for (i = 0; !ret && i < SLOTS; ++i)
		if (s->network_changes[i] != s->slots[i].changes ||
		    s->network_rings[i] != s->slots[i].incoming ||
		    s->guard[i] != s->slots[i].generation)
			ret = -ESTALE;
	if (!ret)
		ret = print_reply(out, "slot=%u operators=%u\n", r->slot, list.count);
	if (ret) {
		/* Never deliver a partial list on an invalid/missing final
		 * reply or following a card, call or transport change. */
		wipe(out->text, sizeof(out->text));
		out->size = 0;
	}
	return ret;
}

/* One speech route shared by both subscriptions. Pin all call descriptors,
 * without retaining subscriber addresses. A changed membership invalidates
 * the route even when a missed ECPI leaves the event counters unchanged.
 */
static int other_slot_idle(struct session *s, unsigned int slot)
{
	unsigned int other = 3 - slot;
	struct calls c;
	int ret;

	if (s->slots[other - 1].sim == BL_SIM_ABSENT || s->slots[other - 1].radio == 0)
		return 0;
	ret = read_calls(s, other, &c);
	return ret ?: (c.count ? -EBUSY : 0);
}

static bool ordinary_call(struct session *s, unsigned int slot,
			  const struct bl_radio_reply *call)
{
	int ims = s->slots[slot - 1].ims;

	/* EEA +30df80 and +30e2d4 route IMS/WFC to a separate handler.
	 * A legacy, undifferentiated CLCC line cannot establish CS on
	 * an IMS-registered slot.
	 */
	return call->cs_voice && !call->ims_class &&
	       !(call->kind == BL_RADIO_CLCC && (ims == 1 || ims == 5));
}

/* RfxImsCallInfo::updateByCallMode +221308, +155f94. Only mode
 * 20 clears all video and conference bits. Never choose a route from
 * registration alone. The fresh call row, VOPS, media indication and
 * voice capability must still refer to this SIM and this packet owner.
 */
static bool ims_voice(const struct session *s, const struct bl_radio_reply *v)
{
	return s->eea_md1 && !s->ccif_only && v->ims_class && v->call_mode == 20 &&
		!v->multiparty;
}

bool ims_speech_ready(const struct session *s, unsigned int slot)
{
	const struct slot_state *p;
	const struct ims_state *im;

	if (!valid_slot(slot) || !s->eea_md1 || s->ccif_only)
		return false;
	p = &s->slots[slot - 1];
	im = &p->packet_voice;
	return p->sim == BL_SIM_READY && p->ims == 1 && im->caps_valid && (im->caps & 1) &&
		!(im->caps & 0x10) && im->vops == 1 && im->speech == 1 &&
		im->enabled != 0 && im->pending != 0 && !im->error;
}

static int bind_audio(struct session *s, unsigned int slot, unsigned int index,
		      const struct calls *c, struct call_identity *id, bool initial)
{
	unsigned int i, j, active = 0;
	uint16_t observed[MAX_CALLS] = {};
	bool found = false;

	for (i = 0; i < c->count; i++) {
		const struct bl_radio_reply *v = &c->items[i];
		uint16_t member;

		if (id->ims) {
			if (id->group || c->count != 1 || !ims_voice(s, v) ||
			    !ims_speech_ready(s, slot))
				return -EOPNOTSUPP;
		} else if (!ordinary_call(s, slot, v)) {
			return -EOPNOTSUPP;
		}
		if (v->call_state == BL_CALL_ACTIVE) {
			if (!!v->multiparty != id->group)
				return -ENOTCONN;
			active++;
			found |= (unsigned int)v->call_index == index;
		} else if (v->call_state != BL_CALL_HELD) {
			return -EBUSY;
		}
		member = v->call_index | v->call_state << 8 | v->direction << 11 |
			 v->multiparty << 12 | (v->kind == BL_RADIO_CLCCS) << 13;
		for (j = i; j && observed[j - 1] > member; j--)
			observed[j] = observed[j - 1];
		observed[j] = member;
	}
	if (!found || (id->group ? active < 2 : active != 1))
		return -ENOTCONN;
	if (initial)
		memcpy(id->members, observed, sizeof(observed));
	return memcmp(id->members, observed, sizeof(observed)) ? -ESTALE : 0;
}

int active_voice_call(struct session *s, unsigned int slot, unsigned int index,
		      struct call_identity *identity, bool initial)
{
	struct calls c;
	int ret;

	if (!valid_slot(slot) || !index || index > 255 || !identity)
		return -EINVAL;
	ret = other_slot_idle(s, slot);
	if (!ret)
		ret = read_calls(s, slot, &c);
	return ret ?: bind_audio(s, slot, index, &c, identity, initial);
}

static int cs_chld_capable(struct session *s, unsigned int slot)
{
	int ret;
	struct bl_radio_reply reg;

	ret = query(s, slot, BL_RADIO_RT, "AT+CREG?", "+CREG:",
		    BL_RADIO_CREG, &reg);
	if ((ret && optional(ret)) || (!ret && reg.act < 0))
		ret = query(s, slot, BL_RADIO_RT, "AT+EREG?", "+EREG:",
			    BL_RADIO_EREG, &reg);
	if (ret)
		return ret;
	if (reg.kind == BL_RADIO_EREG) {
		/* EEA +0x308bec, +0x309c78..+0x309cac. The
		 * vendor field is encoded differently from CREG.
		 * Only a known non-CDMA voice RAT permits indexed
		 * release here. Do not send a group release. */
		int state = bl_radio_reg_state(reg.status, true);
		int tech = bl_radio_reg_tech(reg.act, true);

		if ((state != 1 && state != 5) ||
		    (tech != 16 && tech != 3 && tech != 14 && tech != 20))
			return -EOPNOTSUPP;
	} else if ((reg.status != 1 && reg.status != 5) ||
		   reg.act < 0 || reg.act > 7) {
		return -EOPNOTSUPP;
	}
	return 0;
}

/* EEA libmtk-ril +309e3c..+30a5e4 and +30bef0. Match the complete
 * call list before using an unindexed CHLD. Never issue a batch as a
 * fallback to an indexed command. The remote service is authoritative.
 */
static int extra_call(struct session *s, const struct request *r, const struct calls *c,
		      char *cmd, size_t size, int *role)
{
	unsigned int i, active = 0, held = 0, waiting = 0, group = 0;
	int primary = -1, secondary = -1, action;
	bool pair = r->op == OP_SWAP || r->op == OP_TAKE || r->op == OP_DISMISS ||
		    r->op == OP_MERGE || r->op == OP_TRANSFER || r->op == OP_REPLACE;

	if (!r->arg || r->arg > 255 || r->flags > 255 || pair != !!r->flags ||
	    r->flags == r->arg || (r->op != OP_TONE && r->size) ||
	    (r->op != OP_SECOND && r->address[0]))
		return -EINVAL;
	for (i = 0; i < c->count; i++) {
		const struct bl_radio_reply *v = &c->items[i];

		if (!ordinary_call(s, r->slot, v) &&
		    !(r->op == OP_TONE && c->count == 1 && ims_voice(s, v)))
			return -EOPNOTSUPP;
		if (v->call_index == (int)r->arg)
			primary = v->call_state;
		if (v->call_index == (int)r->flags)
			secondary = v->call_state;
		if (v->call_state == BL_CALL_ACTIVE)
			active++;
		else if (v->call_state == BL_CALL_HELD)
			held++;
		else if (v->call_state == BL_CALL_WAITING && v->direction == 1)
			waiting++;
		else
			return -EBUSY;
		group += v->multiparty;
	}
	if (primary < 0 || (pair && secondary < 0))
		return -ENOENT;
	if (pair && (c->count != 2 || primary != BL_CALL_ACTIVE || active != 1))
		return -ESTALE;
	if (group && r->op != OP_PRIVATE)
		return -EBUSY;
	*role = BL_RADIO_CALL_CONTROL;
	switch (r->op) {
	case OP_TONE:
		if (r->size != 1 || !r->data[0] || !strchr("0123456789*#", r->data[0]))
			return -EINVAL;
		if (primary != BL_CALL_ACTIVE || active != 1 || waiting)
			return -ENOTCONN;
		*role = BL_RADIO_CALL;
		snprintf(cmd, size, "AT+VTS=%c", r->data[0]);
		return 0;
	case OP_SECOND:
		if (c->count != 1 || primary != BL_CALL_HELD || held != 1)
			return -ENOTCONN;
		if (!valid_number(r->address, sizeof(r->address)))
			return -EINVAL;
		*role = BL_RADIO_CALL;
		snprintf(cmd, size, "ATD%s;", r->address);
		return 0;
	case OP_HOLD:
	case OP_RESUME:
		if (c->count != 1 || primary != (r->op == OP_HOLD ? BL_CALL_ACTIVE : BL_CALL_HELD))
			return -ENOTCONN;
		action = 2;
		break;
	case OP_SWAP:
	case OP_MERGE:
	case OP_TRANSFER:
		if (secondary != BL_CALL_HELD || held != 1)
			return -ENOTCONN;
		action = r->op == OP_SWAP ? 2 : r->op == OP_MERGE ? 3 : 4;
		break;
	case OP_TAKE:
	case OP_DISMISS:
	case OP_REPLACE:
		if (secondary != BL_CALL_WAITING || waiting != 1)
			return -ENOTCONN;
		action = r->op == OP_TAKE ? 2 : r->op == OP_DISMISS ? 0 : 1;
		break;
	case OP_PRIVATE:
		if (group < 2 || group != c->count || group != active)
			return -ENOTCONN;
		snprintf(cmd, size, "AT+CHLD=2%u", r->arg);
		return 0;
	default:
		return -EINVAL;
	}
	snprintf(cmd, size, "AT+CHLD=%d", action);
	return 0;
}

static bool has_offer(const struct slot_state *p)
{
	int64_t now = session_now();

	return p->watching && p->offer.ticket && !p->offer.attempted &&
	       p->sim == BL_SIM_READY && now >= 0 && now < p->offer.expires;
}

/* EEA +30ac1c, +24aaec..+24ab20, +30cad8..+30caf0.
 * EAIC admits or declines a pending indication. ATA is a separate
 * operator request, after a fresh incoming line has actually appeared. */
static int offer_control(struct session *s, const struct request *r, struct response *out)
{
	struct slot_state *p = &s->slots[r->slot - 1];
	struct at_result ack;
	char command[56];
	int ret;

	if (!s->eea_md1 || !same_card(s, r) || p->sim != BL_SIM_READY ||
	    r->flags || r->size || r->address[0])
		return -ESTALE;
	if (r->op == OP_CALL_WATCH) {
		if (r->arg || speech_busy(s) || has_offer(p))
			return -EBUSY;
		if (p->watching)
			return print_reply(out, "slot=%u call_watch=enabled\n", r->slot);
		ret = require_idle_calls(s, r->slot);
		if (!ret)
			ret = at_simple(s, r->slot, BL_RADIO_CALL, "AT+ECPI=4294967295");
		if (ret)
			return ret;
		p->watching = true;
		ret = at_simple(s, r->slot, BL_RADIO_CALL, "AT+EAIC=2");
		if (ret || !same_card(s, r)) {
			p->watching = false;
			wipe(&p->offer, sizeof(p->offer));
			return ret ?: -ESTALE;
		}
		return print_reply(out, "slot=%u call_watch=enabled\n", r->slot);
	}
	if (!has_offer(p) || p->offer.ticket != r->arg || p->changes != r->changes ||
	    p->incoming != r->rings)
		return -ESTALE;
	if (r->op == OP_ADMIT && (speech_busy(s) ||
	    (p->offer.mode == 20 && s->ccif_only)))
		return -EBUSY;
	s->call_slot = r->slot;
	s->call_changes = p->changes;
	s->call_rings = p->incoming;
	snprintf(command, sizeof(command), "AT+EAIC=%u,%d,%d",
		 r->op == OP_ADMIT ? 0U : 1U, p->offer.index, p->offer.sequence);
	s->offer_expect = r->arg;
	ret = at_request(s, r->slot, BL_RADIO_CALL, command, NULL, QUERY_MS, &ack, NULL, NULL);
	s->offer_expect = 0;
	wipe(command, sizeof(command));
	if (ack.sent && p->offer.ticket == r->arg)
		p->offer.attempted = true;
	if (ret && ack.sent && !ack.complete)
		print_reply(out, "call_offer=unknown do_not_repeat=1\n");
	return ret ?: print_reply(out, "slot=%u call_offer=%s\n", r->slot,
				  r->op == OP_ADMIT ? "admitted" : "declined");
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
	bool found = false, packet = false;
	bool extra = r->op >= OP_TONE && r->op <= OP_REPLACE;

	if (has_offer(&s->slots[r->slot - 1]) && r->op != OP_CALLS && r->op != OP_HANGUP)
		return -EAGAIN;
	if (extra) {
		const struct slot_state *p = &s->slots[r->slot - 1];

		if (!same_card(s, r) || r->changes != p->changes || r->rings != p->incoming)
			return -ESTALE;
		if (p->sim != BL_SIM_READY || (speech_busy(s) && r->op != OP_TONE))
			return -EBUSY;
		for (i = 0; i < SLOTS; i++) {
			s->guard[i] = s->slots[i].generation;
			s->network_changes[i] = s->slots[i].changes;
			s->network_rings[i] = s->slots[i].incoming;
		}
		s->changing_network = true;
		ret = other_slot_idle(s, r->slot);
		if (ret)
			return ret;
	}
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
		const struct slot_state *p = &s->slots[r->slot - 1];

		ret = print_reply(out, "slot=%u calls=%u ticket=%u\n", r->slot, c.count,
				  has_offer(p) ? p->offer.ticket : 0);
		if (ret)
			return ret;
	}
	for (i = 0; i < c.count; ++i) {
		const struct bl_radio_reply *v = &c.items[i];

		if ((ordinary_call(s, r->slot, v) || ims_voice(s, v)) &&
		    v->direction == 1 && !v->multiparty &&
		    (v->call_state == BL_CALL_INCOMING ||
				    v->call_state == BL_CALL_WAITING))
			incoming++;
		if (v->call_index == (int)r->arg) {
			packet = ims_voice(s, v);
			found = ordinary_call(s, r->slot, v) || packet;
		}
		if (r->op == OP_CALLS) {
			ret = print_reply(out, "index=%d state=%s kind=%s direction=%d group=%d\n",
					  v->call_index, states[v->call_state],
					  ims_voice(s, v) ? "ims-voice" : v->ims_class ? "ims" :
					  ordinary_call(s, r->slot, v) ? "voice" : "other",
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
		/* EEA +309c78..+309ca8. Indexed release also applies
		 * to IMS when the CS registration query is unavailable. */
		if (!packet) {
			ret = cs_chld_capable(s, r->slot);
			if (ret)
				return ret;
		}
		role = BL_RADIO_CALL_CONTROL;
		/* Failed audio teardown must never veto a requested hangup. */
		if (speech_busy(s))
			(void)speech_quiet(s);
		snprintf(command, sizeof(command), "AT+CHLD=1%u", r->arg);
		break;
	default:
		if (!extra)
			return -EINVAL;
		ret = extra_call(s, r, &c, command, sizeof(command), &role);
		if (!ret && role == BL_RADIO_CALL_CONTROL)
			ret = cs_chld_capable(s, r->slot);
		if (ret || !same_card(s, r)) {
			wipe(command, sizeof(command));
			return ret ?: -ESTALE;
		}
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
			  "ccif_only=%u primary_source=%s\n", s->major, s->generation,
			  s->malformed, s->stray, s->ccif_only ? 1U : 0U,
			  s->primary_reports == SLOTS ? "es3g" :
			  s->primary_reports ? "manual-one" : "manual");
	if (ret)
		return ret;
	for (i = 1; i <= SLOTS; ++i) {
		const struct slot_state *p = &s->slots[i - 1];

		if (which && i != which)
			continue;
		ret = print_reply(out,
			"slot=%u card=%s generation=%u cfun=%d cs=%d ps=%d eps=%d "
			"nr=%d ims=%d act=%d psbearer=%d signal0=%d erat=%d pref=%d "
			"nr_supported=%d rings=%u call_events=%u skipped_queries=%u sim_events=%d "
			"call_watch=%d ticket=%u\n",
			i, sim_name(p->sim), p->generation, p->radio, p->cs,
			p->ps, p->eps, p->nr, p->ims, p->access, p->bearer, p->signal,
			p->rat, p->preference, p->nr_support, p->incoming,
			p->changes, p->unsupported, s->subscribed[i - 1], p->watching,
			has_offer(p) ? p->offer.ticket : 0);
		if (ret)
			return ret;
	}
	return 0;
}

/* The EEA IMS request handler is registered on c_id 3 (+420884).
 * Its peer URCs arrive on c_id 0 (+42492c). Do not reuse a pending
 * IMS report as evidence of codec activation or registration.
 */
static int ims_summary(const struct slot_state *p, unsigned int slot,
		       struct response *out)
{
	const struct ims_state *im = &p->packet_voice;
	bool known = im->caps_valid && p->ims == 1;

	return print_reply(out,
		"slot=%u ims_reg=%d ims_reports=%d ims_instances=%d ims_enabled=%d "
		"ims_pending=%d voice_cap=%d sms_cap=%d vops=%d vops_reports=%d "
		"ims_urc=%d vops_urc=%d handovers=%u speech_ind=%d "
		"bearer_watch=%d bearer_events=%u bearer_confirm=%u bearer_reject=%u "
		"bearer_wait=%u bearer_error=%d\n",
		slot, p->ims, im->reporting, im->instances, im->enabled, im->pending,
		known ? !!(im->caps & 1) : -1, known ? !!(im->caps & 4) : -1,
		im->vops, im->vops_reporting, !!p->reg_events.ims,
		!!p->reg_events.vops, im->handovers, im->speech, im->listening,
		im->notifications, im->confirms, im->rejects, im->queued, im->error);
}

static int ims_refresh(struct session *s, unsigned int slot, bool watch)
{
	struct slot_state *p = &s->slots[slot - 1];
	struct ims_state *im = &p->packet_voice;
	struct bl_radio_reply value;
	unsigned int before;
	int ret, count_error, vops_error;

	if (watch) {
		ret = at_simple(s, slot, BL_RADIO_COMMON, "AT+CIREG=2");
		if (ret)
			return ret;
	}
	im->instances = -1;
	count_error = query(s, slot, BL_RADIO_COMMON, "AT+EMULTIIMS?", "+EMULTIIMS:",
			    BL_RADIO_MULTIIMS, &value);
	if (!count_error)
		im->instances = value.status;
	else if (!optional(count_error))
		return count_error;
	if (watch) {
		ret = at_simple(s, slot, BL_RADIO_COMMON, "AT+CIREP=1");
		if (ret)
			return ret;
	}
	before = p->reg_events.ims;
	im->reporting = -1;
	ret = query(s, slot, BL_RADIO_COMMON, "AT+CIREG?", "+CIREG:", BL_RADIO_CIREG, &value);
	if (ret) {
		if (!p->reg_events.ims) {
			p->ims = -1;
			im->caps_valid = false;
			im->caps = 0;
		}
		return ret;
	}
	im->reporting = value.mode;
	if (before == p->reg_events.ims) {
		p->ims = value.status;
		im->caps = value.ims_caps;
		im->caps_valid = value.ims_caps_valid;
		p->reg_events.ims = 0;
	}
	before = p->reg_events.vops;
	im->vops_reporting = -1;
	vops_error = query(s, slot, BL_RADIO_COMMON, "AT+CIREP?", "+CIREP:",
			   BL_RADIO_CIREP, &value);
	if (!vops_error) {
		im->vops_reporting = value.mode;
		if (before == p->reg_events.vops) {
			im->vops = value.status;
			p->reg_events.vops = 0;
		}
	} else if (!p->reg_events.vops) {
		im->vops = -1;
	}
	if (vops_error && (watch || !optional(vops_error)))
		return vops_error;
	if (watch && (im->vops_reporting != 1 || im->reporting != 2))
		return -EIO;
	return watch ? count_error : 0;
}

static int ims_dispatch(struct session *s, const struct request *r, struct response *out)
{
	struct slot_state *p = &s->slots[r->slot - 1];
	struct ims_state *im = &p->packet_voice;
	bool change = r->op == OP_IMS_ON || r->op == OP_IMS_OFF;
	bool enable = r->op == OP_IMS_ON;
	unsigned int generation = p->generation, before;
	struct at_result ack;
	int ret, rc;

	if (r->arg || r->flags || r->size || r->address[0])
		return -EINVAL;
	if (r->op == OP_IMS_STATUS)
		return ims_summary(p, r->slot, out);
	if (speech_busy(s))
		return -EBUSY;
	if (change) {
		if (!s->eea_md1 || s->ccif_only)
			return -EOPNOTSUPP;
		if (!same_card(s, r) || p->changes != r->changes || p->incoming != r->rings)
			return -ESTALE;
		if (sms_busy(s) || data_busy(s))
			return -EBUSY;
	}
	ret = require_sim(s, r->slot);
	if (ret)
		return ret;
	if (r->op != OP_IMS_PROBE) {
		ret = require_idle_calls(s, r->slot);
		if (ret)
			return ret;
	}
	ret = ims_refresh(s, r->slot, r->op != OP_IMS_PROBE);
	if (p->generation != generation || s->failed)
		return s->failed ?: -ESTALE;
	if (ret || !change)
		goto report;

	/* EEA +41fcf4..+41fdc0. A single IMS service belongs to the
	 * primary subscription. Reject unsupported slot mappings. */
	if (im->instances != 2 && !(im->instances == 1 && s->major == r->slot))
		return -EOPNOTSUPP;
	if (!same_card(s, r) || !s->eea_md1 || !client_connected(s))
		return -ESTALE;
	if (im->pending >= 0)
		return -EINPROGRESS;
	if (enable && !im->listening) {
		/* EEA +39efd4. Complete the DATA2 subscription before EIMS.
		 * An immediate notification may accompany the terminal OK.
		 * The current DLCI is busy until that response is consumed. */
		im->listening = true;
		ret = at_simple(s, r->slot, BL_RADIO_DATA2, "AT+EIMSPDN= \"onoff\", 1");
		if (ret || !same_card(s, r)) {
			if (generation == p->generation) {
				im->listening = false;
				im->queued = 0;
				wipe(im->queue, sizeof(im->queue));
				im->error = ret ?: -ESTALE;
			}
			return ret ?: -ESTALE;
		}
	}
	if (enable && im->error)
		return im->error;
	if (im->enabled == (int)enable || (enable && p->ims == 1)) {
		rc = print_reply(out, "ims_request=unchanged\n");
		return rc ?: ims_summary(p, r->slot, out);
	}
	before = im->transitions;
	ret = at_request(s, r->slot, BL_RADIO_COMMON, enable ? "AT+EIMS=1" : "AT+EIMS=0",
			 NULL, RADIO_MS, &ack, NULL, NULL);
	if (ret) {
		if (ack.sent && !ack.complete)
			print_reply(out, "ims_request=unknown do_not_repeat=1\n");
		goto report;
	}
	if (!same_card(s, r))
		return -ESTALE;
	if (before == im->transitions)
		im->pending = enable;
	/* EIMS reports a transition. EIMCFLAG reports final enablement.
	 * Only a CIREG or CIREGU can indicate registration. */
	rc = print_reply(out, "ims_request=accepted desired=%u\n", enable ? 1U : 0U);
	if (rc)
		return rc;
report:
	rc = ims_summary(p, r->slot, out);
	return ret ?: rc;
}

/* Single-threaded cached snapshot. No AT request, network selection,
 * address discovery, SIM contents, mailbox text, USSD or call addresses. */
static int cell_report(struct session *s, struct response *out)
{
	unsigned int i;
	int ret;

	ret = status(s, 0, out);
	for (i = 0; !ret && i < SLOTS; ++i) {
		ret = print_reply(out, "cell_ims=%u ", i + 1);
		if (!ret)
			ret = ims_summary(&s->slots[i], i + 1, out);
		if (!ret)
			ret = print_reply(out, "cell_sms=%u ", i + 1);
		if (!ret)
			ret = sms_cached(s, i + 1, out);
	}
	if (!ret)
		ret = speech_cached(s, out);
	return ret ?: data_cached(s, out);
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
	if ((r->op >= OP_VOICE_STATUS && r->op <= OP_VOICE_QUIET) ||
	    r->op == OP_VOICE_GROUP || r->op == OP_VOICE_IMS)
		return speech_dispatch(s, r, out);
	if (speech_busy(s) &&
	    (r->op == OP_ENABLE || r->op == OP_DISABLE || r->op == OP_SET_MODE ||
	     r->op == OP_AUTO || r->op == OP_MANUAL || r->op == OP_SCAN ||
	     r->op == OP_PROBE ||
	     r->op == OP_ACCESS ||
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
	     r->op == OP_AUTO || r->op == OP_MANUAL || r->op == OP_SCAN ||
	     r->op == OP_STOP) && data_busy(s))
		return -EBUSY;
	switch (r->op) {
	case OP_STATUS:
		return status(s, r->slot, out);
	case OP_CELL_REPORT:
		if (r->slot || r->arg || r->flags || r->size || r->address[0])
			return -EINVAL;
		return cell_report(s, out);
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
	if (r->op >= OP_USSD_STATUS && r->op <= OP_USSD_CANCEL)
		return ussd_dispatch(s, r, out);
	if (r->op == OP_SMS_STORAGE) {
		struct bl_radio_reply value;

		if (speech_busy(s) || sms_busy(s))
			return -EBUSY;
		ret = require_sim(s, r->slot);
		if (!ret)
			ret = query(s, r->slot, BL_RADIO_SMS_SEND, "AT+CPMS?", "+CPMS:",
				    BL_RADIO_CPMS, &value);
		if (ret)
			return ret;
		return print_reply(out, "slot=%u sms_storage=sim used=%d capacity=%d\n",
				   r->slot, value.event, value.detail);
	}
	if (r->op >= OP_IMS_STATUS && r->op <= OP_IMS_OFF)
		return ims_dispatch(s, r, out);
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
		out->changes = s->slots[r->slot - 1].changes;
		out->rings = s->slots[r->slot - 1].incoming;
		return 0;
	case OP_PIN:
		ret = submit_pin(s, r);
		rc = status(s, r->slot, out);
		return ret ?: rc;
	case OP_SCAN:
		return scan_operators(s, r, out);
	case OP_AUTO:
	case OP_MANUAL:
		return select_operator(s, r, out);
	case OP_MODES:
	case OP_SET_MODE:
		return modes(s, r, out);
	case OP_ACCESS:
		return (r->size || r->arg) ? -EINVAL : access_report(s, r->slot, out);
	case OP_CALL_WATCH:
	case OP_ADMIT:
	case OP_DECLINE:
		return offer_control(s, r, out);
	case OP_CALLS:
	case OP_DIAL:
	case OP_ANSWER:
	case OP_REJECT:
	case OP_HANGUP:
	case OP_TONE:
	case OP_HOLD:
	case OP_RESUME:
	case OP_SWAP:
	case OP_TAKE:
	case OP_DISMISS:
	case OP_MERGE:
	case OP_PRIVATE:
	case OP_TRANSFER:
	case OP_SECOND:
	case OP_REPLACE:
		return call_control(s, r, out);
	default:
		return -EINVAL;
	}
}
