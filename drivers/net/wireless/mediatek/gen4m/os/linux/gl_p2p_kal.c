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

/*! \file   gl_p2p_kal.c
 *    \brief
 *
 */

/******************************************************************************
 *                         C O M P I L E R   F L A G S
 ******************************************************************************
 */

/******************************************************************************
 *                    E X T E R N A L   R E F E R E N C E S
 ******************************************************************************
 */
#include "net/cfg80211.h"
/* BL8000 SOC5_0. MediaTek GPL v2, e98a79d08544.
 * For the two factory correspondences see Documentation/bl8000/wifi/. */
#include "precomp.h"
#include "bl8000_wlan.h"

/******************************************************************************
 *                              C O N S T A N T S
 ******************************************************************************
 */

/******************************************************************************
 *                             D A T A   T Y P E S
 ******************************************************************************
 */

/******************************************************************************
 *                            P U B L I C   D A T A
 ******************************************************************************
 */

/******************************************************************************
 *                           P R I V A T E   D A T A
 ******************************************************************************
 */

/******************************************************************************
 *                                 M A C R O S
 ******************************************************************************
 */

/******************************************************************************
 *                   F U N C T I O N   D E C L A R A T I O N S
 ******************************************************************************
 */

struct ieee80211_channel *kalP2pFuncGetChannelEntry(
		IN struct GL_P2P_INFO *prP2pInfo,
		IN struct RF_CHANNEL_INFO *prChannelInfo);

/******************************************************************************
 *                              F U N C T I O N S
 ******************************************************************************
 */

/*---------------------------------------------------------------------------*/
/*!
 * \brief to retrieve Wi-Fi Direct state from glue layer
 *
 * \param[in]
 *           prGlueInfo
 *           rPeerAddr
 * \return
 *           ENUM_BOW_DEVICE_STATE
 */
/*---------------------------------------------------------------------------*/

/*---------------------------------------------------------------------------*/
/*!
 * \brief to set Wi-Fi Direct state in glue layer
 *
 * \param[in]
 *           prGlueInfo
 *           eBowState
 *           rPeerAddr
 * \return
 *           none
 */
/*---------------------------------------------------------------------------*/
/*---------------------------------------------------------------------------*/
/*!
 * \brief to retrieve Wi-Fi Direct operating frequency
 *
 * \param[in]
 *           prGlueInfo
 *
 * \return
 *           in unit of KHz
 */
/*---------------------------------------------------------------------------*/

/*---------------------------------------------------------------------------*/
/*!
 * \brief to set Wi-Fi Direct role
 *
 * \param[in]
 *           prGlueInfo
 *           ucResult
 *                   0: successful
 *                   1: error
 *           ucRole
 *                   0: P2P Device
 *                   1: Group Client
 *                   2: Group Owner
 *
 * \return
 *           none
 */
/*---------------------------------------------------------------------------*/
void kalP2PSetRole(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucRole, IN uint8_t ucRoleIdx)
{
	ASSERT(prGlueInfo);
	ASSERT(ucRole <= 2);

	prGlueInfo->prP2PInfo[ucRoleIdx]->ucRole = ucRole;
	/* Remove non-used code */
}				/* end of kalP2PSetRole() */

/*---------------------------------------------------------------------------*/
/*!
 * \brief to set the cipher for p2p
 *
 * \param[in]
 *           prGlueInfo
 *           u4Cipher
 *
 * \return
 *           none
 */
/*---------------------------------------------------------------------------*/
void kalP2PSetCipher(IN struct GLUE_INFO *prGlueInfo,
		IN uint32_t u4Cipher, IN uint8_t ucRoleIdx)
{
	ASSERT(prGlueInfo);
	ASSERT(prGlueInfo->prP2PInfo[ucRoleIdx]);

	/* It can be WEP40 (used to identify cipher is WEP), TKIP and CCMP */
	prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise = u4Cipher;

}

/*---------------------------------------------------------------------------*/
/*!
 * \brief to get the cipher, return false for security is none
 *
 * \param[in]
 *           prGlueInfo
 *
 * \return
 *           TRUE: cipher is ccmp
 *           FALSE: cipher is none
 */
/*---------------------------------------------------------------------------*/
u_int8_t kalP2PGetCipher(IN struct GLUE_INFO *prGlueInfo, IN uint8_t ucRoleIdx)
{
	ASSERT(prGlueInfo);
	ASSERT(prGlueInfo->prP2PInfo[ucRoleIdx]);

	if (prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise
		== IW_AUTH_CIPHER_CCMP)
		return TRUE;

	if (prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise
		== IW_AUTH_CIPHER_TKIP)
		return TRUE;

	if (prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise
		== IW_AUTH_CIPHER_WEP40)
		return TRUE;

	return FALSE;
}

u_int8_t kalP2PGetWepCipher(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucRoleIdx)
{
	ASSERT(prGlueInfo);
	ASSERT(prGlueInfo->prP2PInfo[ucRoleIdx]);

	if (prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise
		== IW_AUTH_CIPHER_WEP40)
		return TRUE;

	if (prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise
		== IW_AUTH_CIPHER_WEP104)
		return TRUE;

	return FALSE;
}

u_int8_t kalP2PGetCcmpCipher(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucRoleIdx)
{
	ASSERT(prGlueInfo);
	ASSERT(prGlueInfo->prP2PInfo[ucRoleIdx]);

	DBGLOG(P2P, TRACE,
		"P2P get ccmp cipher: %d\n",
		prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise);

	if (prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise
		== IW_AUTH_CIPHER_CCMP)
		return TRUE;

	if (prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise
		== IW_AUTH_CIPHER_TKIP)
		return FALSE;

	return FALSE;
}

u_int8_t kalP2PGetTkipCipher(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucRoleIdx)
{
	ASSERT(prGlueInfo);
	ASSERT(prGlueInfo->prP2PInfo[ucRoleIdx]);

	if (prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise
		== IW_AUTH_CIPHER_CCMP)
		return FALSE;

	if (prGlueInfo->prP2PInfo[ucRoleIdx]->u4CipherPairwise
		== IW_AUTH_CIPHER_TKIP)
		return TRUE;

	return FALSE;
}

/*---------------------------------------------------------------------------*/
/*!
 * \brief to get the wsc ie length
 *
 * \param[in]
 *           prGlueInfo
 *           ucType : 0 for beacon, 1 for probe req, 2 for probe resp
 *
 * \return
 *           The WSC IE length
 */
/*---------------------------------------------------------------------------*/
uint16_t kalP2PCalWSC_IELen(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucType, IN uint8_t ucRoleIdx)
{
	ASSERT(prGlueInfo);

	ASSERT(ucType < 4);

	return prGlueInfo->prP2PInfo[ucRoleIdx]->u2WSCIELen[ucType];
}

/*---------------------------------------------------------------------------*/
/*!
 * \brief to copy the wsc ie setting from p2p supplicant
 *
 * \param[in]
 *           prGlueInfo
 *
 * \return
 *           The WPS IE length
 */
/*---------------------------------------------------------------------------*/
void kalP2PGenWSC_IE(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucType, IN uint8_t *pucBuffer, IN uint8_t ucRoleIdx)
{
	struct GL_P2P_INFO *prGlP2pInfo = (struct GL_P2P_INFO *) NULL;

	do {
		if ((prGlueInfo == NULL)
			|| (ucType >= 4) || (pucBuffer == NULL))
			break;

		prGlP2pInfo = prGlueInfo->prP2PInfo[ucRoleIdx];

		kalMemCopy(pucBuffer,
			prGlP2pInfo->aucWSCIE[ucType],
			prGlP2pInfo->u2WSCIELen[ucType]);

	} while (FALSE);

}

void kalP2PUpdateWSC_IE(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucType, IN uint8_t *pucBuffer,
		IN uint16_t u2BufferLength, IN uint8_t ucRoleIdx)
{
	struct GL_P2P_INFO *prGlP2pInfo = (struct GL_P2P_INFO *) NULL;

	do {
		if ((prGlueInfo == NULL) || (ucType >= 4)
			|| ((u2BufferLength > 0) && (pucBuffer == NULL)))
			break;

		if (u2BufferLength > 400) {
			log_dbg(P2P, ERROR,
				"Buffer length is not enough, GLUE only 400 bytes but %d received\n",
				u2BufferLength);
			ASSERT(FALSE);
			break;
		}

		prGlP2pInfo = prGlueInfo->prP2PInfo[ucRoleIdx];

		kalMemCopy(prGlP2pInfo->aucWSCIE[ucType],
			pucBuffer, u2BufferLength);

		prGlP2pInfo->u2WSCIELen[ucType] = u2BufferLength;

	} while (FALSE);

}				/* kalP2PUpdateWSC_IE */

uint16_t kalP2PCalP2P_IELen(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucIndex, IN uint8_t ucRoleIdx)
{
	ASSERT(prGlueInfo);

	ASSERT(ucIndex < MAX_P2P_IE_SIZE);

	return prGlueInfo->prP2PInfo[ucRoleIdx]->u2P2PIELen[ucIndex];
}

void kalP2PTxCarrierOn(IN struct GLUE_INFO *prGlueInfo,
		IN struct BSS_INFO *prBssInfo)
{
	struct net_device *dev = wlanGetNetDev(prGlueInfo, prBssInfo->ucBssIndex);

	if (dev)
		bl_role_ready(dev, prBssInfo->ucBssIndex, prBssInfo->ucPrimaryChannel);
}

void kalP2PEnableNetDev(IN struct GLUE_INFO *prGlueInfo,
		IN struct BSS_INFO *prBssInfo)
{
	kalP2PTxCarrierOn(prGlueInfo, prBssInfo);
}

void kalP2PGenP2P_IE(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucIndex, IN uint8_t *pucBuffer, IN uint8_t ucRoleIdx)
{
	struct GL_P2P_INFO *prGlP2pInfo = (struct GL_P2P_INFO *) NULL;

	do {
		if ((prGlueInfo == NULL) || (ucIndex >= MAX_P2P_IE_SIZE)
			|| (pucBuffer == NULL))
			break;

		prGlP2pInfo = prGlueInfo->prP2PInfo[ucRoleIdx];

		kalMemCopy(pucBuffer,
			prGlP2pInfo->aucP2PIE[ucIndex],
			prGlP2pInfo->u2P2PIELen[ucIndex]);

	} while (FALSE);
}

void kalP2PUpdateP2P_IE(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucIndex, IN uint8_t *pucBuffer,
		IN uint16_t u2BufferLength, IN uint8_t ucRoleIdx)
{
	struct GL_P2P_INFO *prGlP2pInfo = (struct GL_P2P_INFO *) NULL;

	do {
		if ((prGlueInfo == NULL) ||
			(ucIndex >= MAX_P2P_IE_SIZE) ||
			((u2BufferLength > 0) && (pucBuffer == NULL)))
			break;

		if (u2BufferLength > 400) {
			log_dbg(P2P, ERROR,
			       "kalP2PUpdateP2P_IE > Buffer length is not enough, GLUE only 400 bytes but %d received\n",
					u2BufferLength);
			ASSERT(FALSE);
			break;
		}

		prGlP2pInfo = prGlueInfo->prP2PInfo[ucRoleIdx];

		kalMemCopy(prGlP2pInfo->aucP2PIE[ucIndex],
			pucBuffer, u2BufferLength);

		prGlP2pInfo->u2P2PIELen[ucIndex] = u2BufferLength;

	} while (FALSE);

}

struct net_device *kalP2PGetDevHdlr(struct GLUE_INFO *prGlueInfo)
{
	ASSERT(prGlueInfo);
	ASSERT(prGlueInfo->prP2PInfo[0]);
	return prGlueInfo->prP2PInfo[0]->prDevHandler;
}

/* ////////////////////////////ICS SUPPORT////////////////////////////// */

void
kalP2PIndicateChannelReady(IN struct GLUE_INFO *prGlueInfo,
		IN uint64_t u8SeqNum,
		IN uint32_t u4ChannelNum,
		IN enum ENUM_BAND eBand,
		IN enum ENUM_CHNL_EXT eSco,
		IN uint32_t u4Duration)
{
	bl_direct_roc_event(prGlueInfo, u8SeqNum, u4ChannelNum, u4Duration, true);
}				/* kalP2PIndicateChannelReady */

void
kalP2PIndicateChannelExpired(IN struct GLUE_INFO *prGlueInfo,
		IN uint64_t u8SeqNum,
		IN uint32_t u4ChannelNum,
		IN enum ENUM_BAND eBand,
		IN enum ENUM_CHNL_EXT eSco)
{
	bl_direct_roc_event(prGlueInfo, u8SeqNum, u4ChannelNum, 0, false);
}				/* kalP2PIndicateChannelExpired */

void kalP2PIndicateScanDone(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucRoleIndex, IN u_int8_t fgIsAbort)
{
	struct GL_P2P_DEV_INFO *ctrl = prGlueInfo->prP2PDevInfo;
	struct bl_role *r;
	struct cfg80211_scan_request *req;
	struct MSG_P2P_SCAN_REQUEST *cancel;

	if (!ctrl || ucRoleIndex != 0xff)
		return;
	r = bl_role_state(wiphy_priv(prGlueInfo->prDevHandler->ieee80211_ptr->wiphy));
	if (!r)
		return;
	spin_lock_bh(&r->lock);
	req = ctrl->prScanRequest;
	WRITE_ONCE(ctrl->prScanRequest, NULL);
	cancel = r->abort_scan;
	r->abort_scan = NULL;
	r->scan_id = 0;
	spin_unlock_bh(&r->lock);
	if (cancel)
		cnmMemFree(prGlueInfo->prAdapter, cancel);
	if (req) {
		bl8000_role_note(fgIsAbort ? BL_ROLE_SCAN_ABORT : BL_ROLE_SCAN_DONE, 0);
		kalCfg80211ScanDone(req, fgIsAbort);
	}
}				/* kalP2PIndicateScanDone */

void
kalP2PIndicateBssInfo(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t *pucFrameBuf,
		IN uint32_t u4BufLen,
		IN struct RF_CHANNEL_INFO *prChannelInfo,
		IN int32_t i4SignalStrength)
{
	struct GL_P2P_INFO *prGlueP2pInfo = (struct GL_P2P_INFO *) NULL;
	struct ieee80211_channel *prChannelEntry =
		(struct ieee80211_channel *)NULL;
	struct ieee80211_mgmt *prBcnProbeRspFrame =
		(struct ieee80211_mgmt *)pucFrameBuf;
	struct cfg80211_bss *prCfg80211Bss = (struct cfg80211_bss *)NULL;

	do {
		if ((prGlueInfo == NULL) || (pucFrameBuf == NULL)
			|| (prChannelInfo == NULL)) {
			ASSERT(FALSE);
			break;
		}

		prGlueP2pInfo = prGlueInfo->prP2PInfo[0];

		if (prGlueP2pInfo == NULL) {
			ASSERT(FALSE);
			break;
		}

		prChannelEntry =
			kalP2pFuncGetChannelEntry(prGlueP2pInfo,
				prChannelInfo);

		if (prChannelEntry == NULL) {
			DBGLOG(P2P, TRACE, "Unknown channel info\n");
			break;
		}

		/* rChannelInfo.center_freq =
		 * nicChannelNum2Freq((UINT_32)prChannelInfo->ucChannelNum)
		 * / 1000;
		 */

		if (u4BufLen >= offsetof(struct WLAN_BEACON_FRAME, aucInfoElem) &&
		    !(prChannelEntry->flags & IEEE80211_CHAN_DISABLED)) {
			prCfg80211Bss = cfg80211_inform_bss_frame(
				/* struct wiphy * wiphy, */
				prGlueP2pInfo->prWdev->wiphy,
				prChannelEntry,
				prBcnProbeRspFrame,
				u4BufLen, i4SignalStrength * 100, GFP_KERNEL);
		}

		/* Return this structure. */
		if (prCfg80211Bss)
			cfg80211_put_bss(prGlueP2pInfo->prWdev->wiphy,
				prCfg80211Bss);
		else
			DBGLOG(P2P, WARN,
				"indicate BSS to cfg80211 failed [" MACSTR
				"]: bss channel %d, rcpi %d, frame_len=%d\n",
				MAC2STR(prBcnProbeRspFrame->bssid),
				prChannelInfo->ucChannelNum,
				i4SignalStrength, u4BufLen);

	} while (FALSE);

	return;

}				/* kalP2PIndicateBssInfo */

void kalP2PIndicateMgmtTxStatus(IN struct GLUE_INFO *prGlueInfo,
		IN struct MSDU_INFO *prMsduInfo, IN u_int8_t fgIsAck)
{
	struct net_device *dev;
	u8 *frame;
	u64 cookie;

	if (!prGlueInfo || !prMsduInfo || !prMsduInfo->prPacket ||
	    prMsduInfo->u2FrameLength < WLAN_MAC_MGMT_HEADER_LEN ||
	    !prGlueInfo->fgIsRegistered || !prGlueInfo->prAdapter->fgIsP2PRegistered)
		return;
	dev = prGlueInfo->prDevHandler;
	if (!dev || dev->reg_state != NETREG_REGISTERED)
		return;
	frame = (u8 *)prMsduInfo->prPacket + MAC_TX_RESERVED_FIELD;
	memcpy(&cookie, frame + prMsduInfo->u2FrameLength, sizeof(cookie));
	if (cookie && fgIsAck)
		bl8000_role_note(BL_ROLE_MGMT_ACK, 0);
	if (cookie)
		cfg80211_mgmt_tx_status(dev->ieee80211_ptr, cookie, frame,
					prMsduInfo->u2FrameLength, fgIsAck, GFP_ATOMIC);
}				/* kalP2PIndicateMgmtTxStatus */

void
kalP2PIndicateRxMgmtFrame(IN struct ADAPTER *prAdapter,
		IN struct GLUE_INFO *prGlueInfo,
		IN struct SW_RFB *prSwRfb,
		IN u_int8_t fgIsDevInterface,
		IN uint8_t ucRoleIdx)
{
	struct net_device *dev;
	struct RX_DESC_OPS_T *ops;
	struct ieee80211_channel *channel;
	struct ieee80211_mgmt *m;
	enum ENUM_BAND band = BAND_NULL;
	int freq;
	u8 number;

	if (!prGlueInfo || ucRoleIdx >= KAL_P2P_NUM || !prSwRfb ||
	    !prSwRfb->pvHeader || !prSwRfb->prRxStatus ||
	    prSwRfb->u2PacketLen < WLAN_MAC_MGMT_HEADER_LEN ||
	    !prGlueInfo->fgIsRegistered || !prAdapter->fgIsP2PRegistered)
		return;
	dev = prGlueInfo->prDevHandler;
	if (!dev || dev->reg_state != NETREG_REGISTERED || !dev->ieee80211_ptr)
		return;
	m = prSwRfb->pvHeader;
	if (!ieee80211_is_probe_req(m->frame_control) &&
	    !ieee80211_is_action(m->frame_control))
		return;
	ops = prAdapter->chip_info->prRxDescOps;
	number = prSwRfb->ucChnlNum;
	RX_STATUS_GET(ops, band, get_rf_band, prSwRfb->prRxStatus);
	nicRxdChNumTranslate(band, &number);
	if (band != BAND_2G4 && band != BAND_5G)
		return;
	freq = ieee80211_channel_to_frequency(number,
		band == BAND_2G4 ? KAL_BAND_2GHZ : KAL_BAND_5GHZ);
	channel = ieee80211_get_channel(dev->ieee80211_ptr->wiphy, freq);
	if (!channel || (channel->flags & IEEE80211_CHAN_DISABLED))
		return;
	bl8000_role_note(BL_ROLE_MGMT_RX, 0);
	cfg80211_rx_mgmt(dev->ieee80211_ptr, freq,
			 RCPI_TO_dBm(nicRxGetRcpiValueFromRxv(prAdapter, RCPI_MODE_MAX, prSwRfb)),
			 prSwRfb->pvHeader, prSwRfb->u2PacketLen, 0);
}				/* kalP2PIndicateRxMgmtFrame */

void
kalP2PGCIndicateConnectionStatus(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucRoleIndex,
		IN struct P2P_CONNECTION_REQ_INFO *prP2pConnInfo,
		IN uint8_t *pucRxIEBuf,
		IN uint16_t u2RxIELen,
		IN uint16_t u2StatusReason,
		IN uint32_t eStatus)
{
	struct net_device *dev;
	struct bl8000_sta *sta;
	struct bl_role *r;
	bool was_joining, success, local;
	u8 peer[ETH_ALEN];

	if (!prGlueInfo || ucRoleIndex || !prGlueInfo->fgIsRegistered ||
	    !prGlueInfo->prAdapter->fgIsP2PRegistered)
		return;
	dev = prGlueInfo->prDevHandler;
	if (!dev || dev->reg_state != NETREG_REGISTERED || !dev->ieee80211_ptr)
		return;
	sta = wiphy_priv(dev->ieee80211_ptr->wiphy);
	r = bl_role_state(sta);
	if (!r || READ_ONCE(sta->shutting_down))
		return;
	spin_lock_bh(&r->lock);
	was_joining = r->connecting;
	if (!r->client || (!was_joining && !r->associated) ||
	    (prP2pConnInfo && (!was_joining ||
	     !ether_addr_equal(prP2pConnInfo->aucBssid, r->target)))) {
		spin_unlock_bh(&r->lock);
		return;
	}
	local = r->stopping || eStatus == WLAN_STATUS_MEDIA_DISCONNECT_LOCALLY;
	success = prP2pConnInfo && !u2StatusReason && !local &&
		  prP2pConnInfo->u4BufLength <= sizeof(prP2pConnInfo->aucIEBuf);
	ether_addr_copy(peer, r->target);
	r->connecting = false;
	r->stopping = false;
	r->associated = success;
	if (success) {
		ether_addr_copy(r->peer[0].addr, peer);
		r->peer[0].present = true;
	} else {
		memset(r->peer, 0, sizeof(r->peer));
		r->client_key = false;
		r->gtk = 0;
		r->channel = 0;
	}
	spin_unlock_bh(&r->lock);
	if (success) {
		netif_carrier_on(dev);
		netif_tx_wake_all_queues(dev);
	} else {
		netif_carrier_off(dev);
	}
	bl8000_role_note(!was_joining ? BL_ROLE_GC_LOST :
			 success ? BL_ROLE_GC_UP : BL_ROLE_GC_FAIL,
			 was_joining && !success && !local ? -ECONNREFUSED : 0);
	if (was_joining) {
		u16 status = success ? 0 : (u2StatusReason ? u2StatusReason :
					    WLAN_STATUS_UNSPECIFIED_FAILURE);

		cfg80211_connect_result(dev, peer,
			success ? prP2pConnInfo->aucIEBuf : NULL,
			success ? prP2pConnInfo->u4BufLength : 0,
			pucRxIEBuf, u2RxIELen, status, GFP_KERNEL);
	} else {
		cfg80211_disconnected(dev, u2StatusReason, pucRxIEBuf, u2RxIELen,
				      local, GFP_KERNEL);
	}
	if (prP2pConnInfo)
		prP2pConnInfo->eConnRequest = P2P_CONNECTION_TYPE_IDLE;
}				/* kalP2PGCIndicateConnectionStatus */

void
kalP2PGOStationUpdate(IN struct GLUE_INFO *prGlueInfo,
		IN uint8_t ucRoleIndex,
		IN struct STA_RECORD *prCliStaRec,
		IN u_int8_t fgIsNew)
{
	struct GL_P2P_INFO *prP2pGlueInfo = (struct GL_P2P_INFO *) NULL;

	do {
		if ((prGlueInfo == NULL) || (prCliStaRec == NULL)
			|| ucRoleIndex >= KAL_P2P_NUM)
			break;

		prP2pGlueInfo = prGlueInfo->prP2PInfo[ucRoleIndex];

		if ((prP2pGlueInfo == NULL) ||
		    (prP2pGlueInfo->aprRoleHandler == NULL)) {
			/* This case may occur when the usb is unplugged */
			break;
		}

		if (fgIsNew) {
			struct station_info rStationInfo;

			if (prCliStaRec->fgIsConnected ||
			    !bl_role_peer(prP2pGlueInfo->aprRoleHandler,
					  prCliStaRec->aucMacAddr, true))
				break;
			prCliStaRec->fgIsConnected = TRUE;

			kalMemZero(&rStationInfo, sizeof(rStationInfo));

			rStationInfo.generation = ++prP2pGlueInfo->i4Generation;

			rStationInfo.assoc_req_ies = prCliStaRec->pucAssocReqIe;
			rStationInfo.assoc_req_ies_len =
				prCliStaRec->u2AssocReqIeLen;

			cfg80211_new_sta(prP2pGlueInfo->aprRoleHandler,
				/* struct net_device * dev, */
				prCliStaRec->aucMacAddr,
				&rStationInfo, GFP_KERNEL);
		} else {
			++prP2pGlueInfo->i4Generation;

			/* FIXME: The exception occurs at wlanRemove, and
			 *    check GLUE_FLAG_HALT is the temporarily solution.
			 */
			if (test_bit(GLUE_FLAG_HALT_BIT, &prGlueInfo->ulFlag)
				== 0) {
				if (prCliStaRec->fgIsConnected == FALSE)
					break;
				prCliStaRec->fgIsConnected = FALSE;
				bl_role_peer(prP2pGlueInfo->aprRoleHandler,
					     prCliStaRec->aucMacAddr, false);
				cfg80211_del_sta(prP2pGlueInfo->aprRoleHandler,
					/* struct net_device * dev, */
					prCliStaRec->aucMacAddr, GFP_KERNEL);
			}
		}

	} while (FALSE);

	return;

}				/* kalP2PGOStationUpdate */

u_int8_t kalP2pFuncGetChannelType(IN enum ENUM_CHNL_EXT rChnlSco,
		OUT enum nl80211_channel_type *channel_type)
{
	u_int8_t fgIsValid = FALSE;

	do {
		if (channel_type) {

			switch (rChnlSco) {
			case CHNL_EXT_SCN:
				*channel_type = NL80211_CHAN_NO_HT;
				break;
			case CHNL_EXT_SCA:
				*channel_type = NL80211_CHAN_HT40MINUS;
				break;
			case CHNL_EXT_SCB:
				*channel_type = NL80211_CHAN_HT40PLUS;
				break;
			default:
				ASSERT(FALSE);
				*channel_type = NL80211_CHAN_NO_HT;
				break;
			}

		}

		fgIsValid = TRUE;
	} while (FALSE);

	return fgIsValid;
}				/* kalP2pFuncGetChannelType */

struct ieee80211_channel *kalP2pFuncGetChannelEntry(
		IN struct GL_P2P_INFO *prP2pInfo,
		IN struct RF_CHANNEL_INFO *prChannelInfo)
{
	struct ieee80211_channel *prTargetChannelEntry =
		(struct ieee80211_channel *)NULL;
	uint32_t u4TblSize = 0, u4Idx = 0;
	struct wiphy *wiphy = NULL;

	if ((prP2pInfo == NULL) || (prChannelInfo == NULL))
		return NULL;

	wiphy = prP2pInfo->prWdev->wiphy;

	do {

		switch (prChannelInfo->eBand) {
		case BAND_2G4:
			if (wiphy->bands[KAL_BAND_2GHZ] == NULL)
				DBGLOG(P2P, ERROR,
					"kalP2pFuncGetChannelEntry 2.4G NULL Bands!!\n");
			else {
				prTargetChannelEntry =
					wiphy->bands[KAL_BAND_2GHZ]->channels;
				u4TblSize =
					wiphy->bands[KAL_BAND_2GHZ]->n_channels;
			}
			break;
		case BAND_5G:
			if (wiphy->bands[KAL_BAND_5GHZ] == NULL)
				DBGLOG(P2P, ERROR,
					"kalP2pFuncGetChannelEntry 5G NULL Bands!!\n");
			else {
				prTargetChannelEntry =
					wiphy->bands[KAL_BAND_5GHZ]->channels;
				u4TblSize =
					wiphy->bands[KAL_BAND_5GHZ]->n_channels;
			}
			break;
		default:
			break;
		}

		if (prTargetChannelEntry == NULL)
			break;

		for (u4Idx = 0; u4Idx < u4TblSize
			; u4Idx++, prTargetChannelEntry++) {
			if (prTargetChannelEntry->hw_value
				== prChannelInfo->ucChannelNum)
				break;

		}

		if (u4Idx == u4TblSize) {
			prTargetChannelEntry = NULL;
			break;
		}

	} while (FALSE);

	return prTargetChannelEntry;
}				/* kalP2pFuncGetChannelEntry */

void kalP2pUnlinkBss(IN struct GLUE_INFO *prGlueInfo, IN uint8_t aucBSSID[])
{
	struct GL_P2P_INFO *prGlueP2pInfo = (struct GL_P2P_INFO *) NULL;

	ASSERT(prGlueInfo);
	ASSERT(aucBSSID);

	DBGLOG(P2P, INFO, "bssid: " MACSTR "\n", MAC2STR(aucBSSID));

	prGlueP2pInfo = prGlueInfo->prP2PInfo[0];

	if (prGlueP2pInfo == NULL)
		return;

	if (scanSearchBssDescByBssidAndSsid(prGlueInfo->prAdapter,
			aucBSSID, FALSE, NULL) != NULL)
		scanRemoveBssDescByBssid(prGlueInfo->prAdapter, aucBSSID);
}

void kalP2pIndicateQueuedMgmtFrame(IN struct GLUE_INFO *prGlueInfo,
		IN struct P2P_QUEUED_ACTION_FRAME *prFrame)
{
	struct GL_P2P_INFO *prGlueP2pInfo = (struct GL_P2P_INFO *) NULL;
	struct net_device *prNetdevice = (struct net_device *) NULL;

	if ((prGlueInfo == NULL) || (prFrame == NULL)) {
		ASSERT(FALSE);
		return;
	}

	DBGLOG(P2P, INFO, "Indicate queued p2p action frame.\n");

	if (prFrame->prHeader == NULL || prFrame->u2Length == 0) {
		DBGLOG(P2P, WARN, "Frame pointer is null or length is 0.\n");
		return;
	}

	if (!prGlueInfo->fgIsRegistered || prFrame->ucRoleIdx >= KAL_P2P_NUM ||
	    !prGlueInfo->prP2PInfo[prFrame->ucRoleIdx] ||
	    prFrame->u2Length < WLAN_MAC_MGMT_HEADER_LEN + 2)
		return;
	prGlueP2pInfo = prGlueInfo->prP2PInfo[prFrame->ucRoleIdx];

	if ((prGlueP2pInfo->aprRoleHandler != NULL) &&
		(prGlueP2pInfo->aprRoleHandler != prGlueP2pInfo->prDevHandler))
		prNetdevice = prGlueP2pInfo->aprRoleHandler;
	else
		prNetdevice = prGlueP2pInfo->prDevHandler;

	cfg80211_rx_mgmt(
		/* struct net_device * dev, */
		prNetdevice->ieee80211_ptr,
		prFrame->u4Freq,
		0,
		prFrame->prHeader,
		prFrame->u2Length,
		0);
}

u_int8_t kalP2pIsStoppingAp(IN struct ADAPTER *prAdapter,
	IN struct BSS_INFO *prBssInfo)
{
	struct net_device *prDevHandler = NULL;

	if (!prAdapter)
		return FALSE;

	prDevHandler = wlanGetNetDev(prAdapter->prGlueInfo,
		prBssInfo->ucBssIndex);

	if (prDevHandler && !netif_carrier_ok(prDevHandler))
		return TRUE;

	return FALSE;
}

void kalP2pNotifyStopApComplete(IN struct ADAPTER *prAdapter,
		IN uint8_t ucRoleIndex)
{
	struct GL_P2P_INFO *prP2PInfo;

	if (!prAdapter)
		return;

	prP2PInfo = prAdapter->prGlueInfo->prP2PInfo[ucRoleIndex];
	if (prP2PInfo && !completion_done(&prP2PInfo->rStopApComp))
		complete(&prP2PInfo->rStopApComp);
}
