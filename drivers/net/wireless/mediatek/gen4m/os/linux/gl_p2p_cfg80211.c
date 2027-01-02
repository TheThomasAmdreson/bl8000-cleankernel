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
 ** Id: @(#) gl_p2p_cfg80211.c@@
 */

/*! \file   gl_p2p_cfg80211.c
 *    \brief  Main routines of Linux driver interface for Wi-Fi Direct
 *	    using cfg80211 interface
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

#include "precomp.h"
#include "gl_cfg80211.h"
#include "bl8000_wlan.h"
#include <linux/etherdevice.h>

/* The stock module shares its wiphy. This port binds role zero to the
 * already registered interface and never creates an untracked netdev.
 * NL80211 serializes interface changes with RTNL. */
int bl_role_change(struct wiphy *w, struct net_device *dev,
		   enum nl80211_iftype type, struct vif_params *params)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct NETDEV_PRIVATE_GLUE_INFO *priv = netdev_priv(dev);
	struct bl_role *r = bl_role_state(sta);
	int ret;

	if (dev != sta->wdev.netdev || !bl8000_sta_regd_ready(w) ||
	    !wlanIsDriverReady(sta->glue) || sta->role_fault)
		return -ENETDOWN;
	if (type >= NUM_NL80211_IFTYPES || !(w->interface_modes & BIT(type)) ||
	    (params && params->use_4addr > 0))
		return -EOPNOTSUPP;
	if (type == sta->wdev.iftype)
		return 0;
	if (READ_ONCE(sta->glue->prScanRequest) || READ_ONCE(sta->external) ||
	    kalGetMediaStateIndicated(sta->glue, 0) == MEDIA_STATE_CONNECTED ||
	    (r && (READ_ONCE(r->scan_id) || READ_ONCE(r->beaconing) ||
		   READ_ONCE(r->connecting) ||
		   READ_ONCE(r->associated) || READ_ONCE(r->stopping))))
		return -EBUSY;
	if (type != NL80211_IFTYPE_STATION) {
		ret = bl_role_prepare(sta, type);
		if (ret)
			return ret;
		r = bl_role_state(sta);
		if (!r || !smp_load_acquire(&r->role_init))
			return -ENODEV;
	}
	netif_carrier_off(dev);
	netif_tx_disable(dev);
	cancel_delayed_work_sync(&sta->multicast);
	if (r) {
		spin_lock_bh(&r->lock);
		memset(r->peer, 0, sizeof(r->peer));
		r->client = type == NL80211_IFTYPE_P2P_CLIENT;
		r->gtk = false;
		r->client_key = false;
		r->provisioning = false;
		r->channel = 0;
		spin_unlock_bh(&r->lock);
	}
	WRITE_ONCE(priv->ucIsP2p, type != NL80211_IFTYPE_STATION);
	WRITE_ONCE(priv->ucBssIdx, type == NL80211_IFTYPE_STATION ? 0 : r->index);
	WRITE_ONCE(sta->wdev.iftype, type);
	bl8000_role_note(BL_ROLE_CHANGE, 0);
	if (r) {
		struct BSS_INFO *bss = sta->glue->prAdapter->aprBssInfo[r->index];

		bss->eIftype = type == NL80211_IFTYPE_AP ? IFTYPE_AP :
			       type == NL80211_IFTYPE_P2P_GO ? IFTYPE_P2P_GO :
			       r->client ? IFTYPE_P2P_CLIENT : IFTYPE_P2P_DEVICE;
		kalP2PSetRole(sta->glue, bl_is_go(type) ? 2 : r->client ? 1 : 0, 0);
		bl_role_filter(sta);
	}
	if (netif_running(dev)) {
		netif_tx_wake_all_queues(dev);
		p2pSetMulticastListWorkQueueWrapper(sta->glue);
	}
	return 0;
}

static bool bl_rf(struct wiphy *w, struct ieee80211_channel *ch,
		  struct RF_CHANNEL_INFO *rf)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	int number;

	if (!ch || !bl8000_sta_regd_ready(w) ||
	    ieee80211_get_channel(w, ch->center_freq) != ch ||
	    (ch->flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_IR |
			  IEEE80211_CHAN_RADAR)) ||
	    (ch->band != KAL_BAND_2GHZ && ch->band != KAL_BAND_5GHZ))
		return false;
	number = ieee80211_frequency_to_channel(ch->center_freq);
	if (number <= 0 || number > U8_MAX)
		return false;
	memset(rf, 0, sizeof(*rf));
	rf->ucChannelNum = number;
	rf->eBand = ch->band == KAL_BAND_2GHZ ? BAND_2G4 : BAND_5G;
	rf->u2PriChnlFreq = ch->center_freq;
	rf->u4CenterFreq1 = ch->center_freq;
	rf->ucChnlBw = MAX_BW_20MHZ;
	return rlmDomainIsLegalChannel(sta->glue->prAdapter, rf->eBand, number) &&
	       !bl8000_scan_passive(rf->eBand, number);
}

static bool bl_psk(const struct cfg80211_crypto_settings *c)
{
	return c->wpa_versions == NL80211_WPA_VERSION_2 &&
	       c->cipher_group == WLAN_CIPHER_SUITE_CCMP &&
	       c->n_ciphers_pairwise == 1 &&
	       c->ciphers_pairwise[0] == WLAN_CIPHER_SUITE_CCMP &&
	       c->n_akm_suites == 1 && c->akm_suites[0] == WLAN_AKM_SUITE_PSK &&
	       !c->control_port_over_nl80211;
}

/* The firmware constructs TIM itself. Validate every variable length
 * part before the Gen4m beacon parser can cache it. Each update replaces
 * both halves so a short replacement can't reuse an old body offset. */
static bool bl_ies(const u8 *p, size_t n, bool *rsn, bool direct)
{
	static const u8 wps[] = { 0x00, 0x50, 0xf2, 4 };
	static const u8 wpa[] = { 0x00, 0x50, 0xf2, 1 };
	static const u8 ccmp_psk[] = {
		1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
		1, 0, 0, 0x0f, 0xac, 2,
	};
	size_t remain = n;

	if (n && !p)
		return false;
	while (remain) {
		unsigned int id, len;

		if (remain < 2 || p[1] > remain - 2)
			return false;
		id = p[0];
		len = p[1];
		p += 2;
		remain -= len + 2;
		switch (id) {
		case WLAN_EID_SSID:
			if (len > IEEE80211_MAX_SSID_LEN)
				return false;
			break;
		case WLAN_EID_SUPP_RATES:
			if (!len || len > 8)
				return false;
			break;
		case WLAN_EID_DS_PARAMS:
			if (len != 1)
				return false;
			break;
		case WLAN_EID_TIM:
			return false;
		case WLAN_EID_HT_OPERATION:
			if (len != sizeof(struct ieee80211_ht_operation))
				return false;
			break;
		case WLAN_EID_HT_CAPABILITY:
			if (len != sizeof(struct ieee80211_ht_cap))
				return false;
			break;
		case WLAN_EID_RSN:
			if (!rsn || *rsn || len < sizeof(ccmp_psk) ||
			    len > ELEM_MAX_LEN_RSN || memcmp(p, ccmp_psk, sizeof(ccmp_psk)))
				return false;
			*rsn = true;
			break;
		case WLAN_EID_VENDOR_SPECIFIC:
			if (len < 4 || !memcmp(p, wpa, sizeof(wpa)) ||
			    (!direct && !memcmp(p, wps, sizeof(wps))))
				return false;
			break;
		default:
			break;
		}
		p += len;
	}
	return true;
}

static struct MSG_P2P_BEACON_UPDATE *
bl_beacon(struct GLUE_INFO *g, const struct cfg80211_beacon_data *b)
{
	struct net_device *dev = g->prDevHandler;
	bool direct = dev->ieee80211_ptr->iftype == NL80211_IFTYPE_P2P_GO;
	const struct ieee80211_mgmt *hdr = (const void *)b->head;
	const size_t fixed = offsetof(struct WLAN_BEACON_FRAME, aucInfoElem);
	struct MSG_P2P_BEACON_UPDATE *msg;
	bool rsn = false;
	size_t bytes;

	if (!hdr || !b->tail || !b->tail_len || b->head_len < fixed || b->head_len > fixed + MAX_IE_LENGTH ||
	    b->tail_len > MAX_IE_LENGTH - (b->head_len - fixed) ||
	    b->assocresp_ies_len > VENDOR_SPECIFIC_IE_LENGTH ||
	    !ieee80211_is_beacon(hdr->frame_control) ||
	    !ether_addr_equal(hdr->sa, dev->dev_addr) ||
	    !ether_addr_equal(hdr->bssid, dev->dev_addr) ||
	    !(le16_to_cpu(hdr->u.beacon.capab_info) & WLAN_CAPABILITY_PRIVACY) ||
	    !bl_ies(b->head + fixed, b->head_len - fixed, &rsn, direct) ||
	    !bl_ies(b->tail, b->tail_len, &rsn, direct) || !rsn ||
	    !bl_ies(b->assocresp_ies, b->assocresp_ies_len, NULL, direct))
		return ERR_PTR(-EINVAL);
	bytes = sizeof(*msg) + b->head_len + b->tail_len + b->assocresp_ies_len;
	msg = cnmMemAlloc(g->prAdapter, RAM_TYPE_MSG, bytes);
	if (!msg)
		return ERR_PTR(-ENOMEM);
	memset(msg, 0, sizeof(*msg));
	msg->rMsgHdr.eMsgId = MID_MNY_P2P_BEACON_UPDATE;
	msg->u4BcnHdrLen = b->head_len;
	msg->pucBcnHdr = msg->aucBuffer;
	memcpy(msg->pucBcnHdr, b->head, b->head_len);
	if (b->tail_len) {
		msg->u4BcnBodyLen = b->tail_len;
		msg->pucBcnBody = msg->aucBuffer + b->head_len;
		memcpy(msg->pucBcnBody, b->tail, b->tail_len);
	}
	if (b->assocresp_ies_len) {
		msg->u4AssocRespLen = b->assocresp_ies_len;
		msg->pucAssocRespIE = msg->aucBuffer + b->head_len + b->tail_len;
		memcpy(msg->pucAssocRespIE, b->assocresp_ies, b->assocresp_ies_len);
	}
	return msg;
}

static void bl_mail(struct GLUE_INFO *g, struct MSG_HDR *msg)
{
	mboxSendMsg(g->prAdapter, MBOX_ID_0, msg, MSG_SEND_METHOD_BUF);
}

static int bl_ap_submit(struct wiphy *w, struct net_device *dev,
		struct cfg80211_ap_settings *cfg)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct GLUE_INFO *g = bl_role_glue(w, dev);
	struct bl_role *r = bl_role_state(sta);
	struct MSG_P2P_BEACON_UPDATE *beacon;
	struct MSG_P2P_START_AP *start;
	struct RF_CHANNEL_INFO rf;
	int err;

	if (!g || !r || !bl_is_go(sta->wdev.iftype))
		return -ENETDOWN;
	if (r->beaconing || r->stopping || r->channel)
		return -EBUSY;
	if (!cfg || !cfg->privacy || !bl_psk(&cfg->crypto) ||
	    !cfg->ssid || !cfg->ssid_len || cfg->ssid_len > sizeof(start->aucSsid) ||
	    cfg->dtim_period <= 0 || cfg->dtim_period > U8_MAX ||
	    cfg->beacon_interval <= 0 || cfg->beacon_interval > U16_MAX ||
	    (cfg->chandef.width != NL80211_CHAN_WIDTH_20 &&
	     cfg->chandef.width != NL80211_CHAN_WIDTH_20_NOHT) ||
	    !cfg80211_chandef_valid(&cfg->chandef) ||
	    !bl_rf(w, cfg->chandef.chan, &rf))
		return -EINVAL;
	beacon = bl_beacon(g, &cfg->beacon);
	bl8000_role_note(BL_ROLE_BEACON, IS_ERR(beacon) ? PTR_ERR(beacon) : 0);
	if (IS_ERR(beacon))
		return PTR_ERR(beacon);
	start = cnmMemAlloc(g->prAdapter, RAM_TYPE_MSG, sizeof(*start));
	if (!start) {
		cnmMemFree(g->prAdapter, beacon);
		return -ENOMEM;
	}
	memset(start, 0, sizeof(*start));
	start->rMsgHdr.eMsgId = MID_MNY_P2P_START_AP;
	start->fgIsPrivacy = true;
	start->u4BcnInterval = cfg->beacon_interval;
	start->u4DtimPeriod = cfg->dtim_period;
	start->ucHiddenSsidType = cfg->hidden_ssid;
	start->u2SsidLen = cfg->ssid_len;
	memcpy(start->aucSsid, cfg->ssid, cfg->ssid_len);
	kalP2PSetRole(g, 2, 0);
	p2pFuncSetChannel(g->prAdapter, 0, &rf);
	reinit_completion(&r->started);
	spin_lock_bh(&r->lock);
	r->channel = rf.ucChannelNum;
	r->start_error = 0;
	spin_unlock_bh(&r->lock);
	bl_mail(g, &beacon->rMsgHdr);
	bl_mail(g, &start->rMsgHdr);
	err = wait_for_completion_timeout(&r->started, 4 * HZ) ?
		READ_ONCE(r->start_error) : -ETIMEDOUT;
	if (!err && !netif_carrier_ok(dev))
		err = -ENETDOWN;
	if (err) {
		/* A late grant must not be mistaken for a later attempt. */
		bl_stop_ap(w, dev);
		WRITE_ONCE(sta->role_fault, true);
	}
	return err;
}

int bl_start_ap(struct wiphy *w, struct net_device *dev,
		struct cfg80211_ap_settings *cfg)
{
	int ret;

	bl8000_role_note(BL_ROLE_AP_REQUEST, 0);
	ret = bl_ap_submit(w, dev, cfg);
	if (ret)
		bl8000_role_note(BL_ROLE_AP_FAIL, ret);
	return ret;
}

int bl_change_beacon(struct wiphy *w, struct net_device *dev,
		     struct cfg80211_beacon_data *b)
{
	struct GLUE_INFO *g = bl_role_glue(w, dev);
	struct bl_role *r = bl_role_state(wiphy_priv(w));
	struct MSG_P2P_BEACON_UPDATE *msg;

	if (!g || !r || !r->beaconing || r->stopping)
		return -ENETDOWN;
	msg = bl_beacon(g, b);
	if (IS_ERR(msg))
		return PTR_ERR(msg);
	bl_mail(g, &msg->rMsgHdr);
	return 0;
}

int bl_stop_ap(struct wiphy *w, struct net_device *dev)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct GLUE_INFO *g = bl_role_glue(w, dev);
	struct bl_role *r = bl_role_state(sta);
	struct MSG_P2P_STOP_AP *stop;
	struct completion *done;

	if (!g || !r || !bl_is_go(sta->wdev.iftype))
		return -ENETDOWN;
	if (!r->channel)
		return 0;
	stop = cnmMemAlloc(g->prAdapter, RAM_TYPE_MSG, sizeof(*stop));
	spin_lock_bh(&r->lock);
	r->stopping = true;
	r->beaconing = false;
	r->gtk = false;
	spin_unlock_bh(&r->lock);
	netif_carrier_off(dev);
	netif_tx_disable(dev);
	if (!stop) {
		WRITE_ONCE(sta->role_fault, true);
		return -ENOMEM;
	}
	done = &g->prP2PInfo[0]->rStopApComp;
	reinit_completion(done);
	memset(stop, 0, sizeof(*stop));
	stop->rMsgHdr.eMsgId = MID_MNY_P2P_STOP_AP;
	bl_mail(g, &stop->rMsgHdr);
	if (!wait_for_completion_timeout(done, 3 * HZ)) {
		bl8000_role_note(BL_ROLE_AP_STOP, -ETIMEDOUT);
		WRITE_ONCE(sta->role_fault, true);
		return -ETIMEDOUT;
	}
	bl8000_role_note(BL_ROLE_AP_STOP, 0);
	spin_lock_bh(&r->lock);
	memset(r->peer, 0, sizeof(r->peer));
	r->channel = 0;
	r->stopping = false;
	spin_unlock_bh(&r->lock);
	kalP2PSetRole(g, 0, 0);
	return 0;
}

int bl_change_bss(struct wiphy *w, struct net_device *dev, struct bss_parameters *p)
{
	if (!bl_role_glue(w, dev) || !bl_is_go(dev->ieee80211_ptr->iftype))
		return -ENETDOWN;
	/* The AP always isolates clients. ERP, slot time, rates and HT
	 * protection are maintained by the on-device SME and OBSS events. */
	if (!p || p->p2p_ctwindow > 0 || p->p2p_opp_ps > 0)
		return -EOPNOTSUPP;
	return 0;
}

static int bl_abort_peer(struct GLUE_INFO *g, const u8 *addr, u16 reason)
{
	struct MSG_P2P_CONNECTION_ABORT *abort;

	abort = cnmMemAlloc(g->prAdapter, RAM_TYPE_MSG, sizeof(*abort));
	if (!abort)
		return -ENOMEM;
	memset(abort, 0, sizeof(*abort));
	abort->rMsgHdr.eMsgId = MID_MNY_P2P_CONNECTION_ABORT;
	abort->fgSendDeauth = TRUE;
	abort->u2ReasonCode = reason ? reason : WLAN_REASON_DEAUTH_LEAVING;
	ether_addr_copy(abort->aucTargetID, addr);
	bl_mail(g, &abort->rMsgHdr);
	return 0;
}

int bl_del_station(struct wiphy *w, struct net_device *dev,
		   struct station_del_parameters *params)
{
	struct GLUE_INFO *g = bl_role_glue(w, dev);
	struct bl_role *r = bl_role_state(wiphy_priv(w));
	u8 pending[P2P_MAXIMUM_CLIENT_COUNT][ETH_ALEN];
	unsigned int i, count = 0;
	int ret;

	if (!g || !r || !params || !bl_is_go(dev->ieee80211_ptr->iftype))
		return -EOPNOTSUPP;
	spin_lock_bh(&r->lock);
	for (i = 0; i < ARRAY_SIZE(r->peer); i++) {
		struct bl_peer *p = &r->peer[i];

		if (!p->present || (params->mac && !is_broadcast_ether_addr(params->mac) &&
				    !ether_addr_equal(p->addr, params->mac)))
			continue;
		p->authorized = false;
		ether_addr_copy(pending[count++], p->addr);
	}
	spin_unlock_bh(&r->lock);
	for (i = 0; i < count; i++) {
		ret = bl_abort_peer(g, pending[i], params->reason_code);
		if (ret)
			return ret;
	}
	return 0;
}

void bl_role_filter(struct bl8000_sta *sta)
{
	struct GLUE_INFO *g = sta->glue;
	struct bl_role *r = bl_role_state(sta);
	u32 mask = 0;

	if (!r || !smp_load_acquire(&r->role_init) || READ_ONCE(sta->shutting_down))
		return;
	if (atomic_read(&sta->role_probes))
		mask |= PARAM_PACKET_FILTER_PROBE_REQ;
	if (atomic_read(&sta->role_actions))
		mask |= PARAM_PACKET_FILTER_ACTION_FRAME;
	WRITE_ONCE(g->prP2PDevInfo->u4OsMgmtFrameFilter, mask);
	set_bit(GLUE_FLAG_FRAME_FILTER_BIT, &g->ulFlag);
	wake_up_interruptible(&g->waitq);
}

/* Registration runs under cfg80211's mgmt registrations lock.
 * The callback takes no sleeping locks and never creates an interface. */
void bl_role_register(struct wiphy *w, struct wireless_dev *wd, u16 frame, bool reg)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	atomic_t *counter;

	if (wd != &sta->wdev || READ_ONCE(sta->shutting_down))
		return;
	switch (frame & IEEE80211_FCTL_STYPE) {
	case IEEE80211_STYPE_PROBE_REQ:
		counter = &sta->role_probes;
		break;
	case IEEE80211_STYPE_ACTION:
		counter = &sta->role_actions;
		break;
	default:
		return;
	}
	if (reg)
		atomic_inc(counter);
	else
		atomic_add_unless(counter, -1, 0);
	bl_role_filter(sta);
}

static int bl_send_mgmt(struct bl8000_sta *sta, u8 index,
			struct cfg80211_mgmt_tx_params *p, u64 *cookie,
			const struct RF_CHANNEL_INFO *rf, bool offchannel)
{
	struct ADAPTER *ad = sta->glue->prAdapter;
	struct MSG_MGMT_TX_REQUEST *msg;
	struct MSDU_INFO *msdu;
	u8 *frame;

	msg = cnmMemAlloc(ad, RAM_TYPE_MSG, sizeof(*msg));
	if (!msg)
		return -ENOMEM;
	msdu = cnmMgtPktAlloc(ad, MAC_TX_RESERVED_FIELD + p->len + sizeof(*cookie));
	if (!msdu) {
		cnmMemFree(ad, msg);
		return -ENOMEM;
	}
	memset(msg, 0, sizeof(*msg));
	*cookie = atomic64_inc_return(&sta->role_cookie);
	msg->rMsgHdr.eMsgId = MID_MNY_P2P_MGMT_TX;
	msg->prMgmtMsduInfo = msdu;
	msg->ucBssIdx = index;
	msg->u8Cookie = *cookie;
	msg->fgIsOffChannel = offchannel;
	msg->rChannelInfo = *rf;
	msg->eChnlExt = CHNL_EXT_SCN;
	msg->fgNoneCckRate = p->no_cck;
	msg->fgIsWaitRsp = !p->dont_wait_for_ack;
	msg->u4Duration = p->wait;
	msdu->ucBssIndex = index;
	msdu->u2FrameLength = p->len;
	frame = (u8 *)msdu->prPacket + MAC_TX_RESERVED_FIELD;
	memcpy(frame, p->buf, p->len);
	memcpy(frame + p->len, cookie, sizeof(*cookie));
	bl8000_role_note(BL_ROLE_MGMT_TX, 0);
	bl_mail(sta->glue, &msg->rMsgHdr);
	return 0;
}

/* Limit transition frames to the two Wi-Fi Alliance Direct formats.
 * This is not a general management-frame transmitter.
 */
static bool bl_direct_action(const u8 *frame, size_t len)
{
	const u8 *a = frame + WLAN_MAC_MGMT_HEADER_LEN;
	static const u8 p2p[] = { 0x50, 0x6f, 0x9a, 9 };

	if (len >= WLAN_MAC_MGMT_HEADER_LEN + 8 && a[0] == 4 && a[1] == 9 &&
	    !memcmp(a + 2, p2p, sizeof(p2p)) && a[6] <= 8)
		return true;
	return len >= WLAN_MAC_MGMT_HEADER_LEN + 7 && a[0] == 127 &&
	       !memcmp(a + 1, p2p, sizeof(p2p)) && a[5] <= 3;
}

int bl_role_tx(struct wiphy *w, struct wireless_dev *wd,
	       struct cfg80211_mgmt_tx_params *p, u64 *cookie)
{
	const struct ieee80211_mgmt *m = (const void *)p->buf;
	const size_t fixed = offsetof(struct WLAN_BEACON_FRAME, aucInfoElem);
	struct bl8000_sta *sta = wiphy_priv(w);
	struct bl_role *r = bl_role_state(sta);
	struct ieee80211_channel *ch = p->chan;
	struct RF_CHANNEL_INFO rf;
	bool rsn = false;

	if (wd != &sta->wdev || !cookie || !r || READ_ONCE(sta->role_fault) ||
	    !bl8000_sta_regd_ready(w) || !wlanIsDriverReady(sta->glue) ||
	    p->n_csa_offsets || p->len > IEEE80211_MAX_DATA_LEN ||
	    p->len < WLAN_MAC_MGMT_HEADER_LEN || p->wait > 5000 ||
	    !ether_addr_equal(m->sa, wd->netdev->dev_addr) ||
	    !is_valid_ether_addr(m->da) || ether_addr_equal(m->sa, m->da))
		return -EINVAL;
	if (ieee80211_is_action(m->frame_control)) {
		bool role = wd->iftype == NL80211_IFTYPE_P2P_GO ||
			    wd->iftype == NL80211_IFTYPE_P2P_CLIENT;
		bool off;

		if (wd->iftype == NL80211_IFTYPE_AP ||
		    !bl_direct_action(p->buf, p->len) || !bl_rf(w, ch, &rf) ||
		    !atomic_read(&sta->role_actions) || READ_ONCE(r->stopping))
			return -EOPNOTSUPP;
		spin_lock_bh(&r->lock);
		off = !(r->ready && !r->cancel && r->listen == ch) &&
		      !((r->associated || r->beaconing) && r->channel == rf.ucChannelNum);
		spin_unlock_bh(&r->lock);
		if (off && !p->offchan)
			return -EBUSY;
		return bl_send_mgmt(sta, role ? r->index :
				    sta->glue->prAdapter->ucP2PDevBssIdx, p, cookie, &rf, off);
	}
	if (wd->iftype == NL80211_IFTYPE_STATION &&
	    ieee80211_is_probe_resp(m->frame_control)) {
		bool ready;

		spin_lock_bh(&r->lock);
		ready = r->ready && !r->cancel && r->listen && (!ch || r->listen == ch);
		ch = r->listen;
		spin_unlock_bh(&r->lock);
		if (!ready || !bl_rf(w, ch, &rf) || p->len < fixed ||
		    p->len - fixed > MAX_IE_LENGTH ||
		    !ether_addr_equal(m->bssid, m->sa) ||
		    !bl_ies(p->buf + fixed, p->len - fixed, NULL, true) ||
		    !cfg80211_find_vendor_ie(0x506f9a, 9, p->buf + fixed, p->len - fixed))
			return -EINVAL;
		return bl_send_mgmt(sta, sta->glue->prAdapter->ucP2PDevBssIdx,
				    p, cookie, &rf, false);
	}
	if (!ieee80211_is_probe_resp(m->frame_control) || !bl_is_go(wd->iftype) ||
	    !READ_ONCE(r->beaconing) || !ether_addr_equal(m->bssid, m->sa) ||
	    p->len < fixed || p->len - fixed > MAX_IE_LENGTH ||
	    !bl_ies(p->buf + fixed, p->len - fixed, &rsn, wd->iftype == NL80211_IFTYPE_P2P_GO) ||
	    !rsn)
		return -EOPNOTSUPP;
	if (!ch)
		ch = ieee80211_get_channel(w, ieee80211_channel_to_frequency(r->channel,
			r->channel <= 14 ? KAL_BAND_2GHZ : KAL_BAND_5GHZ));
	if (!bl_rf(w, ch, &rf) || rf.ucChannelNum != r->channel)
		return -EINVAL;
	return bl_send_mgmt(sta, r->index, p, cookie, &rf, false);
}

/* Direct discovery owns the reserved device BSS even when the only
 * Linux netdev has already become a client. Copy the request and reserve
 * its cancellation before cfg80211 hands over ownership. */
int bl_direct_scan(struct wiphy *w, struct cfg80211_scan_request *req)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct GLUE_INFO *g = sta->glue;
	struct MSG_P2P_SCAN_REQUEST *msg, *cancel;
	struct bl_role *r;
	unsigned int i;
	size_t size;
	int err;

	if (req->wdev != &sta->wdev || bl_is_go(sta->wdev.iftype) ||
	    (req->flags & NL80211_SCAN_FLAG_RANDOM_ADDR))
		return -EOPNOTSUPP;
	err = bl_role_prepare(sta, NL80211_IFTYPE_P2P_CLIENT);
	if (err)
		return err;
	r = bl_role_state(sta);
	if (!r || !g->prP2PDevInfo)
		return -ENODEV;
	size = sizeof(*msg) + req->n_channels * sizeof(struct RF_CHANNEL_INFO) +
	       req->n_ssids * sizeof(*msg->prSSID) + req->ie_len;
	msg = cnmMemAlloc(g->prAdapter, RAM_TYPE_MSG, size);
	if (!msg)
		return -ENOMEM;
	cancel = cnmMemAlloc(g->prAdapter, RAM_TYPE_MSG, sizeof(*cancel));
	if (!cancel) {
		cnmMemFree(g->prAdapter, msg);
		return -ENOMEM;
	}
	memset(msg, 0, size);
	memset(cancel, 0, sizeof(*cancel));
	msg->rMsgHdr.eMsgId = MID_MNY_P2P_DEVICE_DISCOVERY;
	msg->ucBssIdx = g->prAdapter->ucP2PDevBssIdx;
	msg->scan_id = atomic64_inc_return(&sta->role_cookie);
	msg->eScanType = req->n_ssids ? SCAN_TYPE_ACTIVE_SCAN : SCAN_TYPE_PASSIVE_SCAN;
	err = -EINVAL;
	for (i = 0; i < req->n_channels; i++) {
		struct RF_CHANNEL_INFO *rf = &msg->arChannelListInfo[msg->u4NumChannel];

		/* Direct Find requires a probe exchange. A mixed scan must
		 * not make passive-only channels active or silence 1/6/11. */
		if (bl_rf(w, req->channels[i], rf))
			msg->u4NumChannel++;
	}
	if (!msg->u4NumChannel)
		goto free;
	msg->prSSID = (void *)(msg->arChannelListInfo + req->n_channels);
	msg->i4SsidNum = req->n_ssids;
	for (i = 0; i < req->n_ssids; i++) {
		if (req->ssids[i].ssid_len > sizeof(msg->prSSID[i].aucSsid))
			goto free;
		msg->prSSID[i].ucSsidLen = req->ssids[i].ssid_len;
		memcpy(msg->prSSID[i].aucSsid, req->ssids[i].ssid, req->ssids[i].ssid_len);
	}
	msg->pucIEBuf = (u8 *)(msg->prSSID + req->n_ssids);
	msg->u4IELen = req->ie_len;
	if (req->ie_len)
		memcpy(msg->pucIEBuf, req->ie, req->ie_len);
	cancel->rMsgHdr.eMsgId = msg->rMsgHdr.eMsgId;
	cancel->scan_id = msg->scan_id;
	cancel->ucBssIdx = msg->ucBssIdx;
	cancel->fgIsAbort = true;
	spin_lock_bh(&r->lock);
	if (r->scan_id || READ_ONCE(g->prScanRequest) || r->stopping ||
	    READ_ONCE(sta->shutting_down)) {
		spin_unlock_bh(&r->lock);
		err = -EBUSY;
		goto free;
	}
	r->scan_id = msg->scan_id;
	r->abort_scan = cancel;
	WRITE_ONCE(g->prP2PDevInfo->prScanRequest, req);
	spin_unlock_bh(&r->lock);
	bl8000_role_note(BL_ROLE_DISCOVERY, 0);
	bl_mail(g, &msg->rMsgHdr);
	return 0;
free:
	cnmMemFree(g->prAdapter, msg);
	cnmMemFree(g->prAdapter, cancel);
	return err;
}

void bl_direct_abort_scan(struct wiphy *w, struct wireless_dev *wd)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct bl_role *r = bl_role_state(sta);
	struct MSG_P2P_SCAN_REQUEST *cancel;

	if (wd != &sta->wdev || !r || READ_ONCE(sta->shutting_down))
		return;
	spin_lock_bh(&r->lock);
	cancel = r->abort_scan;
	r->abort_scan = NULL;
	spin_unlock_bh(&r->lock);
	if (cancel)
		bl_mail(sta->glue, &cancel->rMsgHdr);
}

int bl_direct_roc(struct wiphy *w, struct wireless_dev *wd, struct ieee80211_channel *ch,
		  unsigned int duration, u64 *cookie)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct MSG_P2P_CHNL_REQUEST *msg;
	struct RF_CHANNEL_INFO rf;
	struct bl_role *r;
	int err;

	if (wd != &sta->wdev || !cookie || !duration ||
	    duration > w->max_remain_on_channel_duration || !bl_rf(w, ch, &rf) ||
	    wd->iftype == NL80211_IFTYPE_AP)
		return -EINVAL;
	err = bl_role_prepare(sta, NL80211_IFTYPE_P2P_CLIENT);
	if (err)
		return err;
	r = bl_role_state(sta);
	if (!r)
		return -ENODEV;
	msg = cnmMemAlloc(sta->glue->prAdapter, RAM_TYPE_MSG, sizeof(*msg));
	if (!msg)
		return -ENOMEM;
	memset(msg, 0, sizeof(*msg));
	msg->rMsgHdr.eMsgId = MID_MNY_P2P_CHNL_REQ;
	msg->u4Duration = duration;
	msg->eChnlSco = CHNL_EXT_SCN;
	msg->rChannelInfo = rf;
	msg->eChnlReqType = CH_REQ_TYPE_ROC;
	msg->u8Cookie = atomic64_inc_return(&sta->role_cookie);
	spin_lock_bh(&r->lock);
	if (r->stopping || r->roc || r->scan_id ||
	    ((r->associated || r->beaconing) && rf.ucChannelNum != r->channel)) {
		spin_unlock_bh(&r->lock);
		cnmMemFree(sta->glue->prAdapter, msg);
		return -EBUSY;
	}
	r->roc = msg->u8Cookie;
	r->listen = ch;
	r->ready = false;
	r->cancel = false;
	*cookie = r->roc;
	spin_unlock_bh(&r->lock);
	bl8000_role_note(BL_ROLE_ROC, 0);
	bl_mail(sta->glue, &msg->rMsgHdr);
	return 0;
}

void bl_direct_roc_event(struct GLUE_INFO *g, u64 cookie, u32 channel, u32 duration,
			 bool ready)
{
	struct bl8000_sta *sta = wiphy_priv(g->prDevHandler->ieee80211_ptr->wiphy);
	struct bl_role *r = bl_role_state(sta);
	struct ieee80211_channel *ch;

	if (!r || !cookie)
		return;
	spin_lock_bh(&r->lock);
	ch = r->listen;
	if (cookie != r->roc || !ch || ch->hw_value != channel ||
	    (ready && (r->ready || r->cancel || READ_ONCE(sta->shutting_down)))) {
		spin_unlock_bh(&r->lock);
		return;
	}
	if (ready) {
		r->ready = true;
	} else {
		r->roc = 0;
		r->ready = false;
		r->listen = NULL;
		r->cancel = false;
	}
	spin_unlock_bh(&r->lock);
	bl8000_role_note(ready ? BL_ROLE_READY : BL_ROLE_EXPIRED, 0);
	if (ready)
		cfg80211_ready_on_channel(&sta->wdev, cookie, ch, duration, GFP_KERNEL);
	else
		cfg80211_remain_on_channel_expired(&sta->wdev, cookie, ch, GFP_KERNEL);
}

int bl_direct_cancel(struct wiphy *w, struct wireless_dev *wd, u64 cookie)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct bl_role *r = bl_role_state(sta);
	struct MSG_P2P_CHNL_ABORT *msg;

	if (!r || wd != &sta->wdev || !cookie || READ_ONCE(sta->shutting_down))
		return -ENOENT;
	msg = cnmMemAlloc(sta->glue->prAdapter, RAM_TYPE_MSG, sizeof(*msg));
	if (!msg)
		return -ENOMEM;
	spin_lock_bh(&r->lock);
	if (cookie != r->roc || r->cancel) {
		spin_unlock_bh(&r->lock);
		cnmMemFree(sta->glue->prAdapter, msg);
		return -ENOENT;
	}
	r->cancel = true;
	spin_unlock_bh(&r->lock);
	memset(msg, 0, sizeof(*msg));
	msg->rMsgHdr.eMsgId = MID_MNY_P2P_CHNL_ABORT;
	msg->u8Cookie = cookie;
	bl_mail(sta->glue, &msg->rMsgHdr);
	return 0;
}

int bl_direct_cancel_tx(struct wiphy *w, struct wireless_dev *wd, u64 cookie)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct bl_role *r = bl_role_state(sta);
	struct MSG_CANCEL_TX_WAIT_REQUEST *msg;

	if (!r || !cookie || wd != &sta->wdev || READ_ONCE(sta->shutting_down))
		return -ENOENT;
	msg = cnmMemAlloc(sta->glue->prAdapter, RAM_TYPE_MSG, sizeof(*msg));
	if (!msg)
		return -ENOMEM;
	memset(msg, 0, sizeof(*msg));
	msg->rMsgHdr.eMsgId = MID_MNY_P2P_MGMT_TX_CANCEL_WAIT;
	msg->u8Cookie = cookie;
	msg->ucBssIdx = wd->iftype == NL80211_IFTYPE_STATION ?
		sta->glue->prAdapter->ucP2PDevBssIdx : r->index;
	bl_mail(sta->glue, &msg->rMsgHdr);
	return 0;
}

/* Called after the last RX worker, before wiphy unregister. */
void bl_direct_end(struct bl8000_sta *sta)
{
	struct bl_role *r = bl_role_state(sta);

	if (!r)
		return;
	kalP2PIndicateScanDone(sta->glue, 0xff, true);
	if (r->roc && r->listen)
		bl_direct_roc_event(sta->glue, r->roc, r->listen->hw_value, 0, false);
	if (r->client && r->associated) {
		r->associated = false;
		cfg80211_disconnected(sta->wdev.netdev, WLAN_REASON_DEAUTH_LEAVING,
				      NULL, 0, true, GFP_KERNEL);
	} else if (r->client && r->connecting) {
		r->connecting = false;
		cfg80211_connect_result(sta->wdev.netdev, r->target, NULL, 0, NULL, 0,
					WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
	}
}

/* PBC associates once to provision the selected Direct group. During
 * this association the data path admits EAPOL only. The next, secured
 * association must negotiate RSN-PSK/CCMP before any IPv4 traffic.
 */
int bl_direct_connect(struct wiphy *w, struct net_device *dev,
		      struct cfg80211_connect_params *sme)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct GLUE_INFO *g = bl_role_glue(w, dev);
	struct bl_role *r = bl_role_state(sta);
	struct MSG_P2P_CONNECTION_REQUEST *msg;
	struct cfg80211_bss *bss;
	struct RF_CHANNEL_INFO rf;
	struct ieee80211_channel *ch;
	const u8 *addr;
	bool provisioning;
	size_t bytes;
	int err = -EINVAL;

	if (!g || !r || !r->client || !sme || !sme->ssid || !sme->ssid_len ||
	    sme->ssid_len > sizeof(msg->rSsid.aucSsid) || !sme->ie ||
	    sme->ie_len > MAX_IE_LENGTH || !sme->ie_len ||
	    !cfg80211_find_vendor_ie(0x506f9a, 9, sme->ie, sme->ie_len))
		return -EINVAL;
	provisioning = !sme->crypto.wpa_versions && !sme->crypto.n_akm_suites &&
			!sme->crypto.n_ciphers_pairwise && !sme->crypto.cipher_group &&
			cfg80211_find_vendor_ie(0x0050f2, 4, sme->ie, sme->ie_len);
	if (!provisioning && (!sme->privacy || !bl_psk(&sme->crypto)))
		return -EOPNOTSUPP;
	addr = sme->bssid ? sme->bssid : sme->bssid_hint;
	ch = sme->channel ? sme->channel : sme->channel_hint;
	if (!addr || !is_valid_ether_addr(addr))
		return -EINVAL;
	bss = cfg80211_get_bss(w, ch, addr, sme->ssid, sme->ssid_len,
			       IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ON);
	if (!bss)
		return -ENOENT;
	if (!bl_rf(w, bss->channel, &rf))
		goto put;
	bytes = sizeof(*msg) + sme->ie_len;
	msg = cnmMemAlloc(g->prAdapter, RAM_TYPE_MSG, bytes);
	if (!msg) {
		err = -ENOMEM;
		goto put;
	}
	memset(msg, 0, sizeof(*msg));
	msg->rMsgHdr.eMsgId = MID_MNY_P2P_CONNECTION_REQ;
	msg->rSsid.ucSsidLen = sme->ssid_len;
	memcpy(msg->rSsid.aucSsid, sme->ssid, sme->ssid_len);
	ether_addr_copy(msg->aucBssid, bss->bssid);
	ether_addr_copy(msg->aucSrcMacAddr, dev->dev_addr);
	msg->eChnlSco = CHNL_EXT_SCN;
	msg->rChannelInfo = rf;
	msg->u4IELen = sme->ie_len;
	memcpy(msg->aucIEBuf, sme->ie, sme->ie_len);
	spin_lock_bh(&r->lock);
	if (r->connecting || r->associated || r->stopping || r->scan_id) {
		spin_unlock_bh(&r->lock);
		cnmMemFree(g->prAdapter, msg);
		err = -EBUSY;
		goto put;
	}
	r->connecting = true;
	r->channel = rf.ucChannelNum;
	ether_addr_copy(r->target, bss->bssid);
	r->provisioning = provisioning;
	r->client_key = false;
	r->gtk = 0;
	spin_unlock_bh(&r->lock);
	bl8000_role_note(provisioning ? BL_ROLE_PBC : BL_ROLE_GC_REQUEST, 0);
	kalP2PSetCipher(g, provisioning ? IW_AUTH_CIPHER_NONE : IW_AUTH_CIPHER_CCMP, 0);
	kalP2PSetRole(g, 1, 0);
	bl_mail(g, &msg->rMsgHdr);
	err = 0;
put:
	cfg80211_put_bss(w, bss);
	return err;
}

int bl_direct_disconnect(struct wiphy *w, struct net_device *dev, u16 reason)
{
	struct GLUE_INFO *g = bl_role_glue(w, dev);
	struct bl_role *r = bl_role_state(wiphy_priv(w));
	u8 peer[ETH_ALEN];
	int err;

	if (!g || !r || !r->client)
		return -ENETDOWN;
	spin_lock_bh(&r->lock);
	if (r->stopping || (!r->associated && !r->connecting)) {
		spin_unlock_bh(&r->lock);
		return 0;
	}
	r->stopping = true;
	ether_addr_copy(peer, r->target);
	spin_unlock_bh(&r->lock);
	err = bl_abort_peer(g, peer, reason);
	if (err) {
		spin_lock_bh(&r->lock);
		r->stopping = false;
		spin_unlock_bh(&r->lock);
		return err;
	}
	netif_carrier_off(dev);
	return 0;
}
