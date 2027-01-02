/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _BL8000_ROLES_H
#define _BL8000_ROLES_H

/* This file is included by gl_cfg80211.h after struct bl8000_sta. */
struct bl_peer {
	u8 addr[ETH_ALEN];
	bool present;
	bool keyed;
	bool confirmed;
	bool authorized;
};

struct bl_role {
	spinlock_t lock;
	struct bl_peer peer[16];
	struct completion started;
	int start_error;
	u64 scan_id;
	struct MSG_P2P_SCAN_REQUEST *abort_scan;
	u64 roc;
	struct ieee80211_channel *listen;
	bool ready;
	bool cancel;
	u8 target[ETH_ALEN];
	u8 channel;
	u8 index;
	bool beaconing;
	bool stopping;
	u8 gtk;
	bool client;
	bool provisioning;
	bool connecting;
	bool associated;
	bool client_key;
	bool device_init;
	bool role_init;
};

static inline bool bl_is_go(enum nl80211_iftype type)
{
	return type == NL80211_IFTYPE_AP || type == NL80211_IFTYPE_P2P_GO;
}

void bl_role_filter(struct bl8000_sta *sta);
void bl_role_register(struct wiphy *, struct wireless_dev *, u16, bool);
int bl_role_tx(struct wiphy *, struct wireless_dev *, struct cfg80211_mgmt_tx_params *,
	       u64 *);
struct bl_role *bl_role_state(struct bl8000_sta *sta);
struct GLUE_INFO *bl_role_glue(struct wiphy *w, struct net_device *dev);
int bl_role_prepare(struct bl8000_sta *sta, enum nl80211_iftype type);
void bl_role_quiesce(struct bl8000_sta *sta);
void bl_role_release(struct bl8000_sta *sta);
bool bl_role_bss(struct GLUE_INFO *glue, u8 idx);
bool bl_role_frame(struct net_device *dev, struct sk_buff *skb, u8 idx, bool tx);
bool bl_role_peer(struct net_device *dev, const u8 *addr, bool add);
bool bl_role_confirm(struct net_device *dev, const u8 *addr);
void bl_role_key(struct net_device *dev, const u8 *addr, bool pairwise, u8 index, bool set);
void bl_role_start_failed(struct GLUE_INFO *g, int error);
bool bl_role_ready(struct net_device *dev, u8 index, u8 channel);
int bl_direct_scan(struct wiphy *, struct cfg80211_scan_request *);
void bl_direct_abort_scan(struct wiphy *, struct wireless_dev *);
void bl_direct_end(struct bl8000_sta *);
void bl_direct_roc_event(struct GLUE_INFO *, u64, u32, u32, bool);
int bl_direct_roc(struct wiphy *, struct wireless_dev *, struct ieee80211_channel *,
		  unsigned int, u64 *);
int bl_direct_cancel(struct wiphy *, struct wireless_dev *, u64);
int bl_direct_cancel_tx(struct wiphy *, struct wireless_dev *, u64);
int bl_direct_connect(struct wiphy *, struct net_device *, struct cfg80211_connect_params *);
int bl_direct_disconnect(struct wiphy *, struct net_device *, u16);
int bl_role_change(struct wiphy *, struct net_device *, enum nl80211_iftype,
		   struct vif_params *);
int bl_start_ap(struct wiphy *, struct net_device *, struct cfg80211_ap_settings *);
int bl_change_beacon(struct wiphy *, struct net_device *, struct cfg80211_beacon_data *);
int bl_stop_ap(struct wiphy *, struct net_device *);
int bl_change_bss(struct wiphy *, struct net_device *, struct bss_parameters *);
int bl_change_station(struct wiphy *, struct net_device *, const u8 *,
		      struct station_parameters *);
int bl_del_station(struct wiphy *, struct net_device *, struct station_del_parameters *);
int bl_peer_info(struct wiphy *, struct net_device *, const u8 *, int, u8 *,
		 struct station_info *);
#endif
