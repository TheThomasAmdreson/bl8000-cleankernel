// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * Linux 4.19.191 station operations for BL8000, adapted from the GPL
 * Gen4m gl_cfg80211.c and the factory wlan_drv_gen4m.ko.
 */
#include <linux/etherdevice.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <asm/unaligned.h>

#include "precomp.h"
#include "gl_cfg80211.h"
#include "gl_rst.h"
#include "bl8000_wlan.h"
#include <bl8000_wmt.h>
#include "mgmt/rlm_domain.h"
#include "mgmt/rsn.h"

/* The only management exchange needed by this station is the external
 * SAE authentication requested by its own AIS state machine. No monitor,
 * action frames, off-channel operations or arbitrary command handlers.
 */
const struct ieee80211_txrx_stypes bl8000_sta_stypes[NUM_NL80211_IFTYPES] = {
	[NL80211_IFTYPE_AP] = {
		.tx = BIT(IEEE80211_STYPE_PROBE_RESP >> 4),
		.rx = BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
	[NL80211_IFTYPE_STATION] = {
		.tx = BIT(IEEE80211_STYPE_AUTH >> 4) | BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_RESP >> 4),
		.rx = BIT(IEEE80211_STYPE_AUTH >> 4) | BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
	[NL80211_IFTYPE_P2P_CLIENT] = {
		.tx = BIT(IEEE80211_STYPE_ACTION >> 4),
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4),
	},
	[NL80211_IFTYPE_P2P_GO] = {
		.tx = BIT(IEEE80211_STYPE_ACTION >> 4) | BIT(IEEE80211_STYPE_PROBE_RESP >> 4),
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) | BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
};

static struct GLUE_INFO *sta_glue(struct wiphy *w, struct net_device *dev)
{
	struct bl8000_sta *sta;
	struct GLUE_INFO *glue;

	if (!w || !dev)
		return NULL;
	sta = wiphy_priv(w);
	glue = sta->glue;
	if (READ_ONCE(sta->shutting_down) || READ_ONCE(sta->regd_failed) || !glue ||
	    dev != sta->wdev.netdev || dev->ieee80211_ptr != &sta->wdev ||
	    !READ_ONCE(glue->fgIsRegistered) || !READ_ONCE(glue->u4ReadyFlag) ||
	    !glue->prAdapter || kalIsResetting() || READ_ONCE(g_u4HaltFlag) ||
	    wlanIsChipAssert(glue->prAdapter) || wlanGetBssIdx(dev) != 0 ||
	    sta->wdev.iftype != NL80211_IFTYPE_STATION || sta->role_fault)
		return NULL;
	return glue;
}

/* Use the ordinary Gen4m OID dispatcher, never an ioctl from userspace. */
static int sta_set(struct GLUE_INFO *glue, PFN_OID_HANDLER_FUNC handler,
		   void *buf, u32 size, bool command)
{
	u32 done = 0, status;

	if (!wlanIsDriverReady(glue) || READ_ONCE(g_u4HaltFlag))
		return -ENETDOWN;
	status = kalIoctlByBssIdx(glue, handler, buf, size, FALSE, FALSE,
				   command, &done, 0);
	if (status == WLAN_STATUS_SUCCESS && wlanIsDriverReady(glue))
		return 0;
	if (status == WLAN_STATUS_INVALID_LENGTH ||
	    status == WLAN_STATUS_INVALID_DATA)
		return -EINVAL;
	if (status == WLAN_STATUS_NOT_ACCEPTED)
		return -EBUSY;
	if (status == WLAN_STATUS_RESOURCES)
		return -ENOMEM;
	if (status == WLAN_STATUS_NOT_SUPPORTED)
		return -EOPNOTSUPP;
	if (status == WLAN_STATUS_ADAPTER_NOT_READY)
		return -ENETDOWN;
	return -EIO;
}

bool bl8000_sta_regd_ready(struct wiphy *w)
{
	struct bl8000_sta *sta;

	if (!w || w != wlanGetWiphy())
		return false;
	sta = wiphy_priv(w);
	return sta->glue && !READ_ONCE(sta->shutting_down) &&
	       !READ_ONCE(sta->regd_failed) && READ_ONCE(sta->wiphy_registered) &&
	       !READ_ONCE(g_u4HaltFlag);
}

/* Keep channel flags, DFS state and power limits owned by cfg80211.
 * The shipping Android notifier rebuilt the flags using its private DB.
 * Here the Gen4m channel table consumes Linux's effective policy.
 */
void mtk_reg_notify(struct wiphy *w, struct regulatory_request *req)
{
	struct bl8000_sta *sta;
	struct ADAPTER *ad;
	enum regd_state target;
	int ret;

	if (!bl8000_sta_regd_ready(w))
		return;
	sta = wiphy_priv(w);
	ad = sta->glue->prAdapter;
	if (!bl8000_wlan_domain_bound(ad))
		return;
	/* An immutable board country is never replaced by a later
	 * request. Still propagate the kernel's stricter channel map.
	 */
	if (req && !rlmDomainIsEfuseUsed()) {
		switch (req->initiator) {
		case NL80211_REGDOM_SET_BY_CORE:
			target = REGD_STATE_SET_WW_CORE;
			break;
		case NL80211_REGDOM_SET_BY_USER:
			target = REGD_STATE_SET_COUNTRY_USER;
			break;
		case NL80211_REGDOM_SET_BY_DRIVER:
			target = REGD_STATE_SET_COUNTRY_DRIVER;
			break;
		case NL80211_REGDOM_SET_BY_COUNTRY_IE:
			target = REGD_STATE_SET_COUNTRY_IE;
			break;
		default:
			return;
		}
		if (rlmDomainStateTransition(target, req) != REGD_STATE_INVALID) {
			rlmDomainSetCountryCode(req->alpha2, 2);
			rlmDomainSetDfsRegion(req->dfs_region);
		}
	}
	rlmDomainParsingChannel(w);
	/* The subband protocol retains the calibrated country, including
	 * its byte order. Linux can still impose stricter channel flags. */
	if (regd_is_single_sku_en())
		ad->rWifiVar.u2CountryCode = (u16)rlmDomainGetCountryCode();
	if (!rlmDomainGetActiveChannelCount(KAL_BAND_2GHZ) &&
	    !rlmDomainGetActiveChannelCount(KAL_BAND_5GHZ))
		ret = -ENODATA;
	else
		ret = rlmDomainSendCmd(ad);
	if (!ret && sta->role && bl_is_go(sta->wdev.iftype)) {
		struct bl_role *r = bl_role_state(sta);
		u8 number = READ_ONCE(r->channel);

		if (number && bl8000_scan_passive(number <= 14 ? BAND_2G4 : BAND_5G,
						  number))
			ret = -EPERM;
	}
	if (!ret) {
		WRITE_ONCE(sta->regd_applied, true);
		return;
	}
	/* A failed initial update unwinds through wlanProbe. A runtime
	 * notifier may be under RTNL: never wait for the WMT owner here.
	 */
	if (READ_ONCE(sta->shutting_down))
		return;
	WRITE_ONCE(sta->regd_failed, true);
	WRITE_ONCE(sta->glue->u4ReadyFlag, 0);
	bl8000_wlan_fail(BL_WLAN_STA_REGD, ret);
	if (READ_ONCE(sta->net_registered)) {
		netif_carrier_off(sta->wdev.netdev);
		netif_device_detach(sta->wdev.netdev);
		netif_tx_disable(sta->wdev.netdev);
		bl8000_sta_auth_clear(sta);
		bl8000_wmt_regulatory_fault();
	}
}

void cfg80211_regd_set_wiphy(struct wiphy *w)
{
	rlmDomainResetCtrlInfo(TRUE);
	w->reg_notifier = mtk_reg_notify;
	w->regulatory_flags |= REGULATORY_COUNTRY_IE_IGNORE;
}

static bool sta_channel(struct wiphy *w, struct ieee80211_channel *ch)
{
	if (!ch || (ch->band != KAL_BAND_2GHZ && ch->band != KAL_BAND_5GHZ))
		return false;
	return w->bands[ch->band] && !(ch->flags & IEEE80211_CHAN_DISABLED) &&
	       ieee80211_get_channel(w, ch->center_freq) == ch;
}

static bool sta_channel_number(struct wiphy *w, unsigned int channel)
{
	int freq = ieee80211_channel_to_frequency(channel,
			channel <= 14 ? KAL_BAND_2GHZ : KAL_BAND_5GHZ);

	return freq && sta_channel(w, ieee80211_get_channel(w, freq));
}

static bool valid_ies(const u8 *ie, size_t len)
{
	if (len && !ie)
		return false;
	while (len) {
		size_t n;

		if (len < 2)
			return false;
		n = 2U + ie[1];
		if (n > len)
			return false;
		ie += n;
		len -= n;
	}
	return true;
}

/* gl_kal's scan-complete indication uses this same spin lock. The
 * request crosses exactly one ownership boundary, even during stop.
 */
void bl8000_sta_end_scan(struct GLUE_INFO *glue)
{
	struct cfg80211_scan_request *req;
	struct MSG_SCN_SCAN_DONE *done;
	struct MSG_SCN_SCAN_CANCEL *cancel;
	GLUE_SPIN_LOCK_DECLARATION();

	GLUE_ACQUIRE_SPIN_LOCK(glue, SPIN_LOCK_NET_DEV);
	done = glue->bl_scan_done;
	cancel = glue->bl_scan_cancel;
	glue->bl_scan_done = NULL;
	glue->bl_scan_cancel = NULL;
	glue->bl_scan_armed = false;
	req = glue->prScanRequest;
	glue->prScanRequest = NULL;
	if (req)
		kalCfg80211ScanDone(req, true);
	GLUE_RELEASE_SPIN_LOCK(glue, SPIN_LOCK_NET_DEV);
	if (done)
		cnmMemFree(glue->prAdapter, done);
	if (cancel)
		cnmMemFree(glue->prAdapter, cancel);
}

/* +0xb3428 -> wlanoidSetBssidListScanAdv. Do all length checks before
 * copying an SSID or channel. Mixed passive/active requests use the
 * stricter scan type because the OID has a single type for the list.
 */
static int mtk_cfg80211_scan(struct wiphy *w, struct cfg80211_scan_request *req)
{
	struct GLUE_INFO *glue;
	struct PARAM_SCAN_REQUEST_ADV *scan;
	struct CONNECTION_SETTINGS *conn;
	unsigned int i, n = 0;
	int ret = -EINVAL;
	GLUE_SPIN_LOCK_DECLARATION();

	if (!req || !req->wdev || req->n_ssids < 0 ||
	    req->n_ssids > SCN_SSID_MAX_NUM || (req->n_ssids && !req->ssids) ||
	    !req->n_channels || req->n_channels > MAXIMUM_OPERATION_CHANNEL_LIST ||
	    req->ie_len > min_t(size_t, w->max_scan_ie_len, MAX_IE_LENGTH) ||
	    !valid_ies(req->ie, req->ie_len))
		return -EINVAL;
	/* On a shared interface, ordinary infrastructure scans may also
	 * carry a P2P IE. Only the Direct wildcard, a P2P target search
	 * or a group client selects the device context.
	 */
	if (req->wdev->iftype == NL80211_IFTYPE_P2P_CLIENT ||
	    (req->n_ssids == 1 && req->ssids[0].ssid_len >= 7 &&
	     !memcmp(req->ssids[0].ssid, P2P_WILDCARD_SSID, 7) &&
	     cfg80211_find_vendor_ie(0x506f9a, 9, req->ie, req->ie_len)))
		return bl_direct_scan(w, req);
	glue = sta_glue(w, req->wdev->netdev);
	if (!glue || glue->prAdapter->fgIsRadioOff)
		return -ENETDOWN;
	conn = aisGetConnSettings(glue->prAdapter, 0);
	if (!conn || READ_ONCE(conn->fgIsScanReqIssued))
		return -EBUSY;
	scan = kzalloc(sizeof(*scan), GFP_KERNEL);
	if (!scan)
		return -ENOMEM;
	scan->ucScanType = req->n_ssids ? SCAN_TYPE_ACTIVE_SCAN :
					   SCAN_TYPE_PASSIVE_SCAN;
	for (i = 0; i < (unsigned int)req->n_ssids; i++) {
		struct cfg80211_ssid *s = &req->ssids[i];

		if (!s->ssid_len)
			continue;
		if (n >= ARRAY_SIZE(scan->rSsid) ||
		    s->ssid_len > sizeof(scan->rSsid[n].aucSsid) ||
		    s->ssid_len > sizeof(s->ssid))
			goto out;
		scan->rSsid[n].u4SsidLen = s->ssid_len;
		memcpy(scan->rSsid[n].aucSsid, s->ssid, s->ssid_len);
		n++;
	}
	scan->u4SsidNum = n;
	for (i = 0; i < req->n_channels; i++) {
		struct ieee80211_channel *ch = req->channels[i];

		if (!sta_channel(w, ch) || i >= ARRAY_SIZE(scan->arChannel))
			goto out;
		if (ch->flags & (IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR))
			scan->ucScanType = SCAN_TYPE_PASSIVE_SCAN;
		scan->arChannel[i].ucChannelNum = ch->hw_value;
		scan->arChannel[i].eBand = ch->band == KAL_BAND_2GHZ ?
					  BAND_2G4 : BAND_5G;
	}
	scan->u4ChannelNum = req->n_channels;
	/* ais_fsm.c treats any non-empty SSID list as an active scan.
	 * Do not let directed names undo a passive channel constraint.
	 */
	if (scan->ucScanType == SCAN_TYPE_PASSIVE_SCAN) {
		scan->u4SsidNum = 0;
		memzero_explicit(scan->rSsid, sizeof(scan->rSsid));
	}
	if (!is_broadcast_ether_addr(req->bssid) &&
	    !is_zero_ether_addr(req->bssid)) {
		if (!is_valid_ether_addr(req->bssid))
			goto out;
		ether_addr_copy(scan->aucBssid[0], req->bssid);
	}
	if (req->flags & NL80211_SCAN_FLAG_RANDOM_ADDR) {
		/* The kernel keeps the target BSSID separate from the
		 * local scan address/mask. Never use one as the other.
		 */
		get_random_mask_addr(scan->aucRandomMac, req->mac_addr,
				     req->mac_addr_mask);
		if (!is_valid_ether_addr(scan->aucRandomMac))
			goto out;
		scan->ucScnFuncMask |= ENUM_SCN_RANDOM_MAC_EN;
	}
	scan->u4IELength = req->ie_len;
	scan->pucIE = (u8 *)req->ie;
	scan->u4Flags = req->flags;
	scan->ucBssIndex = 0;
	GLUE_ACQUIRE_SPIN_LOCK(glue, SPIN_LOCK_NET_DEV);
	if ((glue->prP2PDevInfo && READ_ONCE(glue->prP2PDevInfo->prScanRequest)) ||
	    glue->prScanRequest || glue->bl_scan_done || glue->bl_scan_cancel ||
	    glue->bl_scan_armed ||
	    !READ_ONCE(glue->u4ReadyFlag)) {
		GLUE_RELEASE_SPIN_LOCK(glue, SPIN_LOCK_NET_DEV);
		ret = -EBUSY;
		goto out;
	}
	glue->prScanRequest = req;
	GLUE_RELEASE_SPIN_LOCK(glue, SPIN_LOCK_NET_DEV);
	ret = sta_set(glue, wlanoidSetBssidListScanAdv, scan, sizeof(*scan), false);
	if (ret) {
		GLUE_ACQUIRE_SPIN_LOCK(glue, SPIN_LOCK_NET_DEV);
		if (glue->prScanRequest == req && !glue->bl_scan_armed)
			glue->prScanRequest = NULL;
		else
			ret = 0; /* Accepted or already completed. One callback owns it. */
		GLUE_RELEASE_SPIN_LOCK(glue, SPIN_LOCK_NET_DEV);
	}
out:
	kzfree(scan);
	return ret;
}

static void mtk_cfg80211_abort_scan(struct wiphy *w, struct wireless_dev *wdev)
{
	struct GLUE_INFO *glue = sta_glue(w, wdev->netdev);
	u8 unused = 0;

	if (glue && READ_ONCE(glue->prScanRequest))
		sta_set(glue, wlanoidAbortScan, &unused, sizeof(unused), true);
	else
		bl_direct_abort_scan(w, wdev);
}

static void sta_auth_invalidate(struct bl8000_sta *sta)
{
	sta->external = false;
	sta->auth_epoch++;
	sta->auth_sent = false;
	sta->auth_channel = 0;
	sta->auth_deadline = 0;
	sta->auth_ssid_len = 0;
	memzero_explicit(sta->auth_ssid, sizeof(sta->auth_ssid));
	eth_zero_addr(sta->auth_peer);
}

void bl8000_sta_auth_clear(struct bl8000_sta *sta)
{
	unsigned long flags;

	spin_lock_irqsave(&sta->auth_lock, flags);
	sta_auth_invalidate(sta);
	spin_unlock_irqrestore(&sta->auth_lock, flags);
	/* May run in the main indication path. Do not synchronously
	 * wait here for a worker that could be issuing an OID to us.
	 */
}

static int sta_auth_finish(struct bl8000_sta *sta, struct PARAM_EXTERNAL_AUTH *p)
{
	unsigned long flags;
	int ret;

	ret = sta_set(sta->glue, wlanoidExternalAuthDone, p, sizeof(*p), false);
	spin_lock_irqsave(&sta->auth_lock, flags);
	sta->auth_completing = false;
	spin_unlock_irqrestore(&sta->auth_lock, flags);
	memzero_explicit(p, sizeof(*p));
	return ret;
}

/* nl80211_connect assigns conn_owner_nlportid after .connect returns,
 * under RTNL. The AIS main thread can request SAE before that assignment.
 * Hand off to a worker; never wait for RTNL from an OID handler.
 */
static void sta_auth_worker(struct work_struct *work)
{
	struct bl8000_sta *sta = container_of(to_delayed_work(work),
					      struct bl8000_sta, auth_timeout);
	struct cfg80211_external_auth_params request = {};
	struct PARAM_EXTERNAL_AUTH failure = {};
	unsigned long flags, now;
	u32 epoch;
	int ret = 0;

	rtnl_lock();
	spin_lock_irqsave(&sta->auth_lock, flags);
	if (!sta->external || READ_ONCE(sta->shutting_down))
		goto unlock;
	if (!sta_channel_number(sta->wdev.wiphy, sta->auth_channel))
		ret = -EINVAL;
	if (!ret && !sta->auth_sent && time_before(jiffies, sta->auth_deadline)) {
		epoch = sta->auth_epoch;
		request.action = NL80211_EXTERNAL_AUTH_START;
		request.key_mgmt_suite = RSN_AKM_SUITE_SAE;
		ether_addr_copy(request.bssid, sta->auth_peer);
		request.ssid.ssid_len = sta->auth_ssid_len;
		memcpy(request.ssid.ssid, sta->auth_ssid, sta->auth_ssid_len);
		spin_unlock_irqrestore(&sta->auth_lock, flags);

		ret = cfg80211_external_auth_request(sta->wdev.netdev, &request,
						     GFP_KERNEL);
		bl8000_join_note(BL_JOIN_EXTERNAL, ret);
		memzero_explicit(&request, sizeof(request));
		spin_lock_irqsave(&sta->auth_lock, flags);
		if (!sta->external || epoch != sta->auth_epoch ||
		    READ_ONCE(sta->shutting_down))
			goto unlock;
		sta->auth_sent = !ret;
	}
	now = jiffies;
	if (!ret && time_before(now, sta->auth_deadline)) {
		mod_delayed_work(system_wq, &sta->auth_timeout, sta->auth_deadline - now);
		goto unlock;
	}
	ether_addr_copy(failure.bssid, sta->auth_peer);
	failure.status = STATUS_CODE_AUTH_TIMEOUT;
	sta->auth_completing = true;
	sta_auth_invalidate(sta);
	spin_unlock_irqrestore(&sta->auth_lock, flags);
	rtnl_unlock();
	sta_auth_finish(sta, &failure);
	return;
unlock:
	spin_unlock_irqrestore(&sta->auth_lock, flags);
	rtnl_unlock();
}

void bl8000_sta_auth_init(struct bl8000_sta *sta)
{
	spin_lock_init(&sta->auth_lock);
	INIT_DELAYED_WORK(&sta->auth_timeout, sta_auth_worker);
}

/* +0x79778. The AIS FSM requests this exchange. All SAE processing
 * belongs to the normal cfg80211 client. A failed request must cause
 * the caller in SAA_STATE_EXTERNAL_AUTH to terminate the join.
 */
int bl8000_sta_external_auth(struct net_device *dev,
			    struct cfg80211_external_auth_params *params,
			    unsigned int channel)
{
	struct bl8000_sta *sta;
	struct wiphy *w;
	unsigned long flags;

	if (!dev || !dev->ieee80211_ptr || !params || !channel || channel > U8_MAX ||
	    params->action != NL80211_EXTERNAL_AUTH_START ||
	    params->key_mgmt_suite != RSN_AKM_SUITE_SAE ||
	    !params->ssid.ssid_len || params->ssid.ssid_len > IEEE80211_MAX_SSID_LEN ||
	    !is_valid_ether_addr(params->bssid))
		return -EINVAL;
	w = dev->ieee80211_ptr->wiphy;
	if (!sta_glue(w, dev))
		return -ENETDOWN;
	if (!sta_channel_number(w, channel))
		return -EINVAL;
	sta = wiphy_priv(w);
	spin_lock_irqsave(&sta->auth_lock, flags);
	if (sta->external || sta->auth_completing || READ_ONCE(sta->shutting_down)) {
		spin_unlock_irqrestore(&sta->auth_lock, flags);
		return -EBUSY;
	}
	sta->auth_epoch++;
	sta->external = true;
	sta->auth_sent = false;
	sta->auth_channel = channel;
	ether_addr_copy(sta->auth_peer, params->bssid);
	sta->auth_ssid_len = params->ssid.ssid_len;
	memcpy(sta->auth_ssid, params->ssid.ssid, sta->auth_ssid_len);
	sta->auth_deadline = jiffies + 10 * HZ;
	spin_unlock_irqrestore(&sta->auth_lock, flags);

	mod_delayed_work(system_wq, &sta->auth_timeout, 0);
	return 0;
}

static int mtk_cfg80211_external_auth(struct wiphy *w, struct net_device *dev,
				      struct cfg80211_external_auth_params *p)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct PARAM_EXTERNAL_AUTH auth = {};
	unsigned long flags;

	if (!sta_glue(w, dev))
		return -ENETDOWN;
	spin_lock_irqsave(&sta->auth_lock, flags);
	if (!p || !sta->external || !sta->auth_sent ||
	    time_after_eq(jiffies, sta->auth_deadline) ||
	    !ether_addr_equal(p->bssid, sta->auth_peer) ||
	    p->ssid.ssid_len != sta->auth_ssid_len ||
	    memcmp(p->ssid.ssid, sta->auth_ssid, sta->auth_ssid_len)) {
		spin_unlock_irqrestore(&sta->auth_lock, flags);
		return -ENOENT;
	}
	ether_addr_copy(auth.bssid, sta->auth_peer);
	auth.status = p->status;
	bl8000_join_note(BL_JOIN_EXT_REPLY, p->status ? -ECONNREFUSED : 0);
	sta->auth_completing = true;
	sta_auth_invalidate(sta);
	spin_unlock_irqrestore(&sta->auth_lock, flags);
	return sta_auth_finish(sta, &auth);
}

/* Only the registered STA can receive an outstanding exchange. The
 * vendor u4OsMgmtFrameFilter check otherwise depends on P2P/action
 * subscriptions which are intentionally absent in this profile.
 */
bool bl8000_sta_auth_rx(struct net_device *dev, const void *buf,
			 size_t len, unsigned int channel)
{
	const struct ieee80211_mgmt *mgmt = buf;
	struct bl8000_sta *sta;
	struct wiphy *w;
	unsigned long flags;
	bool accept;

	if (!dev || !dev->ieee80211_ptr || !buf ||
	    len < offsetof(struct ieee80211_mgmt, u.auth.variable) ||
	    len > IEEE80211_MAX_DATA_LEN ||
	    !ieee80211_is_auth(mgmt->frame_control) ||
	    le16_to_cpu(mgmt->u.auth.auth_alg) != WLAN_AUTH_SAE ||
	    !ether_addr_equal(mgmt->da, dev->dev_addr) ||
	    !ether_addr_equal(mgmt->sa, mgmt->bssid))
		return false;
	w = dev->ieee80211_ptr->wiphy;
	if (!sta_glue(w, dev))
		return false;
	sta = wiphy_priv(w);
	spin_lock_irqsave(&sta->auth_lock, flags);
	accept = sta->external && sta->auth_sent &&
		 time_before(jiffies, sta->auth_deadline) &&
		 sta->auth_channel == channel &&
		 ether_addr_equal(mgmt->bssid, sta->auth_peer);
	spin_unlock_irqrestore(&sta->auth_lock, flags);
	return accept;
}

static int mtk_cfg80211_mgmt_tx(struct wiphy *w, struct wireless_dev *wdev,
				struct cfg80211_mgmt_tx_params *params, u64 *cookie)
{
	struct bl8000_sta *sta = wiphy_priv(w);
	struct GLUE_INFO *glue = sta_glue(w, wdev->netdev);
	const struct ieee80211_mgmt *mgmt;
	struct MSG_MGMT_TX_REQUEST *msg;
	struct MSDU_INFO *packet;
	unsigned long flags;
	u16 fc, seq;
	u8 *buf;

	if (params && params->buf && params->len >= WLAN_MAC_MGMT_HEADER_LEN &&
	    !ieee80211_is_auth(((const struct ieee80211_hdr *)params->buf)->frame_control))
		return bl_role_tx(w, wdev, params, cookie);
	if (!glue)
		return -ENETDOWN;
	if (!params || !params->buf || !cookie || params->offchan ||
	    params->n_csa_offsets || params->len < offsetof(struct ieee80211_mgmt,
							     u.auth.variable) ||
	    params->len > IEEE80211_MAX_DATA_LEN)
		return -EINVAL;
	mgmt = (const void *)params->buf;
	fc = le16_to_cpu(mgmt->frame_control);
	seq = le16_to_cpu(mgmt->u.auth.auth_transaction);
	if ((fc & ~IEEE80211_FCTL_RETRY) != IEEE80211_STYPE_AUTH ||
	    le16_to_cpu(mgmt->u.auth.auth_alg) != WLAN_AUTH_SAE ||
	    (seq != 1 && seq != 2) ||
	    !ether_addr_equal(mgmt->sa, wdev->netdev->dev_addr) ||
	    !ether_addr_equal(mgmt->da, mgmt->bssid) ||
	    (params->chan && !sta_channel(w, params->chan)))
		return -EOPNOTSUPP;

	msg = cnmMemAlloc(glue->prAdapter, RAM_TYPE_MSG, sizeof(*msg));
	if (!msg)
		return -ENOMEM;
	memset(msg, 0, sizeof(*msg));
	packet = cnmMgtPktAlloc(glue->prAdapter,
				params->len + sizeof(*cookie) + MAC_TX_RESERVED_FIELD);
	if (!packet) {
		cnmMemFree(glue->prAdapter, msg);
		return -ENOMEM;
	}
	spin_lock_irqsave(&sta->auth_lock, flags);
	if (!sta->external || !sta->auth_sent ||
	    time_after_eq(jiffies, sta->auth_deadline) ||
	    !sta_channel_number(w, sta->auth_channel) ||
	    READ_ONCE(sta->shutting_down) ||
	    !ether_addr_equal(mgmt->bssid, sta->auth_peer) ||
	    (params->chan && params->chan->hw_value != sta->auth_channel)) {
		spin_unlock_irqrestore(&sta->auth_lock, flags);
		cnmMgtPktFree(glue->prAdapter, packet);
		cnmMemFree(glue->prAdapter, msg);
		return -ENOENT;
	}
	*cookie = ++glue->u8Cookie;
	spin_unlock_irqrestore(&sta->auth_lock, flags);

	/* Keep the factory AIS mailbox layout. The cookie follows an
	 * arbitrary-length frame and need not be naturally aligned.
	 */
	buf = (u8 *)packet->prPacket + MAC_TX_RESERVED_FIELD;
	memcpy(buf, params->buf, params->len);
	memcpy(buf + params->len, cookie, sizeof(*cookie));
	packet->u2FrameLength = params->len;
	packet->ucBssIndex = 0;
	msg->rMsgHdr.eMsgId = MID_MNY_AIS_MGMT_TX;
	msg->ucBssIdx = 0;
	msg->u8Cookie = *cookie;
	msg->fgIsOffChannel = FALSE;
	msg->fgNoneCckRate = params->no_cck;
	msg->fgIsWaitRsp = !params->dont_wait_for_ack;
	msg->u4Duration = params->wait;
	msg->prMgmtMsduInfo = packet;
	bl8000_join_note(BL_JOIN_EXT_TX, 0);
	mboxSendMsg(glue->prAdapter, MBOX_ID_0, &msg->rMsgHdr, MSG_SEND_METHOD_BUF);
	return 0;
}

/* +0xb3ca0, +0xb44dc, +0xb46b0, +0xb4860. Resolve only a selected
 * infrastructure suite. A failed OID must never fall back to open.
 */
static int sta_cipher(u32 suite, u32 *mask)
{
	switch (suite) {
	case WLAN_CIPHER_SUITE_CCMP:
		*mask = IW_AUTH_CIPHER_CCMP;
		return 0;
	case WLAN_CIPHER_SUITE_GCMP:
		*mask = IW_AUTH_CIPHER_GCMP128;
		return 0;
	case WLAN_CIPHER_SUITE_GCMP_256:
		*mask = IW_AUTH_CIPHER_GCMP256;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* Both factory images select the two ciphers separately at +b3f10
 * and +b3fa0. Only the group key can use the legacy selector here.
 * Keep the ordinary pairwise cipher allowlist unchanged.
 */
static bool sta_ccmp_group_request(const struct cfg80211_crypto_settings *crypto)
{
	return crypto->wpa_versions == NL80211_WPA_VERSION_2 &&
	       crypto->n_ciphers_pairwise == 1 &&
	       crypto->ciphers_pairwise[0] == WLAN_CIPHER_SUITE_CCMP &&
	       crypto->n_akm_suites == 1 &&
	       crypto->akm_suites[0] == WLAN_AKM_SUITE_PSK &&
	       crypto->cipher_group == WLAN_CIPHER_SUITE_TKIP;
}

static int sta_security(struct ADAPTER *ad, struct cfg80211_connect_params *sme,
			struct GL_WPA_INFO *info, enum ENUM_PARAM_AUTH_MODE *mode,
			enum ENUM_WEP_STATUS *enc, u32 *akm)
{
	const struct cfg80211_crypto_settings *crypto = &sme->crypto;
	const u8 *ie;
	bool sae = false;

	info->u4AuthAlg = IW_AUTH_ALG_OPEN_SYSTEM;
	if (sme->key_len || crypto->wep_keys || crypto->psk ||
	    crypto->control_port_over_nl80211 || (sme->auth_type != NL80211_AUTHTYPE_OPEN_SYSTEM &&
			     sme->auth_type != NL80211_AUTHTYPE_AUTOMATIC &&
			     sme->auth_type != NL80211_AUTHTYPE_SAE))
		return -EOPNOTSUPP;
	if (!crypto->wpa_versions) {
		if (crypto->n_ciphers_pairwise || crypto->n_akm_suites ||
		    crypto->cipher_group || sme->privacy ||
		    (sme->ie_len && cfg80211_find_ie(ELEM_ID_RSN, sme->ie, sme->ie_len)) ||
		    sme->auth_type == NL80211_AUTHTYPE_SAE ||
		    sme->mfp == NL80211_MFP_REQUIRED)
			return -EOPNOTSUPP;
		info->u4WpaVersion = IW_AUTH_WPA_VERSION_DISABLED;
		info->u4CipherPairwise = IW_AUTH_CIPHER_NONE;
		info->u4CipherGroup = IW_AUTH_CIPHER_NONE;
		*akm = 0;
		*mode = AUTH_MODE_OPEN;
		*enc = ENUM_ENCRYPTION_DISABLED;
		return 0;
	}
	if (crypto->n_ciphers_pairwise != 1 || crypto->n_akm_suites != 1 ||
	    (crypto->wpa_versions != NL80211_WPA_VERSION_2 &&
	     (crypto->wpa_versions != NL80211_WPA_VERSION_3 ||
	      crypto->akm_suites[0] != WLAN_AKM_SUITE_SAE)))
		return -EOPNOTSUPP;
	if (sta_cipher(crypto->ciphers_pairwise[0], &info->u4CipherPairwise))
		return -EOPNOTSUPP;
	if (sta_ccmp_group_request(crypto))
		info->u4CipherGroup = IW_AUTH_CIPHER_TKIP;
	else if (sta_cipher(crypto->cipher_group, &info->u4CipherGroup))
		return -EOPNOTSUPP;
	/* Gen4m represents RSN here. The selected AKM, AUTH_MODE_WPA3_SAE,
	 * external authentication and mandatory PMF remain distinct below.
	 */
	info->u4WpaVersion = IW_AUTH_WPA_VERSION_WPA2;
	info->fgPrivacyInvoke = TRUE;
	switch (crypto->akm_suites[0]) {
	case WLAN_AKM_SUITE_8021X:
		*mode = AUTH_MODE_WPA2;
		*akm = RSN_AKM_SUITE_802_1X;
		break;
	case WLAN_AKM_SUITE_PSK:
		*mode = AUTH_MODE_WPA2_PSK;
		*akm = RSN_AKM_SUITE_PSK;
		break;
	case WLAN_AKM_SUITE_8021X_SHA256:
		*mode = AUTH_MODE_WPA2;
		*akm = RSN_AKM_SUITE_802_1X_SHA256;
		break;
	case WLAN_AKM_SUITE_PSK_SHA256:
		*mode = AUTH_MODE_WPA2_PSK;
		*akm = RSN_AKM_SUITE_PSK_SHA256;
		break;
	case WLAN_AKM_SUITE_SAE:
		if (!(sme->flags & CONNECT_REQ_EXTERNAL_AUTH_SUPPORT) ||
		    sme->auth_type != NL80211_AUTHTYPE_SAE ||
		    sme->mfp != NL80211_MFP_REQUIRED)
			return -EOPNOTSUPP;
		sae = true;
		info->u4AuthAlg = IW_AUTH_ALG_SAE;
		*mode = AUTH_MODE_WPA3_SAE;
		*akm = RSN_AKM_SUITE_SAE;
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (!sae && sme->auth_type == NL80211_AUTHTYPE_SAE)
		return -EINVAL;
	*enc = (info->u4CipherGroup | info->u4CipherPairwise) &
		(IW_AUTH_CIPHER_GCMP128 | IW_AUTH_CIPHER_GCMP256) ?
		ENUM_ENCRYPTION4_ENABLED : ENUM_ENCRYPTION3_ENABLED;

	ie = sme->ie_len ? cfg80211_find_ie(ELEM_ID_RSN, sme->ie, sme->ie_len) : NULL;
	if (info->u4CipherGroup == IW_AUTH_CIPHER_TKIP && !ie)
		return -EINVAL;
	if (ie) {
		struct RSN_INFO rsn = {};

		if (!rsnParseRsnIE(ad, (struct RSN_INFO_ELEM *)ie, &rsn))
			return -EINVAL;
		if (info->u4CipherGroup == IW_AUTH_CIPHER_TKIP &&
		    (rsn.u4GroupKeyCipherSuite != RSN_CIPHER_SUITE_TKIP ||
		     rsn.u4PairwiseKeyCipherSuiteCount != 1 ||
		     rsn.au4PairwiseKeyCipherSuite[0] != RSN_CIPHER_SUITE_CCMP ||
		     rsn.u4AuthKeyMgtSuiteCount != 1 ||
		     rsn.au4AuthKeyMgtSuite[0] != RSN_AKM_SUITE_PSK))
			return -EINVAL;
		if (rsn.u2RsnCap & ELEM_WPA_CAP_MFPC)
			info->ucRSNMfpCap = rsn.u2RsnCap & ELEM_WPA_CAP_MFPR ?
				RSN_AUTH_MFP_REQUIRED : RSN_AUTH_MFP_OPTIONAL;
		else if (rsn.u2RsnCap & ELEM_WPA_CAP_MFPR)
			return -EINVAL;
	}
	if (sme->mfp == NL80211_MFP_REQUIRED ||
	    info->ucRSNMfpCap == RSN_AUTH_MFP_REQUIRED)
		info->u4Mfp = IW_AUTH_MFP_REQUIRED;
	else if (sme->mfp == NL80211_MFP_OPTIONAL ||
		 info->ucRSNMfpCap == RSN_AUTH_MFP_OPTIONAL)
		info->u4Mfp = IW_AUTH_MFP_OPTIONAL;
	else
		info->u4Mfp = IW_AUTH_MFP_DISABLED;

	ie = sme->ie_len ? cfg80211_find_ie(ELEM_ID_RSNX, sme->ie, sme->ie_len) : NULL;
	if (ie) {
		struct RSNX_INFO ext = {};

		if (!rsnParseRsnxIE(ad, (struct RSNX_INFO_ELEM *)ie, &ext))
			return -EINVAL;
		info->u2RSNXCap = ext.u2Cap;
	}
	return 0;
}

static int mtk_cfg80211_connect(struct wiphy *w, struct net_device *dev,
				struct cfg80211_connect_params *sme)
{
	struct GLUE_INFO *glue = sta_glue(w, dev);
	struct bl8000_sta *sta = wiphy_priv(w);
	struct PARAM_OP_MODE op = { .eOpMode = NET_TYPE_INFRA };
	struct PARAM_CONNECT target = {};
	struct GL_WPA_INFO info = {}, *wpa;
	struct IEEE_802_11_MIB *mib;
	struct CONNECTION_SETTINGS *conn;
	struct ADAPTER *ad;
	enum ENUM_PARAM_AUTH_MODE mode;
	enum ENUM_WEP_STATUS enc;
	unsigned long flags;
	unsigned int i;
	u32 akm;
	int ret;

	if (!glue)
		return -ENETDOWN;
	if (!sme || !sme->ssid || !sme->ssid_len ||
	    sme->ssid_len > IEEE80211_MAX_SSID_LEN ||
	    sme->ie_len > MAX_IE_LENGTH || !valid_ies(sme->ie, sme->ie_len) ||
	    (sme->bssid && !is_valid_ether_addr(sme->bssid)) ||
	    (sme->bssid_hint && !is_valid_ether_addr(sme->bssid_hint)) ||
	    (sme->channel && !sta_channel(w, sme->channel)))
		return -EINVAL;
	spin_lock_irqsave(&sta->auth_lock, flags);
	ret = sta->auth_completing || sta->external ? -EBUSY : 0;
	spin_unlock_irqrestore(&sta->auth_lock, flags);
	if (ret)
		return ret;

	ad = glue->prAdapter;
	wpa = aisGetWpaInfo(ad, 0);
	conn = aisGetConnSettings(ad, 0);
	mib = aisGetMib(ad, 0);
	if (!wpa || !conn || !mib)
		return -ENODEV;
	ret = sta_security(ad, sme, &info, &mode, &enc, &akm);
	bl8000_join_note(BL_JOIN_POLICY, ret);
	if (ret)
		return ret;
	ret = sta_set(glue, wlanoidSetInfrastructureMode, &op, sizeof(op), true);
	bl8000_join_note(BL_JOIN_INFRA, ret);
	if (ret)
		return ret;

	/* +0xb3df4 resets the connection-specific RSN information.
	 * Reuse the initial layout in aisFsmInitializeConnectionSettings.
	 */
	memset(&conn->rRsnInfo, 0, sizeof(conn->rRsnInfo));
	conn->rRsnInfo.ucElemId = ELEM_ID_RSN;
	conn->rRsnInfo.u2Version = 1;
	if (akm) {
		conn->rRsnInfo.au4PairwiseKeyCipherSuite[0] =
			sme->crypto.ciphers_pairwise[0];
		conn->rRsnInfo.u4GroupKeyCipherSuite = sme->crypto.cipher_group;
		conn->rRsnInfo.au4AuthKeyMgtSuite[0] = sme->crypto.akm_suites[0];
	}
	*wpa = info;
	conn->fgWpsActive = FALSE;
	conn->non_wfa_vendor_ie_len = 0;
	memset(&glue->prDetRplyInfo[0], 0, sizeof(glue->prDetRplyInfo[0]));
	{
		const u8 *hs = NULL;
		struct HS20_INFO *info20 = aisGetHS20Info(ad, 0);

		if (!info20)
			return -ENODEV;
		info20->fgConnectHS20AP = FALSE;
		if (sme->ie_len)
			hs = cfg80211_find_vendor_ie(WLAN_OUI_WFA, 0x10,
						      sme->ie, sme->ie_len);
		if (hs) {
			if (hs[1] + 2U < sizeof(struct IE_HS20_INDICATION))
				return -EINVAL;
			ret = sta_set(glue, wlanoidSetHS20Info, (void *)hs,
				      hs[1] + 2, true);
			if (ret)
				return ret;
		}
	}
	ret = sta_set(glue, wlanoidSetAuthMode, &mode, sizeof(mode), false);
	bl8000_join_note(BL_JOIN_AUTH_MODE, ret);
	if (ret)
		return ret;
	for (i = 0; i < MAX_NUM_SUPPORTED_AKM_SUITES; i++) {
		struct DOT11_RSNA_CONFIG_AUTHENTICATION_SUITES_ENTRY *entry =
			&mib->dot11RSNAConfigAuthenticationSuitesTable[i];

		entry->dot11RSNAConfigAuthenticationSuiteEnabled =
			akm && entry->dot11RSNAConfigAuthenticationSuite == akm;
	}
	ret = sta_set(glue, wlanoidSetEncryptionStatus, &enc, sizeof(enc), false);
	bl8000_join_note(BL_JOIN_CIPHER, ret);
	if (ret)
		return ret;
	target.u4CenterFreq = sme->channel ? sme->channel->center_freq : 0;
	target.pucBssid = (u8 *)sme->bssid;
	target.pucBssidHint = (u8 *)sme->bssid_hint;
	target.pucSsid = (u8 *)sme->ssid;
	target.u4SsidLen = sme->ssid_len;
	target.pucIEs = (u8 *)sme->ie;
	target.u4IesLen = sme->ie_len;
	return sta_set(glue, wlanoidSetConnect, &target, sizeof(target), true);
}

static int mtk_cfg80211_disconnect(struct wiphy *w, struct net_device *dev,
				   u16 reason)
{
	struct GLUE_INFO *glue = sta_glue(w, dev);

	if (dev->ieee80211_ptr->iftype == NL80211_IFTYPE_P2P_CLIENT)
		return bl_direct_disconnect(w, dev, reason);
	bl8000_sta_auth_clear(wiphy_priv(w));
	if (!glue)
		return -ENETDOWN;
	return sta_set(glue, wlanoidSetDisassociate, NULL, 0, true);
}

/* Linux and the firmware use opposite MIC subkey order in the TKIP
 * layout. The two OEM objects both dispatch selector 2 to +b2888
 * and exchange those fields at +b2944..+b2954. Keep the caller's
 * buffer immutable. This is layout conversion, never key generation.
 */
static void sta_copy_group_tkip(u8 *dst, const u8 *src)
{
	BUILD_BUG_ON(WLAN_KEY_LEN_TKIP != 32 || MIC_KEY_LEN != 8);
	memcpy(dst, src, 16);
	memcpy(dst + 16, src + 24, MIC_KEY_LEN);
	memcpy(dst + 24, src + 16, MIC_KEY_LEN);
}

static bool sta_group_tkip_allowed(struct GLUE_INFO *glue, u8 index,
				   bool pairwise, const u8 *peer)
{
	struct ADAPTER *ad = glue->prAdapter;
	struct GL_WPA_INFO *info = aisGetWpaInfo(ad, 0);
	struct BSS_INFO *bss = aisGetAisBssInfo(ad, 0);

	return !pairwise && index < 4 && (!peer || is_broadcast_ether_addr(peer)) &&
	       info && bss && IS_BSS_AIS(bss) &&
	       kalGetMediaStateIndicated(glue, 0) == MEDIA_STATE_CONNECTED &&
	       info->u4WpaVersion == IW_AUTH_WPA_VERSION_WPA2 &&
	       info->u4CipherGroup == IW_AUTH_CIPHER_TKIP &&
	       info->u4CipherPairwise == IW_AUTH_CIPHER_CCMP &&
	       aisGetAuthMode(ad, 0) == AUTH_MODE_WPA2_PSK &&
	       bss->u4RsnSelectedGroupCipher == RSN_CIPHER_SUITE_TKIP &&
	       bss->u4RsnSelectedPairwiseCipher == RSN_CIPHER_SUITE_CCMP &&
	       bss->u4RsnSelectedAKMSuite == RSN_AKM_SUITE_PSK;
}

/* Translate cfg80211 objects into the normal Gen4m STA commands.
 * There is no key retrieval operation or runtime logging.
 */
static int mtk_cfg80211_add_key(struct wiphy *w, struct net_device *dev,
				u8 index, bool pairwise, const u8 *peer,
				struct key_params *params)
{
	u8 idx = wlanGetBssIdx(dev);
	struct GLUE_INFO *glue = idx ? bl_role_glue(w, dev) : sta_glue(w, dev);
	struct PARAM_KEY key = {};
	int ret;

	if (!glue)
		return -ENETDOWN;
	if (!params || !params->key ||
	    params->key_len != ((params->cipher == WLAN_CIPHER_SUITE_GCMP_256 ||
				 params->cipher == WLAN_CIPHER_SUITE_TKIP) ? 32 : 16) ||
	    params->seq_len < 0 || params->seq_len > (int)sizeof(key.rKeyRSC) ||
	    (params->seq_len && !params->seq))
		return -EINVAL;
	if (pairwise && (!peer || !is_valid_ether_addr(peer)))
		return -EINVAL;
	if ((params->cipher == WLAN_CIPHER_SUITE_AES_CMAC) ?
	    (pairwise || index < 4 || index > 5) : index > 3)
		return -EINVAL;
	switch (params->cipher) {
	case WLAN_CIPHER_SUITE_TKIP:
		if (!sta_group_tkip_allowed(glue, index, pairwise, peer) ||
		    (params->seq_len && params->seq_len != 6))
			return -EOPNOTSUPP;
		key.ucCipher = CIPHER_SUITE_TKIP;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
		key.ucCipher = CIPHER_SUITE_CCMP;
		break;
	case WLAN_CIPHER_SUITE_GCMP:
		key.ucCipher = CIPHER_SUITE_GCMP_128;
		break;
	case WLAN_CIPHER_SUITE_GCMP_256:
		key.ucCipher = CIPHER_SUITE_GCMP_256;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
		key.ucCipher = CIPHER_SUITE_BIP;
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (idx && params->cipher != WLAN_CIPHER_SUITE_CCMP)
		return -EOPNOTSUPP;
	key.ucBssIdx = idx;
	key.u4KeyIndex = index;
	if (idx && bl_is_go(dev->ieee80211_ptr->iftype))
		key.u4KeyIndex |= BIT(28);
	if (pairwise) {
		key.u4KeyIndex |= BIT(31) | BIT(30);
		ether_addr_copy(key.arBSSID, peer);
	} else {
		eth_broadcast_addr(key.arBSSID);
	}
	if (params->seq_len)
		memcpy(&key.rKeyRSC, params->seq, params->seq_len);
	key.u4KeyLength = params->key_len;
	key.u4Length = offsetof(struct PARAM_KEY, aucKeyMaterial) + key.u4KeyLength;
	if (key.ucCipher == CIPHER_SUITE_TKIP)
		sta_copy_group_tkip(key.aucKeyMaterial, params->key);
	else
		memcpy(key.aucKeyMaterial, params->key, params->key_len);
	ret = sta_set(glue, wlanoidSetAddKey, &key, key.u4Length, true);
	if (idx)
		bl8000_role_note(pairwise ? BL_ROLE_PTK : BL_ROLE_GTK, ret);
	if (idx && !ret)
		bl_role_key(dev, peer, pairwise, index, true);
	else if (!ret && !pairwise && key.ucCipher == CIPHER_SUITE_TKIP)
		bl8000_join_note(BL_JOIN_GTK_TKIP, 0);
	else if (!ret && !pairwise && key.ucCipher == CIPHER_SUITE_CCMP)
		bl8000_join_note(BL_JOIN_GTK_CCMP, 0);
	memzero_explicit(&key, sizeof(key));
	return ret;
}

static int mtk_cfg80211_del_key(struct wiphy *w, struct net_device *dev,
				u8 index, bool pairwise, const u8 *peer)
{
	u8 idx = wlanGetBssIdx(dev);
	struct GLUE_INFO *glue = idx ? bl_role_glue(w, dev) : sta_glue(w, dev);
	struct PARAM_REMOVE_KEY remove = {};
	struct BSS_INFO *bss;

	if (!glue)
		return -ENETDOWN;
	if (index > 5 || (pairwise &&
	    (index > 3 || !peer || !is_valid_ether_addr(peer))))
		return -EINVAL;
	bss = GET_BSS_INFO_BY_INDEX(glue->prAdapter, idx);
	if (!bss)
		return -ENODEV;
	remove.ucBssIdx = idx;
	if (idx)
		bl_role_key(dev, peer, pairwise, index, false);
	if (READ_ONCE(bss->encryptedDeauthIsInProcess) &&
	    !wait_for_completion_timeout(&bss->rDeauthComp, HZ))
		return -ETIMEDOUT;
	remove.u4KeyIndex = index;
	remove.u4Length = sizeof(remove);
	if (pairwise) {
		ether_addr_copy(remove.arBSSID, peer);
		remove.u4KeyIndex |= BIT(30);
	}
	return sta_set(glue, wlanoidSetRemoveKey, &remove, sizeof(remove), true);
}

static int mtk_cfg80211_set_default_key(struct wiphy *w, struct net_device *dev,
					u8 index, bool unicast, bool multicast)
{
	u8 idx = wlanGetBssIdx(dev);
	struct GLUE_INFO *glue = idx ? bl_role_glue(w, dev) : sta_glue(w, dev);
	struct PARAM_DEFAULT_KEY key = {
		.ucBssIdx = idx,
		.ucKeyID = index,
		.ucUnicast = unicast,
		.ucMulticast = multicast,
	};

	if (!glue)
		return -ENETDOWN;
	if (index > 3 || !multicast)
		return -EOPNOTSUPP;
	return sta_set(glue, wlanoidSetDefaultKey, &key, sizeof(key), true);
}

static int sta_pmksa(struct wiphy *w, struct net_device *dev,
		     struct cfg80211_pmksa *entry, PFN_OID_HANDLER_FUNC handler)
{
	struct GLUE_INFO *glue = sta_glue(w, dev);
	struct PARAM_PMKID id = {};
	int ret;

	if (!glue)
		return -ENETDOWN;
	if (!entry || !entry->bssid || !entry->pmkid ||
	    !is_valid_ether_addr(entry->bssid))
		return -EINVAL;
	ether_addr_copy(id.arBSSID, entry->bssid);
	memcpy(id.arPMKID, entry->pmkid, sizeof(id.arPMKID));
	ret = sta_set(glue, handler, &id, sizeof(id), false);
	memzero_explicit(&id, sizeof(id));
	return ret;
}

static int mtk_cfg80211_set_pmksa(struct wiphy *w, struct net_device *dev,
				  struct cfg80211_pmksa *entry)
{
	return sta_pmksa(w, dev, entry, wlanoidSetPmkid);
}

static int mtk_cfg80211_del_pmksa(struct wiphy *w, struct net_device *dev,
				  struct cfg80211_pmksa *entry)
{
	return sta_pmksa(w, dev, entry, wlanoidDelPmkid);
}

static int mtk_cfg80211_flush_pmksa(struct wiphy *w, struct net_device *dev)
{
	struct GLUE_INFO *glue = sta_glue(w, dev);

	return glue ? sta_set(glue, wlanoidFlushPmkid, NULL, 0, false) : -ENETDOWN;
}

static int mtk_cfg80211_set_power_mgmt(struct wiphy *w, struct net_device *dev,
				       bool enabled, int timeout)
{
	struct GLUE_INFO *glue = sta_glue(w, dev);
	struct PARAM_POWER_MODE_ pm = {};
	struct BSS_INFO *bss;

	if (!glue)
		return -ENETDOWN;
	bss = GET_BSS_INFO_BY_INDEX(glue->prAdapter, 0);
	if (!bss)
		return -ENODEV;
	if (enabled && bss->eConnectionState == MEDIA_STATE_CONNECTED &&
	    !bss->fgTIMPresent)
		return -EOPNOTSUPP;
	if (!enabled)
		pm.ePowerMode = Param_PowerModeCAM;
	else if (timeout == -1)
		pm.ePowerMode = Param_PowerModeFast_PSP;
	else
		pm.ePowerMode = Param_PowerModeMAX_PSP;
	return sta_set(glue, wlanoidSet802dot11PowerSaveProfile, &pm, sizeof(pm), true);
}

/* +0xb2da4. Report only valid live measurements. LinkSpeedEx uses
 * 100 bit/s units, cfg80211 legacy rates are in units of 100 kbit/s.
 */
static int sta_station(struct wiphy *w, struct net_device *dev, const u8 *peer,
		       u8 *out, struct station_info *info)
{
	struct GLUE_INFO *glue = sta_glue(w, dev);
	struct PARAM_LINK_SPEED_EX link = {};
	u8 bssid[ETH_ALEN] = {};
	u32 done = 0, tx, rx;

	if (!glue)
		return -ENETDOWN;
	if (kalGetMediaStateIndicated(glue, 0) != MEDIA_STATE_CONNECTED)
		return -ENOENT;
	if (kalIoctlByBssIdx(glue, wlanoidQueryBssid, bssid, sizeof(bssid),
			      TRUE, TRUE, FALSE, &done, 0) != WLAN_STATUS_SUCCESS ||
	    done != ETH_ALEN || !is_valid_ether_addr(bssid) ||
	    (peer && !ether_addr_equal(peer, bssid)))
		return -ENOENT;
	if (out)
		ether_addr_copy(out, bssid);
	info->rx_packets = dev->stats.rx_packets;
	info->tx_packets = dev->stats.tx_packets;
	info->rx_bytes = dev->stats.rx_bytes;
	info->tx_bytes = dev->stats.tx_bytes;
	info->filled |= BIT_ULL(NL80211_STA_INFO_RX_PACKETS) |
			BIT_ULL(NL80211_STA_INFO_TX_PACKETS) |
			BIT_ULL(NL80211_STA_INFO_RX_BYTES64) |
			BIT_ULL(NL80211_STA_INFO_TX_BYTES64);

	done = 0;
	if (kalIoctlByBssIdx(glue, wlanoidQueryLinkSpeedEx, &link, sizeof(link),
			      TRUE, FALSE, FALSE, &done, 0) != WLAN_STATUS_SUCCESS ||
	    done != sizeof(link))
		return 0;
	if (link.rLq[0].cRssi < 0 && link.rLq[0].cRssi > -128) {
		info->signal = link.rLq[0].cRssi;
		info->filled |= BIT_ULL(NL80211_STA_INFO_SIGNAL);
	}
	tx = link.rLq[0].u2TxLinkSpeed / 1000;
	rx = link.rLq[0].u2RxLinkSpeed / 1000;
	if (tx && tx <= U16_MAX) {
		info->txrate.legacy = tx;
		info->filled |= BIT_ULL(NL80211_STA_INFO_TX_BITRATE);
	}
	if (rx && rx <= U16_MAX) {
		info->rxrate.legacy = rx;
		info->filled |= BIT_ULL(NL80211_STA_INFO_RX_BITRATE);
	}
	return 0;
}

static int mtk_cfg80211_get_station(struct wiphy *w, struct net_device *dev,
				    const u8 *peer, struct station_info *info)
{
	if (wlanGetBssIdx(dev))
		return bl_peer_info(w, dev, peer, 0, NULL, info);
	return sta_station(w, dev, peer, NULL, info);
}

static int mtk_cfg80211_dump_station(struct wiphy *w, struct net_device *dev,
				     int index, u8 *peer, struct station_info *info)
{
	if (wlanGetBssIdx(dev))
		return bl_peer_info(w, dev, NULL, index, peer, info);
	if (index)
		return -ENOENT;
	return sta_station(w, dev, NULL, peer, info);
}

/* Count the invocation and the actual return, including early rejection.
 * No nl80211 argument or per-network identity enters the receipt.
 */
static int sta_join_scan(struct wiphy *w, struct cfg80211_scan_request *req)
{
	int ret;

	bl8000_join_note(BL_JOIN_SCAN, 0);
	ret = mtk_cfg80211_scan(w, req);
	bl8000_join_note(ret ? BL_JOIN_SCAN_ERR : BL_JOIN_SCAN_OK, ret);
	return ret;
}

static int sta_join_connect(struct wiphy *w, struct net_device *dev,
			    struct cfg80211_connect_params *sme)
{
	int ret;

	bl8000_join_note(BL_JOIN_CONNECT, 0);
	ret = dev->ieee80211_ptr->iftype == NL80211_IFTYPE_P2P_CLIENT ?
		bl_direct_connect(w, dev, sme) : mtk_cfg80211_connect(w, dev, sme);
	bl8000_join_note(ret ? BL_JOIN_REJECTED : BL_JOIN_SUBMITTED, ret);
	return ret;
}

static int sta_join_key(struct wiphy *w, struct net_device *dev, u8 index,
			bool pairwise, const u8 *peer, struct key_params *params)
{
	int ret = mtk_cfg80211_add_key(w, dev, index, pairwise, peer, params);

	bl8000_join_note(ret ? BL_JOIN_KEY_ERR : BL_JOIN_KEY, ret);
	return ret;
}

const struct cfg80211_ops bl8000_sta_ops = {
	.change_virtual_intf = bl_role_change,
	.start_ap = bl_start_ap,
	.change_beacon = bl_change_beacon,
	.stop_ap = bl_stop_ap,
	.change_bss = bl_change_bss,
	.change_station = bl_change_station,
	.del_station = bl_del_station,
	.add_key = sta_join_key,
	.del_key = mtk_cfg80211_del_key,
	.set_default_key = mtk_cfg80211_set_default_key,
	.set_pmksa = mtk_cfg80211_set_pmksa,
	.del_pmksa = mtk_cfg80211_del_pmksa,
	.flush_pmksa = mtk_cfg80211_flush_pmksa,
	.get_station = mtk_cfg80211_get_station,
	.dump_station = mtk_cfg80211_dump_station,
	.scan = sta_join_scan,
	.abort_scan = mtk_cfg80211_abort_scan,
	.connect = sta_join_connect,
	.disconnect = mtk_cfg80211_disconnect,
	.external_auth = mtk_cfg80211_external_auth,
	.remain_on_channel = bl_direct_roc,
	.cancel_remain_on_channel = bl_direct_cancel,
	.mgmt_tx_cancel_wait = bl_direct_cancel_tx,
	.mgmt_frame_register = bl_role_register,
	.mgmt_tx = mtk_cfg80211_mgmt_tx,
	.set_power_mgmt = mtk_cfg80211_set_power_mgmt,
};
