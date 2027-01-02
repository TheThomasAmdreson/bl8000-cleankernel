/******************************************************************************
 *
 * This file is provided under a dual license.  When you use or
 * distribute this software, you may choose to be licensed under
 * version 2 of the GNU General Public License ("GPLv2 License")
 * or BSD License.
 *
 * GPLv2 License
 *
 * Copyright(C) 2016 MediaTek Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of version 2 of the GNU General Public License as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See http://www.gnu.org/licenses/gpl-2.0.html for more details.
 *
 * BSD LICENSE
 *
 * Copyright(C) 2016 MediaTek Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 *  * Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *  * Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 *****************************************************************************/
/*
 ** Id: @(#) gl_p2p.c@@
 */

/*! \file   gl_p2p.c
 *    \brief  Main routines of Linux driver interface for Wi-Fi Direct
 *
 *    This file contains the main routines of Linux driver
 *    for MediaTek Inc. 802.11 Wireless LAN Adapters.
 */

/******************************************************************************
 *                         C O M P I L E R   F L A G S
 ******************************************************************************
 */

/******************************************************************************
 *                    E X T E R N A L   R E F E R E N C E S
 ******************************************************************************
 */

/* BL8000 SOC5_0. MediaTek GPL v2, e98a79d08544.
 * For the two factory correspondences see Documentation/bl8000/wifi/. */
#include <linux/mm.h>
#include <linux/etherdevice.h>
#include "precomp.h"
#include "bl8000_wlan.h"

struct net_device *g_P2pPrDev;
struct wireless_dev *gprP2pWdev[KAL_P2P_NUM];
struct wireless_dev *gprP2pRoleWdev[KAL_P2P_NUM];
struct net_device *gPrP2pDev[KAL_P2P_NUM];
uint32_t g_u4DevIdx[KAL_P2P_NUM];

/* One physical port. The P2P device BSS is a firmware context, never
 * another Linux data interface. Keep both contexts through the last RX,
 * timer and TX completion. Only a cold WMT stop frees the allocation.
 */
struct bl_p2p_store {
	struct bl_role role;
	struct GL_P2P_INFO link;
	struct GL_P2P_DEV_INFO ctrl;
	struct P2P_INFO info;
	struct P2P_DEV_FSM_INFO device;
	struct P2P_CONNECTION_SETTINGS settings;
	struct P2P_SPECIFIC_BSS_INFO specific;
};

struct bl_role *bl_role_state(struct bl8000_sta *sta)
{
	struct bl_p2p_store *s = smp_load_acquire(&sta->role);

	return s ? &s->role : NULL;
}

u_int8_t p2PAllocInfo(struct GLUE_INFO *g, uint8_t id)
{
	struct net_device *dev = g->prDevHandler;
	struct bl8000_sta *sta = wiphy_priv(dev->ieee80211_ptr->wiphy);
	struct ADAPTER *ad = g->prAdapter;
	struct bl_p2p_store *s;

	if (id || sta->role || ad->ucHwBssIdNum < 2 ||
	    ad->ucP2PDevBssIdx != ad->ucHwBssIdNum ||
	    ad->ucP2PDevBssIdx >= ARRAY_SIZE(ad->aprBssInfo) ||
	    !ad->aprBssInfo[ad->ucP2PDevBssIdx])
		return FALSE;
	s = kvzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return FALSE;
	spin_lock_init(&s->role.lock);
	init_completion(&s->role.started);
	init_completion(&s->link.rStopApComp);
	s->link.prDevHandler = dev;
	s->link.aprRoleHandler = dev;
	s->link.prWdev = &sta->wdev;
	s->info.u4DeviceNum = 1;
	g->prP2PInfo[0] = &s->link;
	g->prP2PDevInfo = &s->ctrl;
	ad->prP2pInfo = &s->info;
	ad->rWifiVar.prP2pDevFsmInfo = &s->device;
	ad->rWifiVar.prP2PConnSettings[0] = &s->settings;
	ad->rWifiVar.prP2pSpecificBssInfo[0] = &s->specific;
	ether_addr_copy(ad->rWifiVar.aucDeviceAddress, dev->dev_addr);
	ether_addr_copy(ad->rWifiVar.aucInterfaceAddress[0], dev->dev_addr);
	g_P2pPrDev = gPrP2pDev[0] = dev;
	gprP2pWdev[0] = gprP2pRoleWdev[0] = &sta->wdev;
	smp_store_release(&sta->role, s);
	return TRUE;
}

u_int8_t p2PFreeInfo(struct GLUE_INFO *g, uint8_t id)
{
	struct bl8000_sta *sta = wiphy_priv(g->prDevHandler->ieee80211_ptr->wiphy);
	struct ADAPTER *ad = g->prAdapter;
	struct bl_p2p_store *s = sta->role;

	if (id || !s || s->role.role_init || s->role.device_init)
		return FALSE;
	g_P2pPrDev = gPrP2pDev[0] = NULL;
	gprP2pWdev[0] = gprP2pRoleWdev[0] = NULL;
	g->prP2PInfo[0] = NULL;
	g->prP2PDevInfo = NULL;
	ad->prP2pInfo = NULL;
	ad->rWifiVar.prP2pDevFsmInfo = NULL;
	ad->rWifiVar.prP2PConnSettings[0] = NULL;
	ad->rWifiVar.prP2pSpecificBssInfo[0] = NULL;
	sta->role = NULL;
	kvfree_sensitive(s, sizeof(*s));
	return TRUE;
}

static uint32_t bl_role_open_oid(struct ADAPTER *ad, void *buf, u32 len, u32 *done)
{
	struct GLUE_INFO *g = ad->prGlueInfo;
	struct bl8000_sta *sta = wiphy_priv(g->prDevHandler->ieee80211_ptr->wiphy);
	struct bl_role *r;
	u8 index, type;
	bool ap;

	if (len != sizeof(type) || !buf || !done)
		return WLAN_STATUS_INVALID_LENGTH;
	*done = len;
	type = *(u8 *)buf;
	ap = type == NL80211_IFTYPE_AP;
	if (sta->role_fault || sta->shutting_down ||
	    kalGetMediaStateIndicated(g, 0) == MEDIA_STATE_CONNECTED ||
	    READ_ONCE(g->prScanRequest) || READ_ONCE(sta->external))
		return WLAN_STATUS_NOT_ACCEPTED;
	r = bl_role_state(sta);
	if (r) {
		if (!r->role_init || r->stopping)
			return WLAN_STATUS_NOT_ACCEPTED;
		if ((ad->u4P2pMode == RUNNING_AP_MODE) != ap) {
			if (r->beaconing || r->connecting || r->associated ||
			    r->roc || r->scan_id || IS_NET_ACTIVE(ad, r->index))
				return WLAN_STATUS_NOT_ACCEPTED;
			ad->u4P2pMode = ap ? RUNNING_AP_MODE : RUNNING_P2P_MODE;
			p2pFuncInitConnectionSettings(ad, ad->rWifiVar.prP2PConnSettings[0], ap);
		}
		return WLAN_STATUS_SUCCESS;
	}
	if (!p2PAllocInfo(g, 0))
		return WLAN_STATUS_RESOURCES;
	r = bl_role_state(sta);
	ad->u4P2pMode = ap ? RUNNING_AP_MODE : RUNNING_P2P_MODE;
	p2pFuncInitConnectionSettings(ad, ad->rWifiVar.prP2PConnSettings[0], ap);
	if (p2pDevFsmInit(ad) != ad->ucP2PDevBssIdx)
		goto fail;
	r->device_init = true;
	index = p2pRoleFsmInit(ad, 0);
	if (!index || index >= ad->ucHwBssIdNum ||
	    !P2P_ROLE_INDEX_2_ROLE_FSM_INFO(ad, 0))
		goto fail;
	r->index = index;
	wlanBindBssIdxToNetInterface(g, index, g->prDevHandler);
	ad->rP2PRegState = ENUM_P2P_REG_STATE_REGISTERED;
	ad->rP2PNetRegState = ENUM_NET_REG_STATE_REGISTERED;
	ad->fgIsP2PRegistered = TRUE;
	smp_store_release(&r->role_init, true);
	bl_role_filter(sta);
	return WLAN_STATUS_SUCCESS;

fail:
	/* The common stop path owns even a partly initialized device. */
	WRITE_ONCE(sta->role_fault, true);
	return WLAN_STATUS_RESOURCES;
}

int bl_role_prepare(struct bl8000_sta *sta, enum nl80211_iftype type)
{
	u8 request = type;
	u32 done = 0, status;

	if (!bl8000_sta_regd_ready(sta->wdev.wiphy) || sta->role_fault ||
	    sta->shutting_down || !wlanIsDriverReady(sta->glue))
		return -ENETDOWN;
	status = kalIoctl(sta->glue, bl_role_open_oid, &request, sizeof(request),
			  FALSE, FALSE, FALSE, &done);
	if (status != WLAN_STATUS_SUCCESS) {
		int err = status == WLAN_STATUS_RESOURCES ? -ENOMEM : -EBUSY;

		bl8000_role_note(BL_ROLE_CONTEXT, err);
		return err;
	}
	bl8000_role_note(BL_ROLE_CONTEXT, 0);
	return 0;
}

bool bl_role_bss(struct GLUE_INFO *g, u8 idx)
{
	struct ADAPTER *ad = g->prAdapter;
	struct P2P_ROLE_FSM_INFO *fsm;

	if (!ad || !idx || idx >= ad->ucHwBssIdNum ||
	    !READ_ONCE(ad->fgIsP2PRegistered))
		return false;
	fsm = P2P_ROLE_INDEX_2_ROLE_FSM_INFO(ad, 0);
	return fsm && fsm->ucBssIndex == idx && g->prDevHandler &&
	       wlanGetBssIdx(g->prDevHandler) == idx;
}

struct GLUE_INFO *bl_role_glue(struct wiphy *w, struct net_device *dev)
{
	struct bl8000_sta *sta;
	struct GLUE_INFO *g;

	if (!w || !dev)
		return NULL;
	sta = wiphy_priv(w);
	g = sta->glue;
	if (!g || !g->prAdapter || sta->wdev.netdev != dev ||
	    dev->ieee80211_ptr != &sta->wdev || READ_ONCE(sta->role_fault) ||
	    READ_ONCE(sta->shutting_down) || !READ_ONCE(g->fgIsRegistered) ||
	    !wlanIsDriverReady(g) || kalIsResetting() || wlanIsChipAssert(g->prAdapter) ||
	    !bl8000_sta_regd_ready(w) || !bl_role_bss(g, wlanGetBssIdx(dev)))
		return NULL;
	return g;
}

/* All three workers and the IRQ have stopped. Retain the backing store
 * until queues, management timers and delayed confirmations are drained. */
void bl_role_quiesce(struct bl8000_sta *sta)
{
	struct bl_role *r = bl_role_state(sta);
	struct ADAPTER *ad = sta->glue->prAdapter;

	if (!r)
		return;
	r->stopping = true;
	ad->rP2PNetRegState = ENUM_NET_REG_STATE_UNREGISTERING;
	if (r->role_init) {
		p2pRoleFsmUninit(ad, 0);
		wlanBindBssIdxToNetInterface(sta->glue, r->index, NULL);
		r->role_init = false;
	}
	if (r->device_init) {
		p2pDevFsmUninit(ad);
		r->device_init = false;
	}
	ad->fgIsP2PRegistered = FALSE;
	ad->rP2PRegState = ENUM_P2P_REG_STATE_UNREGISTERED;
	ad->rP2PNetRegState = ENUM_NET_REG_STATE_UNREGISTERED;
}

void bl_role_release(struct bl8000_sta *sta)
{
	if (sta->role)
		p2PFreeInfo(sta->glue, 0);
}

void p2pSetMulticastListWorkQueueWrapper(struct GLUE_INFO *g)
{
	struct bl8000_sta *sta = wiphy_priv(g->prDevHandler->ieee80211_ptr->wiphy);

	if (!READ_ONCE(sta->shutting_down))
		mod_delayed_work(system_wq, &sta->multicast, 0);
}

/* A firmware STA record alone never opens the controlled port. Key
 * installation and the AP SME's authorization are independent events.
 * Avoid retaining a STA_RECORD pointer across a worker boundary.
 */
static struct bl_peer *bl_lookup(struct bl_role *r, const u8 *addr)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(r->peer); i++)
		if (r->peer[i].present && ether_addr_equal(r->peer[i].addr, addr))
			return &r->peer[i];
	return NULL;
}

bool bl_role_peer(struct net_device *dev, const u8 *addr, bool add)
{
	struct bl8000_sta *sta = wiphy_priv(dev->ieee80211_ptr->wiphy);
	struct bl_role *r = bl_role_state(sta);
	struct bl_peer *p;
	unsigned int i;

	if (!r || !is_valid_ether_addr(addr) || READ_ONCE(sta->shutting_down))
		return false;
	spin_lock_bh(&r->lock);
	p = bl_lookup(r, addr);
	if (!p && add && r->beaconing && !r->stopping) {
		for (i = 0; i < ARRAY_SIZE(r->peer); i++) {
			if (!r->peer[i].present) {
				p = &r->peer[i];
				break;
			}
		}
	}
	if (p) {
		memset(p, 0, sizeof(*p));
		if (add) {
			ether_addr_copy(p->addr, addr);
			p->present = true;
		}
	}
	spin_unlock_bh(&r->lock);
	if (p)
		bl8000_role_note(add ? BL_ROLE_PEER_IN : BL_ROLE_PEER_OUT, 0);
	return p != NULL;
}

bool bl_role_confirm(struct net_device *dev, const u8 *addr)
{
	struct bl8000_sta *sta = wiphy_priv(dev->ieee80211_ptr->wiphy);
	struct bl_role *r = bl_role_state(sta);
	struct bl_peer *p;

	if (!r || READ_ONCE(sta->shutting_down))
		return false;
	spin_lock_bh(&r->lock);
	p = bl_lookup(r, addr);
	if (p)
		p->confirmed = true;
	spin_unlock_bh(&r->lock);
	return p != NULL;
}

void bl_role_key(struct net_device *dev, const u8 *addr, bool pairwise, u8 index, bool set)
{
	struct bl8000_sta *sta = wiphy_priv(dev->ieee80211_ptr->wiphy);
	struct bl_role *r = bl_role_state(sta);
	struct bl_peer *p;

	if (!r || !wlanGetBssIdx(dev))
		return;
	spin_lock_bh(&r->lock);
	if (!pairwise) {
		if (index < 4) {
			if (set)
				r->gtk |= BIT(index);
			else
				r->gtk &= ~BIT(index);
		}
	} else if (r->client) {
		r->client_key = set;
		if (!set)
			r->peer[0].confirmed = false;
	} else if (addr) {
		p = bl_lookup(r, addr);
		if (p) {
			p->keyed = set;
			if (!set) {
				p->authorized = false;
				p->confirmed = false;
			}
		}
	}
	spin_unlock_bh(&r->lock);
}

bool bl_role_frame(struct net_device *dev, struct sk_buff *skb, u8 idx, bool tx)
{
	struct bl8000_sta *sta = wiphy_priv(dev->ieee80211_ptr->wiphy);
	struct bl_role *r;
	struct bl_peer *p;
	struct ethhdr *eth;
	bool allow = false;

	/* Before the first request for another role only the station
	 * interface exists. Keep the stock receive fallback for that case. */
	if (!READ_ONCE(sta->role) && !READ_ONCE(sta->role_fault))
		return sta->wdev.iftype == NL80211_IFTYPE_STATION;
	if (idx != wlanGetBssIdx(dev) || READ_ONCE(sta->role_fault))
		return false;
	if (!idx)
		return sta->wdev.iftype == NL80211_IFTYPE_STATION;
	r = bl_role_state(sta);
	if (!r || idx != r->index || !pskb_may_pull(skb, ETH_HLEN))
		return false;
	eth = (struct ethhdr *)skb->data;
	spin_lock_bh(&r->lock);
	if (r->stopping)
		goto out;
	if (r->client) {
		allow = r->associated && (eth->h_proto == htons(ETH_P_PAE) ||
			(!r->provisioning && r->client_key && r->peer[0].confirmed && r->gtk));
	} else if (r->beaconing) {
		if (tx && is_multicast_ether_addr(eth->h_dest)) {
			allow = r->gtk;
		} else {
			p = bl_lookup(r, tx ? eth->h_dest : eth->h_source);
			allow = p && (eth->h_proto == htons(ETH_P_PAE) ||
				      (p->keyed && p->confirmed && p->authorized));
		}
	}
out:
	spin_unlock_bh(&r->lock);
	if (eth->h_proto != htons(ETH_P_PAE))
		bl8000_role_note(!allow ? BL_ROLE_BLOCKED :
				 tx ? BL_ROLE_DATA_TX : BL_ROLE_DATA_RX, 0);
	return allow;
}

int bl_change_station(struct wiphy *w, struct net_device *dev, const u8 *addr,
		      struct station_parameters *params)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct bl_role *r = bl_role_state(sta);
	struct bl_peer *p;
	int err = -ENOENT;

	if (!bl_role_glue(w, dev) || !r || !addr || !params || r->client)
		return -EOPNOTSUPP;
	if (params->sta_flags_mask & ~(BIT(NL80211_STA_FLAG_AUTHORIZED) |
				      BIT(NL80211_STA_FLAG_WME) |
				      BIT(NL80211_STA_FLAG_SHORT_PREAMBLE) |
				      BIT(NL80211_STA_FLAG_MFP)))
		return -EOPNOTSUPP;
	spin_lock_bh(&r->lock);
	p = bl_lookup(r, addr);
	if (p) {
		if (params->sta_flags_mask & BIT(NL80211_STA_FLAG_AUTHORIZED))
			p->authorized = !!(params->sta_flags_set &
					    BIT(NL80211_STA_FLAG_AUTHORIZED));
		err = 0;
	}
	spin_unlock_bh(&r->lock);
	if (!err && (params->sta_flags_set & params->sta_flags_mask &
		     BIT(NL80211_STA_FLAG_AUTHORIZED)))
		bl8000_role_note(BL_ROLE_AUTHORIZE, 0);
	return err;
}

int bl_peer_info(struct wiphy *w, struct net_device *dev, const u8 *peer,
		 int index, u8 *addr, struct station_info *info)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct bl_role *r = bl_role_state(sta);
	unsigned int i;
	int err = -ENOENT;

	if (!bl_role_glue(w, dev) || !r || !info)
		return -ENETDOWN;
	spin_lock_bh(&r->lock);
	for (i = 0; i < ARRAY_SIZE(r->peer); i++) {
		struct bl_peer *p = &r->peer[i];

		if (!p->present || (peer ? !ether_addr_equal(peer, p->addr) : index-- != 0))
			continue;
		if (addr)
			ether_addr_copy(addr, p->addr);
		info->filled |= BIT_ULL(NL80211_STA_INFO_STA_FLAGS);
		info->sta_flags.mask = BIT(NL80211_STA_FLAG_AUTHORIZED) |
				       BIT(NL80211_STA_FLAG_ASSOCIATED);
		info->sta_flags.set = BIT(NL80211_STA_FLAG_ASSOCIATED);
		if (r->client ? (r->client_key && p->confirmed && r->gtk && !r->provisioning) :
		    (p->keyed && p->confirmed && p->authorized))
			info->sta_flags.set |= BIT(NL80211_STA_FLAG_AUTHORIZED);
		err = 0;
		break;
	}
	spin_unlock_bh(&r->lock);
	return err;
}

void bl_role_start_failed(struct GLUE_INFO *g, int error)
{
	struct bl8000_sta *sta = wiphy_priv(g->prDevHandler->ieee80211_ptr->wiphy);
	struct bl_role *r = bl_role_state(sta);

	if (!r || READ_ONCE(sta->shutting_down))
		return;
	spin_lock_bh(&r->lock);
	if (!r->stopping && !r->beaconing && r->channel && !r->start_error) {
		r->start_error = error;
		complete(&r->started);
	}
	spin_unlock_bh(&r->lock);
}

bool bl_role_ready(struct net_device *dev, u8 index, u8 channel)
{
	struct bl8000_sta *sta = wiphy_priv(dev->ieee80211_ptr->wiphy);
	struct bl_role *r = bl_role_state(sta);
	bool ok;

	if (!r || !bl_is_go(sta->wdev.iftype) || READ_ONCE(sta->shutting_down))
		return false;
	spin_lock_bh(&r->lock);
	ok = index == r->index && channel == r->channel && !r->stopping &&
	     !r->start_error &&
	     !READ_ONCE(sta->role_fault);
	if (ok) {
		r->beaconing = true;
		netif_carrier_on(dev);
		netif_tx_start_all_queues(dev);
		complete(&r->started);
	}
	spin_unlock_bh(&r->lock);
	if (ok)
		bl8000_role_note(BL_ROLE_CARRIER, 0);
	return ok;
}
