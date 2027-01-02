// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 packet data. RIL ELF virtual addresses are documented in pdn.rst.
 * This unit does not own a transport, read settings, open sockets, log,
 * select a carrier, install an address or change an APN profile.
 */
#include "bl_pdn.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define COUNT(x) (sizeof(x) / sizeof((x)[0]))
#define LINE_MAX_BYTES 4096U
#define FIELD_MAX_COUNT 48U

struct span {
	const char *p;
	size_t n;
};

struct fields {
	struct span v[FIELD_MAX_COUNT];
	unsigned int n;
};

static int decimal(struct span f, int max, int *out)
{
	int value = 0;
	size_t i;

	if (!f.n)
		return -EBADMSG;
	for (i = 0; i < f.n; i++) {
		int d = f.p[i] - '0';

		if (d < 0 || d > 9)
			return -EBADMSG;
		if (d > max || value > (max - d) / 10)
			return -ERANGE;
		value = value * 10 + d;
	}
	*out = value;
	return 0;
}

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

static bool same(struct span f, const char *name)
{
	return f.n == strlen(name) && !memcmp(f.p, name, f.n);
}

static bool take(struct span *s, const char *prefix)
{
	size_t n = strlen(prefix);

	if (s->n < n || memcmp(s->p, prefix, n))
		return false;
	s->p += n;
	s->n -= n;
	trim(s);
	return true;
}

/* Tokens are spans into the current line, including zero-length fields.
 * Quoted strings may contain commas. Do not silently discard an extra
 * field or treat unbalanced quotes as a successful response.
 */
static int split(struct span s, struct fields *f)
{
	f->n = 0;
	for (;;) {
		struct span val;
		size_t i = 0;

		if (f->n == COUNT(f->v))
			return -E2BIG;
		trim(&s);
		if (s.n && s.p[0] == '"') {
			s.p++;
			s.n--;
			while (i < s.n && s.p[i] != '"')
				i++;
			if (i == s.n)
				return -EBADMSG;
			val = (struct span){ s.p, i };
			i++;
		} else {
			while (i < s.n && s.p[i] != ',') {
				if (s.p[i] == '"')
					return -EBADMSG;
				i++;
			}
			val = (struct span){ s.p, i };
			trim(&val);
		}
		s.p += i;
		s.n -= i;
		trim(&s);
		f->v[f->n++] = val;
		if (!s.n)
			return 0;
		if (s.p[0] != ',')
			return -EBADMSG;
		s.p++;
		s.n--;
	}
}

static int number(const struct fields *f, unsigned int index, int *value)
{
	if (index >= f->n)
		return -EBADMSG;
	return decimal(f->v[index], INT_MAX, value);
}

static bool valid_apn(const char *name)
{
	unsigned int label = 0;
	size_t i;

	if (!name)
		return false;
	for (i = 0; i <= BL_PDN_APN_MAX; i++) {
		unsigned char c = (unsigned char)name[i];

		if (c == '.' || !c) {
			if (!label || name[i - 1] == '-')
				return false;
			if (!c)
				return true;
			label = 0;
			continue;
		}
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || (c == '-' && label)))
			return false;
		if (++label > 63)
			return false;
	}
	return false;
}

int bl_pdn_role(enum bl_pdn_op op)
{
	/* +408490, +40e668. DATA2 (+3cbef4) is an IMS handler. */
	if ((unsigned int)op > BL_PDN_URC)
		return -EINVAL;
	return op == BL_PDN_URC ? 0 : 4;
}

int bl_pdn_command(char *out, size_t cap, enum bl_pdn_op op,
		   int aid, const char *apn)
{
	char line[BL_PDN_COMMAND_MAX];
	int n;

	if (!out || !cap)
		return -EINVAL;
	out[0] = '\0';
	if (op != BL_PDN_ACTIVATE && apn)
		return -EINVAL;
	if (op == BL_PDN_ACTIVATE || op == BL_PDN_LIMITS || op == BL_PDN_LIST ||
	    op == BL_PDN_ALLOW || op == BL_PDN_DISALLOW ||
	    op == BL_PDN_EIAREG || op == BL_PDN_ECCAUSE) {
		if (aid != BL_PDN_NO_AID)
			return -EINVAL;
	} else if (aid < 0) {
		return -EINVAL;
	}
	switch (op) {
	case BL_PDN_ALLOW:
	case BL_PDN_DISALLOW:
		/* +40f108. No state readback is implied by a successful SET. */
		n = snprintf(line, sizeof(line), "AT+EDALLOW=%d", op == BL_PDN_ALLOW);
		break;
	case BL_PDN_EIAREG:
		n = snprintf(line, sizeof(line), "AT+EIAREG=1");
		break;
	case BL_PDN_ECCAUSE:
		n = snprintf(line, sizeof(line), "AT+ECCAUSE=1");
		break;
	case BL_PDN_LIMITS:
		n = snprintf(line, sizeof(line), "AT+CGDCONT=?");
		break;
	case BL_PDN_LIST:
		n = snprintf(line, sizeof(line), "AT+CGACT?");
		break;
	case BL_PDN_ACTIVATE:
		if (!valid_apn(apn))
			return -EINVAL;
		/* +3d0634, +404540, +3cc860. No Android table index.
		 * The second argument is a profile name, not the IP type.
		 */
		n = snprintf(line, sizeof(line),
			     "AT+EAPNACT=1,\"%s\",\"default\",-1", apn);
		break;
	case BL_PDN_IFST:
		/* +3d0a34, +404c94, +3ce584. 0x10 + bitmap[3 - 1]. */
		n = snprintf(line, sizeof(line), "AT+EPDN=%d,\"ifst\",20", aid);
		break;
	case BL_PDN_BEARER:
		n = snprintf(line, sizeof(line), "AT+CGCONTRDP=%d", aid);
		break;
	case BL_PDN_ADDR:
		n = snprintf(line, sizeof(line), "AT+EPDN=%d,\"addr\"", aid);
		break;
	case BL_PDN_MTU:
		n = snprintf(line, sizeof(line), "AT+EPDN=%d,\"mtu\"", aid);
		break;
	case BL_PDN_DEACTIVATE:
		/* Ordinary release +3d6e10 -> +3e0c54. AID, not trans_id. */
		n = snprintf(line, sizeof(line), "AT+EAPNACT=0,%d,1", aid);
		break;
	default:
		return -EINVAL;
	}
	if (n < 0)
		return -EINVAL;
	if ((size_t)n >= sizeof(line) || (size_t)n >= cap)
		return -ENOSPC;
	memcpy(out, line, (size_t)n + 1);
	return 0;
}

static void empty_ip(struct bl_pdn_ip *ip)
{
	*ip = (struct bl_pdn_ip){
		.prefix4 = -1, .prefix6 = -1, .prefix_ll6 = -1,
	};
}

static struct bl_pdn_reply blank(enum bl_pdn_op op)
{
	struct bl_pdn_reply r = {
		.op = op, .kind = BL_PDN_NONE, .family = BL_PDN_ANY,
		.first_aid = -1, .last_aid = -1, .aid = -1, .active = -1,
		.bearer = -1, .reason = -1, .emergency = -1, .detail = -1,
		.rat = -1, .trans_id = -1, .net_if = -1,
		.mtu = -1, .mtu4 = -1, .mtu6 = -1,
	};

	empty_ip(&r.ip);
	return r;
}

enum address_use { ADDR_LOCAL, ADDR_GATEWAY, ADDR_DNS };

struct address {
	enum bl_pdn_family family;
	int prefix;
	struct in_addr v4;
	struct in6_addr v6;
};

static int mask_prefix(const unsigned char *bytes, size_t len)
{
	bool zero = false;
	int prefix = 0;
	size_t i;

	for (i = 0; i < len; i++) {
		unsigned int bit;

		for (bit = 128; bit; bit >>= 1) {
			if (bytes[i] & bit) {
				if (zero)
					return -EBADMSG;
				prefix++;
			} else {
				zero = true;
			}
		}
	}
	return prefix;
}

/* The MTK IPv6 response is 16 decimal octets separated by dots, with
 * optional /length (+3cfdb8). CGCONTRDP local data can contain a second
 * group of octets as an explicit mask. Never infer a prefix from an IP.
 */
static int read_ip(struct span s, enum address_use use, struct address *a)
{
	unsigned char octets[32];
	size_t i, total = 0, start = 0;
	const char *slash;
	int err;

	*a = (struct address){ .prefix = -1 };
	if (!s.n)
		return 0;
	slash = memchr(s.p, '/', s.n);
	if (slash) {
		size_t part = (size_t)(slash - s.p);
		struct span suffix = { slash + 1, s.n - part - 1 };

		if (use != ADDR_LOCAL)
			return -EBADMSG;
		err = decimal(suffix, 128, &a->prefix);
		if (err)
			return err;
		s.n = part;
	}
	if (memchr(s.p, ':', s.n)) {
		char text[INET6_ADDRSTRLEN];

		if (s.n >= sizeof(text))
			return -EBADMSG;
		memcpy(text, s.p, s.n);
		text[s.n] = '\0';
		if (inet_pton(AF_INET6, text, &a->v6) != 1)
			return -EBADMSG;
		a->family = BL_PDN_V6;
	} else {
		for (i = 0; i <= s.n; i++) {
			struct span cell;
			int value;

			if (i != s.n && s.p[i] != '.')
				continue;
			if (total == sizeof(octets) || i - start > 3)
				return -EBADMSG;
			cell = (struct span){ s.p + start, i - start };
			err = decimal(cell, 255, &value);
			if (err)
				return err;
			octets[total++] = (unsigned char)value;
			start = i + 1;
		}
		if (total == 8 || total == 32) {
			if (use != ADDR_LOCAL || slash)
				return -EBADMSG;
			total /= 2;
			a->prefix = mask_prefix(octets + total, total);
			if (a->prefix < 0)
				return a->prefix;
		}
		if (total == 4) {
			if (a->prefix > 32)
				return -ERANGE;
			memcpy(&a->v4, octets, 4);
			a->family = BL_PDN_V4;
		} else if (total == 16) {
			memcpy(&a->v6, octets, 16);
			a->family = BL_PDN_V6;
		} else {
			return -EBADMSG;
		}
	}
	if (a->family == BL_PDN_V4) {
		uint32_t ip = ntohl(a->v4.s_addr);

		if (!ip)
			a->family = BL_PDN_ANY;
		else if (!(ip >> 24) || (ip >> 24) == 127 || (ip >> 24) >= 224)
			return -EADDRNOTAVAIL;
	} else {
		if (IN6_IS_ADDR_UNSPECIFIED(&a->v6))
			a->family = BL_PDN_ANY;
		else if (IN6_IS_ADDR_LOOPBACK(&a->v6) ||
			 IN6_IS_ADDR_MULTICAST(&a->v6) ||
			 IN6_IS_ADDR_V4MAPPED(&a->v6))
			return -EADDRNOTAVAIL;
	}
	return 0;
}

static int add_dns(void *array, size_t width, unsigned int *count, const void *addr)
{
	unsigned char *base = array;
	unsigned int i;

	if (*count > BL_PDN_DNS_MAX)
		return -EINVAL;
	for (i = 0; i < *count; i++)
		if (!memcmp(base + width * i, addr, width))
			return 0;
	if (*count == BL_PDN_DNS_MAX)
		return -E2BIG;
	memcpy(base + width * *count, addr, width);
	(*count)++;
	return 0;
}

static int put_address(bool *have, void *dst, size_t size, int *prefix,
		       const void *src, int bits)
{
	if (*have && memcmp(dst, src, size))
		return -EADDRINUSE;
	if (prefix && bits >= 0) {
		if (*have && *prefix >= 0 && *prefix != bits)
			return -EPROTO;
		*prefix = bits;
	}
	memcpy(dst, src, size);
	*have = true;
	return 0;
}

static int address_field(struct bl_pdn_ip *ip, struct span s,
			 enum address_use use, enum bl_pdn_family expected)
{
	struct address a;
	int err = read_ip(s, use, &a);

	if (err || a.family == BL_PDN_ANY)
		return err;
	if (expected != BL_PDN_ANY && a.family != expected)
		return -EPROTO;
	if (a.family == BL_PDN_V4) {
		if (use == ADDR_DNS)
			return add_dns(ip->dns4, sizeof(a.v4), &ip->dns4_count, &a.v4);
		if (use == ADDR_GATEWAY)
			return put_address(&ip->have_gw4, &ip->gw4, sizeof(a.v4),
					   NULL, &a.v4, -1);
		return put_address(&ip->have_v4, &ip->v4, sizeof(a.v4),
				   &ip->prefix4, &a.v4, a.prefix);
	}
	if (use == ADDR_DNS)
		return add_dns(ip->dns6, sizeof(a.v6), &ip->dns6_count, &a.v6);
	if (use == ADDR_GATEWAY)
		return put_address(&ip->have_gw6, &ip->gw6, sizeof(a.v6),
				   NULL, &a.v6, -1);
	if (IN6_IS_ADDR_LINKLOCAL(&a.v6))
		return put_address(&ip->have_ll6, &ip->ll6, sizeof(a.v6),
				   &ip->prefix_ll6, &a.v6, a.prefix);
	return put_address(&ip->have_v6, &ip->v6, sizeof(a.v6),
			   &ip->prefix6, &a.v6, a.prefix);
}

static int merge_ip(struct bl_pdn_ip *dst, const struct bl_pdn_ip *src)
{
	unsigned int i;
	int ret = 0;

	if (src->dns4_count > BL_PDN_DNS_MAX || src->dns6_count > BL_PDN_DNS_MAX)
		return -E2BIG;
	if (src->have_v4)
		ret = put_address(&dst->have_v4, &dst->v4, sizeof(dst->v4),
				  &dst->prefix4, &src->v4, src->prefix4);
	if (!ret && src->have_v6)
		ret = put_address(&dst->have_v6, &dst->v6, sizeof(dst->v6),
				  &dst->prefix6, &src->v6, src->prefix6);
	if (!ret && src->have_ll6)
		ret = put_address(&dst->have_ll6, &dst->ll6, sizeof(dst->ll6),
				  &dst->prefix_ll6, &src->ll6, src->prefix_ll6);
	if (!ret && src->have_gw4)
		ret = put_address(&dst->have_gw4, &dst->gw4, sizeof(dst->gw4),
				  NULL, &src->gw4, -1);
	if (!ret && src->have_gw6)
		ret = put_address(&dst->have_gw6, &dst->gw6, sizeof(dst->gw6),
				  NULL, &src->gw6, -1);
	for (i = 0; !ret && i < src->dns4_count; i++)
		ret = add_dns(dst->dns4, sizeof(dst->dns4[0]),
			      &dst->dns4_count, &src->dns4[i]);
	for (i = 0; !ret && i < src->dns6_count; i++)
		ret = add_dns(dst->dns6, sizeof(dst->dns6[0]),
			      &dst->dns6_count, &src->dns6[i]);
	return ret;
}

/* +3c54b8..+3c5640, first field of CGDCONT=? is the live AID range.
 * No fallback to the RIL's guessed table length on an unknown modem.
 */
static int limits(const struct fields *f, struct bl_pdn_reply *r)
{
	struct span range, lo, hi;
	const char *dash;
	int ret;

	if (f->n < 2)
		return -EBADMSG;
	range = f->v[0];
	if (range.n < 3 || range.p[0] != '(' || range.p[range.n - 1] != ')')
		return -EBADMSG;
	range.p++;
	range.n -= 2;
	dash = memchr(range.p, '-', range.n);
	lo = range;
	hi = range;
	if (dash) {
		lo.n = (size_t)(dash - range.p);
		hi.p = dash + 1;
		hi.n -= lo.n + 1;
	}
	trim(&lo);
	trim(&hi);
	ret = decimal(lo, INT_MAX, &r->first_aid);
	if (!ret)
		ret = decimal(hi, INT_MAX, &r->last_aid);
	if (ret)
		return ret;
	if (r->first_aid > r->last_aid)
		return -ERANGE;
	if (same(f->v[1], "IP"))
		r->family = BL_PDN_V4;
	else if (same(f->v[1], "IPV6"))
		r->family = BL_PDN_V6;
	else if (same(f->v[1], "IPV4V6"))
		r->family = BL_PDN_V4V6;
	else
		return -EOPNOTSUPP;
	r->kind = BL_PDN_CGDCONT;
	return 0;
}

/* +3d466c..+3d49fc. AID, bearer, APN, local, gateway, DNS1, DNS2.
 * Skip APN and vendor extensions. The RIL does not use fields beyond
 * DNS as additional DNS servers. Those may contain other service data.
 */
static int bearer(const struct fields *f, struct bl_pdn_reply *r)
{
	unsigned int i;
	int ret;

	if (f->n < 3)
		return -EBADMSG;
	ret = number(f, 0, &r->aid);
	if (!ret && f->v[1].n)
		ret = number(f, 1, &r->bearer);
	for (i = 3; !ret && i < f->n && i <= 6; i++) {
		enum address_use use = i == 3 ? ADDR_LOCAL : i == 4 ? ADDR_GATEWAY : ADDR_DNS;

		ret = address_field(&r->ip, f->v[i], use, BL_PDN_ANY);
	}
	if (ret)
		return ret;
	r->kind = BL_PDN_CGCONTRDP;
	return 0;
}

static int cgev(struct span s, struct bl_pdn_reply *r)
{
	struct fields f;
	int ret;

	if (take(&s, "ME PDN ACT "))
		r->kind = BL_PDN_ME_ACT;
	else if (take(&s, "ME PDN DEACT "))
		r->kind = BL_PDN_ME_DEACT;
	else if (take(&s, "NW PDN ACT "))
		r->kind = BL_PDN_NW_ACT;
	else if (take(&s, "NW PDN DEACT "))
		r->kind = BL_PDN_NW_DEACT;
	else if (r->op == BL_PDN_URC) {
		/* Dedicated bearers and network changes are hints only. */
		r->kind = BL_PDN_RECHECK;
		return 0;
	} else {
		return -ENOMSG;
	}

	if ((r->op == BL_PDN_ACTIVATE && r->kind != BL_PDN_ME_ACT) ||
	    (r->op == BL_PDN_DEACTIVATE && r->kind != BL_PDN_ME_DEACT))
		return -ENOMSG;
	ret = split(s, &f);
	if (ret)
		return ret;
	if (f.n > (r->kind == BL_PDN_ME_ACT ? 4U : 2U))
		return -EBADMSG;
	ret = number(&f, 0, &r->aid);
	if (!ret && f.n > 1 && f.v[1].n)
		ret = number(&f, 1, &r->reason);
	if (!ret && f.n > 2 && f.v[2].n)
		ret = number(&f, 2, &r->emergency);
	if (!ret && f.n > 3 && f.v[3].n)
		ret = number(&f, 3, &r->detail);
	return ret;
}

/* +3ed9f4 and +3d2130 use signed remainder by 100. A wrapper must
 * preserve the original trans_id across DSDS and detect ownership
 * conflicts between slots. Index 8 is invalid, 21 is the LAN device.
 */
static int ccmni_number(int trans_id)
{
	int n;

	if (trans_id < 0)
		return -EINVAL;
	n = trans_id % 100;
	if (n == 8 || n > 20)
		return -EOPNOTSUPP;
	return n;
}

static int ifst(const struct fields *f, struct bl_pdn_reply *r)
{
	unsigned int pos;
	int family, ret;

	if (same(f->v[1], "new")) {
		r->kind = BL_PDN_NEW;
		ret = number(f, 2, &r->rat);
		if (!ret)
			ret = number(f, 3, &r->trans_id);
		if (!ret)
			ret = number(f, 4, &r->mtu);
		pos = 5;
	} else if (same(f->v[1], "update")) {
		r->kind = BL_PDN_UPDATE;
		ret = number(f, 2, &r->trans_id);
		pos = 3;
	} else {
		return -ENOMSG;
	}
	if (ret)
		return ret;
	r->net_if = ccmni_number(r->trans_id);
	if (r->net_if < 0)
		return r->net_if;
	ret = number(f, pos++, &family);
	if (ret)
		return ret;
	if (family < BL_PDN_V4 || family > BL_PDN_V4V6)
		return -EPROTONOSUPPORT;
	r->family = (enum bl_pdn_family)family;
	if (f->n > pos + (family == BL_PDN_V4V6 ? 2U : 1U))
		return -EBADMSG;
	/* The no-address form is metadata only. It cannot imply readiness. */
	if (pos < f->n)
		ret = address_field(&r->ip, f->v[pos++], ADDR_LOCAL,
				    family == BL_PDN_V6 ? BL_PDN_V6 : BL_PDN_V4);
	if (!ret && pos < f->n)
		ret = address_field(&r->ip, f->v[pos], ADDR_LOCAL, BL_PDN_V6);
	return ret;
}

static int epdn(const struct fields *f, struct bl_pdn_reply *r)
{
	int ret, type;

	if (f->n < 2)
		return -EBADMSG;
	if (r->op == BL_PDN_URC) {
		r->kind = BL_PDN_RECHECK;
		return f->v[0].n ? number(f, 0, &r->aid) : 0;
	}
	ret = number(f, 0, &r->aid);
	if (ret)
		return ret;
	if (same(f->v[1], "err")) {
		r->kind = BL_PDN_ERROR;
		if (f->n > 3)
			return -EBADMSG;
		return f->n == 3 ? number(f, 2, &r->reason) : 0;
	}
	if (r->op == BL_PDN_IFST)
		return ifst(f, r);
	if (!(r->op == BL_PDN_ADDR && same(f->v[1], "addr")) &&
	    !(r->op == BL_PDN_MTU && same(f->v[1], "mtu")))
		return -ENOMSG;
	if (f->n != 4)
		return -EBADMSG;
	ret = number(f, 2, &type);
	if (ret)
		return ret;
	if (r->op == BL_PDN_ADDR) {
		/* +3de7d8, unlike ifst, IPv6 here is 5. */
		if (type != 1 && type != 5)
			return -EPROTONOSUPPORT;
		r->kind = BL_PDN_ADDRESS;
		r->family = type == 1 ? BL_PDN_V4 : BL_PDN_V6;
		return address_field(&r->ip, f->v[3], ADDR_LOCAL, r->family);
	}
	/* +3cf8d8. The MTU query uses 1,2 for IPv4,IPv6. */
	if (type != 1 && type != 2)
		return -EPROTONOSUPPORT;
	r->kind = BL_PDN_LINK_MTU;
	r->family = type == 1 ? BL_PDN_V4 : BL_PDN_V6;
	return number(f, 3, type == 1 ? &r->mtu4 : &r->mtu6);
}

static int parse_payload(struct span s, struct bl_pdn_reply *r)
{
	struct fields f;
	int ret;

	switch (r->op) {
	case BL_PDN_LIMITS:
		if (!take(&s, "+CGDCONT:"))
			return -ENOMSG;
		ret = split(s, &f);
		return ret ? ret : limits(&f, r);
	case BL_PDN_LIST:
		if (!take(&s, "+CGACT:"))
			return -ENOMSG;
		ret = split(s, &f);
		if (ret || f.n != 2)
			return ret ? ret : -EBADMSG;
		r->kind = BL_PDN_CGACT;
		ret = number(&f, 0, &r->aid);
		return ret ? ret : decimal(f.v[1], 1, &r->active);
	case BL_PDN_BEARER:
		if (!take(&s, "+CGCONTRDP:"))
			return -ENOMSG;
		ret = split(s, &f);
		return ret ? ret : bearer(&f, r);
	case BL_PDN_DEACTIVATE:
	case BL_PDN_ACTIVATE:
		if (!take(&s, "+CGEV:"))
			return -ENOMSG;
		return cgev(s, r);
	case BL_PDN_ALLOW:
	case BL_PDN_DISALLOW:
	case BL_PDN_EIAREG:
	case BL_PDN_ECCAUSE:
		/* No payload in these exchanges. Final result is external. */
		return -ENOMSG;
	case BL_PDN_URC:
		/* +408184 and +40823c. Do not retain network-specific fields
		 * or infer an AID from a rejection or an attach indication.
		 */
		if (take(&s, "+EIAREG: ME ATTACH") || take(&s, "+ECCAUSE:")) {
			r->kind = BL_PDN_RECHECK;
			return 0;
		}
		if (take(&s, "+CGEV:"))
			return cgev(s, r);
		/* fall through */
	case BL_PDN_MTU:
	case BL_PDN_ADDR:
	case BL_PDN_IFST:
		if (!take(&s, "+EPDN:"))
			return -ENOMSG;
		ret = split(s, &f);
		return ret ? ret : epdn(&f, r);
	default:
		return -EINVAL;
	}
}

int bl_pdn_parse(enum bl_pdn_op op, const char *line, size_t len,
		 struct bl_pdn_reply *out)
{
	struct span s = { line, len };
	struct bl_pdn_reply r = blank(op);
	size_t i;
	int ret;

	if (!out)
		return -EINVAL;
	*out = r;
	if (!line || !len || bl_pdn_role(op) < 0)
		return -EINVAL;
	if (len > LINE_MAX_BYTES)
		return -EMSGSIZE;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)line[i];

		if ((c < ' ' && c != '\t') || c > 126)
			return -EBADMSG;
	}
	trim(&s);
	ret = parse_payload(s, &r);
	if (!ret)
		*out = r;
	return ret;
}

static void finish(struct bl_pdn_context *c)
{
	c->active = false;
	c->released = true;
	c->have_ifst = false;
	c->have_bearer = false;
	/* Preserve the binding for a late matching EIF down. */
	c->mtu = c->mtu4 = c->mtu6 = -1;
	empty_ip(&c->ip);
}

static int merge_one(struct bl_pdn_context *c, const struct bl_pdn_reply *r)
{
	if (c->released)
		return -ESTALE;
	if (r->op == BL_PDN_ACTIVATE && r->kind == BL_PDN_ME_ACT) {
		if (c->candidate)
			return -EALREADY;
		if (r->aid < 0 || r->emergency > 0)
			return -EOPNOTSUPP;
		*c = (struct bl_pdn_context){
			.candidate = true, .aid = r->aid,
			.trans_id = -1, .net_if = -1, .bearer = -1, .rat = -1,
			.mtu = -1, .mtu4 = -1, .mtu6 = -1,
		};
		empty_ip(&c->ip);
		return 0;
	}
	if (!c->candidate)
		return -ENODATA;
	if (r->kind == BL_PDN_RECHECK)
		return -EAGAIN;
	if (r->aid != c->aid)
		return -EXDEV;
	if (r->op == BL_PDN_URC) {
		if (r->kind != BL_PDN_NW_DEACT && r->kind != BL_PDN_ME_DEACT)
			return -EAGAIN;
		finish(c);
		return 0;
	}
	switch (r->kind) {
	case BL_PDN_ME_DEACT:
		if (r->op != BL_PDN_DEACTIVATE)
			return -EPROTO;
		finish(c);
		return 0;
	case BL_PDN_CGACT:
		if (r->op != BL_PDN_LIST || (r->active != 0 && r->active != 1))
			return -EPROTO;
		if (!r->active)
			finish(c);
		else
			c->active = true;
		return 0;
	case BL_PDN_NEW:
	case BL_PDN_UPDATE:
		if (r->op != BL_PDN_IFST || r->net_if < 0 ||
		    r->net_if != ccmni_number(r->trans_id) ||
		    r->family < BL_PDN_V4 || r->family > BL_PDN_V4V6)
			return -EPROTO;
		if (r->kind == BL_PDN_NEW) {
			if (c->have_ifst)
				return -EALREADY;
			c->trans_id = r->trans_id;
			c->net_if = r->net_if;
			c->rat = r->rat;
			c->mtu = r->mtu;
			c->have_ifst = true;
		} else {
			/* +3cea5c. "update" alone is not a new binding. */
			if (!c->have_ifst || c->trans_id != r->trans_id)
				return -EXDEV;
			if (c->family != r->family)
				return -ESTALE;
		}
		c->family = r->family;
		break;
	case BL_PDN_CGCONTRDP: {
		struct bl_pdn_ip endpoints = r->ip;

		if (r->op != BL_PDN_BEARER || !c->have_ifst)
			return -EPROTO;
		if (c->bearer >= 0 && r->bearer >= 0 && c->bearer != r->bearer)
			return -EXDEV;
		if (r->bearer >= 0)
			c->bearer = r->bearer;
		/* The RIL takes local addresses from EPDN. A matching bearer
		 * may refine their prefixes but cannot invent the local IP.
		 */
		endpoints.have_v4 &= c->ip.have_v4;
		endpoints.have_v6 &= c->ip.have_v6;
		endpoints.have_ll6 &= c->ip.have_ll6;
		c->have_bearer = true;
		return merge_ip(&c->ip, &endpoints);
	}
	case BL_PDN_ADDRESS:
		if (r->op != BL_PDN_ADDR || !c->have_ifst)
			return -EPROTO;
		if (r->family != c->family && c->family != BL_PDN_V4V6)
			return -EAFNOSUPPORT;
		break;
	case BL_PDN_LINK_MTU:
		if (r->op != BL_PDN_MTU || !c->have_ifst)
			return -EPROTO;
		if (r->family == BL_PDN_V4)
			c->mtu4 = r->mtu4;
		else if (r->family == BL_PDN_V6)
			c->mtu6 = r->mtu6;
		else
			return -EPROTO;
		return 0;
	case BL_PDN_ERROR:
		return -EIO;
	default:
		return -ENOMSG;
	}
	return merge_ip(&c->ip, &r->ip);
}

int bl_pdn_merge(struct bl_pdn_context *ctx, const struct bl_pdn_reply *r)
{
	struct bl_pdn_context next;
	int ret;

	if (!ctx || !r)
		return -EINVAL;
	next = *ctx;
	ret = merge_one(&next, r);
	if (!ret)
		*ctx = next;
	return ret;
}

/* EEA +367980..+367a88. There may be two entries in the activation
 * vector, one for each family, but both use one full transaction ID.
 * Keep all original context records for active-list and teardown checks.
 */
int bl_pdn_shared_link(struct bl_pdn_context *out, const struct bl_pdn_context *first,
		       const struct bl_pdn_context *second)
{
	struct bl_pdn_context joined;
	const struct bl_pdn_context *v4, *v6;
	int ret;

	if (!out || !first || !second || first == out || second == out)
		return -EINVAL;
	if (!first->candidate || !second->candidate || first->released || second->released)
		return -ESTALE;
	if (!first->have_ifst || !second->have_ifst)
		return -EAGAIN;
	if (first->aid < 0 || second->aid < 0 || first->aid == second->aid ||
	    first->net_if < 0 || first->net_if != second->net_if ||
	    first->net_if != ccmni_number(first->trans_id) ||
	    first->trans_id != second->trans_id)
		return -EXDEV;
	v4 = first->family == BL_PDN_V4 ? first : second;
	v6 = v4 == first ? second : first;
	if (v4->family != BL_PDN_V4 || v6->family != BL_PDN_V6 ||
	    v4->ip.have_v6 || v4->ip.have_ll6 || v6->ip.have_v4)
		return -EAFNOSUPPORT;
	joined = *first;
	joined.family = BL_PDN_V4V6;
	joined.active = first->active && second->active;
	joined.have_bearer = first->have_bearer && second->have_bearer;
	joined.bearer = -1;
	if (first->rat != second->rat)
		joined.rat = -1;
	joined.mtu = -1;
	joined.mtu4 = v4->mtu4 > 0 ? v4->mtu4 : v4->mtu;
	joined.mtu6 = v6->mtu6 > 0 ? v6->mtu6 : v6->mtu;
	ret = merge_ip(&joined.ip, &second->ip);
	if (ret)
		return ret;
	if (out->have_ifst) {
		/* Preserve a matching early EIF address, never silently replace
		 * it with a conflicting EPDN value. A rebind needs a fresh owner.
		 */
		if (out->released || out->trans_id != joined.trans_id ||
		    out->net_if != joined.net_if || out->aid != joined.aid ||
		    out->family != joined.family)
			return -ESTALE;
		ret = merge_ip(&joined.ip, &out->ip);
		if (ret)
			return ret;
	}
	*out = joined;
	return 0;
}

int bl_pdn_ready(const struct bl_pdn_context *ctx, enum bl_pdn_family wanted)
{
	unsigned int got = 0;

	if (!ctx || (unsigned int)wanted > BL_PDN_V4V6)
		return -EINVAL;
	if (ctx->released)
		return -ESTALE;
	if (!ctx->candidate || !ctx->have_ifst || !ctx->have_bearer || !ctx->active)
		return -EAGAIN;
	if (ctx->net_if < 0 || ctx->net_if != ccmni_number(ctx->trans_id))
		return -EXDEV;
	if (ctx->ip.have_v4 && (ctx->family & BL_PDN_V4))
		got |= BL_PDN_V4;
	if (ctx->ip.have_v6 && (ctx->family & BL_PDN_V6))
		got |= BL_PDN_V6;
	if (!got || (got & wanted) != (unsigned int)wanted)
		return -EADDRNOTAVAIL;
	return 0;
}

/*
 * The shared NetAgent channel is not the slot's DATA channel. Its IPv6
 * wire format is sixteen hexadecimal bytes separated by colons, unlike
 * the decimal EPDN address. No subnet is present in that field.
 */
static int hex_value(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int eif_v6(struct span s, struct bl_pdn_ip *ip)
{
	struct in6_addr addr;
	unsigned int i;

	if (s.n != 47)
		return -EBADMSG;
	for (i = 0; i < 16; i++) {
		int hi = hex_value(s.p[3 * i]);
		int lo = hex_value(s.p[3 * i + 1]);

		if (hi < 0 || lo < 0 || (i < 15 && s.p[3 * i + 2] != ':'))
			return -EBADMSG;
		addr.s6_addr[i] = (unsigned char)((hi << 4) | lo);
	}
	if (IN6_IS_ADDR_MULTICAST(&addr) || IN6_IS_ADDR_V4MAPPED(&addr) ||
	    IN6_IS_ADDR_LOOPBACK(&addr) || IN6_IS_ADDR_UNSPECIFIED(&addr))
		return -EADDRNOTAVAIL;
	if (IN6_IS_ADDR_LINKLOCAL(&addr)) {
		ip->have_ll6 = true;
		ip->ll6 = addr;
	} else {
		ip->have_v6 = true;
		ip->v6 = addr;
	}
	return 0;
}

static int eif_payload(const struct fields *f, struct bl_eif_event *e)
{
	unsigned int index = 3;
	int family, ret;

	if (f->n < 2)
		return -EBADMSG;
	if (same(f->v[1], "ifup"))
		e->kind = BL_EIF_IFUP;
	else if (same(f->v[1], "ifdown"))
		e->kind = BL_EIF_IFDOWN;
	else if (same(f->v[1], "ifchg"))
		e->kind = BL_EIF_IFCHG;
	else if (same(f->v[1], "mtu"))
		e->kind = BL_EIF_MTU;
	else
		return -ENOMSG;
	ret = number(f, 0, &e->trans_id);
	if (ret)
		return ret;
	e->net_if = ccmni_number(e->trans_id);
	if (e->net_if < 0)
		return e->net_if;
	if (e->kind == BL_EIF_MTU) {
		if (f->n != 3)
			return -EBADMSG;
		ret = number(f, 2, &e->mtu);
		if (ret)
			return ret;
		return e->mtu >= 68 && e->mtu <= 1500 ? 0 : -ERANGE;
	}
	if (e->kind == BL_EIF_IFDOWN) {
		if (f->n != 2 && f->n != 3)
			return -EBADMSG;
		return f->n == 3 && f->v[2].n ? number(f, 2, &e->reason) : 0;
	}
	/* +44d8dc uses base 16. MD +18a57e4..+18a5830 emits 1,2,3. */
	if (f->n < 5 || f->v[2].n != 1)
		return -EBADMSG;
	ret = number(f, 2, &family);
	if (ret || family < BL_PDN_V4 || family > BL_PDN_V4V6)
		return -EPROTONOSUPPORT;
	e->family = (enum bl_pdn_family)family;
	if (f->n != (family == BL_PDN_V4V6 ? 6U : 5U))
		return -EBADMSG;
	if (family & BL_PDN_V4) {
		ret = address_field(&e->ip, f->v[index++], ADDR_LOCAL, BL_PDN_V4);
		if (ret)
			return ret;
		if (!e->ip.have_v4 || e->ip.prefix4 != -1)
			return -EADDRNOTAVAIL;
	}
	if (family & BL_PDN_V6) {
		ret = eif_v6(f->v[index++], &e->ip);
		if (ret)
			return ret;
	}
	return number(f, index, &e->reason);
}

int bl_eif_parse(const char *line, size_t len, struct bl_eif_event *out)
{
	struct bl_eif_event e = {
		.trans_id = -1, .net_if = -1, .mtu = -1, .reason = -1,
	};
	struct span s = { line, len };
	struct fields f;
	size_t i;
	int ret;

	if (!out)
		return -EINVAL;
	empty_ip(&e.ip);
	*out = e;
	if (!line || !len)
		return -EINVAL;
	if (len > LINE_MAX_BYTES)
		return -EMSGSIZE;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)line[i];

		if ((c < ' ' && c != '\t') || c > 126)
			return -EBADMSG;
	}
	trim(&s);
	if (!take(&s, "+EIF:"))
		return -ENOMSG;
	ret = split(s, &f);
	if (!ret)
		ret = eif_payload(&f, &e);
	if (!ret)
		*out = e;
	return ret;
}

static bool matches_v4(const struct bl_pdn_ip *actual, const struct bl_pdn_ip *event)
{
	return actual->have_v4 && event->have_v4 &&
		actual->v4.s_addr == event->v4.s_addr;
}

static bool matches_v6(const struct bl_pdn_ip *actual, const struct bl_pdn_ip *event)
{
	if (event->have_ll6)
		return actual->have_ll6 &&
		       !memcmp(&actual->ll6, &event->ll6, sizeof(event->ll6));
	return actual->have_v6 && event->have_v6 &&
	       !memcmp(&actual->v6, &event->v6, sizeof(event->v6));
}

/* +4269c8..+426ca4. The two data sources are independent. Do not ACK
 * the receipt of an event as success configuring the interface. No
 * fallback to matching only the suffix of trans_id is permitted.
 */
static int eif_up(const struct bl_eif_event *e, const struct bl_pdn_context *c,
		  const struct bl_eif_link *link)
{
	if (!c->have_ifst || c->released || !link->up || link->cleared)
		return -EAGAIN;
	if (e->family < BL_PDN_V4 || e->family > BL_PDN_V4V6 ||
	    (c->family & e->family) != e->family)
		return -EAFNOSUPPORT;
	if ((e->family & BL_PDN_V4) &&
	    (!matches_v4(&link->ip, &e->ip) ||
	     (c->ip.have_v4 && !matches_v4(&c->ip, &e->ip))))
		return -EADDRNOTAVAIL;
	if (e->family & BL_PDN_V6) {
		bool same_scope = e->ip.have_ll6 ? c->ip.have_ll6 : c->ip.have_v6;

		if (!matches_v6(&link->ip, &e->ip) ||
		    (same_scope && !matches_v6(&c->ip, &e->ip)))
			return -EADDRNOTAVAIL;
		if (link->mtu < 1280)
			return -EMSGSIZE;
	}
	return 0;
}

int bl_eif_ifst(char *out, size_t cap, const struct bl_eif_event *e,
		const struct bl_pdn_context *c, const struct bl_eif_link *link)
{
	char tmp[BL_PDN_COMMAND_MAX];
	const char *state;
	int type, ret;

	if (!out || !cap)
		return -EINVAL;
	out[0] = '\0';
	if (!e || !c || !link)
		return -EINVAL;
	if (e->kind != BL_EIF_IFUP && e->kind != BL_EIF_IFDOWN)
		return -EOPNOTSUPP;
	if (!c->candidate || c->aid < 0 || e->net_if < 0 ||
	    e->net_if != ccmni_number(e->trans_id) || c->trans_id != e->trans_id ||
	    c->net_if != e->net_if || link->net_if != e->net_if)
		return -EXDEV;
	if (!link->verified)
		return -EAGAIN;
	if (link->mtu < 68 || link->mtu > 1500 || link->expected_mtu < 0 ||
	    (link->expected_mtu && link->expected_mtu != link->mtu))
		return -EMSGSIZE;
	if (e->kind == BL_EIF_IFUP) {
		ret = eif_up(e, c, link);
		if (ret)
			return ret;
		state = "up";
		type = e->family;
	} else {
		if (link->up || !link->cleared || link->ip.have_v4 ||
		    link->ip.have_v6 || link->ip.have_ll6)
			return -EBUSY;
		state = "down";
		type = 0;
	}
	/* +42d1f4 recovers full trans_id. +44f6bc formats command 1. */
	ret = snprintf(tmp, sizeof(tmp), "AT+EIF=%d, \"ifst\", \"%s\", %d",
		       e->trans_id, state, type);
	if (ret < 0)
		return -EINVAL;
	if ((size_t)ret >= cap || (size_t)ret >= sizeof(tmp))
		return -ENOSPC;
	memcpy(out, tmp, (size_t)ret + 1);
	return 0;
}
