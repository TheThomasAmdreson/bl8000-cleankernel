// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * BL8000 adaptation of the MediaTek ruby GPL CCMNI and ECCCI port_net
 * data path. See Documentation/bl8000/md-ccmni.rst for Image offsets.
 *
 * One built-in MD1, no private ioctl, Android filter, offload tag, IRAT,
 * virtual MBIM target or automatic activation of a packet data context.
 */
#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/rcupdate.h>
#include <linux/skbuff.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/tcp.h>
#include <net/arp.h>
#include <net/ip.h>
#include <net/ipv6.h>

#include "ccci_core.h"
#include "ccci_hif.h"
#include "ccci_fsm.h"
#include "bl8000-ccmni.h"

#define BL_LAN		21
#define BL_TXQS		2
#define BL_ACK		1
#define BL_FAST_MARK	BIT(31)
#define BL_ACK_MAX	(128 - sizeof(struct ccci_header))
#define BL_IMS		3

/* Image +90d074 jump table +1a41dd8, and md1_ccci_ports +1dd5a20.
 * The LHIF number is the initial minor, not the port table index.
 * Index 8 has no port. The ACK channel is not always the TX channel.
 */
struct bl_ccmni_channel {
	u16 rx;
	u16 tx;
	u16 ack;
};

#define BL_IP_PORT(n)	{ CCCI_CCMNI##n##_RX, CCCI_CCMNI##n##_TX, \
			  CCCI_CCMNI##n##_TX }

static const struct bl_ccmni_channel channels[BL_LAN + 1] = {
	[0] = { CCCI_CCMNI1_RX, CCCI_CCMNI1_TX, CCCI_CCMNI1_DL_ACK },
	[1] = { CCCI_CCMNI2_RX, CCCI_CCMNI2_TX, CCCI_CCMNI2_DL_ACK },
	[2] = BL_IP_PORT(3),
	[3] = BL_IP_PORT(4),
	[4] = BL_IP_PORT(5),
	[5] = BL_IP_PORT(6),
	[6] = BL_IP_PORT(7),
	[7] = { CCCI_CCMNI8_RX, CCCI_CCMNI8_TX, CCCI_CCMNI8_DLACK_RX },
	[9] = BL_IP_PORT(10),
	[10] = BL_IP_PORT(11),
	[11] = BL_IP_PORT(12),
	[12] = BL_IP_PORT(13),
	[13] = BL_IP_PORT(14),
	[14] = BL_IP_PORT(15),
	[15] = BL_IP_PORT(16),
	[16] = BL_IP_PORT(17),
	[17] = BL_IP_PORT(18),
	[18] = BL_IP_PORT(19),
	[19] = BL_IP_PORT(20),
	[20] = BL_IP_PORT(21),
	[BL_LAN] = { CCCI_CCMNILAN_RX, CCCI_CCMNILAN_TX, CCCI_CCMNILAN_DLACK_RX },
};

struct bl_ccmni {
	unsigned int index;
	u8 queue[BL_TXQS];
	bool enabled;
	atomic64_t tx_packets, tx_bytes, tx_errors, tx_dropped;
	atomic64_t rx_packets, rx_bytes, rx_errors, rx_dropped;
};

/* Registration is permanent after a successful all-or-nothing setup.
 * TX lock ordering: Linux TX queue -> DPMAIF TX -> link_lock. Never
 * call HIF, netif_tx_disable() or netif_tx_lock_bh() under link_lock.
 */
static struct net_device *devices[ARRAY_SIZE(channels)];
static DEFINE_MUTEX(register_lock);
static DEFINE_SPINLOCK(link_lock);
static bool registered;
static bool online;
static u32 blocked;

static bool available(unsigned int index)
{
	return index < ARRAY_SIZE(channels) && channels[index].rx;
}

static bool link_ready(const struct bl_ccmni *p)
{
	return bl8000_md_data_enabled() &&
		READ_ONCE(p->enabled) && READ_ONCE(online) &&
		ccci_fsm_get_md_state(MD_SYS1) == READY &&
		!bl8000_md_start_permit(MD_SYS1);
}

static void default_map(struct bl_ccmni *p)
{
	p->queue[0] = 0;
	p->queue[BL_ACK] = p->index == BL_LAN ? 0 : 1;
}

/* A single full hardware queue can block many logical interfaces.
 * Both LAN subqueues normally refer to Q0. Both IMS subqueues use Q3.
 */
static void update_subqueues(struct net_device *dev)
{
	struct bl_ccmni *p = netdev_priv(dev);
	unsigned int i;

	lockdep_assert_held(&link_lock);
	for (i = 0; i < BL_TXQS; i++) {
		if (!p->enabled || !online || (blocked & BIT(p->queue[i]))) {
			struct netdev_queue *tx = netdev_get_tx_queue(dev, i);

			if (!netif_tx_queue_stopped(tx)) {
				WRITE_ONCE(tx->trans_start, jiffies);
				netif_tx_stop_queue(tx);
			}
		} else {
			netif_wake_subqueue(dev, i);
		}
	}
}

void bl8000_ccmni_queue(int qno, int dir, unsigned int status)
{
	unsigned long flags;
	unsigned int i;

	if (!smp_load_acquire(&registered) || dir != OUT ||
	    (qno != 0 && qno != 1 && qno != BL_IMS) ||
	    (status != TX_FULL && status != TX_IRQ))
		return;
	spin_lock_irqsave(&link_lock, flags);
	if (!online)
		goto out;
	if (status == TX_FULL)
		blocked |= BIT(qno);
	else
		blocked &= ~BIT(qno);
	for (i = 0; i < ARRAY_SIZE(devices); i++) {
		struct bl_ccmni *p;

		if (!devices[i])
			continue;
		p = netdev_priv(devices[i]);
		if (p->enabled && (qno == p->queue[0] || qno == p->queue[BL_ACK]))
			update_subqueues(devices[i]);
	}
out:
	spin_unlock_irqrestore(&link_lock, flags);
}

/* Image +9150dc..+915198. A remap can arrive during the handshake.
 * Serialize it against both Linux TX queues before acknowledging RPC.
 */
int bl8000_ccmni_remap(unsigned int net_if, unsigned int lhif_q)
{
	struct net_device *dev;
	struct bl_ccmni *p;
	unsigned long flags;
	int ret;

	if (!bl8000_md_data_enabled())
		return -EOPNOTSUPP;
	if (!available(net_if) || (lhif_q != 2 && lhif_q != 3))
		return -EINVAL;
	if (!smp_load_acquire(&registered))
		return -ENODEV;
	dev = devices[net_if];
	p = netdev_priv(dev);
	netif_tx_lock_bh(dev);
	spin_lock_irqsave(&link_lock, flags);
	ret = bl8000_md_start_permit(MD_SYS1);
	if (!ret) {
		p->queue[0] = lhif_q == 2 ? 0 : BL_IMS;
		p->queue[BL_ACK] = lhif_q == 2 ? 1 : BL_IMS;
		update_subqueues(dev);
	}
	spin_unlock_irqrestore(&link_lock, flags);
	netif_tx_unlock_bh(dev);
	return ret;
}

void bl8000_ccmni_state(enum MD_STATE state)
{
	unsigned long flags;
	unsigned int i;
	bool quiescing;
	bool ready = state == READY && bl8000_md_data_enabled() &&
		     !bl8000_md_start_permit(MD_SYS1);

	if (!smp_load_acquire(&registered))
		return;
	spin_lock_irqsave(&link_lock, flags);
	quiescing = online && !ready;
	WRITE_ONCE(online, ready);
	if (!online) {
		blocked = 0;
		for (i = 0; i < ARRAY_SIZE(devices); i++) {
			struct net_device *dev = devices[i];
			struct bl_ccmni *p;

			if (!dev)
				continue;
			p = netdev_priv(dev);
			WRITE_ONCE(p->enabled, false);
			if (state != BOOT_WAITING_FOR_HS2)
				default_map(p);
			netif_carrier_off(dev);
			netif_tx_stop_all_queues(dev);
		}
	}
	spin_unlock_irqrestore(&link_lock, flags);
	if (quiescing) {
		for (i = 0; i < ARRAY_SIZE(devices); i++)
			if (devices[i])
				netif_tx_disable(devices[i]);
		synchronize_net();
	}
}

static int bl_open(struct net_device *dev)
{
	struct bl_ccmni *p = netdev_priv(dev);
	unsigned long flags;
	int ret = -ENETDOWN;

	if (!smp_load_acquire(&registered))
		return -ENODEV;
	spin_lock_irqsave(&link_lock, flags);
	if (online && bl8000_md_data_enabled() &&
	    ccci_fsm_get_md_state(MD_SYS1) == READY &&
	    !bl8000_md_start_permit(MD_SYS1)) {
		WRITE_ONCE(p->enabled, true);
		netif_carrier_on(dev);
		update_subqueues(dev);
		ret = 0;
	}
	spin_unlock_irqrestore(&link_lock, flags);
	return ret;
}

static int bl_close(struct net_device *dev)
{
	struct bl_ccmni *p = netdev_priv(dev);
	unsigned long flags;

	spin_lock_irqsave(&link_lock, flags);
	WRITE_ONCE(p->enabled, false);
	netif_carrier_off(dev);
	spin_unlock_irqrestore(&link_lock, flags);
	netif_tx_disable(dev);
	return 0;
}

static int bl_change_mtu(struct net_device *dev, int mtu)
{
	if (mtu < ETH_MIN_MTU || mtu > CCCI_NET_MTU)
		return -EINVAL;
	WRITE_ONCE(dev->mtu, mtu);
	return 0;
}

static void bl_stats(struct net_device *dev, struct rtnl_link_stats64 *s)
{
	struct bl_ccmni *p = netdev_priv(dev);

	s->tx_packets = atomic64_read(&p->tx_packets);
	s->tx_bytes = atomic64_read(&p->tx_bytes);
	s->tx_errors = atomic64_read(&p->tx_errors);
	s->tx_dropped = atomic64_read(&p->tx_dropped);
	s->rx_packets = atomic64_read(&p->rx_packets);
	s->rx_bytes = atomic64_read(&p->rx_bytes);
	s->rx_errors = atomic64_read(&p->rx_errors);
	s->rx_dropped = atomic64_read(&p->rx_dropped);
}

struct bl_ip {
	__be16 proto;
	unsigned int bytes;
	bool pure_ack;
};

/* Image +8c5488. 128 bytes including 16 bytes CCCI. This profile uses
 * no Android modem tag. Reject fragments, truncated headers and invalid
 * TCP offsets instead of assuming that all headers are linear.
 */
static int parse_ip(const struct sk_buff *skb, unsigned int off, bool priority,
		    struct bl_ip *ip)
{
	struct tcphdr tcp;
	unsigned int l4;
	u8 version, protocol;

	if (off >= skb->len || skb_copy_bits(skb, off, &version, 1))
		return -EMSGSIZE;
	ip->pure_ack = false;
	switch (version >> 4) {
	case 4: {
		struct iphdr h;

		if (skb_copy_bits(skb, off, &h, sizeof(h)) || h.ihl < 5)
			return -EINVAL;
		ip->bytes = ntohs(h.tot_len);
		ip->proto = htons(ETH_P_IP);
		protocol = h.protocol;
		l4 = h.ihl * 4;
		priority &= !ip_is_fragment(&h);
		break;
	}
#if IS_BUILTIN(CONFIG_IPV6)
	case 6: {
		struct ipv6hdr h;

		if (skb_copy_bits(skb, off, &h, sizeof(h)))
			return -EINVAL;
		ip->bytes = sizeof(h) + ntohs(h.payload_len);
		ip->proto = htons(ETH_P_IPV6);
		protocol = h.nexthdr;
		l4 = sizeof(h);
		if (priority && ip->bytes <= BL_ACK_MAX && ip->bytes <= skb->len - off) {
			__be16 frag = 0;
			int pos = ipv6_skip_exthdr(skb, off + sizeof(h), &protocol, &frag);

			if (pos < (int)(off + sizeof(h)) || frag)
				priority = false;
			else
				l4 = pos - off;
		}
		break;
	}
#endif
	default:
		return -EPROTONOSUPPORT;
	}
	if (ip->bytes < l4 || ip->bytes > skb->len - off)
		return -EMSGSIZE;
	/* Only the Ethernet port can carry padding after an IP frame. */
	if (ip->bytes != skb->len - off && !(off == ETH_HLEN && skb->len <= ETH_ZLEN))
		return -EMSGSIZE;
	if (!priority || protocol != IPPROTO_TCP || ip->bytes > BL_ACK_MAX ||
	    ip->bytes - l4 < sizeof(tcp) ||
	    skb_copy_bits(skb, off + l4, &tcp, sizeof(tcp)))
		return 0;
	ip->pure_ack = tcp.ack && !tcp.syn && !tcp.fin && !tcp.rst &&
		       tcp.doff >= 5 && tcp.doff * 4 == ip->bytes - l4;
	return 0;
}

static bool priority_frame(const struct bl_ccmni *p, const struct sk_buff *skb,
			   const struct bl_ip *ip)
{
	return ip->bytes <= BL_ACK_MAX && ((skb->mark & BL_FAST_MARK) ||
		(p->index != BL_LAN && ip->pure_ack));
}

static u16 bl_select_queue(struct net_device *dev, struct sk_buff *skb,
			   struct net_device *sb_dev, select_queue_fallback_t fallback)
{
	struct bl_ccmni *p = netdev_priv(dev);
	unsigned int off = p->index == BL_LAN ? ETH_HLEN : 0;
	struct bl_ip ip;

	if (off && skb->protocol == htons(ETH_P_ARP))
		return 0;
	if (parse_ip(skb, off, !off, &ip))
		return 0;
	return priority_frame(p, skb, &ip) ? BL_ACK : 0;
}

/* Locally synthesised LAN peer in +8c5e2c..+8c5e3c. It never identifies
 * a physical interface. Ethernet and ARP stay on the AP side.
 */
static const u8 lan_peer[ETH_ALEN] __aligned(2) = {
	0x06, 0x16, 0x26, 0x36, 0x46, 0x56,
};

struct bl_arp {
	struct arphdr header;
	u8 from[ETH_ALEN];
	__be32 src;
	u8 to[ETH_ALEN];
	__be32 target;
} __packed;

static bool arp_request(struct net_device *dev, const struct sk_buff *skb,
			const struct ethhdr *eth)
{
	struct bl_arp arp;
	struct sk_buff *reply;

	BUILD_BUG_ON(sizeof(arp) != 28);
	if (skb_copy_bits(skb, ETH_HLEN, &arp, sizeof(arp)) ||
	    arp.header.ar_hrd != htons(ARPHRD_ETHER) ||
	    arp.header.ar_pro != htons(ETH_P_IP) ||
	    arp.header.ar_hln != ETH_ALEN || arp.header.ar_pln != 4 ||
	    arp.header.ar_op != htons(ARPOP_REQUEST) ||
	    memcmp(eth->h_source, dev->dev_addr, ETH_ALEN) ||
	    memcmp(arp.from, dev->dev_addr, ETH_ALEN) ||
	    !arp.src || !arp.target || arp.src == arp.target ||
	    ipv4_is_multicast(arp.target) || ipv4_is_lbcast(arp.target) ||
	    ipv4_is_loopback(arp.target))
		return false;
	reply = arp_create(ARPOP_REPLY, ETH_P_ARP, arp.src, dev, arp.target,
			   dev->dev_addr, lan_peer, dev->dev_addr);
	if (!reply)
		return false;
	reply->protocol = eth_type_trans(reply, dev);
	skb_reset_network_header(reply);
	return netif_rx(reply) == NET_RX_SUCCESS;
}

/* +90d3d4..+90d46c, +911668..+9116c4: CCCI header, selected port, then
 * HIF2. Build it in a separate skb. A busy queue cannot change the
 * caller's IP header, Ethernet header, checksum state or control block.
 */
static netdev_tx_t bl_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct bl_ccmni *p = netdev_priv(dev);
	const struct bl_ccmni_channel *ch = &channels[p->index];
	unsigned int off = p->index == BL_LAN ? ETH_HLEN : 0;
	unsigned int sub = skb_get_queue_mapping(skb);
	struct ccci_header *h;
	struct sk_buff *wire;
	struct ethhdr eth = {};
	unsigned long flags;
	struct bl_ip ip;
	u8 q;
	int ret;

	if (unlikely(!link_ready(p) || sub >= BL_TXQS))
		goto drop;
	if (unlikely(skb_is_gso(skb) || skb->len > READ_ONCE(dev->mtu) + off))
		goto invalid;
	if (off) {
		if (skb_copy_bits(skb, 0, &eth, sizeof(eth)))
			goto invalid;
		if (eth.h_proto == htons(ETH_P_ARP)) {
			if (arp_request(dev, skb, &eth))
				goto sent;
			goto drop;
		}
	}
	if (parse_ip(skb, off, sub == BL_ACK && !off, &ip) ||
	    (off && eth.h_proto != ip.proto) ||
	    (sub == BL_ACK && !priority_frame(p, skb, &ip)))
		goto invalid;

	wire = skb_copy_expand(skb, sizeof(*h), 0, GFP_ATOMIC);
	if (!wire)
		goto drop;
	if (off)
		skb_pull(wire, off);
	skb_trim(wire, ip.bytes);
	if (wire->ip_summed == CHECKSUM_PARTIAL && skb_checksum_help(wire)) {
		dev_kfree_skb_any(wire);
		goto invalid;
	}
	h = (struct ccci_header *)skb_push(wire, sizeof(*h));
	memset(h, 0, sizeof(*h));
	h->channel = sub == BL_ACK ? ch->ack : ch->tx;
	h->data[0] = p->index;
	h->data[1] = wire->len;
	if (sub != BL_ACK)
		wire->mark &= ~BL_FAST_MARK;

	spin_lock_irqsave(&link_lock, flags);
	q = p->queue[sub];
	ret = !link_ready(p) ? -ENETDOWN : (blocked & BIT(q)) ? -EBUSY : 0;
	spin_unlock_irqrestore(&link_lock, flags);
	if (!ret)
		ret = ccci_hif_send_skb(DPMAIF_HIF_ID, q, wire, 0, 0);
	if (ret) {
		dev_kfree_skb_any(wire);
		if (ret == -EBUSY)
			return NETDEV_TX_BUSY;
		goto invalid;
	}
sent:
	atomic64_inc(&p->tx_packets);
	atomic64_add(skb->len, &p->tx_bytes);
	dev_consume_skb_any(skb);
	return NETDEV_TX_OK;
invalid:
	atomic64_inc(&p->tx_errors);
drop:
	atomic64_inc(&p->tx_dropped);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static void bl_tx_timeout(struct net_device *dev)
{
	struct bl_ccmni *p = netdev_priv(dev);
	unsigned long flags;
	bool stalled;

	spin_lock_irqsave(&link_lock, flags);
	stalled = link_ready(p) &&
		  (blocked & (BIT(p->queue[0]) | BIT(p->queue[BL_ACK])));
	spin_unlock_irqrestore(&link_lock, flags);
	if (stalled) {
		atomic64_inc(&p->tx_errors);
		bl8000_md_request_stop(-ETIMEDOUT);
	}
}

/*
 * +90dd2c drops four LHIF bytes, +8c48fc..+8c4924 maps the IP version.
 * A registered interface has permanent storage. Hold the network read
 * side across the final state check and delivery, not the TX spinlock.
 */
int bl8000_ccmni_rx(struct sk_buff *skb)
{
	struct lhif_header lh;
	struct net_device *dev;
	struct bl_ccmni *p = NULL;
	struct bl_ip ip;
	unsigned int bytes;
	int ret;

	if (!skb)
		return -EINVAL;
	if (!smp_load_acquire(&registered) ||
	    !pskb_may_pull(skb, sizeof(lh)) ||
	    skb_copy_bits(skb, 0, &lh, sizeof(lh)) ||
	    !available(lh.netif))
		goto drop;
	dev = devices[lh.netif];
	p = netdev_priv(dev);
	skb_pull(skb, sizeof(lh));
	if (!link_ready(p) || !netif_running(dev))
		goto drop;
	bytes = skb->len;
	if (parse_ip(skb, 0, false, &ip) || bytes > READ_ONCE(dev->mtu)) {
		atomic64_inc(&p->rx_errors);
		goto drop;
	}
	memset(skb->cb, 0, sizeof(skb->cb));
	skb->dev = dev;
	if (lh.netif == BL_LAN) {
		struct ethhdr *eth;

		if (skb_cow_head(skb, ETH_HLEN))
			goto drop;
		eth = (struct ethhdr *)skb_push(skb, ETH_HLEN);
		ether_addr_copy(eth->h_dest, dev->dev_addr);
		ether_addr_copy(eth->h_source, lan_peer);
		eth->h_proto = ip.proto;
		skb->protocol = eth_type_trans(skb, dev);
	} else {
		skb_reset_mac_header(skb);
		skb->pkt_type = PACKET_HOST;
		skb->protocol = ip.proto;
	}
	skb_reset_network_header(skb);
	skb_reset_transport_header(skb);
	skb_reset_mac_len(skb);
	rcu_read_lock_bh();
	if (!link_ready(p) || !netif_running(dev)) {
		rcu_read_unlock_bh();
		goto drop;
	}
	ret = netif_rx(skb);
	rcu_read_unlock_bh();
	/* netif_rx consumes its argument even if the backlog was full. */
	if (ret != NET_RX_SUCCESS) {
		atomic64_inc(&p->rx_dropped);
		return -CCCI_ERR_DROP_PACKET;
	}
	atomic64_inc(&p->rx_packets);
	atomic64_add(bytes, &p->rx_bytes);
	return 0;
drop:
	if (p)
		atomic64_inc(&p->rx_dropped);
	ccci_free_skb(skb);
	return -CCCI_ERR_DROP_PACKET;
}

/* A stable hardware port label for the native link owner. Neither an
 * operator identifier nor the current netdev name is used as identity. */
static int bl_phys_name(struct net_device *dev, char *name, size_t len)
{
	const struct bl_ccmni *p = netdev_priv(dev);
	int n = snprintf(name, len, "bl8000-md1-%u", p->index);

	return n < 0 || (size_t)n >= len ? -EINVAL : 0;
}

static const struct net_device_ops bl_net_ops = {
	.ndo_get_phys_port_name = bl_phys_name,
	.ndo_open = bl_open,
	.ndo_stop = bl_close,
	.ndo_change_mtu = bl_change_mtu,
	.ndo_start_xmit = bl_xmit,
	.ndo_select_queue = bl_select_queue,
	.ndo_tx_timeout = bl_tx_timeout,
	.ndo_get_stats64 = bl_stats,
};

static int create_interface(unsigned int index)
{
	struct net_device *dev;
	struct bl_ccmni *p;
	int ret;

	dev = alloc_etherdev_mqs(sizeof(*p), BL_TXQS, 1);
	if (!dev)
		return -ENOMEM;
	p = netdev_priv(dev);
	p->index = index;
	default_map(p);
	dev->netdev_ops = &bl_net_ops;
	dev->mtu = CCCI_NET_MTU;
	dev->min_mtu = ETH_MIN_MTU;
	dev->max_mtu = CCCI_NET_MTU;
	dev->tx_queue_len = 1000;
	dev->watchdog_timeo = HZ;
	dev->needed_headroom = sizeof(struct ccci_header);
	dev->features = NETIF_F_VLAN_CHALLENGED | NETIF_F_NETNS_LOCAL;
	dev->hw_features = 0;
	dev->vlan_features = 0;
	if (index == BL_LAN) {
		strscpy(dev->name, "ccmni-lan", IFNAMSIZ);
		eth_hw_addr_random(dev);
	} else {
		snprintf(dev->name, IFNAMSIZ, "ccmni%u", index);
		dev->header_ops = NULL;
		dev->type = ARPHRD_RAWIP;
		dev->hard_header_len = 0;
		dev->addr_len = 0;
		dev->flags = IFF_NOARP;
	}
	netif_carrier_off(dev);
	ret = register_netdev(dev);
	if (ret) {
		free_netdev(dev);
		return ret;
	}
	devices[index] = dev;
	return 0;
}

int bl8000_ccmni_init(void)
{
	unsigned int i;
	int ret = 0;

	BUILD_BUG_ON(sizeof(struct lhif_header) != 4);
	BUILD_BUG_ON(sizeof(struct ccci_header) != 16);
	BUILD_BUG_ON(CCCI_NET_MTU != 1500);
	mutex_lock(&register_lock);
	if (registered)
		goto out;
	for (i = 0; i < ARRAY_SIZE(devices); i++) {
		if (!available(i))
			continue;
		ret = create_interface(i);
		if (ret)
			goto unwind;
	}
	smp_store_release(&registered, true);
	goto out;
unwind:
	while (i--) {
		if (!devices[i])
			continue;
		unregister_netdev(devices[i]);
		free_netdev(devices[i]);
		devices[i] = NULL;
	}
out:
	mutex_unlock(&register_lock);
	return ret;
}
