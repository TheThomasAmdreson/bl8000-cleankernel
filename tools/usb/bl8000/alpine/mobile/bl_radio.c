// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pure BL8000 control-plane decoding. No control socket, modem writes,
 * contact handling, operator identifiers or SMS payload storage.
 * ELF offsets below refer to libmtk-ril.so unless stated otherwise.
 */
#include "bl_radio.h"

#include <errno.h>
#include <limits.h>
#include <string.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define MAX_LINE 4096U
#define MAX_FIELDS 24U

/* Two-SIM basic muxd table +0x12050. libmtk-ril +0x159268 is indexed
 * by c_id. +0x20e9b8..0x20ea28 swaps the first 11 entries as a group.
 */
int bl_radio_slot_dlci(unsigned int slot, unsigned int major, int c_id)
{
	static const unsigned char pairs[11][2] = {
		[0] = { 2, 7 }, [1] = { 3, 8 }, [2] = { 4, 9 },
		[3] = { 5, 10 }, [4] = { 1, 6 },
		[6] = { 61, 57 }, [7] = { 60, 56 }, [8] = { 59, 55 },
		[9] = { 58, 54 }, [10] = { 43, 42 },
	};

	if (slot < 1 || slot > 2 || major < 1 || major > 2)
		return -EINVAL;
	if (c_id < 0 || (unsigned int)c_id >= COUNT(pairs) || !pairs[c_id][0])
		return -EOPNOTSUPP;
	return pairs[c_id][slot != major];
}

/* +0x300adc..0x300c34, two slots only. Zero is an explicit off mask.
 * It must never be used as a response to failed detection.
 */
int bl_radio_efun_mask(unsigned int major, unsigned int enabled,
		       unsigned int requested, unsigned int *out)
{
	unsigned int mask;

	if (!out)
		return -EINVAL;
	*out = UINT_MAX;
	if ((major != 1 && major != 2) || enabled > 3 || requested > 3)
		return -EINVAL;
	mask = enabled & requested;
	*out = major == 1 ? mask : ((mask & 1U) << 1) | ((mask & 2U) >> 1);
	return 0;
}

/* +0x333610..0x33372c, table +0x15d253. The preference for a regular
 * (non-GCF, non-test) SIM is conditional, independent of the mode.
 */
int bl_radio_erat(unsigned int android_mode, bool ordinary_sim,
		  struct bl_radio_rat *out)
{
	static const unsigned char modes[] = {
		2, 0, 1, 2, 7, 7, 7, 10, 11, 6, 14, 3, 5, 1, 1, 5, 2,
		6, 2, 5, 6, 10, 14, 15, 19, 27, 22, 30, 21, 21, 22,
		21, 22, 30,
	};
	int pref = 0;

	if (!out)
		return -EINVAL;
	*out = (struct bl_radio_rat){ .mode = -1, .preference = -1 };
	if (android_mode >= COUNT(modes))
		return -EOPNOTSUPP;
	if (android_mode == 5)
		pref = 32;
	else if (android_mode == 6)
		pref = 64;
	else if (ordinary_sim) {
		switch (android_mode) {
		case 0:
		case 16:
		case 18:
			pref = 2;
			break;
		case 9:
		case 10:
		case 17:
		case 20:
		case 22:
			pref = 4;
			break;
		default:
			if (android_mode >= 24)
				pref = 128;
			break;
		}
	}
	out->mode = modes[android_mode];
	out->preference = pref;
	out->includes_nr = android_mode >= 23;
	return 0;
}

/* Check the advertised capability and reject manufactured pairs.
 * This cannot confirm registration or authorize a configuration change.
 */
int bl_radio_erat_supported(const struct bl_radio_rat *rat,
			    uint64_t live_modes, bool nr_confirmed)
{
	unsigned int i, j;

	if (!rat || rat->mode < 0 || rat->mode >= 64)
		return -EINVAL;
	if (!live_modes)
		return -ENODATA;
	if (!(live_modes & (UINT64_C(1) << rat->mode)))
		return -EOPNOTSUPP;
	if (rat->includes_nr && !nr_confirmed)
		return -EOPNOTSUPP;
	for (i = 0; i <= 33; ++i) {
		for (j = 0; j < 2; ++j) {
			struct bl_radio_rat cand;

			if (!bl_radio_erat(i, j != 0, &cand) &&
			    cand.mode == rat->mode &&
			    cand.preference == rat->preference &&
			    cand.includes_nr == rat->includes_nr)
				return 0;
		}
	}
	return -EINVAL;
}

/* +0x33750c, tables +0x15d32e, +0x15d333. Applies to the vendor's
 * EREG / EGREG paths. Keep raw codes available for service restrictions.
 */
int bl_radio_reg_state(int raw, bool voice)
{
	switch (raw) {
	case 0: case 1: case 2: case 3: case 4: case 5:
		return raw;
	case 6: case 9:
		return 1;
	case 7: case 10:
		return 5;
	case 8: case 103: case 104:
		return 0;
	case 101:
		return voice ? 1 : 0;
	case 102:
		return voice ? 2 : 0;
	default:
		return -ENODATA;
	}
}

struct span {
	const char *p;
	size_t n;
};

struct fields {
	unsigned int count;
	struct span v[MAX_FIELDS];
};

static bool space(char c)
{
	return c == ' ' || c == '\t';
}

static void trim(struct span *s)
{
	while (s->n && space(s->p[0])) {
		s->p++;
		s->n--;
	}
	while (s->n && space(s->p[s->n - 1]))
		s->n--;
}

static bool same(struct span s, const char *literal)
{
	return strlen(literal) == s.n && !memcmp(s.p, literal, s.n);
}

static bool take(struct span *s, const char *literal)
{
	size_t n = strlen(literal);

	if (s->n < n || memcmp(s->p, literal, n))
		return false;
	s->p += n;
	s->n -= n;
	return true;
}

/* Keep empty fields in CLCCS and never split a quoted name/number.
 * The original text is borrowed, immutable and never copied to a reply.
 */
static bool split(struct span s, struct fields *f)
{
	size_t i = 0;

	f->count = 0;
	for (;;) {
		size_t start;
		struct span v;

		if (f->count == MAX_FIELDS)
			return false;
		while (i < s.n && space(s.p[i]))
			i++;
		if (i < s.n && s.p[i] == '"') {
			start = ++i;
			for (;;) {
				if (i >= s.n)
					return false;
				if (s.p[i] == '"') {
					if (i + 1 >= s.n || s.p[i + 1] != '"')
						break;
					i++;
				} else if (s.p[i] == '\\') {
					if (++i >= s.n)
						return false;
				}
				i++;
			}
			v = (struct span){ s.p + start, i - start };
			i++;
			while (i < s.n && space(s.p[i]))
				i++;
		} else {
			start = i;
			while (i < s.n && s.p[i] != ',') {
				if (s.p[i] == '"')
					return false;
				i++;
			}
			v = (struct span){ s.p + start, i - start };
			trim(&v);
		}
		f->v[f->count++] = v;
		if (i == s.n)
			return true;
		if (s.p[i++] != ',')
			return false;
	}
}

static bool integer(struct span s, int min, int max, int *out)
{
	int v = 0;
	bool neg = false;
	size_t i = 0;

	if (s.n && s.p[0] == '-') {
		neg = true;
		i++;
	}
	if (i == s.n)
		return false;
	for (; i < s.n; i++) {
		int d = s.p[i] - '0';

		if (d < 0 || d > 9 || v > (INT_MAX - d) / 10)
			return false;
		v = v * 10 + d;
	}
	if (neg)
		v = -v;
	if (v < min || v > max)
		return false;
	*out = v;
	return true;
}

static bool number(const struct fields *f, unsigned int i, int max, int *out)
{
	return i < f->count && integer(f->v[i], 0, max, out);
}

static int capabilities(struct span s, struct bl_radio_reply *out)
{
	struct fields f;
	unsigned int i;

	if (s.n < 3 || s.p[0] != '(' || s.p[s.n - 1] != ')')
		return -EPROTO;
	s.p++;
	s.n -= 2;
	if (!split(s, &f))
		return -EPROTO;
	for (i = 0; i < f.count; i++) {
		struct span left = f.v[i];
		const char *dash = memchr(left.p, '-', left.n);
		int a, b;

		if (dash) {
			struct span right = { dash + 1,
				left.n - (size_t)(dash - left.p) - 1 };

			left.n = (size_t)(dash - left.p);
			trim(&left);
			trim(&right);
			if (!integer(left, 0, 63, &a) || !integer(right, a, 63, &b))
				return -EPROTO;
		} else {
			if (!integer(left, 0, 63, &a))
				return -EPROTO;
			b = a;
		}
		for (; a <= b; ++a)
			out->erat_modes |= UINT64_C(1) << a;
	}
	out->kind = BL_RADIO_ERAT_CAPS;
	return 0;
}

static int registration(const struct fields *f, struct bl_radio_reply *reply)
{
	unsigned int i = reply->solicited ? 1U : 0U;

	if (i && !number(f, 0, 9, &reply->mode))
		return -EPROTO;
	if (!number(f, i, 104, &reply->status))
		return -EPROTO;
	if (reply->kind == BL_RADIO_CIREG)
		return 0;
	if (f->count > i + 1 && f->count < i + 3)
		return -EPROTO;
	/* The two fields after stat are location data. Never export them. */
	if (f->count > i + 3 && f->v[i + 3].n &&
	    !number(f, i + 3, 255, &reply->act))
		return -EPROTO;
	return 0;
}

static int call_line(const struct fields *f, struct bl_radio_reply *reply)
{
	/* clccsStateToRILState +0x30e1ec, bitmask 0x1c1f, +0x15cd60. */
	static const int states[] = {
		-1, -1, 2, 2, 3, 4, 0, -1, -1, -1, -1, -1, 5, 1, 1,
	};
	bool extended = reply->kind == BL_RADIO_CLCCS;
	int raw;

	if (!number(f, 0, 255, &reply->call_index) || !reply->call_index ||
	    !number(f, 1, 1, &reply->direction) ||
	    !number(f, extended ? 5 : 3, 255, &reply->call_mode) ||
	    !number(f, extended ? 6 : 2, extended ? 14 : 5, &raw) ||
	    !number(f, extended ? 7 : 4, 1, &reply->multiparty))
		return -EPROTO;
	reply->call_state = extended ? states[raw] : raw;
	if (reply->call_state < 0)
		return -EPROTO;
	reply->ims_class = reply->call_mode >= 20;
	reply->cs_voice = reply->call_mode == (extended ? 1 : 0);
	return 0;
}

struct tag {
	const char *name;
	enum bl_radio_kind kind;
};

static const struct tag results[] = {
	{ "OK", BL_RADIO_OK }, { "ERROR", BL_RADIO_ERROR },
	{ "NO ANSWER", BL_RADIO_NO_ANSWER },
	{ "NO CARRIER", BL_RADIO_NO_CARRIER },
	{ "BUSY", BL_RADIO_BUSY },
	{ "NO DIALTONE", BL_RADIO_NO_DIALTONE },
	{ "NO DIAL TONE", BL_RADIO_NO_DIALTONE },
	{ "CONNECT", BL_RADIO_CONNECT },
	{ "RING", BL_RADIO_RING },
};

static const struct tag tags[] = {
	{ "+CME ERROR:", BL_RADIO_CME }, { "+CMS ERROR:", BL_RADIO_CMS },
	{ "+EMDVER:", BL_RADIO_FEATURE },
	{ "+CPIN:", BL_RADIO_CPIN }, { "+ESIMS:", BL_RADIO_ESIMS },
	{ "+ESIMMAP:", BL_RADIO_ESIMMAP }, { "+EIND:", BL_RADIO_EIND },
	{ "+EFUN:", BL_RADIO_EFUN }, { "+CFUN:", BL_RADIO_CFUN },
	{ "+ESADM:", BL_RADIO_ESADM }, { "+ERAT:", BL_RADIO_ERAT },
	{ "+E5GOPT:", BL_RADIO_E5GOPT }, { "+PSBEARER:", BL_RADIO_PSBEARER },
	{ "+EREG:", BL_RADIO_EREG }, { "+EGREG:", BL_RADIO_EGREG },
	{ "+CREG:", BL_RADIO_CREG }, { "+CGREG:", BL_RADIO_CGREG },
	{ "+CEREG:", BL_RADIO_CEREG }, { "+C5GREG:", BL_RADIO_C5GREG },
	{ "+CIREG:", BL_RADIO_CIREG },
	{ "+COPS:", BL_RADIO_COPS }, { "+EOPS:", BL_RADIO_EOPS },
	{ "+CSQ:", BL_RADIO_CSQ }, { "+ECSQ:", BL_RADIO_ECSQ },
	{ "+CLCC:", BL_RADIO_CLCC }, { "+CLCCS:", BL_RADIO_CLCCS },
	{ "+ECPI:", BL_RADIO_ECPI }, { "+CRING:", BL_RADIO_RING },
	{ "+CCWA:", BL_RADIO_CALL_HINT }, { "+CLIP:", BL_RADIO_CALL_HINT },
	{ "+COLP:", BL_RADIO_CALL_HINT },
	{ "+CMT:", BL_RADIO_CMT }, { "+CDS:", BL_RADIO_CDS },
	{ "+CMTI:", BL_RADIO_CMTI }, { "+CMGS:", BL_RADIO_CMGS },
	{ "+CGACT:", BL_RADIO_CGACT }, { "+EPDN:", BL_RADIO_PDN_HINT },
	{ "+CGCONTRDP:", BL_RADIO_PDN_HINT },
};

static int handle_fields(const struct fields *f, struct bl_radio_reply *r)
{
	int ignored;
	unsigned int i;

	switch (r->kind) {
	case BL_RADIO_CME:
	case BL_RADIO_CMS:
		r->terminal = true;
		return f->count == 1 && number(f, 0, 65535, &r->error) ?
			0 : -EPROTO;
	case BL_RADIO_FEATURE:
		/* Only these two feature names are needed. No generic
		 * property store, model strings or identifying attributes.
		 */
		if (f->count != 2)
			return -EPROTO;
		if (same(f->v[0], "5G_SUPPORTED"))
			r->feature = BL_FEATURE_5G_SUPPORTED;
		else if (same(f->v[0], "REG_REPORT_MODE"))
			r->feature = BL_FEATURE_REG_REPORT_MODE;
		else if (same(f->v[0], "MD trigger edallow"))
			r->feature = BL_FEATURE_MD_EDALLOW;
		else
			return -ENOMSG;
		return number(f, 1, 65535, &r->version) ? 0 : -EPROTO;
	case BL_RADIO_CPIN:
		if (f->count != 1 || !f->v[0].n)
			return -EPROTO;
		if (same(f->v[0], "READY"))
			r->sim = BL_SIM_READY;
		else if (same(f->v[0], "SIM PIN"))
			r->sim = BL_SIM_PIN;
		else if (same(f->v[0], "SIM PUK"))
			r->sim = BL_SIM_PUK;
		else if (same(f->v[0], "NOT INSERTED") ||
			 same(f->v[0], "SIM NOT INSERTED"))
			r->sim = BL_SIM_ABSENT;
		else
			r->sim = BL_SIM_UNAVAILABLE;
		return 0;
	case BL_RADIO_ESIMS:
		if (f->count > 3 || !number(f, 0, 255, &r->event))
			return -EPROTO;
		if (f->count >= 2 && !number(f, 1, 255, &r->detail))
			return -EPROTO;
		/* An ESIMS notification invalidates the cached SIM status.
		 * Never derive READY from an event code alone.
		 */
		return f->count < 3 || number(f, 2, 65535, &ignored) ? 0 : -EPROTO;
	case BL_RADIO_EIND:
	case BL_RADIO_ESIMMAP:
		return number(f, 0, 65535, &r->event) ? 0 : -EPROTO;
	case BL_RADIO_EFUN:
	case BL_RADIO_CFUN:
	case BL_RADIO_ESADM:
	case BL_RADIO_E5GOPT:
		return f->count == 1 && number(f, 0, 255, &r->mode) ?
			0 : -EPROTO;
	case BL_RADIO_ERAT:
		/* +0x333c2c..0x333c6c reads four. The MD template at
		 * +0x1958670 also has a fifth field.
		 */
		if ((f->count != 4 && f->count != 5) ||
		    !integer(f->v[0], -1, 65535, &ignored) ||
		    !integer(f->v[1], -1, 65535, &ignored) ||
		    !number(f, 2, 255, &r->mode) ||
		    !number(f, 3, 65535, &r->preference) ||
		    (f->count == 5 && !integer(f->v[4], -1, 65535, &ignored)))
			return -EPROTO;
		return 0;
	case BL_RADIO_EREG:
	case BL_RADIO_EGREG:
	case BL_RADIO_CREG:
	case BL_RADIO_CGREG:
	case BL_RADIO_CEREG:
	case BL_RADIO_C5GREG:
	case BL_RADIO_CIREG:
		return registration(f, r);
	case BL_RADIO_EOPS:
	case BL_RADIO_COPS:
		/* +0x341c54, +0x341c8c, discard the operator at +0x341cb0. */
		if (!number(f, 0, 6, &r->mode))
			return -EPROTO;
		if (f->count > 1 && f->v[1].n &&
		    !number(f, 1, 3, &r->format))
			return -EPROTO;
		if (f->count > 3 && f->v[3].n &&
		    !number(f, 3, 255, &r->act))
			return -EPROTO;
		return f->count <= 4 ? 0 : -EPROTO;
	case BL_RADIO_PSBEARER:
		if ((f->count != 2 && f->count != 4) ||
		    !number(f, 0, INT_MAX, &r->bearer) ||
		    !integer(f->v[1], -1, INT_MAX, &r->bearer_extra))
			return -EPROTO;
		return 0;
	case BL_RADIO_CSQ:
		if (f->count != 2 || !number(f, 0, 99, &r->signal[0]) ||
		    !number(f, 1, 99, &r->signal[1]) ||
		    (r->signal[0] > 31 && r->signal[0] != 99) ||
		    (r->signal[1] > 7 && r->signal[1] != 99))
			return -EPROTO;
		r->signal_count = 2;
		return 0;
	case BL_RADIO_ECSQ:
		/* A single number is a report mode, not signal strength. */
		if (f->count == 1)
			return number(f, 0, 4, &r->mode) ? 0 : -EPROTO;
		if (f->count != 10 && f->count != 13)
			return -EPROTO;
		for (i = 0; i < f->count; i++)
			if (!integer(f->v[i], -65535, 65535, &r->signal[i]))
				return -EPROTO;
		r->signal_count = f->count;
		return 0;
	case BL_RADIO_CLCC:
	case BL_RADIO_CLCCS:
		return call_line(f, r);
	case BL_RADIO_ECPI:
		/* Only the call index, event and in-band indication. */
		return number(f, 0, 255, &r->call_index) &&
		       number(f, 1, 255, &r->event) &&
		       number(f, 2, 255, &r->detail) ? 0 : -EPROTO;
	case BL_RADIO_CMGS:
		return f->count <= 2 && number(f, 0, 255, &r->event) ? 0 : -EPROTO;
	case BL_RADIO_CGACT:
		return f->count == 2 && number(f, 0, 255, &r->pdn) &&
		       number(f, 1, 1, &r->status) ? 0 : -EPROTO;
	case BL_RADIO_PDN_ACT:
	case BL_RADIO_PDN_DEACT:
		return f->count <= 4 && number(f, 0, 255, &r->pdn) ?
			0 : -EPROTO;
	default:
		return -ENOMSG;
	}
}

static int parse_line(struct span s, struct bl_radio_reply *r)
{
	struct fields f;
	size_t i;

	for (i = 0; i < COUNT(results); i++) {
		if (same(s, results[i].name)) {
			r->kind = results[i].kind;
			r->terminal = r->kind != BL_RADIO_RING;
			return 0;
		}
	}
	if (take(&s, "+CGEV:")) {
		trim(&s);
		if (take(&s, "ME PDN ACT ") || take(&s, "NW PDN ACT "))
			r->kind = BL_RADIO_PDN_ACT;
		else if (take(&s, "ME PDN DEACT ") || take(&s, "NW PDN DEACT "))
			r->kind = BL_RADIO_PDN_DEACT;
		else
			return -ENOMSG;
	} else {
		for (i = 0; i < COUNT(tags); i++) {
			if (take(&s, tags[i].name)) {
				r->kind = tags[i].kind;
				break;
			}
		}
		if (i == COUNT(tags))
			return -ENOMSG;
	}
	trim(&s);
	if (!s.n)
		return -EPROTO;
	switch (r->kind) {
	case BL_RADIO_CMT:
	case BL_RADIO_CDS:
	case BL_RADIO_CMTI:
	case BL_RADIO_CALL_HINT:
	case BL_RADIO_RING:
	case BL_RADIO_PDN_HINT:
		/* Never parse a caller address, message or network address. */
		return 0;
	case BL_RADIO_ERAT:
		if (s.p[0] == '(')
			return capabilities(s, r);
		break;
	default:
		break;
	}
	if (!split(s, &f))
		return -EPROTO;
	return handle_fields(&f, r);
}

int bl_radio_parse(const char *line, size_t len, bool solicited,
		   struct bl_radio_reply *out)
{
	struct bl_radio_reply r = {
		.solicited = solicited,
		.error = -1, .version = -1, .event = -1, .detail = -1,
		.mode = -1, .status = -1, .act = -1, .format = -1,
		.preference = -1, .bearer = -1, .bearer_extra = -1,
		.call_index = -1, .direction = -1, .call_state = -1,
		.call_mode = -1, .multiparty = -1, .pdn = -1,
	};
	struct span s = { line, len };
	size_t i;
	int ret;

	if (!out)
		return -EINVAL;
	*out = (struct bl_radio_reply){ 0 };
	if (!line || !len)
		return -EINVAL;
	if (len > MAX_LINE)
		return -EMSGSIZE;
	while (s.n && (s.p[s.n - 1] == '\r' || s.p[s.n - 1] == '\n'))
		s.n--;
	for (i = 0; i < s.n; i++) {
		unsigned char c = (unsigned char)s.p[i];

		if ((c < 32 && c != '\t') || c > 126)
			return -EPROTO;
	}
	trim(&s);
	if (!s.n)
		return -ENOMSG;
	ret = parse_line(s, &r);
	if (!ret)
		*out = r;
	return ret;
}

/*
 * RmcNetworkRealTimeRequestHandler::requestDataRegistrationStateGsm,
 * libmtk-ril.so +343254..+34336c and +343374..+343394. The second
 * field is an index into the table at +17f560; it is ignored for an
 * LTE bearer. Only the packet bearer is returned. The RIL's separate
 * network registration cache (including NR) is not inferred here.
 */
int bl_radio_data_tech(int first, int second)
{
	static const unsigned char fallback[] = {
		1, 2, 3, 9, 10, 11, 129, 130, 131, 132, 15, 133, 134,
		135, 136, 137, 138, 14,
	};
	int tech, extra = 0;

	if (first < 0)
		return -1;
	if (first & 0x2000)
		tech = 19;
	else if (first & 0x5000)
		tech = 14;
	else if (first & 0xe0)
		tech = 15;
	else if ((first & 0x18) == 0x18)
		tech = 11;
	else if (first & 0x10)
		tech = 10;
	else if (first & 8)
		tech = 9;
	else if (first & 4)
		tech = 3;
	else
		tech = (first & 2) ? 2 : first & 1;
	if (first <= 0xfff && second > 0 && (unsigned int)second <= COUNT(fallback))
		extra = fallback[second - 1];
	if (extra > tech)
		tech = extra;
	return tech >= 128 ? 15 : tech;
}

const char *bl_radio_tech_name(int tech)
{
	switch (tech) {
	case 1: return "GPRS";
	case 2: return "EDGE";
	case 3: return "UMTS";
	case 9: return "HSDPA";
	case 10: return "HSUPA";
	case 11: return "HSPA";
	case 14: return "LTE";
	case 15: return "HSPA+";
	case 19: return "LTE-CA";
	default: return "unknown";
	}
}
