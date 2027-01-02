// SPDX-License-Identifier: GPL-2.0-only
/* Small NETLINK_NETFILTER transport for the fixed policy in filter.c.
 * Each change is one generation-guarded transaction. Linux 4.19 has
 * table handles but no NFT_TABLE_F_OWNER, so retain creation receipts,
 * re-read before deletion and never send an unqualified DELTABLE.
 */
#define _GNU_SOURCE
#include "nft.h"
#include <errno.h>
#include <linux/netfilter/nf_conntrack_common.h>
#include <linux/netfilter/nfnetlink_conntrack.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct channel {
	struct lan_batch tx;
	_Alignas(8) unsigned char rx[65536];
	int fd;
	uint32_t port;
};

static void message(struct lan_batch *b, uint16_t type, uint16_t flags,
		    uint8_t family, uint16_t id)
{
	struct nfgenmsg *gen;
	size_t len = NLMSG_LENGTH(sizeof(*gen));

	if (b->error)
		return;
	if (b->depth || len > sizeof(b->bytes) - b->length) {
		b->error = -EOVERFLOW;
		return;
	}
	b->head = (struct nlmsghdr *)(b->bytes + b->length);
	*b->head = (struct nlmsghdr){
		.nlmsg_len = len, .nlmsg_type = type, .nlmsg_flags = NLM_F_REQUEST | flags,
		.nlmsg_seq = ++b->sequence,
	};
	gen = NLMSG_DATA(b->head);
	*gen = (struct nfgenmsg){ .nfgen_family = family, .version = NFNETLINK_V0,
				 .res_id = htons(id) };
	b->length += len;
}

void lan_nft_msg(struct lan_batch *b, uint16_t op, uint16_t flags)
{
	message(b, LAN_NFT_TYPE(op), flags, op == NFT_MSG_GETGEN ? AF_UNSPEC : AF_INET, 0);
}

void lan_nft_put(struct lan_batch *b, uint16_t type, const void *data, size_t size)
{
	size_t len = NLA_HDRLEN + size, step = NLA_ALIGN(len);
	struct nlattr *a;

	if (b->error)
		return;
	if (!b->head || size > UINT16_MAX - NLA_HDRLEN ||
	    step > sizeof(b->bytes) - b->length) {
		b->error = -EOVERFLOW;
		return;
	}
	a = (struct nlattr *)(b->bytes + b->length);
	memset(a, 0, step);
	a->nla_type = type;
	a->nla_len = len;
	if (size)
		memcpy((unsigned char *)a + NLA_HDRLEN, data, size);
	b->head->nlmsg_len += step;
	b->length += step;
}

void lan_nft_str(struct lan_batch *b, uint16_t type, const char *text)
{
	lan_nft_put(b, type, text, strlen(text) + 1);
}

void lan_nft_u32(struct lan_batch *b, uint16_t type, uint32_t host)
{
	uint32_t net = htonl(host);

	lan_nft_put(b, type, &net, sizeof(net));
}

void lan_nft_nest(struct lan_batch *b, uint16_t type)
{
	if (b->depth >= sizeof(b->nest) / sizeof(b->nest[0])) {
		b->error = -EOVERFLOW;
		return;
	}
	b->nest[b->depth++] = b->length;
	lan_nft_put(b, type | NLA_F_NESTED, NULL, 0);
}

void lan_nft_end(struct lan_batch *b)
{
	size_t pos;
	struct nlattr *a;

	if (b->error)
		return;
	if (!b->depth) {
		b->error = -EINVAL;
		return;
	}
	pos = b->nest[--b->depth];
	a = (struct nlattr *)(b->bytes + pos);
	a->nla_len = b->length - pos;
}

static int open_channel(struct channel *c)
{
	struct sockaddr_nl me = { .nl_family = AF_NETLINK };
	socklen_t len = sizeof(me);

	c->fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_NETFILTER);
	if (c->fd < 0)
		return -errno;
	if (bind(c->fd, (struct sockaddr *)&me, sizeof(me)) ||
	    getsockname(c->fd, (struct sockaddr *)&me, &len))
		return -errno;
	if (len != sizeof(me) || me.nl_family != AF_NETLINK || !me.nl_pid || me.nl_groups)
		return -EPROTO;
	c->port = me.nl_pid;
	return 0;
}

static int transmit(struct channel *c)
{
	const struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	struct lan_batch *b = &c->tx;
	ssize_t n;

	if (b->error || b->depth || !b->length)
		return b->error ? b->error : -EINVAL;
	n = sendto(c->fd, b->bytes, b->length, 0, (const struct sockaddr *)&kernel,
		   sizeof(kernel));
	return n < 0 ? -errno : (size_t)n == b->length ? 0 : -EIO;
}

static int receive(struct channel *c, size_t *length)
{
	struct sockaddr_nl from = { 0 };
	struct iovec iov = { .iov_base = c->rx, .iov_len = sizeof(c->rx) };
	struct msghdr msg = {
		.msg_name = &from, .msg_namelen = sizeof(from),
		.msg_iov = &iov, .msg_iovlen = 1,
	};
	struct pollfd pfd = { .fd = c->fd, .events = POLLIN };
	int ret = poll(&pfd, 1, 600);
	ssize_t n;

	if (ret <= 0)
		return ret < 0 ? -errno : -ETIMEDOUT;
	n = recvmsg(c->fd, &msg, 0);
	if (n < 0)
		return -errno;
	if (!n || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
	    msg.msg_namelen != sizeof(from) || from.nl_family != AF_NETLINK ||
	    from.nl_pid || from.nl_groups)
		return -EPROTO;
	*length = (size_t)n;
	return 0;
}

static int validate(const struct channel *c, const struct nlmsghdr *h, size_t left,
		    uint32_t seq)
{
	if (left < NLMSG_HDRLEN || h->nlmsg_len < NLMSG_HDRLEN ||
	    h->nlmsg_len > left || NLMSG_ALIGN(h->nlmsg_len) > left ||
	    h->nlmsg_seq != seq || (h->nlmsg_pid && h->nlmsg_pid != c->port) ||
	    (h->nlmsg_flags & NLM_F_DUMP_INTR))
		return -EBADMSG;
	if (h->nlmsg_type == NLMSG_ERROR) {
		struct nlmsgerr e;

		if (h->nlmsg_len < NLMSG_LENGTH(sizeof(e)))
			return -EBADMSG;
		memcpy(&e, NLMSG_DATA(h), sizeof(e));
		if (e.error > 0 || e.msg.nlmsg_seq != seq)
			return -EPROTO;
		return e.error;
	}
	return 0;
}

static int single(struct channel *c, uint32_t seq, uint16_t type)
{
	const struct nlmsghdr *h = (const struct nlmsghdr *)c->rx;
	size_t len = 0;
	int ret = receive(c, &len);

	if (!ret)
		ret = validate(c, h, len, seq);
	if (ret)
		return ret;
	if (h->nlmsg_type != type || NLMSG_ALIGN(h->nlmsg_len) != len)
		return -EPROTO;
	if (type != NLMSG_ERROR) {
		const struct nfgenmsg *gen = NLMSG_DATA(h);

		if (h->nlmsg_len < NLMSG_LENGTH(sizeof(*gen)) ||
		    gen->version != NFNETLINK_V0 ||
		    gen->nfgen_family != (type == LAN_NFT_TYPE(NFT_MSG_NEWGEN) ?
					  AF_UNSPEC : AF_INET))
			return -EBADMSG;
	}
	return 0;
}

#define ATTR_OFFSET NLMSG_LENGTH(sizeof(struct nfgenmsg))

static const struct nlattr *attribute(const unsigned char *bytes, size_t size, uint16_t key)
{
	size_t offset = 0;
	const struct nlattr *found = NULL;

	while (offset < size) {
		const struct nlattr *a = (const struct nlattr *)(bytes + offset);
		size_t left = size - offset;

		if (left < NLA_HDRLEN || a->nla_len < NLA_HDRLEN ||
		    (size_t)NLA_ALIGN(a->nla_len) > left)
			return NULL;
		if ((a->nla_type & NLA_TYPE_MASK) == key) {
			if (found)
				return NULL;
			found = a;
		}
		offset += NLA_ALIGN(a->nla_len);
	}
	return found;
}

static const struct nlattr *top(const struct nlmsghdr *h, uint16_t key)
{
	if (h->nlmsg_len < ATTR_OFFSET)
		return NULL;
	return attribute((const unsigned char *)h + ATTR_OFFSET, h->nlmsg_len - ATTR_OFFSET, key);
}

static const void *field(const struct nlmsghdr *h, uint16_t key, size_t len)
{
	const struct nlattr *a = top(h, key);

	if (!a || a->nla_len != NLA_HDRLEN + len)
		return NULL;
	return (const unsigned char *)a + NLA_HDRLEN;
}

static int query(struct channel *c, uint16_t op, uint16_t answer, const char *chain)
{
	struct lan_batch *b = &c->tx;
	int ret;

	b->length = 0;
	lan_nft_msg(b, op, 0);
	if (op == NFT_MSG_GETTABLE)
		lan_nft_str(b, NFTA_TABLE_NAME, b->name);
	if (op == NFT_MSG_GETCHAIN) {
		lan_nft_str(b, NFTA_CHAIN_TABLE, b->name);
		lan_nft_str(b, NFTA_CHAIN_NAME, chain);
	}
	ret = transmit(c);
	return ret ? ret : single(c, b->sequence, LAN_NFT_TYPE(answer));
}

static int generation(struct channel *c, uint32_t *id)
{
	const void *p;
	uint32_t net;
	int ret = query(c, NFT_MSG_GETGEN, NFT_MSG_NEWGEN, NULL);

	if (ret)
		return ret;
	p = field((const struct nlmsghdr *)c->rx, NFTA_GEN_ID, sizeof(net));
	if (!p)
		return -EBADMSG;
	memcpy(&net, p, sizeof(net));
	*id = ntohl(net);
	return *id ? 0 : -EPROTO;
}

static int table(struct channel *c, struct lan_filter *f, unsigned int chains)
{
	const struct nlmsghdr *h = (const struct nlmsghdr *)c->rx;
	const void *name, *id, *flags, *use;
	uint32_t zero = 0, expected = htonl(chains);
	uint64_t handle;
	size_t len = strlen(f->name) + 1;
	int ret = query(c, NFT_MSG_GETTABLE, NFT_MSG_NEWTABLE, NULL);

	if (ret)
		return ret;
	name = field(h, NFTA_TABLE_NAME, len);
	id = field(h, NFTA_TABLE_HANDLE, sizeof(handle));
	flags = field(h, NFTA_TABLE_FLAGS, sizeof(zero));
	use = field(h, NFTA_TABLE_USE, sizeof(expected));
	if (!name || memcmp(name, f->name, len) || !id || !flags || !use)
		return -EBADMSG;
	memcpy(&handle, id, sizeof(handle));
	if (!handle)
		return -EBADMSG;
	if (f->handle && f->handle != handle)
		return -ENOENT; /* the old table is gone, never touch the successor */
	if (memcmp(flags, &zero, sizeof(zero)) || memcmp(use, &expected, sizeof(expected)))
		return -ESTALE;
	f->handle = handle; /* opaque network-order handle */
	return 0;
}

/* No dynamic counters in this policy. Keep the kernel's exact serialized
 * chain and rule attributes, excluding changing seq/generation headers.
 * A change in another table can then be distinguished from one in ours.
 */
static int record(struct lan_filter *f, const struct nlmsghdr *h, size_t *pos)
{
	const unsigned char *bytes = (const unsigned char *)h + ATTR_OFFSET;
	size_t n = h->nlmsg_len - ATTR_OFFSET;

	if (!n || n > sizeof(f->receipt) - *pos)
		return -EOVERFLOW;
	if (f->length) {
		if (*pos + n > f->length || memcmp(f->receipt + *pos, bytes, n))
			return -ESTALE;
	} else {
		memcpy(f->receipt + *pos, bytes, n);
	}
	*pos += n;
	return 0;
}

typedef int (*consumer)(const struct nlmsghdr *h, void *context);

static int read_dump(struct channel *c, uint16_t type, consumer consume, void *context)
{
	struct lan_batch *b = &c->tx;
	int ret = transmit(c);

	if (ret)
		return ret;
	for (;;) {
		size_t left = 0, offset = 0;

		ret = receive(c, &left);
		if (ret)
			return ret;
		while (left) {
			const struct nlmsghdr *h = (const struct nlmsghdr *)(c->rx + offset);
			const struct nfgenmsg *gen;
			size_t step;

			ret = validate(c, h, left, b->sequence);
			if (ret)
				return ret;
			step = NLMSG_ALIGN(h->nlmsg_len);
			if (h->nlmsg_type == NLMSG_DONE) {
				int status = 0;

				if (step != left || h->nlmsg_len != NLMSG_LENGTH(sizeof(status)))
					return -EBADMSG;
				memcpy(&status, NLMSG_DATA(h), sizeof(status));
				return status <= 0 ? status : -EPROTO;
			}
			gen = NLMSG_DATA(h);
			if (h->nlmsg_type != type ||
			    h->nlmsg_len < ATTR_OFFSET || gen->nfgen_family != AF_INET ||
			    gen->version != NFNETLINK_V0)
				return -ESTALE;
			ret = consume(h, context);
			if (ret)
				return ret;
			offset += step;
			left -= step;
		}
	}
}

struct rule_dump {
	struct lan_filter *filter;
	size_t *pos;
	unsigned int count;
};

static int record_rule(const struct nlmsghdr *h, void *context)
{
	struct rule_dump *d = context;
	struct lan_filter *f = d->filter;
	const char *name = field(h, NFTA_RULE_TABLE, strlen(f->name) + 1);

	if (!name || memcmp(name, f->name, strlen(f->name) + 1) || ++d->count > f->rules)
		return -ESTALE;
	return record(f, h, d->pos);
}

static int dump_rules(struct channel *c, struct lan_filter *f, size_t *pos)
{
	struct rule_dump d = { .filter = f, .pos = pos };
	struct lan_batch *b = &c->tx;
	int ret;

	b->length = 0;
	lan_nft_msg(b, NFT_MSG_GETRULE, NLM_F_DUMP);
	lan_nft_str(b, NFTA_RULE_TABLE, f->name);
	ret = read_dump(c, LAN_NFT_TYPE(NFT_MSG_NEWRULE), record_rule, &d);
	return ret ? ret : d.count == f->rules ? 0 : -ESTALE;
}

#define CT_TYPE(op) ((NFNL_SUBSYS_CTNETLINK << 8) | (op))

struct flow_dump {
	const struct lan_state *s;
	struct channel *writer;
	int64_t deadline;
	bool seen;
};

static int64_t milliseconds(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return -1;
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static const struct nlattr *nested(const struct nlattr *a, uint16_t key)
{
	if (!a)
		return NULL;
	return attribute((const unsigned char *)a + NLA_HDRLEN, a->nla_len - NLA_HDRLEN, key);
}

static bool number(const struct nlattr *a, uint32_t *value)
{
	uint32_t raw;

	if (!a || a->nla_len != NLA_HDRLEN + sizeof(raw))
		return false;
	memcpy(&raw, (const unsigned char *)a + NLA_HDRLEN, sizeof(raw));
	*value = ntohl(raw);
	return true;
}

/* Linux 4.19 treats a tuple-less CT_DELETE as a flush. A mark is used
 * only to narrow a read. Delete by the exact original tuple AND the
 * kernel ID after validating the addresses in both directions.
 */
static int flow(const struct nlmsghdr *h, void *context)
{
	struct flow_dump *d = context;
	const struct nlattr *orig = top(h, CTA_TUPLE_ORIG);
	const struct nlattr *reply = top(h, CTA_TUPLE_REPLY);
	const struct nlattr *ip = nested(orig, CTA_TUPLE_IP);
	const struct nlattr *rev = nested(reply, CTA_TUPLE_IP);
	const void *id = field(h, CTA_ID, sizeof(uint32_t));
	uint32_t src, dst, mark, status, peer, reverse;
	struct lan_batch *b;
	int64_t now;
	int ret;

	if (!d->writer)
		return -EEXIST; /* mark already in use before installation */
	if (!number(top(h, CTA_MARK), &mark) || mark != d->s->filter.mark ||
	    !number(top(h, CTA_STATUS), &status) || (status & IPS_DST_NAT) ||
	    !number(nested(ip, CTA_IP_V4_SRC), &src) ||
	    !number(nested(ip, CTA_IP_V4_DST), &peer) ||
	    !number(nested(rev, CTA_IP_V4_SRC), &reverse) || reverse != peer ||
	    !number(nested(rev, CTA_IP_V4_DST), &dst) ||
	    !id || !orig || !nested(orig, CTA_TUPLE_PROTO) || top(h, CTA_ZONE) ||
	    nested(orig, CTA_TUPLE_ZONE) || nested(reply, CTA_TUPLE_ZONE))
		return -ESTALE;
	if (status & IPS_SRC_NAT) {
		if (!d->s->mobile.ifindex || dst != d->s->mobile.address ||
		    src < LAN_FIRST || src > LAN_LAST)
			return -ESTALE;
	} else if (src != LAN_HOST || dst != LAN_HOST || peer < LAN_FIRST || peer > LAN_LAST) {
		return -ESTALE;
	}
	now = milliseconds();
	if (now < 0 || now >= d->deadline)
		return -EAGAIN; /* bound one stop attempt, retry the remainder */
	d->seen = true;
	b = &d->writer->tx;
	b->length = 0;
	message(b, CT_TYPE(IPCTNL_MSG_CT_DELETE), NLM_F_ACK, AF_INET, 0);
	lan_nft_put(b, CTA_TUPLE_ORIG | NLA_F_NESTED,
		    (const unsigned char *)orig + NLA_HDRLEN, orig->nla_len - NLA_HDRLEN);
	lan_nft_put(b, CTA_ID, id, sizeof(uint32_t));
	if (b->error || !b->head || !top(b->head, CTA_TUPLE_ORIG) ||
	    !field(b->head, CTA_ID, sizeof(uint32_t)))
		return -EPROTO;
	ret = transmit(d->writer);
	if (!ret)
		ret = single(d->writer, b->sequence, NLMSG_ERROR);
	return ret == -ENOENT ? 0 : ret;
}

static int list_flows(struct channel *c, struct flow_dump *d)
{
	struct lan_batch *b = &c->tx;

	d->seen = false;
	b->length = 0;
	message(b, CT_TYPE(IPCTNL_MSG_CT_GET), NLM_F_DUMP, AF_INET, 0);
	lan_nft_u32(b, CTA_MARK, d->s->filter.mark);
	lan_nft_u32(b, CTA_MARK_MASK, UINT32_MAX);
	return read_dump(c, CT_TYPE(IPCTNL_MSG_CT_NEW), flow, d);
}

int lan_flows_clear(struct lan_state *s)
{
	struct flow_dump d = { .s = s };
	struct channel *c;
	int ret;

	if (!s->tracked)
		return 0;
	if (s->forward >= 0 || s->reverse >= 0 || !s->filter.mark)
		return -EBUSY;
	c = calloc(2, sizeof(*c));
	if (!c)
		return -ENOMEM;
	c[1].fd = -1;
	ret = open_channel(c);
	if (!ret)
		ret = open_channel(c + 1);
	if (!ret) {
		d.writer = c + 1;
		d.deadline = milliseconds() + 1500;
		ret = list_flows(c, &d);
		if (!ret && d.seen) {
			d.writer = NULL;
			ret = list_flows(c, &d);
		}
	}
	if (c[0].fd >= 0)
		close(c[0].fd);
	if (c[1].fd >= 0)
		close(c[1].fd);
	wl_wipe(c, 2 * sizeof(*c));
	free(c);
	if (!ret)
		s->tracked = false;
	return ret;
}

static int inspect(struct channel *c, struct lan_state *s, bool removing)
{
	static const char *const chains[] = {
		"guard", "origin", "host", "transit", "source", "translated",
	};
	const unsigned int count = s->mobile.ifindex ? 6U : 4U;
	struct lan_filter *f = &s->filter;
	uint32_t before = 0, after = 0;
	size_t pos = 0;
	unsigned int i;
	int ret;

	ret = generation(c, &before);
	if (ret)
		return ret;
	if (!removing && f->length && f->generation == before)
		return 0;
	ret = table(c, f, count);
	if (ret == -ENOENT) {
		f->pending = false;
		return removing ? 0 : -ESTALE;
	}
	if (ret)
		return ret;
	/* Never adopt a table if the first generation following the
	 * exclusive creation was already replaced before our readback.
	 */
	if (!f->length && f->generation != before)
		return -ESTALE;
	for (i = 0; i < count; ++i) {
		ret = query(c, NFT_MSG_GETCHAIN, NFT_MSG_NEWCHAIN, chains[i]);
		if (!ret)
			ret = record(f, (const struct nlmsghdr *)c->rx, &pos);
		if (ret)
			return ret;
	}
	ret = dump_rules(c, f, &pos);
	if (!ret)
		ret = generation(c, &after);
	if (ret)
		return ret;
	if (after != before || (f->length && f->length != pos))
		return -ESTALE;
	f->length = pos;
	f->generation = before;
	return 0;
}

static int transaction(struct channel *c, struct lan_state *s, bool add)
{
	struct lan_batch *b = &c->tx;
	struct lan_filter *f = &s->filter;
	uint32_t first, seq;
	int ret;

	b->length = 0;
	message(b, NFNL_MSG_BATCH_BEGIN, 0, AF_UNSPEC, NFNL_SUBSYS_NFTABLES);
	lan_nft_u32(b, NFNL_BATCH_GENID, f->generation);
	first = b->sequence + 1;
	if (add) {
		lan_nft_msg(b, NFT_MSG_NEWTABLE, LAN_NFT_CREATE);
		lan_nft_str(b, NFTA_TABLE_NAME, f->name);
		lan_nft_policy(b, s);
		f->rules = b->rules;
	} else {
		if (!f->pending || !f->length || !f->handle || !f->name[0] || !f->generation)
			return -EINVAL;
		lan_nft_msg(b, NFT_MSG_DELTABLE, NLM_F_ACK);
		lan_nft_str(b, NFTA_TABLE_NAME, f->name);
		lan_nft_put(b, NFTA_TABLE_HANDLE, &f->handle, sizeof(f->handle));
	}
	message(b, NFNL_MSG_BATCH_END, 0, AF_UNSPEC, NFNL_SUBSYS_NFTABLES);
	ret = transmit(c);
	if (ret)
		return ret;
	if (add) {
		/* A missing ACK is ambiguous. Keep the receipt for stop.
		 * The 4.19 commit path increments base_seq, skipping zero.
		 */
		f->pending = true;
		if (!++f->generation)
			f->generation = 1;
	}
	/* nfnetlink.c returns one ACK per enclosed command after commit.
	 * Batch delimiters have no success ACK.
	 */
	for (seq = first; seq < b->sequence; seq++) {
		ret = single(c, seq, NLMSG_ERROR);
		if (ret)
			return ret;
	}
	if (add)
		return inspect(c, s, false);
	ret = query(c, NFT_MSG_GETTABLE, NFT_MSG_NEWTABLE, NULL);
	if (ret == -ENOENT) {
		f->pending = false;
		return 0;
	}
	return ret ? ret : -ESTALE;
}

enum action { INSTALL, VERIFY, REMOVE };

static int operate(struct lan_state *s, enum action action)
{
	struct lan_filter *f = &s->filter;
	struct channel *c;
	int ret;

	if (!f->pending && action != INSTALL)
		return action == REMOVE ? 0 : -ENETDOWN;
	c = calloc(1, sizeof(*c));
	if (!c)
		return -ENOMEM;
	c->tx.name = f->name;
	ret = open_channel(c);
	if (ret)
		goto done;
	if (action == INSTALL) {
		struct flow_dump d = { .s = s };

		ret = list_flows(c, &d);
		if (ret)
			goto done;
		ret = generation(c, &f->generation);
		if (ret)
			goto done;
		ret = query(c, NFT_MSG_GETTABLE, NFT_MSG_NEWTABLE, NULL);
		if (ret == -ENOENT)
			ret = transaction(c, s, true);
		else if (!ret)
			ret = -EEXIST;
	} else {
		ret = inspect(c, s, action == REMOVE);
		if (!ret && action == REMOVE && f->pending)
			ret = transaction(c, s, false);
	}
done:
	if (c->fd >= 0)
		close(c->fd);
	free(c);
	return ret;
}

int lan_filter_add(struct lan_state *s)
{
	struct lan_filter *f = &s->filter;
	uint32_t cookie[5];

	if (f->pending)
		return -EBUSY;
	if (getrandom(cookie, sizeof(cookie), GRND_NONBLOCK) != (ssize_t)sizeof(cookie) ||
	    !cookie[4])
		return -EAGAIN;
	snprintf(f->name, sizeof(f->name), "bl8_%08x%08x%08x%08x",
		 cookie[0], cookie[1], cookie[2], cookie[3]);
	f->mark = cookie[4];
	return operate(s, INSTALL);
}

int lan_filter_check(struct lan_state *s)
{
	return operate(s, VERIFY);
}

int lan_filter_remove(struct lan_state *s)
{
	return operate(s, REMOVE);
}
