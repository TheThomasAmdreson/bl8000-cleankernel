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
 * EEA table +0x151a70, switchMuxPath +0x1f73b0.
 */
int bl_radio_slot_dlci(unsigned int slot, unsigned int major, int c_id)
{
	static const unsigned char pairs[11][2] = {
		[0] = { 2, 7 }, [1] = { 3, 8 }, [2] = { 4, 9 },
		[3] = { 5, 10 }, [4] = { 1, 6 }, [5] = { 26, 27 },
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
 * EEA +0x32c048..+0x32c18c and branch table +0x15d2cb.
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

/* EEA MD1 +195f490/+194d37c and RIL +422a0c..+422a40. The
 * extension is a hexadecimal capability bitmap, not a second status.
 * Never parse or retain URIs from the separate EIMSREGURI message.
 */
static int ims_registration(const struct fields *f, struct bl_radio_reply *r)
{
	unsigned int i = r->solicited ? 1 : 0, n;
	struct span value;
	uint32_t mask = 0;

	if ((i && (r->kind == BL_RADIO_CIREGU || !number(f, 0, 2, &r->mode))) ||
	    !number(f, i, 1, &r->status) || f->count > i + 2)
		return -EPROTO;
	if (f->count == i + 1 || !f->v[i + 1].n)
		return 0;
	value = f->v[i + 1];
	if (value.n > 8)
		return -EPROTO;
	for (n = 0; n < value.n; n++) {
		unsigned char c = value.p[n];
		int v;

		if (c >= '0' && c <= '9')
			v = c - '0';
		else if (c >= 'A' && c <= 'F')
			v = c - 'A' + 10;
		else if (c >= 'a' && c <= 'f')
			v = c - 'a' + 10;
		else
			return -EPROTO;
		mask = (mask << 4) | (unsigned int)v;
	}
	r->ims_caps_valid = r->status == 1;
	r->ims_caps = r->ims_caps_valid ? mask : 0;
	return 0;
}

static int registration(const struct fields *f, struct bl_radio_reply *reply)
{
	unsigned int i = reply->solicited ? 1U : 0U;
	/* EEA uses a vendor RAT value (including 0x8000) after the
	 * two location fields. Only standard *REG use 27.007 AcT here. */
	bool vendor = reply->kind == BL_RADIO_EREG || reply->kind == BL_RADIO_EGREG;

	if (i && !number(f, 0, 9, &reply->mode))
		return -EPROTO;
	if (!number(f, i, 104, &reply->status))
		return -EPROTO;
	if (f->count > i + 1 && f->count < i + 3)
		return -EPROTO;
	/* The two fields after stat are location data. Never export them. */
	if (f->count > i + 3 && f->v[i + 3].n &&
	    !number(f, i + 3, vendor ? 65535 : 255, &reply->act))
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
	{ "+EAPPROVE:", BL_RADIO_APPROVE }, { "+CPMS:", BL_RADIO_CPMS },
	{ "+ES3G:", BL_RADIO_ES3G },
	{ "+CPIN:", BL_RADIO_CPIN }, { "+ESIMS:", BL_RADIO_ESIMS },
	{ "+ESIMMAP:", BL_RADIO_ESIMMAP }, { "+EIND:", BL_RADIO_EIND },
	{ "+EFUN:", BL_RADIO_EFUN }, { "+CFUN:", BL_RADIO_CFUN },
	{ "+ESADM:", BL_RADIO_ESADM }, { "+ERAT:", BL_RADIO_ERAT },
	{ "+E5GOPT:", BL_RADIO_E5GOPT }, { "+PSBEARER:", BL_RADIO_PSBEARER },
	{ "+EREG:", BL_RADIO_EREG }, { "+EGREG:", BL_RADIO_EGREG },
	{ "+CREG:", BL_RADIO_CREG }, { "+CGREG:", BL_RADIO_CGREG },
	{ "+CEREG:", BL_RADIO_CEREG }, { "+C5GREG:", BL_RADIO_C5GREG },
	{ "+CIREG:", BL_RADIO_CIREG }, { "+CIREGU:", BL_RADIO_CIREGU },
	{ "+CIREP:", BL_RADIO_CIREP }, { "+CIREPI:", BL_RADIO_CIREPI },
	{ "+EMULTIIMS:", BL_RADIO_MULTIIMS }, { "+EIMS:", BL_RADIO_IMS_TRANSITION },
	{ "+EIMSPDN:", BL_RADIO_IMS_PDN },
	{ "+EIMCFLAG:", BL_RADIO_IMS_READY }, { "+ESPEECH:", BL_RADIO_SPEECH },
	{ "+COPS:", BL_RADIO_COPS }, { "+EOPS:", BL_RADIO_EOPS },
	{ "+ENRCABAND:", BL_RADIO_ENRCABAND },
	{ "+CSQ:", BL_RADIO_CSQ }, { "+ECSQ:", BL_RADIO_ECSQ },
	{ "+CLCC:", BL_RADIO_CLCC }, { "+CLCCS:", BL_RADIO_CLCCS },
	{ "+EAIC:", BL_RADIO_EAIC }, { "+ECPI:", BL_RADIO_ECPI }, { "+CRING:", BL_RADIO_RING },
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
		/* Ignore unconsumed version strings, even when their value
		 * includes additional commas. Validate every consumed record. */
		if (same(f->v[0], "5G_SUPPORTED"))
			r->feature = BL_FEATURE_5G_SUPPORTED;
		else if (same(f->v[0], "REG_REPORT_MODE"))
			r->feature = BL_FEATURE_REG_REPORT_MODE;
		else if (same(f->v[0], "MD trigger edallow"))
			r->feature = BL_FEATURE_MD_EDALLOW;
		else if (same(f->v[0], "POWER_ON_WITHOUT_ESIMS"))
			r->feature = BL_FEATURE_POWER_WITHOUT_ESIMS;
		else
			return -ENOMSG;
		return f->count == 2 && number(f, 1, 65535, &r->version) ? 0 : -EPROTO;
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
	case BL_RADIO_ES3G:
		/* EEA +314418 reads the first integer. Masks 4 and 8 map
		 * to protocols 3 and 4 and cannot describe this DSDS build.
		 * The optional numeric capability is not the slot. */
		if (!r->solicited || !number(f, 0, 2, &r->mode) || !r->mode)
			return -EPROTO;
		for (i = 1; i < f->count; i++)
			if (!integer(f->v[i], -1, INT_MAX, &ignored))
				return -EPROTO;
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
		return registration(f, r);
	case BL_RADIO_CIREG:
	case BL_RADIO_CIREGU:
		return ims_registration(f, r);
	case BL_RADIO_CIREP:
		return r->solicited && f->count == 2 && number(f, 0, 1, &r->mode) &&
			number(f, 1, 1, &r->status) ? 0 : -EPROTO;
	case BL_RADIO_CIREPI:
		/* A two-field handover report is not a VOPS update. */
		if (r->solicited)
			return -EPROTO;
		if (f->count == 2) {
			r->kind = BL_RADIO_SRVCC;
			return number(f, 0, 255, &r->event) && number(f, 1, 255, &r->detail) ?
				0 : -EPROTO;
		}
		return f->count == 1 && number(f, 0, 1, &r->status) ? 0 : -EPROTO;
	case BL_RADIO_IMS_PDN:
		/* EEA MD1 +18a8e24, +1943e98, +1943ef8. Preserve no
		 * APN, reject cause, network identifier or optional CID. */
		if (r->solicited)
			return -EPROTO;
		if (f->count == 1 && same(f->v[0], "init")) {
			r->event = 2;
			return 0;
		}
		if (f->count == 3 && same(f->v[0], "reject") && same(f->v[2], "ims")) {
			r->event = 3;
			return number(f, 1, INT_MAX, &r->pdn) ? 0 : -EPROTO;
		}
		if ((f->count != 4 && f->count != 5) || !same(f->v[0], "notify") ||
		    !same(f->v[3], "ims") || !number(f, 1, INT_MAX, &r->pdn) ||
		    !number(f, 2, 1, &r->event))
			return -EPROTO;
		if (f->count == 5 && (!r->event || !number(f, 4, INT_MAX, &r->detail)))
			return -EPROTO;
		return 0;
	case BL_RADIO_APPROVE:
		/* EEA +3cbf68..+3cc02c. Require a definite, positive FDN
		 * decision before any string is offered to the network. */
		return r->solicited && f->count == 2 && number(f, 0, 1, &r->status) &&
			number(f, 1, INT_MAX, &r->detail) ? 0 : -EPROTO;
	case BL_RADIO_CPMS:
		/* Read only the SM occupancy. No selection or message read. */
		if (!r->solicited || f->count < 3 || f->count > 9 || f->count % 3 ||
		    !same(f->v[0], "SM"))
			return -EPROTO;
		for (i = 0; i < f->count; i += 3) {
			int used, limit;

			if (!f->v[i].n || !number(f, i + 1, 65535, &used) ||
			    !number(f, i + 2, 65535, &limit) || used > limit)
				return -EPROTO;
			if (!i) {
				r->event = used;
				r->detail = limit;
			}
		}
		return 0;
	case BL_RADIO_MULTIIMS:
		return r->solicited && f->count == 1 && number(f, 0, 2, &r->status) ? 0 : -EPROTO;
	case BL_RADIO_IMS_TRANSITION:
	case BL_RADIO_IMS_READY:
		return !r->solicited && f->count == 1 && number(f, 0, 1, &r->status) ?
			0 : -EPROTO;
	case BL_RADIO_SPEECH:
		return !r->solicited && f->count == 3 && number(f, 0, 1, &r->status) &&
			number(f, 1, 255, &r->event) && number(f, 2, 255, &r->detail) ?
			0 : -EPROTO;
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
	case BL_RADIO_ENRCABAND:
		/* EEA +0x323ed8..+0x323f28 and +0x34ed50..+0x34ed8c.
		 * A one-field report setting is not carrier information. */
		if (f->count == 1)
			return number(f, 0, 1, &r->mode) ? 0 : -EPROTO;
		if (f->count != 2 && f->count != 3)
			return -EPROTO;
		r->nr_ca[2] = 0;
		for (i = 0; i < f->count; ++i)
			if (!integer(f->v[i], -1, INT_MAX, &r->nr_ca[i]))
				return -EPROTO;
		return 0;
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
	case BL_RADIO_EAIC:
		/* MD1 EEA +18aeb90; libmtk-ril +243efc..+243f20 consumes
		 * 0, 3 and 4. Discard the number and all caller metadata. */
		if (r->solicited || f->count < 5 || f->count > 8 ||
		    !number(f, 0, 255, &r->call_index) || !r->call_index ||
		    !number(f, 3, 255, &r->call_mode) || !number(f, 4, INT_MAX, &r->event))
			return -EPROTO;
		return 0;
	case BL_RADIO_ECPI:
		/* EEA MD +0x194c180 and +0x194c96c omit the in-band
		 * indication. Such events still invalidate a call snapshot. */
		return f->count >= 3 && number(f, 0, 255, &r->call_index) &&
		       number(f, 1, 255, &r->event) &&
		       (!f->v[2].n || number(f, 2, 255, &r->detail)) ? 0 : -EPROTO;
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
		.nr_ca = { -1, -1, -1 },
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
	case 6: return "1xRTT";
	case 8: return "EVDO-A";
	case 9: return "HSDPA";
	case 10: return "HSUPA";
	case 11: return "HSPA";
	case 13: return "eHRPD";
	case 14: return "LTE";
	case 15: return "HSPA+";
	case 16: return "GSM";
	case 19: return "LTE-CA";
	case 20: return "NR";
	default: return "unknown";
	}
}

/*
 * EEA RmcNetworkHandler::convertCSNetworkType (+0x346794) and
 * convertPSNetworkType (+0x346888). Tables +0x15d63b and +0x15d69b.
 * These are exact codes. The separate PSBEARER algorithm tests bits.
 */
int bl_radio_reg_tech(int act, bool voice)
{
	switch (act) {
	case 1: return voice ? 16 : 1;
	case 2: return voice ? 16 : 2;
	case 4: return 3;
	case 8: return voice ? 3 : 9;
	case 16: return voice ? 3 : 10;
	case 24: return voice ? 3 : 11;
	case 32: case 48: case 64: case 72: case 96:
	case 136: case 152: case 160: case 176: case 200: case 224:
		return voice ? 3 : 15;
	case 256: return 6;
	case 512: return 8;
	case 1024: return 13;
	case 4096: case 16384: return 14;
	case 8192: return voice ? 14 : 19;
	case 32768: return 20;
	default: return 0;
	}
}

/* +0x3503c4..+0x350400 and +0x352588..+0x3525c8. Only a registered
 * EGREG cache can take precedence over an LTE bearer and report NR.
 * A feature flag, a preferred network or an NR band never suffices. */
int bl_radio_packet_tech(int status, int act, int first, int second)
{
	int state = bl_radio_reg_state(status, false);
	int tech = bl_radio_reg_tech(act, false);
	int bearer = bl_radio_data_tech(first, second);

	if (status < 0)
		return bearer;
	if (state != 1 && state != 5)
		return 0;
	return tech == 20 || bearer <= 0 ? tech : bearer;
}

/* EEA manual network selection +0x32ec94..+0x32ed6c. Keep leading
 * zeroes. The test sentinel is explicitly rejected by the stock RIL. */
bool bl_radio_plmn_valid(const char *code, size_t size)
{
	size_t i;

	if (!code || (size != 5 && size != 6) ||
	    (size == 6 && !memcmp(code, "123456", size)) ||
	    !memcmp(code, "000000", size))
		return false;
	for (i = 0; i < size; i++)
		if (code[i] < '0' || code[i] > '9')
			return false;
	return true;
}

/* Compare in the receiving buffer. Never copy the operator identifier to
 * a reply, a log or a persistent cache. Absence is not a match. */
int bl_radio_operator_matches(const char *line, size_t len, const char *code,
			      size_t size, int act)
{
	struct bl_radio_reply r;
	struct span s = { line, len };
	struct fields f;
	int ret;

	if (!bl_radio_plmn_valid(code, size))
		return -EINVAL;
	ret = bl_radio_parse(line, len, true, &r);
	if (ret)
		return ret;
	if (r.kind != BL_RADIO_EOPS || r.mode != 1 || r.format != 2 ||
	    (act >= 0 && r.act != act))
		return -ENODATA;
	while (s.n && (s.p[s.n - 1] == '\r' || s.p[s.n - 1] == '\n'))
		s.n--;
	trim(&s);
	if (!take(&s, "+EOPS:") || !split(s, &f) || f.count < 3 ||
	    f.v[2].n != size || memcmp(f.v[2].p, code, size))
		return -ENODATA;
	return 0;
}

/* A COPS tuple can contain punctuation, commas and doubled quotes in
 * either display name. Ignore both names and any optional LAC field. */
static int survey_tuple(struct span *s, struct span *tuple)
{
	bool quoted = false;
	size_t i;

	if (!take(s, "("))
		return -EPROTO;
	for (i = 0; i < s->n; ++i) {
		if (quoted && s->p[i] == '\\') {
			if (++i == s->n)
				return -EPROTO;
		} else if (s->p[i] == '"') {
			if (quoted && i + 1 < s->n && s->p[i + 1] == '"')
				i++;
			else
				quoted = !quoted;
		} else if (!quoted && s->p[i] == '(') {
			return -EPROTO;
		} else if (!quoted && s->p[i] == ')') {
			*tuple = (struct span){ s->p, i };
			s->p += i + 1;
			s->n -= i + 1;
			trim(s);
			return 0;
		}
	}
	return -EPROTO;
}

/* In +COPS the operator list ends at a double comma. Only numeric
 * capability lists may follow. Never treat the tail as an operator. */
static int survey_tail(struct span s)
{
	struct span tuple;

	for (int list = 0; list < 2; ++list) {
		size_t i;
		bool digit = false;

		if (list && !take(&s, ","))
			return -EPROTO;
		trim(&s);
		if (survey_tuple(&s, &tuple) || !tuple.n)
			return -EPROTO;
		for (i = 0; i < tuple.n; ++i) {
			char c = tuple.p[i];

			if (c >= '0' && c <= '9')
				digit = true;
			else if (digit && (c == ',' || c == '-'))
				digit = false;
			else if (!space(c))
				return -EPROTO;
		}
		if (!digit)
			return -EPROTO;
	}
	return s.n ? -EPROTO : 0;
}

int bl_radio_operators(const char *line, size_t len, bl_radio_operator_fn emit,
		       void *context)
{
	struct span s = { line, len };
	size_t i;

	if (!line || !emit || !len)
		return -EINVAL;
	if (len > BL_RADIO_SURVEY_LINE)
		return -EMSGSIZE;
	while (s.n && (s.p[s.n - 1] == '\r' || s.p[s.n - 1] == '\n'))
		s.n--;
	for (i = 0; i < s.n; ++i)
		if (((unsigned char)s.p[i] < 32 && s.p[i] != '\t') || s.p[i] == 127)
			return -EPROTO;
	trim(&s);
	if (!take(&s, "+COPS:"))
		return -EPROTO;
	trim(&s);
	if (take(&s, ",,"))
		return survey_tail(s);
	/* RmcNetworkNrtRequestHandler +0x327ad0, +0x327b70..+0x327c74.
	 * Optional LAC precedes AcT. Neither display name is retained. */
	while (s.n) {
		struct span tuple;
		struct fields f;
		int state, act, ret;

		if (survey_tuple(&s, &tuple) || !split(tuple, &f) ||
		    (f.count != 5 && f.count != 6) ||
		    !number(&f, 0, 3, &state) ||
		    !bl_radio_plmn_valid(f.v[3].p, f.v[3].n) ||
		    !number(&f, f.count - 1, 13, &act) ||
		    !(0x3885U & (1U << act)))
			return -EPROTO;
		ret = emit(context, f.v[3].p, f.v[3].n, state, act);
		if (ret || !s.n)
			return ret;
		if (!take(&s, ","))
			return -EPROTO;
		trim(&s);
		if (take(&s, ","))
			return survey_tail(s);
		if (!s.n)
			return -EPROTO;
	}
	return 0;
}

/* Match ARM ASR for negative quarter units, independent of compiler
 * signed-shift conventions. The wire parser bounds every field. */
static int rf_quarters(int n)
{
	return n / 4 - (n % 4 < 0);
}

static int rf_limit(int value, int lo, int hi)
{
	return value < lo ? lo : value > hi ? hi : value;
}

static int rf_metric(int raw, int lo, int hi)
{
	return raw == 32767 ? INT_MAX : rf_limit(rf_quarters(raw), lo, hi);
}

/* EEA libmtk-ril getMdSignalStrengthByAT +345848 and updateSignalStrength
 * +345a58. Names verified against +34a4f4..+34a570, format at +15028e.
 * Output the signed physical values for LTE and NR rather than internal
 * RIL magnitudes. No serving-cell data, registered PLMN or band numbers. */
int bl_radio_measure(const struct bl_radio_reply *r, struct bl_rf *result)
{
	const int *v;
	int type;
	struct bl_rf m = {
		.strength = INT_MAX, .power = INT_MAX, .quality = INT_MAX,
		.ratio = INT_MAX, .csi_power = INT_MAX, .csi_quality = INT_MAX,
		.csi_ratio = INT_MAX,
	};

	if (!r || !result || r->kind != BL_RADIO_ECSQ ||
	    (r->signal_count != 10 && r->signal_count != 13))
		return -EINVAL;
	v = r->signal;
	for (unsigned int i = 0; i < r->signal_count; i++)
		if (v[i] < -65535 || v[i] > 65535)
			return -ERANGE;
	m.act = v[7];
	switch (m.act) {
	case 1:
	case 2:
		if ((unsigned int)v[0] > 63 || ((unsigned int)v[1] > 7 && v[1] != 99))
			return -ERANGE;
		type = BL_RF_GSM;
		if (v[2] != 32767 && v[2] != 1) {
			m.power = rf_quarters(v[2]);
			m.strength = rf_limit((m.power + 113) / 2, 0, 31);
		}
		if (v[1] != 99)
			m.quality = v[1];
		break;
	case 256:
	case 512:
	case 1024:
		/* The final C2K conversion is a virtual call in the vendor
		 * plugin. Retain validated source units, not invented dBm. */
		if ((unsigned int)v[0] > 31 || v[1] > 0 ||
		    v[1] < (m.act == 256 ? -128 : -512) ||
		    (m.act != 256 && !v[0] && v[1] == -512))
			return -ERANGE;
		type = m.act == 256 ? BL_RF_CDMA : BL_RF_EVDO;
		m.strength = v[0];
		m.quality = v[1];
		break;
	case 4096:
	case 8192:
		if ((unsigned int)v[0] > 34 || (unsigned int)v[1] > 97)
			return -ERANGE;
		type = BL_RF_LTE;
		if (v[2] != 1 && v[2] != 32767)
			m.strength = rf_limit((rf_quarters(v[2]) + 113) / 2, 0, 63);
		m.power = rf_metric(v[6], -140, -44);
		m.quality = rf_metric(v[5], -20, -3);
		if (v[8] != 32767)
			m.ratio = rf_limit(rf_quarters(v[8] * 10), -200, 300);
		break;
	case 32768:
		if (r->signal_count != 13)
			return -EPROTO;
		type = BL_RF_NR;
		m.power = rf_metric(v[6], -140, -44);
		m.quality = rf_metric(v[5], -20, -3);
		m.ratio = rf_metric(v[8], -23, 40);
		m.csi_power = rf_metric(v[11], -140, -44);
		m.csi_quality = rf_metric(v[10], -20, -3);
		m.csi_ratio = rf_metric(v[12], -23, 23);
		break;
	default:
		if (m.act < 4 || m.act > 255)
			return -EOPNOTSUPP;
		if ((unsigned int)v[0] > 96 || (unsigned int)v[1] > 49)
			return -ERANGE;
		type = BL_RF_UMTS;
		m.power = rf_metric(v[3], -120, -25);
		if (m.power != INT_MAX)
			m.strength = rf_limit((m.power + 113) / 2, 0, 31);
		m.quality = v[1];
		break;
	}
	*result = m;
	return type;
}
