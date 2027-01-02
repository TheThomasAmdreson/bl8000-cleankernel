/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_WLAN_LAN_NFT_H
#define BL8000_WLAN_LAN_NFT_H
#include "internal.h"
#include <arpa/inet.h>
#include <linux/netlink.h>
#include <linux/netfilter.h>
#include <linux/netfilter/nf_tables.h>
#include <linux/netfilter/nfnetlink.h>

#define LAN_NFT_TYPE(op) ((NFNL_SUBSYS_NFTABLES << 8) | (op))
#define LAN_NFT_CREATE (NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL)

struct lan_batch {
	_Alignas(8) unsigned char bytes[32768];
	size_t length, nest[8];
	struct nlmsghdr *head;
	int error;
	unsigned int depth, sequence, rules;
	const char *name;
};

void lan_nft_msg(struct lan_batch *b, uint16_t op, uint16_t flags);
void lan_nft_put(struct lan_batch *b, uint16_t type, const void *data, size_t size);
void lan_nft_str(struct lan_batch *b, uint16_t type, const char *text);
void lan_nft_u32(struct lan_batch *b, uint16_t type, uint32_t host);
void lan_nft_nest(struct lan_batch *b, uint16_t type);
void lan_nft_end(struct lan_batch *b);
void lan_nft_policy(struct lan_batch *b, const struct lan_state *s);
#endif
