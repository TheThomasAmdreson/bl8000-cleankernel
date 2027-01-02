/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2016 MediaTek Inc. */
#ifndef _GL_CFG80211_H
#define _GL_CFG80211_H

#include <linux/netdevice.h>
#include <linux/workqueue.h>
#include <linux/wireless.h>
#include <linux/ieee80211.h>
#include <net/cfg80211.h>

struct GLUE_INFO;
struct bl_p2p_store;
struct ADAPTER;

/* Vendor internal encoding. No WEXT operations are registered. */
#ifndef IW_AUTH_ALG_FT
#define IW_AUTH_ALG_FT 0x00000008
#endif
#ifndef IW_AUTH_ALG_SAE
#define IW_AUTH_ALG_SAE 0x00000010
#endif

/* The first word must remain the GLUE_INFO pointer used by WIPHY_PRIV.
 * There is one new instance per successful cold start. No static pointer
 * to a reused network device or to a client operation survives removal.
 */
struct bl8000_sta {
	struct GLUE_INFO *glue;
	struct wireless_dev wdev;
	struct bl_p2p_store *role;
	atomic64_t role_cookie;
	atomic_t role_probes;
	atomic_t role_actions;
	bool role_fault;
	struct task_struct *main, *hif, *rx;
	struct delayed_work multicast;
	struct ieee80211_supported_band band[2];
	struct ieee80211_channel ch2[14], ch5[25];
	struct ieee80211_rate rates[12];
	bool irq;
	bool started;
	bool wiphy_registered;
	bool regd_applied;
	bool regd_failed;
	bool net_registered;
	bool shutting_down;
	struct delayed_work auth_timeout;
	spinlock_t auth_lock;
	unsigned long auth_deadline;
	u8 auth_peer[ETH_ALEN];
	u8 auth_channel;
	u8 auth_ssid[IEEE80211_MAX_SSID_LEN];
	u8 auth_ssid_len;
	u32 auth_epoch;
	bool auth_sent;
	bool auth_completing;
	bool external;
};

#include "bl_roles.h"

extern const struct cfg80211_ops bl8000_sta_ops;
extern const struct ieee80211_txrx_stypes
	bl8000_sta_stypes[NUM_NL80211_IFTYPES];

bool bl8000_sta_regd_ready(struct wiphy *w);
void mtk_reg_notify(struct wiphy *wiphy, struct regulatory_request *request);
void cfg80211_regd_set_wiphy(struct wiphy *wiphy);
void bl8000_sta_quiesce(struct GLUE_INFO *glue);
int bl8000_sta_stop_result(void);
void bl8000_sta_end_scan(struct GLUE_INFO *glue);
bool bl8000_sta_auth_rx(struct net_device *dev, const void *buf,
			 size_t len, unsigned int channel);
void bl8000_sta_auth_init(struct bl8000_sta *sta);
void bl8000_sta_auth_clear(struct bl8000_sta *sta);
int bl8000_sta_external_auth(struct net_device *dev,
			    struct cfg80211_external_auth_params *params,
			    unsigned int channel);
int mtk_wcn_wlan_gen4_init(void);
void mtk_wcn_wlan_gen4_exit(void);

#endif
