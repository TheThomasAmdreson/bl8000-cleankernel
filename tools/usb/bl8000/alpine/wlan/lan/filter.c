// SPDX-License-Identifier: GPL-2.0-only
/* The complete AP/GO policy. Accept means continue through any other
 * base chains. No earlier or later administrator rule is bypassed, moved
 * or replaced. Every DROP is scoped to one of the selected interfaces.
 */
#include "nft.h"
#include <linux/netfilter/nf_conntrack_common.h>
#include <linux/netfilter/nf_conntrack_tuple_common.h>

enum { IP_SRC = 12, IP_DST = 16 };
static const uint8_t protocols[] = { IPPROTO_TCP, IPPROTO_UDP, IPPROTO_ICMP };

static void chain(struct lan_batch *b, const char *name, const char *type,
		  uint32_t hook, int priority)
{
	lan_nft_msg(b, NFT_MSG_NEWCHAIN, LAN_NFT_CREATE);
	lan_nft_str(b, NFTA_CHAIN_TABLE, b->name);
	lan_nft_str(b, NFTA_CHAIN_NAME, name);
	lan_nft_str(b, NFTA_CHAIN_TYPE, type);
	lan_nft_u32(b, NFTA_CHAIN_POLICY, NF_ACCEPT);
	lan_nft_nest(b, NFTA_CHAIN_HOOK);
	lan_nft_u32(b, NFTA_HOOK_HOOKNUM, hook);
	lan_nft_u32(b, NFTA_HOOK_PRIORITY, (uint32_t)priority);
	lan_nft_end(b);
}

static void rule(struct lan_batch *b, const char *name)
{
	lan_nft_msg(b, NFT_MSG_NEWRULE, LAN_NFT_CREATE | NLM_F_APPEND);
	lan_nft_str(b, NFTA_RULE_TABLE, b->name);
	lan_nft_str(b, NFTA_RULE_CHAIN, name);
	lan_nft_nest(b, NFTA_RULE_EXPRESSIONS);
	b->rules++;
}

static void expr(struct lan_batch *b, const char *name)
{
	lan_nft_nest(b, NFTA_LIST_ELEM);
	lan_nft_str(b, NFTA_EXPR_NAME, name);
	lan_nft_nest(b, NFTA_EXPR_DATA);
}

static void end_expr(struct lan_batch *b)
{
	lan_nft_end(b);
	lan_nft_end(b);
}

static void data(struct lan_batch *b, uint16_t key, const void *bytes, size_t len)
{
	lan_nft_nest(b, key);
	lan_nft_put(b, NFTA_DATA_VALUE, bytes, len);
	lan_nft_end(b);
}

/* Values in nft registers are opaque bytes. Interface indexes, ct state
 * and ct mark use native order. Packet fields use network order.
 */
static void equal(struct lan_batch *b, const void *value, size_t len)
{
	expr(b, "cmp");
	lan_nft_u32(b, NFTA_CMP_SREG, NFT_REG_1);
	lan_nft_u32(b, NFTA_CMP_OP, NFT_CMP_EQ);
	data(b, NFTA_CMP_DATA, value, len);
	end_expr(b);
}

static void meta(struct lan_batch *b, uint32_t key)
{
	expr(b, "meta");
	lan_nft_u32(b, NFTA_META_KEY, key);
	lan_nft_u32(b, NFTA_META_DREG, NFT_REG_1);
	end_expr(b);
}

static void iface(struct lan_batch *b, uint32_t dir, uint32_t index)
{
	meta(b, dir);
	equal(b, &index, sizeof(index));
}

static void protocol(struct lan_batch *b, uint8_t proto)
{
	meta(b, NFT_META_L4PROTO);
	equal(b, &proto, sizeof(proto));
}

static void payload(struct lan_batch *b, uint32_t base, uint32_t pos, uint32_t len)
{
	expr(b, "payload");
	lan_nft_u32(b, NFTA_PAYLOAD_BASE, base);
	lan_nft_u32(b, NFTA_PAYLOAD_OFFSET, pos);
	lan_nft_u32(b, NFTA_PAYLOAD_LEN, len);
	lan_nft_u32(b, NFTA_PAYLOAD_DREG, NFT_REG_1);
	end_expr(b);
}

static void address(struct lan_batch *b, uint32_t pos, uint32_t ip)
{
	uint32_t net = htonl(ip);

	payload(b, NFT_PAYLOAD_NETWORK_HEADER, pos, 4);
	equal(b, &net, sizeof(net));
}

static void range(struct lan_batch *b, uint32_t pos, uint32_t first,
		  uint32_t last, uint32_t op)
{
	uint32_t lo = htonl(first), hi = htonl(last);

	payload(b, NFT_PAYLOAD_NETWORK_HEADER, pos, 4);
	expr(b, "range");
	lan_nft_u32(b, NFTA_RANGE_SREG, NFT_REG_1);
	lan_nft_u32(b, NFTA_RANGE_OP, op);
	data(b, NFTA_RANGE_FROM_DATA, &lo, sizeof(lo));
	data(b, NFTA_RANGE_TO_DATA, &hi, sizeof(hi));
	end_expr(b);
}

static void verdict(struct lan_batch *b, uint32_t code)
{
	expr(b, "immediate");
	lan_nft_u32(b, NFTA_IMMEDIATE_DREG, NFT_REG_VERDICT);
	lan_nft_nest(b, NFTA_IMMEDIATE_DATA);
	lan_nft_nest(b, NFTA_DATA_VERDICT);
	lan_nft_u32(b, NFTA_VERDICT_CODE, code);
	lan_nft_end(b);
	lan_nft_end(b);
	end_expr(b);
	lan_nft_end(b); /* end rule */
}

static void ct_is(struct lan_batch *b, uint32_t key, uint32_t value)
{
	expr(b, "ct");
	lan_nft_u32(b, NFTA_CT_KEY, key);
	lan_nft_u32(b, NFTA_CT_DREG, NFT_REG_1);
	end_expr(b);
	equal(b, &value, sizeof(value));
}

static void reply_only(struct lan_batch *b)
{
	const uint8_t dir = IP_CT_DIR_REPLY;

	expr(b, "ct");
	lan_nft_u32(b, NFTA_CT_KEY, NFT_CT_DIRECTION);
	lan_nft_u32(b, NFTA_CT_DREG, NFT_REG_1);
	end_expr(b);
	equal(b, &dir, sizeof(dir));
}

static void mark_new(struct lan_batch *b, uint32_t mark)
{
	ct_is(b, NFT_CT_STATE, NF_CT_STATE_BIT(IP_CT_NEW));
	ct_is(b, NFT_CT_MARK, 0);
	expr(b, "immediate");
	lan_nft_u32(b, NFTA_IMMEDIATE_DREG, NFT_REG_1);
	data(b, NFTA_IMMEDIATE_DATA, &mark, sizeof(mark));
	end_expr(b);
	expr(b, "ct");
	lan_nft_u32(b, NFTA_CT_KEY, NFT_CT_MARK);
	lan_nft_u32(b, NFTA_CT_SREG, NFT_REG_1);
	end_expr(b);
	lan_nft_end(b);
}

static void dhcp(struct lan_batch *b, uint32_t dest)
{
	uint16_t ports[2] = { htons(68), htons(67) };

	address(b, IP_DST, dest);
	protocol(b, IPPROTO_UDP);
	payload(b, NFT_PAYLOAD_TRANSPORT_HEADER, 0, sizeof(ports));
	equal(b, ports, sizeof(ports));
	verdict(b, NF_ACCEPT);
}

static void sharing(struct lan_batch *b, const struct lan_state *s)
{
	const uint32_t wlan = s->link->ifindex, wan = s->mobile.ifindex;
	const uint32_t mark = s->filter.mark;
	unsigned int i;

	/* The selected cellular ingress originally had forwarding off.
	 * Keep all transit from it closed except replies to our flows.
	 */
	for (i = 0; i < sizeof(protocols); i++) {
		rule(b, "transit");
		iface(b, NFT_META_IIF, wlan);
		iface(b, NFT_META_OIF, wan);
		range(b, IP_SRC, LAN_FIRST, LAN_LAST, NFT_RANGE_EQ);
		protocol(b, protocols[i]);
		mark_new(b, mark);
	}
	rule(b, "transit");
	iface(b, NFT_META_IIF, wlan);
	iface(b, NFT_META_OIF, wan);
	range(b, IP_SRC, LAN_FIRST, LAN_LAST, NFT_RANGE_EQ);
	ct_is(b, NFT_CT_MARK, mark);
	verdict(b, NF_ACCEPT);

	for (i = 0; i < 2; i++) {
		rule(b, "transit");
		iface(b, NFT_META_IIF, wan);
		iface(b, NFT_META_OIF, wlan);
		range(b, IP_DST, LAN_FIRST, LAN_LAST, NFT_RANGE_EQ);
		ct_is(b, NFT_CT_MARK, mark);
		reply_only(b);
		ct_is(b, NFT_CT_STATE, i ? NF_CT_STATE_BIT(IP_CT_RELATED) :
		       NF_CT_STATE_BIT(IP_CT_ESTABLISHED));
		verdict(b, NF_ACCEPT);
	}
	rule(b, "transit");
	iface(b, NFT_META_IIF, wan);
	verdict(b, NF_DROP);

	/* Linux 4.19 ip_output() passes in=NULL to POSTROUTING. Bind
	 * translation to the exact flow selected above, never a subnet
	 * or output name alone. No change to the packet routing mark.
	 */
	chain(b, "source", "nat", NF_INET_POST_ROUTING, 100);
	rule(b, "source");
	iface(b, NFT_META_OIF, wan);
	range(b, IP_SRC, LAN_FIRST, LAN_LAST, NFT_RANGE_EQ);
	ct_is(b, NFT_CT_MARK, mark);
	expr(b, "masq");
	lan_nft_u32(b, NFTA_MASQ_FLAGS, 0);
	end_expr(b);
	lan_nft_end(b);

	/* Never transmit the private source, or another interface's
	 * fallback source if the original bearer disappeared mid-packet.
	 */
	chain(b, "translated", "filter", NF_INET_POST_ROUTING, 110);
	rule(b, "translated");
	iface(b, NFT_META_OIF, wan);
	ct_is(b, NFT_CT_MARK, mark);
	range(b, IP_SRC, s->mobile.address, s->mobile.address, NFT_RANGE_NEQ);
	verdict(b, NF_DROP);
}

void lan_nft_policy(struct lan_batch *b, const struct lan_state *s)
{
	const uint32_t wlan = s->link->ifindex;
	const uint8_t echo = 8;
	unsigned int i;

	/* Before conntrack: no source outside our client pool except
	 * DHCP bootstrap. Reserve USB even while unplugged.
	 */
	chain(b, "guard", "filter", NF_INET_PRE_ROUTING, -310);
	rule(b, "guard");
	iface(b, NFT_META_IIF, wlan);
	address(b, IP_SRC, 0);
	dhcp(b, INADDR_BROADCAST);
	rule(b, "guard");
	iface(b, NFT_META_IIF, wlan);
	range(b, IP_SRC, LAN_FIRST, LAN_LAST, NFT_RANGE_NEQ);
	verdict(b, NF_DROP);
	rule(b, "guard");
	iface(b, NFT_META_IIF, wlan);
	range(b, IP_DST, LAN_USB, LAN_USB + 3, NFT_RANGE_EQ);
	verdict(b, NF_DROP);

	/* Let a phone application initiate traffic to a group peer. Only
	 * replies to flows marked during this owner lifetime can return.
	 */
	chain(b, "origin", "filter", NF_INET_LOCAL_OUT, -10);
	for (i = 0; i < sizeof(protocols); i++) {
		rule(b, "origin");
		iface(b, NFT_META_OIF, wlan);
		address(b, IP_SRC, LAN_HOST);
		range(b, IP_DST, LAN_FIRST, LAN_LAST, NFT_RANGE_EQ);
		protocol(b, protocols[i]);
		mark_new(b, s->filter.mark);
	}

	/* No new weak-host access to SSH, USB or any local service
	 * other than DHCP and an echo request to the AP itself.
	 */
	chain(b, "host", "filter", NF_INET_LOCAL_IN, -10);
	rule(b, "host");
	iface(b, NFT_META_IIF, wlan);
	dhcp(b, INADDR_BROADCAST);
	rule(b, "host");
	iface(b, NFT_META_IIF, wlan);
	dhcp(b, LAN_HOST);
	rule(b, "host");
	iface(b, NFT_META_IIF, wlan);
	address(b, IP_DST, LAN_HOST);
	protocol(b, IPPROTO_ICMP);
	payload(b, NFT_PAYLOAD_TRANSPORT_HEADER, 0, 1);
	equal(b, &echo, sizeof(echo));
	verdict(b, NF_ACCEPT);
	rule(b, "host");
	iface(b, NFT_META_IIF, wlan);
	range(b, IP_SRC, LAN_FIRST, LAN_LAST, NFT_RANGE_EQ);
	address(b, IP_DST, LAN_HOST);
	ct_is(b, NFT_CT_MARK, s->filter.mark);
	ct_is(b, NFT_CT_STATE, NF_CT_STATE_BIT(IP_CT_ESTABLISHED));
	reply_only(b);
	verdict(b, NF_ACCEPT);
	rule(b, "host");
	iface(b, NFT_META_IIF, wlan);
	verdict(b, NF_DROP);

	chain(b, "transit", "filter", NF_INET_FORWARD, -10);
	if (s->mobile.ifindex)
		sharing(b, s);
	rule(b, "transit");
	iface(b, NFT_META_IIF, wlan);
	verdict(b, NF_DROP);
	rule(b, "transit");
	iface(b, NFT_META_OIF, wlan);
	verdict(b, NF_DROP);
}
