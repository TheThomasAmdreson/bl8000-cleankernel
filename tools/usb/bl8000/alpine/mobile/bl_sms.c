// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 PDU-mode SMS, no modem I/O. Stock libmtk-ril.so virtual addresses:
 * 0x39f114 smsPackPdu (default "00", TPDU length in octets, <=164),
 * 0x39803c handleSendSms (separate TPDU length and complete PDU hex),
 * 0x39eb0c/0x39edd4 onNewSms/onNewSmsStatusReport -> smsCheckReceivedPdu
 * 0x3a0608..0x3a0614 (length excludes the SMSC field and length octet),
 * 0x39fdd4/0x3a00ec/0x3a0158/0x3a031c smsDeliverPduCheck bounds.
 * Text coding follows 3GPP TS 23.038 sections 4, 6.1.2.1, 6.2.1 and
 * TS 23.040 sections 9.1.2, 9.2.2, 9.2.3. No IMS or binary SMS handling.
 */
#include "bl_sms.h"

#include <errno.h>
#include <string.h>

#define SMS_UD_MAX 140U
#define SMS_SEPTETS_MAX 160U
#define SMS_DIGITS_MAX 20U
#define SMS_SCA_MAX 11U
#define SMS_DELIVER_MAX 175U
#define SMS_SUBMIT_TPDU_MAX 164U
#define SMS_UDHI 0x40U
#define GSM_ESC 0x1bU

static const uint16_t gsm_default[128] = {
	0x0040, 0x00a3, 0x0024, 0x00a5, 0x00e8, 0x00e9, 0x00f9, 0x00ec,
	0x00f2, 0x00c7, 0x000a, 0x00d8, 0x00f8, 0x000d, 0x00c5, 0x00e5,
	0x0394, 0x005f, 0x03a6, 0x0393, 0x039b, 0x03a9, 0x03a0, 0x03a8,
	0x03a3, 0x0398, 0x039e,      0, 0x00c6, 0x00e6, 0x00df, 0x00c9,
	0x0020, 0x0021, 0x0022, 0x0023, 0x00a4, 0x0025, 0x0026, 0x0027,
	0x0028, 0x0029, 0x002a, 0x002b, 0x002c, 0x002d, 0x002e, 0x002f,
	0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
	0x0038, 0x0039, 0x003a, 0x003b, 0x003c, 0x003d, 0x003e, 0x003f,
	0x00a1, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
	0x0048, 0x0049, 0x004a, 0x004b, 0x004c, 0x004d, 0x004e, 0x004f,
	0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
	0x0058, 0x0059, 0x005a, 0x00c4, 0x00d6, 0x00d1, 0x00dc, 0x00a7,
	0x00bf, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
	0x0068, 0x0069, 0x006a, 0x006b, 0x006c, 0x006d, 0x006e, 0x006f,
	0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
	0x0078, 0x0079, 0x007a, 0x00e4, 0x00f6, 0x00f1, 0x00fc, 0x00e0,
};

static const uint16_t gsm_ext[128] = {
	[0x0a] = '\f', [0x14] = '^', [0x28] = '{', [0x29] = '}',
	[0x2f] = '\\', [0x3c] = '[', [0x3d] = '~', [0x3e] = ']',
	[0x40] = '|', [0x65] = 0x20ac,
};

static void scrub(void *data, size_t len)
{
	volatile unsigned char *p = data;

	while (len--)
		*p++ = 0;
}

static bool text_scalar(uint32_t cp)
{
	if (cp < 0x20)
		return cp == '\t' || cp == '\n' || cp == '\f' || cp == '\r';
	return !(cp >= 0x7f && cp <= 0x9f) &&
	       !(cp >= 0xd800 && cp <= 0xdfff) && cp < 0xfffe;
}

/* Reject overlong UTF-8, truncations, surrogate pairs and substitutions. */
static int next_char(const char *s, size_t len, size_t *pos, uint16_t *cp)
{
	const unsigned char *u = (const unsigned char *)s;
	uint32_t v, low;
	size_t i = *pos, extra;

	if (i >= len)
		return -EILSEQ;
	v = u[i++];
	if (v < 0x80) {
		low = 0;
		extra = 0;
	} else if (v >= 0xc2 && v <= 0xdf) {
		v &= 31;
		low = 0x80;
		extra = 1;
	} else if (v >= 0xe0 && v <= 0xef) {
		v &= 15;
		low = 0x800;
		extra = 2;
	} else if (v >= 0xf0 && v <= 0xf4) {
		v &= 7;
		low = 0x10000;
		extra = 3;
	} else {
		return -EILSEQ;
	}
	if (extra > len - i)
		return -EILSEQ;
	while (extra--) {
		if ((u[i] & 0xc0) != 0x80)
			return -EILSEQ;
		v = (v << 6) | (u[i++] & 63U);
	}
	if (v < low || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff))
		return -EILSEQ;
	if (v > 0xffff)
		return -EOPNOTSUPP;
	if (!text_scalar(v))
		return -EILSEQ;
	*pos = i;
	*cp = (uint16_t)v;
	return 0;
}

static int put_char(char *s, size_t cap, size_t *used, uint16_t cp)
{
	size_t pos = *used, n = cp < 0x80 ? 1U : cp < 0x800 ? 2U : 3U;

	if (!text_scalar(cp))
		return -EILSEQ;
	if (pos >= cap || n >= cap - pos)
		return -ENOSPC;
	if (n == 3) {
		s[pos++] = (char)(0xe0U | (cp >> 12));
		s[pos++] = (char)(0x80U | ((cp >> 6) & 63U));
	} else if (n == 2) {
		s[pos++] = (char)(0xc0U | (cp >> 6));
	}
	s[pos++] = n == 1 ? (char)cp : (char)(0x80U | (cp & 63U));
	s[pos] = 0;
	*used = pos;
	return 0;
}

/* Returns the number of septets, or 0 if the whole message needs UCS-2. */
static unsigned int gsm_code(uint16_t cp, uint8_t code[2])
{
	unsigned int i;

	for (i = 0; i < 128; i++) {
		if (gsm_default[i] == cp && cp) {
			code[0] = (uint8_t)i;
			return 1;
		}
		if (gsm_ext[i] == cp && cp) {
			code[0] = GSM_ESC;
			code[1] = (uint8_t)i;
			return 2;
		}
	}
	return 0;
}

static size_t header_septets(size_t bytes)
{
	return (bytes * 8 + 6) / 7;
}

static size_t packed_size(size_t septets)
{
	return (septets * 7 + 7) / 8;
}

/* The UDH remains octet-aligned. Its final fill bits start out zero. */
static int put_septet(uint8_t *ud, size_t idx, uint8_t v)
{
	size_t off;
	unsigned int shift;

	if (idx >= SMS_SEPTETS_MAX)
		return -EMSGSIZE;
	off = idx * 7 / 8;
	shift = (unsigned int)(idx * 7 % 8);
	ud[off] |= (uint8_t)(v << shift);
	if (shift > 1)
		ud[off + 1] |= (uint8_t)(v >> (8 - shift));
	return 0;
}

static int unpack_gsm(const uint8_t *ud, size_t bytes, size_t start,
		      size_t end, char *dst, size_t cap, size_t *used,
		      bool address)
{
	bool escape = false;
	size_t i;

	if (start > end || end > SMS_SEPTETS_MAX || packed_size(end) != bytes)
		return -EBADMSG;
	for (i = start; i < end; i++) {
		size_t off = i * 7 / 8;
		unsigned int shift = (unsigned int)(i * 7 % 8);
		unsigned int code = ud[off] >> shift;
		uint16_t cp;
		int rc;

		if (shift > 1)
			code |= (unsigned int)ud[off + 1] << (8 - shift);
		code &= 0x7f;
		if (!escape && code == GSM_ESC) {
			escape = true;
			continue;
		}
		cp = escape ? gsm_ext[code] : gsm_default[code];
		escape = false;
		if (!cp || (address && cp < 0x20))
			return -EILSEQ;
		rc = put_char(dst, cap, used, cp);
		if (rc)
			return rc;
	}
	return escape ? -EILSEQ : 0;
}

struct plan {
	enum bl_sms_alphabet alphabet;
	size_t pos[BL_SMS_PARTS_MAX + 1];
	unsigned int total;
};

/* Decide the alphabet before splitting. Never split a GSM escape pair. */
static int make_plan(struct plan *p, const char *s, size_t len, bool ref16)
{
	size_t chars = 0, septets = 0, pos = 0, used = 0;
	size_t limit, hlen = ref16 ? 7U : 6U;
	uint8_t code[2];
	uint16_t cp;
	int rc;

	p->alphabet = BL_SMS_GSM7;
	p->total = 1;
	p->pos[0] = 0;
	while (pos < len) {
		unsigned int n;

		rc = next_char(s, len, &pos, &cp);
		if (rc)
			return rc;
		chars++;
		n = gsm_code(cp, code);
		if (!n)
			p->alphabet = BL_SMS_UCS2;
		septets += n;
	}
	if (p->alphabet == BL_SMS_GSM7) {
		if (septets <= SMS_SEPTETS_MAX)
			goto done;
		limit = SMS_SEPTETS_MAX - header_septets(hlen);
	} else {
		if (chars <= SMS_UD_MAX / 2)
			goto done;
		limit = (SMS_UD_MAX - hlen) / 2;
	}
	pos = 0;
	while (pos < len) {
		size_t old = pos;
		unsigned int n;

		rc = next_char(s, len, &pos, &cp);
		if (rc)
			return rc;
		n = p->alphabet == BL_SMS_GSM7 ? gsm_code(cp, code) : 1U;
		if (!n)
			return -EILSEQ;
		if (used + n > limit) {
			if (p->total == BL_SMS_PARTS_MAX)
				return -EMSGSIZE;
			p->pos[p->total++] = old;
			used = 0;
		}
		used += n;
	}
done:
	p->pos[p->total] = len;
	return 0;
}

static int make_da(uint8_t *da, const char *to, size_t len, size_t *n)
{
	bool intl;
	size_t i;

	if (!to || !len || len > SMS_DIGITS_MAX + 1)
		return -EINVAL;
	intl = to[0] == '+';
	if (intl) {
		to++;
		len--;
	}
	if (!len || len > SMS_DIGITS_MAX)
		return -EINVAL;
	da[0] = (uint8_t)len;
	da[1] = intl ? 0x91 : 0x81;
	for (i = 0; i < len; i++) {
		unsigned int digit;

		if (to[i] < '0' || to[i] > '9')
			return -EINVAL;
		digit = (unsigned int)(to[i] - '0');
		if (i & 1)
			da[2 + i / 2] |= (uint8_t)(digit << 4);
		else
			da[2 + i / 2] = (uint8_t)digit;
	}
	if (len & 1)
		da[2 + len / 2] |= 0xf0;
	*n = 2 + (len + 1) / 2;
	return 0;
}

static size_t make_udh(uint8_t *ud, unsigned int index, unsigned int total,
		       uint16_t reference, bool ref16)
{
	size_t n = 0;

	if (total == 1)
		return 0;
	ud[n++] = ref16 ? 6 : 5;
	ud[n++] = ref16 ? 0x08 : 0x00;
	ud[n++] = ref16 ? 4 : 3;
	if (ref16)
		ud[n++] = (uint8_t)(reference >> 8);
	ud[n++] = (uint8_t)reference;
	ud[n++] = (uint8_t)total;
	ud[n++] = (uint8_t)index;
	return n;
}

static int make_ud(uint8_t *udl, size_t *bytes, const char *s, size_t len,
		   enum bl_sms_alphabet alphabet, size_t hlen)
{
	uint8_t *ud = udl + 1;
	size_t pos = 0;
	size_t used = alphabet == BL_SMS_GSM7 ? header_septets(hlen) : hlen;

	while (pos < len) {
		uint16_t cp;
		int rc = next_char(s, len, &pos, &cp);

		if (rc)
			return rc;
		if (alphabet == BL_SMS_GSM7) {
			uint8_t code[2] = {};
			unsigned int i, n = gsm_code(cp, code);

			if (!n || n > sizeof(code))
				return -EILSEQ;
			for (i = 0; i < n; i++) {
				rc = put_septet(ud, used++, code[i]);
				if (rc)
					return rc;
			}
		} else {
			if (used > SMS_UD_MAX - 2)
				return -EMSGSIZE;
			ud[used++] = (uint8_t)(cp >> 8);
			ud[used++] = (uint8_t)cp;
		}
	}
	*udl = (uint8_t)used;
	*bytes = alphabet == BL_SMS_GSM7 ? packed_size(used) : used;
	return 0;
}

static void to_hex(const uint8_t *src, size_t bytes, char *dst)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t i;

	for (i = 0; i < bytes; i++) {
		dst[2 * i] = hex[src[i] >> 4];
		dst[2 * i + 1] = hex[src[i] & 15];
	}
	dst[2 * bytes] = 0;
}

int bl_sms_encode(const char *to, size_t to_len, const char *utf8, size_t len,
		  uint16_t reference, bool ref16, bool request_report,
		  struct bl_sms_submit *out, size_t capacity, size_t *count)
{
	uint8_t raw[BL_SMS_PDU_MAX] = { 0 };
	struct plan plan;
	unsigned int i;
	size_t da_len, pos;
	int rc;

	if (!count)
		return -EINVAL;
	*count = 0;
	if (!utf8 || !len || (!out && capacity) || (!ref16 && reference > 255))
		return -EINVAL;
	if (len > BL_SMS_JOIN_MAX)
		return -EMSGSIZE;
	rc = make_plan(&plan, utf8, len, ref16);
	if (rc)
		return rc;
	/* SMSC=00, SUBMIT, TP-MR=0 (assigned by the terminal), no TP-VP. */
	raw[1] = (uint8_t)(1U | (request_report ? 0x20U : 0U) |
			   (plan.total > 1 ? SMS_UDHI : 0U));
	rc = make_da(raw + 3, to, to_len, &da_len);
	if (rc)
		goto done;
	if (capacity < plan.total) {
		*count = plan.total;
		rc = -ENOSPC;
		goto done;
	}
	pos = 3 + da_len;
	raw[pos++] = 0; /* PID */
	raw[pos++] = plan.alphabet == BL_SMS_GSM7 ? 0 : 8;
	if (pos + 1 + SMS_UD_MAX > sizeof(raw)) {
		rc = -EOVERFLOW;
		goto done;
	}
	for (i = 0; i < plan.total; i++) {
		struct bl_sms_submit *p = &out[i];
		size_t hlen, bytes;

		memset(raw + pos, 0, 1 + SMS_UD_MAX);
		hlen = make_udh(raw + pos + 1, i + 1, plan.total,
				reference, ref16);
		rc = make_ud(raw + pos, &bytes, utf8 + plan.pos[i],
			     plan.pos[i + 1] - plan.pos[i], plan.alphabet, hlen);
		if (rc || pos + bytes > SMS_SUBMIT_TPDU_MAX) {
			if (!rc)
				rc = -EMSGSIZE;
			scrub(out, i * sizeof(*out));
			goto done;
		}
		memset(p, 0, sizeof(*p));
		p->tpdu_len = pos + bytes; /* +UDL, -SMSC */
		p->hex_len = (p->tpdu_len + 1) * 2;
		p->index = i + 1;
		p->total = plan.total;
		p->alphabet = plan.alphabet;
		to_hex(raw, p->tpdu_len + 1, p->hex);
	}
	*count = plan.total;
done:
	scrub(raw, sizeof(raw));
	return rc;
}

struct cursor {
	const uint8_t *data;
	size_t len;
};

static const uint8_t *take(struct cursor *c, size_t n)
{
	const uint8_t *p = c->data;

	if (n > c->len)
		return NULL;
	c->data += n;
	c->len -= n;
	return p;
}

static int hex_digit(unsigned char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

static int unhex(const char *hex, size_t len, uint8_t *raw)
{
	size_t i;

	for (i = 0; i < len; i += 2) {
		int hi = hex_digit((unsigned char)hex[i]);
		int lo = hex_digit((unsigned char)hex[i + 1]);

		if (hi < 0 || lo < 0)
			return -EBADMSG;
		raw[i / 2] = (uint8_t)((hi << 4) | lo);
	}
	return 0;
}

/* RIL EEA checkCbsDcs +3c84bc and handleOnUssd +3c4d78..+3c51b0.
 * The modem has already expanded GSM septets to one byte per symbol.
 * Do not reinterpret 8-bit data or control characters as terminal text.
 */
int bl_ussd_decode(const char *hex, size_t n, int dcs, char text[BL_USSD_TEXT])
{
	uint8_t raw[256] = {};
	size_t i, used = 0;
	bool ucs, escape = false;
	int ret;

	if (!text)
		return -EINVAL;
	text[0] = 0;
	if (!hex || !n || n % 2 || n > sizeof(raw) * 2 || dcs < -1 || dcs > 255)
		return -EBADMSG;
	ucs = dcs == -1 || dcs == 0x11 || (dcs & 0x4c) == 0x48 || (dcs & 0x9c) == 0x98;
	if (ucs && (n % 4 || (dcs == 0x11 && n <= 4)))
		return -EBADMSG;
	if (!ucs && ((dcs & 0x4c) == 0x44 || (dcs & 0x9c) == 0x94 ||
		     (dcs & 0xf4) == 0xf4))
		return -EOPNOTSUPP;
	ret = unhex(hex, n, raw);
	if (ret)
		goto done;
	for (i = dcs == 0x11 ? 2U : 0U; i < n / 2; ++i) {
		uint16_t cp;

		if (ucs) {
			cp = (uint16_t)(raw[i] << 8) | raw[i + 1];
			++i;
		} else {
			if (raw[i] >= 128) {
				ret = -EILSEQ;
				break;
			}
			if (!escape && raw[i] == GSM_ESC) {
				escape = true;
				continue;
			}
			cp = escape ? gsm_ext[raw[i]] : gsm_default[raw[i]];
			escape = false;
		}
		if (!cp || !text_scalar(cp) || (cp >= 0x202a && cp <= 0x202e) ||
		    (cp >= 0x2066 && cp <= 0x2069)) {
			ret = -EILSEQ;
			break;
		}
		if (cp < 0x20 || cp == 0x2028 || cp == 0x2029)
			cp = ' ';
		ret = put_char(text, BL_USSD_TEXT, &used, cp);
		if (ret)
			break;
	}
	if (escape)
		ret = -EILSEQ;
done:
	scrub(raw, sizeof(raw));
	if (ret)
		scrub(text, BL_USSD_TEXT);
	return ret;
}

static int skip_sca(struct cursor *c)
{
	const uint8_t *p = take(c, 1);
	size_t n, i;

	if (!p || p[0] > SMS_SCA_MAX || p[0] == 1)
		return -EBADMSG;
	n = p[0];
	if (!n)
		return 0;
	p = take(c, n);
	if (!p || !(p[0] & 0x80))
		return -EBADMSG;
	/* The service centre address is not returned to the client. */
	for (i = 1; i < n; i++) {
		if ((p[i] & 15) == 15 || (i + 1 < n && (p[i] >> 4) == 15))
			return -EBADMSG;
	}
	return 0;
}

static int read_address(struct cursor *c, struct bl_sms_message *m)
{
	static const char bcd[] = "0123456789*#abc";
	const uint8_t *p = take(c, 2);
	size_t n, bytes, i;
	unsigned int ton;

	if (!p || !p[0] || p[0] > SMS_DIGITS_MAX || !(p[1] & 0x80))
		return -EBADMSG;
	n = p[0];
	m->toa = p[1];
	ton = (m->toa >> 4) & 7U;
	bytes = (n + 1) / 2;
	p = take(c, bytes);
	if (!p || ton == 7)
		return -EBADMSG;
	if (ton == 5) {
		size_t septets = n * 4 / 7;

		if (!septets || (septets * 7 + 3) / 4 != n)
			return -EBADMSG;
		return unpack_gsm(p, bytes, 0, septets, m->address,
				  sizeof(m->address), &m->address_len, true);
	}
	if ((n & 1) && (p[bytes - 1] >> 4) != 15)
		return -EBADMSG;
	if (ton == 1)
		m->address[m->address_len++] = '+';
	for (i = 0; i < n; i++) {
		unsigned int digit = (p[i / 2] >> (4 * (i & 1))) & 15U;

		if (digit == 15)
			return -EBADMSG;
		m->address[m->address_len++] = bcd[digit];
	}
	m->address[m->address_len] = 0;
	return 0;
}

static int read_time(struct cursor *c, struct bl_sms_time *t)
{
	static const uint8_t days[] = {31, 28, 31, 30, 31, 30,
				       31, 31, 30, 31, 30, 31};
	const uint8_t *p = take(c, 7);
	uint8_t value[7];
	unsigned int i, last;

	if (!p)
		return -EBADMSG;
	for (i = 0; i < 7; i++) {
		unsigned int tens = p[i] & (i == 6 ? 7U : 15U);
		unsigned int ones = p[i] >> 4;

		if (tens > 9 || ones > 9)
			return -EBADMSG;
		value[i] = (uint8_t)(tens * 10 + ones);
	}
	if (!value[1] || value[1] > 12 || !value[2] || value[3] > 23 ||
	    value[4] > 59 || value[5] > 59)
		return -EBADMSG;
	last = days[value[1] - 1];
	if (value[1] == 2 && value[0] % 4 == 0)
		last++;
	if (value[2] > last)
		return -EBADMSG;
	t->year = value[0];
	t->month = value[1];
	t->day = value[2];
	t->hour = value[3];
	t->minute = value[4];
	t->second = value[5];
	t->offset_minutes = (p[6] & 8 ? -15 : 15) * value[6];
	return 0;
}

/*
 * Ordinary GSM text and supported class-coded text. Do not convert
 * compressed, 8-bit, automatic deletion, waiting indications, SIM data
 * downloads, or reserved groups into plain text deliveries.
 */
static int select_alphabet(struct bl_sms_message *m)
{
	int dcs = m->dcs;

	if (dcs < 0)
		dcs = 0;
	if (m->pid > 0)
		return -EOPNOTSUPP;
	/* A class-2 delivery requires SIM storage, not this private queue. */
	if ((dcs & 0xf3) == 0x12 || dcs == 0xf2)
		return -EOPNOTSUPP;
	if (dcs < 0x20) {
		switch (dcs & 0x0c) {
		case 0:
			m->alphabet = BL_SMS_GSM7;
			return 0;
		case 8:
			m->alphabet = BL_SMS_UCS2;
			return 0;
		}
	} else if ((dcs & 0xfc) == 0xf0) {
		m->alphabet = BL_SMS_GSM7;
		return 0;
	}
	return -EOPNOTSUPP;
}

static int read_header(const uint8_t *ud, size_t bytes,
		       struct bl_sms_message *m, size_t *hlen)
{
	struct cursor c;

	if (!bytes || !ud[0] || ud[0] >= bytes)
		return -EBADMSG;
	c.data = ud + 1;
	c.len = ud[0];
	*hlen = c.len + 1;
	while (c.len) {
		const uint8_t *ie = take(&c, 2);
		const uint8_t *p;

		if (!ie)
			return -EBADMSG;
		p = take(&c, ie[1]);
		if (!p)
			return -EBADMSG;
		/* Do not ignore port addressing, shifts or unknown data IEs. */
		if (ie[0] != 0 && ie[0] != 8)
			return -EOPNOTSUPP;
		if (m->concat || ie[1] != (ie[0] == 8 ? 4 : 3))
			return -EBADMSG;
		m->concat = true;
		m->ref16 = ie[0] == 8;
		m->ref = *p++;
		if (m->ref16)
			m->ref = (m->ref << 8) | *p++;
		m->total = *p++;
		m->index = *p;
		if (!m->total || !m->index || m->index > m->total)
			return -EBADMSG;
		if (m->total > BL_SMS_PARTS_MAX)
			return -EMSGSIZE;
	}
	return 0;
}

static int read_ud(struct cursor *c, struct bl_sms_message *m, bool udhi,
		   bool extra)
{
	const uint8_t *p = take(c, 1);
	size_t udl, bytes, i, hlen = 0;
	int rc;

	if (!p)
		return -EBADMSG;
	rc = select_alphabet(m);
	if (rc)
		return rc;
	udl = p[0];
	bytes = m->alphabet == BL_SMS_GSM7 ? packed_size(udl) : udl;
	if (bytes > SMS_UD_MAX || bytes > c->len || (!extra && bytes != c->len))
		return -EBADMSG;
	p = take(c, bytes);
	m->has_ud = true;
	if (udhi) {
		rc = read_header(p, bytes, m, &hlen);
		if (rc)
			return rc;
	}
	if (m->alphabet == BL_SMS_GSM7)
		return unpack_gsm(p, bytes, header_septets(hlen), udl,
				  m->text, sizeof(m->text), &m->text_len, false);
	if ((bytes - hlen) & 1)
		return -EBADMSG;
	for (i = hlen; i < bytes; i += 2) {
		uint16_t cp = (uint16_t)((p[i] << 8) | p[i + 1]);

		rc = put_char(m->text, sizeof(m->text), &m->text_len, cp);
		if (rc)
			return rc;
	}
	return 0;
}

static int read_deliver(struct cursor *c, struct bl_sms_message *m, uint8_t fo)
{
	const uint8_t *p;
	int rc;

	m->kind = BL_SMS_DELIVER;
	rc = read_address(c, m);
	if (rc)
		return rc;
	p = take(c, 2);
	if (!p)
		return -EBADMSG;
	m->pid = p[0];
	m->dcs = p[1];
	rc = read_time(c, &m->scts);
	if (rc)
		return rc;
	return read_ud(c, m, (fo & SMS_UDHI) != 0, false);
}

static int read_status(struct cursor *c, struct bl_sms_message *m, uint8_t fo)
{
	const uint8_t *p = take(c, 1);
	bool udhi = (fo & SMS_UDHI) != 0;
	bool extra;
	uint8_t flags;
	int rc;

	if (!p)
		return -EBADMSG;
	m->kind = BL_SMS_STATUS_REPORT;
	m->srq = (fo & 0x20) != 0; /* true: report for a COMMAND, not SUBMIT */
	m->mr = p[0];
	rc = read_address(c, m);
	if (rc)
		return rc;
	rc = read_time(c, &m->scts);
	if (rc)
		return rc;
	rc = read_time(c, &m->discharge);
	if (rc)
		return rc;
	p = take(c, 1);
	if (!p)
		return -EBADMSG;
	m->status = p[0]; /* Preserve TP-ST, do not turn any report into success. */
	if (!c->len)
		return udhi ? -EBADMSG : 0;
	p = take(c, 1);
	flags = *p;
	/* TS 23.040 9.2.3.27: reserved bits may announce trailing fields. */
	extra = (flags & 0x78) != 0;
	while (*p & 0x80) {
		p = take(c, 1);
		if (!p)
			return -EBADMSG;
		if (*p & 0x7f)
			extra = true;
	}
	if (flags & 1) {
		p = take(c, 1);
		if (!p)
			return -EBADMSG;
		m->pid = p[0];
	}
	if (flags & 2) {
		p = take(c, 1);
		if (!p)
			return -EBADMSG;
		m->dcs = p[0];
	}
	if (flags & 4) {
		rc = read_ud(c, m, udhi, extra);
		if (rc)
			return rc;
	} else if (udhi) {
		return -EBADMSG;
	}
	if (extra)
		take(c, c->len);
	return c->len ? -EBADMSG : 0;
}

int bl_sms_decode(const char *hex, size_t hex_len, size_t expected_tpdu_len,
		  struct bl_sms_message *out)
{
	uint8_t raw[BL_SMS_PDU_MAX];
	struct cursor c;
	const uint8_t *fo;
	int rc;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	if (!hex)
		return -EINVAL;
	if (hex_len > sizeof(raw) * 2)
		return -EMSGSIZE;
	if (!hex_len || (hex_len & 1))
		return -EBADMSG;
	rc = unhex(hex, hex_len, raw);
	if (rc)
		goto done;
	c.data = raw;
	c.len = hex_len / 2;
	rc = skip_sca(&c);
	if (rc)
		goto done;
	if (expected_tpdu_len && expected_tpdu_len != c.len) {
		rc = -EBADMSG;
		goto done;
	}
	fo = take(&c, 1);
	if (!fo) {
		rc = -EBADMSG;
		goto done;
	}
	out->mr = out->status = out->pid = out->dcs = -1;
	out->index = out->total = 1;
	switch (*fo & 3) {
	case 0:
		rc = hex_len / 2 > SMS_DELIVER_MAX ? -EMSGSIZE :
		     read_deliver(&c, out, *fo);
		break;
	case 2:
		rc = read_status(&c, out, *fo);
		break;
	default:
		rc = -EOPNOTSUPP;
		break;
	}
	if (!rc && c.len)
		rc = -EBADMSG;
done:
	scrub(raw, sizeof(raw));
	if (rc)
		scrub(out, sizeof(*out));
	return rc;
}

static bool valid_piece(const struct bl_sms_message *m)
{
	if (m->kind != BL_SMS_DELIVER || !m->has_ud || !m->total ||
	    m->total > BL_SMS_PARTS_MAX || !m->index || m->index > m->total ||
	    !m->address_len || m->address_len > BL_SMS_ADDR_MAX ||
	    m->text_len > BL_SMS_TEXT_MAX ||
	    m->address[m->address_len] || m->text[m->text_len] ||
	    memchr(m->address, 0, m->address_len) ||
	    memchr(m->text, 0, m->text_len))
		return false;
	if (!m->concat)
		return m->total == 1 && !m->ref && !m->ref16;
	return m->ref <= (m->ref16 ? 65535U : 255U);
}

static bool same_message(const struct bl_sms_message *a,
			 const struct bl_sms_message *b)
{
	return a->total == b->total && a->concat == b->concat &&
	       a->ref16 == b->ref16 && a->ref == b->ref && a->toa == b->toa &&
	       a->pid == b->pid && a->dcs == b->dcs && a->alphabet == b->alphabet &&
	       a->address_len == b->address_len &&
	       !memcmp(a->address, b->address, a->address_len);
}

int bl_sms_join(const struct bl_sms_message *parts, size_t count,
		char *dst, size_t cap, size_t *len)
{
	const struct bl_sms_message *order[BL_SMS_PARTS_MAX] = { NULL };
	size_t i, bytes = 0;

	if (!len)
		return -EINVAL;
	*len = 0;
	if (dst && cap)
		dst[0] = 0;
	if (!parts || !count || (!dst && cap))
		return -EINVAL;
	if (count > BL_SMS_PARTS_MAX)
		return -EMSGSIZE;
	for (i = 0; i < count; i++) {
		const struct bl_sms_message *m = &parts[i];

		if (!valid_piece(m) || !same_message(parts, m))
			return -EBADMSG;
		if (order[m->index - 1])
			return -EEXIST;
		order[m->index - 1] = m;
		bytes += m->text_len;
	}
	if (count != parts->total)
		return -ENODATA;
	*len = bytes;
	if (cap <= bytes)
		return -ENOSPC;
	bytes = 0;
	for (i = 0; i < count; i++) {
		memcpy(dst + bytes, order[i]->text, order[i]->text_len);
		bytes += order[i]->text_len;
	}
	dst[bytes] = 0;
	return 0;
}
