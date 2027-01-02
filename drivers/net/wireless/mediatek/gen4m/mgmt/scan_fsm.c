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
 * Id: //Department/DaVinci/BRANCHES/MT6620_WIFI_DRIVER_V2_3/mgmt/scan_fsm.c#2
 */

/*! \file   "scan_fsm.c"
 *    \brief  This file defines the state transition function for SCAN FSM.
 *
 *    The SCAN FSM is part of SCAN MODULE and responsible for performing basic
 *    SCAN behavior as metioned in IEEE 802.11 2007 11.1.3.1 & 11.1.3.2.
 */

/*******************************************************************************
 *                         C O M P I L E R   F L A G S
 *******************************************************************************
 */

/*******************************************************************************
 *                    E X T E R N A L   R E F E R E N C E S
 *******************************************************************************
 */
/* BL8000 SOC5_0 station profile, adapted under GPLv2 from MediaTek
 * Gen4m, Motorola Mobility e98a79d085446a96344450da24282c2881fcef63.
 * Disabled interfaces are not registered by this built-in driver.
 */
#include "precomp.h"
#include "gl_cfg80211.h"

/*******************************************************************************
 *                              C O N S T A N T S
 *******************************************************************************
 */

/*******************************************************************************
 *                             D A T A   T Y P E S
 *******************************************************************************
 */

/*******************************************************************************
 *                            P U B L I C   D A T A
 *******************************************************************************
 */

/*******************************************************************************
 *                           P R I V A T E   D A T A
 *******************************************************************************
 */
static uint8_t *apucDebugScanState[SCAN_STATE_NUM] = {
	(uint8_t *) DISP_STRING("IDLE"),
	(uint8_t *) DISP_STRING("SCANNING"),
};

/*******************************************************************************
 *                                 M A C R O S
 *******************************************************************************
 */
#define SCN_GET_EBAND_BY_CH_NUM(_ucChNum) \
	((_ucChNum <= HW_CHNL_NUM_MAX_2G4) ? BAND_2G4 :	BAND_5G)

/*******************************************************************************
 *                   F U N C T I O N   D E C L A R A T I O N S
 *******************************************************************************
 */

/*******************************************************************************
 *                              F U N C T I O N S
 *******************************************************************************
 */
/*----------------------------------------------------------------------------*/
/*!
 * \brief
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
/* .text+11e500 / +11eb6c. Firmware expects a 0x4a4-byte V2 command.
 * Resolve every request against the current kernel and firmware policy.
 * Never fall back to a wider active scan after a list error.
 */
static bool bl_scan_channels(struct ADAPTER *ad, const struct SCAN_PARAM *req,
			     struct CMD_SCAN_REQ_V2 *cmd)
{
	struct RF_CHANNEL_INFO legal[MAX_SUPPORTED_CH_COUNT] = {};
	const struct RF_CHANNEL_INFO *wanted = req->arChnlInfoList;
	const unsigned int first = ARRAY_SIZE(cmd->arChannelList);
	const unsigned int all = first + ARRAY_SIZE(cmd->arChannelListExtend);
	enum ENUM_BAND band = BAND_NULL;
	bool no_dfs = ad->rWifiVar.rScanInfo.fgSkipDFS;
	bool only_dfs = false;
	u8 count = 0;
	unsigned int i, n = 0;

	switch (req->eScanChannel) {
	case SCAN_CHANNEL_SPECIFIED:
		count = req->ucChannelListNum;
		if (count > ARRAY_SIZE(req->arChnlInfoList))
			return false;
		break;
	case SCAN_CHANNEL_2G4:
		band = BAND_2G4;
		break;
	case SCAN_CHANNEL_5G:
	case SCAN_CHANNEL_5G_NO_DFS:
	case SCAN_CHANNEL_5G_DFS_ONLY:
		band = BAND_5G;
		no_dfs |= req->eScanChannel == SCAN_CHANNEL_5G_NO_DFS;
		only_dfs = req->eScanChannel == SCAN_CHANNEL_5G_DFS_ONLY;
		break;
	case SCAN_CHANNEL_FULL:
	case SCAN_CHANNEL_FULL_NO_DFS:
		no_dfs |= req->eScanChannel == SCAN_CHANNEL_FULL_NO_DFS;
		break;
	default:
		return false;
	}
	if (req->eScanChannel != SCAN_CHANNEL_SPECIFIED) {
		rlmDomainGetChnlList(ad, band, no_dfs, ARRAY_SIZE(legal), &count, legal);
		wanted = legal;
	}
	for (i = 0; i < count; ++i) {
		struct CHANNEL_INFO *slot;
		enum ENUM_BAND id = wanted[i].eBand;
		u8 number = wanted[i].ucChannelNum;
		bool dfs;

		if (!rlmDomainIsLegalChannel(ad, id, number))
			continue;
		dfs = rlmDomainIsLegalDfsChannel(ad, id, number);
		if ((no_dfs && dfs) || (only_dfs && !dfs))
			continue;
		if (n >= all)
			return false;
		if (bl8000_scan_passive(id, number))
			cmd->ucScanType = SCAN_TYPE_PASSIVE_SCAN;
		slot = n < first ? &cmd->arChannelList[n] :
				  &cmd->arChannelListExtend[n - first];
		slot->ucBand = id;
		slot->ucChannelNum = number;
		++n;
	}
	if (!n)
		return false;
	cmd->ucChannelType = SCAN_CHANNEL_SPECIFIED;
	cmd->ucChannelListNum = min(n, first);
	cmd->ucChannelListExtNum = n - cmd->ucChannelListNum;
	return true;
}

static bool bl_scan_send(struct ADAPTER *ad)
{
	struct SCAN_INFO *info = &ad->rWifiVar.rScanInfo;
	struct SCAN_PARAM *req = &info->rScanParam;
	struct CMD_SCAN_REQ_V2 *cmd;
	unsigned int i, first;
	u32 status;
	bool ok = false;

	BUILD_BUG_ON(sizeof(struct CMD_SCAN_REQ_V2) != 0x4a4);
	BUILD_BUG_ON(CMD_ID_SCAN_REQ_V2 != 3);
	if (req->ucSSIDNum > ARRAY_SIZE(req->aucSpecifiedSSID) ||
	    req->ucSSIDNum > ARRAY_SIZE(cmd->arSSID) + ARRAY_SIZE(cmd->arSSIDExtend) ||
	    req->u2IELen > sizeof(req->aucIE) || req->u2IELen > sizeof(cmd->aucIE))
		return false;
	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return false;
	cmd->ucSeqNum = req->ucSeqNum;
	cmd->ucBssIndex = req->ucBssIndex;
	cmd->ucScanType = req->eScanType;
	cmd->ucSSIDType = req->ucSSIDType;
	cmd->auVersion[0] = 1;
	cmd->ucScnFuncMask = req->ucScnFuncMask;
	if (req->ucScnFuncMask & ENUM_SCN_USE_PADDING_AS_BSSID)
		memcpy(cmd->aucExtBSSID, req->aucBSSID, sizeof(cmd->aucExtBSSID));
	else
		COPY_MAC_ADDR(cmd->aucBSSID, req->aucBSSID[0]);
	memcpy(cmd->ucBssidMatchCh, req->ucBssidMatchCh, sizeof(cmd->ucBssidMatchCh));
	memcpy(cmd->ucBssidMatchSsidInd, req->ucBssidMatchSsidInd,
	       sizeof(cmd->ucBssidMatchSsidInd));
	if (kalIsValidMacAddr(req->aucRandomMac)) {
		cmd->ucScnFuncMask |= ENUM_SCN_RANDOM_MAC_EN | ENUM_SCN_RANDOM_SN_EN;
		COPY_MAC_ADDR(cmd->aucRandomMac, req->aucRandomMac);
	}
	if (ad->rWifiVar.eDbdcMode == ENUM_DBDC_MODE_DISABLED)
		cmd->ucScnFuncMask |= ENUM_SCN_DBDC_SCAN_DIS;
	first = ARRAY_SIZE(cmd->arSSID);
	for (i = 0; i < req->ucSSIDNum; ++i) {
		struct PARAM_SSID *ssid = i < first ? &cmd->arSSID[i] :
					&cmd->arSSIDExtend[i - first];

		if (req->ucSpecifiedSSIDLen[i] > sizeof(ssid->aucSsid))
			goto out;
		ssid->u4SsidLen = req->ucSpecifiedSSIDLen[i];
		memcpy(ssid->aucSsid, req->aucSpecifiedSSID[i], ssid->u4SsidLen);
	}
	cmd->ucSSIDNum = min_t(unsigned int, req->ucSSIDNum, first);
	cmd->ucSSIDExtNum = req->ucSSIDNum - cmd->ucSSIDNum;
	if (!bl_scan_channels(ad, req, cmd))
		goto out;
	cmd->u2ChannelDwellTime = req->u2ChannelDwellTime;
	cmd->u2ChannelMinDwellTime = req->u2ChannelMinDwellTime;
	if (req->u2ProbeDelayTime <= req->u2ChannelMinDwellTime)
		cmd->u2ProbeDelayTime = req->u2ProbeDelayTime;
	cmd->u2TimeoutValue = req->u2TimeoutValue;
	cmd->u2IELen = req->u2IELen;
	memcpy(cmd->aucIE, req->aucIE, cmd->u2IELen);
	status = wlanSendSetQueryCmd(ad, CMD_ID_SCAN_REQ_V2, TRUE, FALSE, FALSE,
				     NULL, NULL, sizeof(*cmd), (u8 *)cmd, NULL, 0);
	if (status == WLAN_STATUS_PENDING || status == WLAN_STATUS_SUCCESS) {
		GET_CURRENT_SYSTIME(&info->rLastScanStartTime);
		ok = true;
	}
out:
	kfree(cmd);
	return ok;
}

void scnFsmSteps(IN struct ADAPTER *prAdapter,
	IN enum ENUM_SCAN_STATE eNextState)
{
	struct SCAN_INFO *prScanInfo;
	struct SCAN_PARAM *prScanParam;
	struct MSG_HDR *prMsgHdr;

	u_int8_t fgIsTransition = (u_int8_t) FALSE;

	prScanInfo = &(prAdapter->rWifiVar.rScanInfo);
	prScanParam = &prScanInfo->rScanParam;

	do {
		/* Coverity */
		if (prScanInfo->eCurrentState >= 0 && eNextState >= 0) {
			log_dbg(SCN, STATE, "[SCAN]TRANSITION: [%s] -> [%s]\n",
				apucDebugScanState[prScanInfo->eCurrentState],
				apucDebugScanState[eNextState]);
		}
		/* NOTE(Kevin): This is the only place to change the
		 * eCurrentState(except initial)
		 */
		prScanInfo->eCurrentState = eNextState;

		fgIsTransition = (u_int8_t) FALSE;

		switch (prScanInfo->eCurrentState) {
		case SCAN_STATE_IDLE:
			prScanParam->fg6gOobRnrParseEn = FALSE;
			/* check for pending scanning requests */
			if (!LINK_IS_EMPTY(&(prScanInfo->rPendingMsgList))) {
				/* load next message from pending list as
				 * scan parameters
				 */
				LINK_REMOVE_HEAD(&(prScanInfo->rPendingMsgList),
					prMsgHdr, struct MSG_HDR *);

#define __MSG_ID__ prMsgHdr->eMsgId
				if (__MSG_ID__ == MID_AIS_SCN_SCAN_REQ
					|| __MSG_ID__ == MID_RLM_SCN_SCAN_REQ) {
					scnFsmHandleScanMsg(prAdapter,
						(struct MSG_SCN_SCAN_REQ *)
						 prMsgHdr);

					eNextState = SCAN_STATE_SCANNING;
					fgIsTransition = TRUE;
				} else if (__MSG_ID__ == MID_AIS_SCN_SCAN_REQ_V2
					|| __MSG_ID__ == MID_P2P_SCN_SCAN_REQ_V2
					|| __MSG_ID__ == MID_RLM_SCN_SCAN_REQ_V2
					) {
					scnFsmHandleScanMsgV2(prAdapter,
						(struct MSG_SCN_SCAN_REQ_V2 *)
						 prMsgHdr);

					eNextState = SCAN_STATE_SCANNING;
					fgIsTransition = TRUE;
				} else {
					/* should not happen */
					ASSERT(0);
				}
#undef __MSG_ID__

				/* switch to next state */
				cnmMemFree(prAdapter, prMsgHdr);
			}
			break;

		case SCAN_STATE_SCANNING:
			prScanInfo->fgIsScanTimeout = FALSE;
			/* Support AP Selection */
			prScanInfo->u4ScanUpdateIdx++;
			if (!bl_scan_send(prAdapter)) {
				scnFsmGenerateScanDoneMsg(prAdapter, prScanParam->eMsgId,
						prScanParam->ucSeqNum, prScanParam->ucBssIndex,
						SCAN_STATUS_FAIL);
				eNextState = SCAN_STATE_IDLE;
				fgIsTransition = TRUE;
			}
			break;

		default:
			ASSERT(0);
			break;

		}
	} while (fgIsTransition);
}

/*----------------------------------------------------------------------------*/
/*!
 * \brief
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
void scnFsmMsgStart(IN struct ADAPTER *prAdapter, IN struct MSG_HDR *prMsgHdr)
{
	struct SCAN_INFO *prScanInfo;
	struct SCAN_PARAM *prScanParam;

	ASSERT(prMsgHdr);

	prScanInfo = &(prAdapter->rWifiVar.rScanInfo);
	prScanParam = &prScanInfo->rScanParam;

	if (prScanInfo->eCurrentState == SCAN_STATE_IDLE) {
		if (prMsgHdr->eMsgId == MID_AIS_SCN_SCAN_REQ
			|| prMsgHdr->eMsgId == MID_RLM_SCN_SCAN_REQ) {
			scnFsmHandleScanMsg(prAdapter,
				(struct MSG_SCN_SCAN_REQ *) prMsgHdr);
		} else if (prMsgHdr->eMsgId == MID_AIS_SCN_SCAN_REQ_V2
			|| prMsgHdr->eMsgId == MID_P2P_SCN_SCAN_REQ_V2
			|| prMsgHdr->eMsgId == MID_RLM_SCN_SCAN_REQ_V2) {
			scnFsmHandleScanMsgV2(prAdapter,
				(struct MSG_SCN_SCAN_REQ_V2 *) prMsgHdr);
		} else {
			/* should not deliver to this function */
			ASSERT(0);
		}

		cnmMemFree(prAdapter, prMsgHdr);
		scnFsmSteps(prAdapter, SCAN_STATE_SCANNING);
	} else {
		LINK_INSERT_TAIL(&prScanInfo->rPendingMsgList,
			&prMsgHdr->rLinkEntry);
	}
}

/*----------------------------------------------------------------------------*/
/*!
 * \brief
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
static bool bl_scan_origin(enum ENUM_MSG_ID cancel, enum ENUM_MSG_ID request)
{
	if (cancel == MID_AIS_SCN_SCAN_CANCEL)
		return request == MID_AIS_SCN_SCAN_REQ ||
		       request == MID_AIS_SCN_SCAN_REQ_V2;
	if (cancel == MID_P2P_SCN_SCAN_CANCEL)
		return request == MID_P2P_SCN_SCAN_REQ_V2;
	if (cancel == MID_RLM_SCN_SCAN_CANCEL)
		return request == MID_RLM_SCN_SCAN_REQ ||
		       request == MID_RLM_SCN_SCAN_REQ_V2;
	return false;
}

void scnFsmMsgAbort(IN struct ADAPTER *prAdapter, IN struct MSG_HDR *prMsgHdr)
{
	struct MSG_SCN_SCAN_CANCEL *prScanCancel;
	struct SCAN_INFO *prScanInfo;
	struct SCAN_PARAM *prScanParam;
	struct CMD_SCAN_CANCEL rCmdScanCancel;

	ASSERT(prMsgHdr);

	prScanCancel = (struct MSG_SCN_SCAN_CANCEL *) prMsgHdr;
	prScanInfo = &(prAdapter->rWifiVar.rScanInfo);
	prScanParam = &prScanInfo->rScanParam;

	if (prScanInfo->eCurrentState != SCAN_STATE_IDLE) {
		if (bl_scan_origin(prMsgHdr->eMsgId, prScanParam->eMsgId) &&
		    prScanCancel->ucSeqNum == prScanParam->ucSeqNum &&
			prScanCancel->ucBssIndex == prScanParam->ucBssIndex) {
			enum ENUM_SCAN_STATUS eStatus = SCAN_STATUS_DONE;
			uint32_t result;

			/* send cancel message to firmware domain */
			memset(&rCmdScanCancel, 0, sizeof(rCmdScanCancel));
			rCmdScanCancel.ucSeqNum = prScanParam->ucSeqNum;
			rCmdScanCancel.ucIsExtChannel
				= (uint8_t) prScanCancel->fgIsChannelExt;

			result = wlanSendSetQueryCmd(prAdapter,
				CMD_ID_SCAN_CANCEL,
				TRUE,
				FALSE,
				FALSE,
				NULL,
				NULL,
				sizeof(struct CMD_SCAN_CANCEL),
				(uint8_t *) &rCmdScanCancel,
				NULL,
				0);

			/* Full2Partial: ignore this statistics */
			if (prScanInfo->fgIsScanForFull2Partial) {
				prScanInfo->fgIsScanForFull2Partial = FALSE;
				prScanInfo->u4LastFullScanTime = 0;
				log_dbg(SCN, INFO,
					"Full2Partial: scan canceled(%u)\n",
					prScanParam->ucSeqNum);
			}

			/* generate scan-done event for caller */
			if (prScanInfo->fgIsScanTimeout ||
			    (result != WLAN_STATUS_PENDING && result != WLAN_STATUS_SUCCESS))
				eStatus = SCAN_STATUS_FAIL;
			else if (prScanCancel->fgIsOidRequest)
				eStatus = SCAN_STATUS_CANCELLED;
			else
				eStatus = SCAN_STATUS_DONE;
			scnFsmGenerateScanDoneMsg(prAdapter,
				prScanParam->eMsgId,
				prScanParam->ucSeqNum,
				prScanParam->ucBssIndex,
				eStatus);

			/* switch to next pending scan */
			scnFsmSteps(prAdapter, SCAN_STATE_IDLE);
		} else {
			scnFsmRemovePendingMsg(prAdapter,
				prScanCancel->ucSeqNum,
				prScanCancel->ucBssIndex, prMsgHdr->eMsgId);
		}
	}

	cnmMemFree(prAdapter, prMsgHdr);
}

/*----------------------------------------------------------------------------*/
/*!
 * \brief            Scan Message Parsing (Legacy)
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
void scnFsmHandleScanMsg(IN struct ADAPTER *prAdapter,
	IN struct MSG_SCN_SCAN_REQ *prScanReqMsg)
{
	struct SCAN_INFO *prScanInfo;
	struct SCAN_PARAM *prScanParam;
	uint32_t i;

	ASSERT(prAdapter);
	ASSERT(prScanReqMsg);

	prScanInfo = &(prAdapter->rWifiVar.rScanInfo);
	prScanParam = &prScanInfo->rScanParam;

	kalMemZero(prScanParam, sizeof(*prScanParam));
	prScanParam->eScanType = prScanReqMsg->eScanType;
	prScanParam->ucBssIndex = prScanReqMsg->ucBssIndex;
	prScanParam->ucSSIDType = prScanReqMsg->ucSSIDType;
	if (prScanParam->ucSSIDType
		& SCAN_REQ_SSID_SPECIFIED) {
		prScanParam->ucSSIDNum = 1;

		COPY_SSID(prScanParam->aucSpecifiedSSID[0],
			prScanParam->ucSpecifiedSSIDLen[0],
			prScanReqMsg->aucSSID, prScanReqMsg->ucSSIDLength);

		/* reset SSID length to zero for rest array entries */
		for (i = 1; i < SCN_SSID_MAX_NUM; i++)
			prScanParam->ucSpecifiedSSIDLen[i] = 0;
	} else {
		prScanParam->ucSSIDNum = 0;

		for (i = 0; i < SCN_SSID_MAX_NUM; i++)
			prScanParam->ucSpecifiedSSIDLen[i] = 0;
	}

	prScanParam->u2ProbeDelayTime = 0;
	prScanParam->eScanChannel = prScanReqMsg->eScanChannel;
	if (prScanParam->eScanChannel == SCAN_CHANNEL_SPECIFIED) {
		if (prScanReqMsg->ucChannelListNum
			<= MAXIMUM_OPERATION_CHANNEL_LIST) {
			prScanParam->ucChannelListNum
				= prScanReqMsg->ucChannelListNum;
		} else {
			prScanParam->ucChannelListNum
				= MAXIMUM_OPERATION_CHANNEL_LIST;
		}

		kalMemCopy(prScanParam->arChnlInfoList,
			prScanReqMsg->arChnlInfoList,
			sizeof(struct RF_CHANNEL_INFO)
				* prScanParam->ucChannelListNum);
	}

	if (prScanReqMsg->u2IELen <= MAX_IE_LENGTH)
		prScanParam->u2IELen = prScanReqMsg->u2IELen;
	else
		prScanParam->u2IELen = MAX_IE_LENGTH;

	if (prScanParam->u2IELen) {
		kalMemCopy(prScanParam->aucIE,
			prScanReqMsg->aucIE, prScanParam->u2IELen);
	}

	prScanParam->u2ChannelDwellTime = prScanReqMsg->u2ChannelDwellTime;
	prScanParam->u2TimeoutValue = prScanReqMsg->u2TimeoutValue;
	prScanParam->ucSeqNum = prScanReqMsg->ucSeqNum;
	prScanParam->eMsgId = prScanReqMsg->rMsgHdr.eMsgId;
	prScanParam->fgIsScanV2 = FALSE;
}

/*----------------------------------------------------------------------------*/
/*!
 * \brief            Scan Message Parsing - V2 with multiple SSID support
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
void scnFsmHandleScanMsgV2(IN struct ADAPTER *prAdapter,
	IN struct MSG_SCN_SCAN_REQ_V2 *prScanReqMsg)
{
	struct SCAN_INFO *prScanInfo;
	struct SCAN_PARAM *prScanParam;
	uint32_t i;

	ASSERT(prAdapter);
	ASSERT(prScanReqMsg);
	ASSERT(prScanReqMsg->ucSSIDNum <= SCN_SSID_MAX_NUM);

	prScanInfo = &(prAdapter->rWifiVar.rScanInfo);
	prScanParam = &prScanInfo->rScanParam;

	kalMemZero(prScanParam, sizeof(*prScanParam));
	prScanParam->eScanType = prScanReqMsg->eScanType;
	prScanParam->ucBssIndex = prScanReqMsg->ucBssIndex;
	prScanParam->ucSSIDType = prScanReqMsg->ucSSIDType;
	prScanParam->ucSSIDNum = prScanReqMsg->ucSSIDNum;
	prScanParam->ucScnFuncMask |= prScanReqMsg->ucScnFuncMask;

	kalMemCopy(prScanParam->aucRandomMac, prScanReqMsg->aucRandomMac,
		MAC_ADDR_LEN);
	/* for 6G OOB scan */
	kalMemCopy(prScanParam->ucBssidMatchCh, prScanReqMsg->ucBssidMatchCh,
			CFG_SCAN_OOB_MAX_NUM);
	kalMemCopy(prScanParam->ucBssidMatchSsidInd,
		prScanReqMsg->ucBssidMatchSsidInd, CFG_SCAN_OOB_MAX_NUM);
	prScanParam->fg6gOobRnrParseEn = prScanReqMsg->fg6gOobRnrParseEn;

	if ((prScanParam->ucSSIDType & SCAN_REQ_SSID_SPECIFIED_ONLY) &&
		((prScanReqMsg->ucScnFuncMask &
		ENUM_SCN_USE_PADDING_AS_BSSID) == 0)) {
		prScanParam->ucSSIDNum = 1;
		kalMemZero(prScanParam->ucSpecifiedSSIDLen,
			   sizeof(prScanParam->ucSpecifiedSSIDLen));
		COPY_SSID(prScanParam->aucSpecifiedSSID[0],
			  prScanParam->ucSpecifiedSSIDLen[0],
			  &prScanReqMsg->prSsid[0].aucSsid[0],
			  prScanReqMsg->prSsid[0].u4SsidLen);
	} else {
		for (i = 0; i < prScanReqMsg->ucSSIDNum; i++) {
			COPY_SSID(prScanParam->aucSpecifiedSSID[i],
				  prScanParam->ucSpecifiedSSIDLen[i],
				  prScanReqMsg->prSsid[i].aucSsid,
				  (uint8_t) prScanReqMsg->prSsid[i].u4SsidLen);
		}
	}

	prScanParam->u2ProbeDelayTime = prScanReqMsg->u2ProbeDelay;
	prScanParam->eScanChannel = prScanReqMsg->eScanChannel;
	if (prScanParam->eScanChannel == SCAN_CHANNEL_SPECIFIED) {
		if (prScanReqMsg->ucChannelListNum
			<= MAXIMUM_OPERATION_CHANNEL_LIST) {
			prScanParam->ucChannelListNum
				= prScanReqMsg->ucChannelListNum;
		} else {
			prScanParam->ucChannelListNum
				= MAXIMUM_OPERATION_CHANNEL_LIST;
		}

		kalMemCopy(prScanParam->arChnlInfoList,
			prScanReqMsg->arChnlInfoList,
			sizeof(struct RF_CHANNEL_INFO)
				* prScanParam->ucChannelListNum);
	}

	if (prScanReqMsg->u2IELen <= MAX_IE_LENGTH)
		prScanParam->u2IELen = prScanReqMsg->u2IELen;
	else
		prScanParam->u2IELen = MAX_IE_LENGTH;

	if (prScanParam->u2IELen) {
		kalMemCopy(prScanParam->aucIE,
			prScanReqMsg->aucIE, prScanParam->u2IELen);
	}

	prScanParam->u2ChannelDwellTime = prScanReqMsg->u2ChannelDwellTime;
	prScanParam->u2ChannelMinDwellTime =
		prScanReqMsg->u2ChannelMinDwellTime;
	prScanParam->u2TimeoutValue = prScanReqMsg->u2TimeoutValue;
	prScanParam->ucSeqNum = prScanReqMsg->ucSeqNum;
	prScanParam->eMsgId = prScanReqMsg->rMsgHdr.eMsgId;
	prScanParam->fgIsScanV2 = TRUE;

	kalMemCopy(&prScanParam->aucBSSID[0][0],
		&prScanReqMsg->aucExtBssid[0][0],
		CFG_SCAN_OOB_MAX_NUM * MAC_ADDR_LEN);
}

/*----------------------------------------------------------------------------*/
/*!
 * \brief            Remove pending scan request
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
void scnFsmRemovePendingMsg(IN struct ADAPTER *prAdapter, IN uint8_t ucSeqNum,
	IN uint8_t ucBssIndex, enum ENUM_MSG_ID cancel)
{
	struct SCAN_INFO *prScanInfo;
	struct MSG_HDR *prPendingMsgHdr = NULL;
	struct MSG_HDR *prPendingMsgHdrNext = NULL;
	struct MSG_HDR *prRemoveMsgHdr = NULL;
	struct LINK_ENTRY *prRemoveLinkEntry = NULL;
	u_int8_t fgIsRemovingScan = FALSE;

	ASSERT(prAdapter);

	prScanInfo = &(prAdapter->rWifiVar.rScanInfo);

	/* traverse through rPendingMsgList for removal */
	LINK_FOR_EACH_ENTRY_SAFE(prPendingMsgHdr,
		prPendingMsgHdrNext, &(prScanInfo->rPendingMsgList),
		rLinkEntry, struct MSG_HDR) {

		if (!bl_scan_origin(cancel, prPendingMsgHdr->eMsgId))
			continue;
#define __MSG_ID__ prPendingMsgHdr->eMsgId
		if (__MSG_ID__ == MID_AIS_SCN_SCAN_REQ
		    || __MSG_ID__ == MID_RLM_SCN_SCAN_REQ) {
			struct MSG_SCN_SCAN_REQ *prScanReqMsg
				= (struct MSG_SCN_SCAN_REQ *)
					prPendingMsgHdr;

			if (ucSeqNum == prScanReqMsg->ucSeqNum
				&& ucBssIndex == prScanReqMsg->ucBssIndex) {
				prRemoveLinkEntry
					= &(prScanReqMsg->rMsgHdr.rLinkEntry);
				prRemoveMsgHdr = prPendingMsgHdr;
				fgIsRemovingScan = TRUE;
			}
		} else if (__MSG_ID__ == MID_AIS_SCN_SCAN_REQ_V2
			   || __MSG_ID__ == MID_P2P_SCN_SCAN_REQ_V2
			   || __MSG_ID__ == MID_RLM_SCN_SCAN_REQ_V2) {
			struct MSG_SCN_SCAN_REQ_V2 *prScanReqMsgV2
				= (struct MSG_SCN_SCAN_REQ_V2 *)
					prPendingMsgHdr;

			if (ucSeqNum == prScanReqMsgV2->ucSeqNum
				&& ucBssIndex == prScanReqMsgV2->ucBssIndex) {
				prRemoveLinkEntry
					= &(prScanReqMsgV2->rMsgHdr.rLinkEntry);
				prRemoveMsgHdr = prPendingMsgHdr;
				fgIsRemovingScan = TRUE;
			}
		}
#undef __MSG_ID__

		if (prRemoveLinkEntry) {
			if (fgIsRemovingScan == TRUE) {
				/* generate scan-done event for caller */
				scnFsmGenerateScanDoneMsg(prAdapter,
					prPendingMsgHdr->eMsgId, ucSeqNum,
					ucBssIndex, SCAN_STATUS_CANCELLED);
			}

			/* remove from pending list */
			LINK_REMOVE_KNOWN_ENTRY(&(prScanInfo->rPendingMsgList),
				prRemoveLinkEntry);
			cnmMemFree(prAdapter, prRemoveMsgHdr);

			break;
		}
	}
}

/*----------------------------------------------------------------------------*/
/*!
 * \brief
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
void scnEventScanDone(IN struct ADAPTER *prAdapter,
	IN struct EVENT_SCAN_DONE *prScanDone, u_int8_t fgIsNewVersion)
{
	struct SCAN_INFO *prScanInfo;
	struct SCAN_PARAM *prScanParam;

	prScanInfo = &(prAdapter->rWifiVar.rScanInfo);
	prScanParam = &prScanInfo->rScanParam;

	if (prScanInfo->eCurrentState != SCAN_STATE_SCANNING ||
	    prScanDone->ucSeqNum != prScanParam->ucSeqNum)
		return;
	prScanInfo->fgIsSparseChannelValid = FALSE;
	prScanInfo->ucSparseChannelArrayValidNum = 0;
	if (prScanDone->ucSparseChannelValid &&
	    rlmDomainIsLegalChannel(prAdapter, prScanDone->rSparseChannel.ucBand,
				    prScanDone->rSparseChannel.ucChannelNum)) {
		prScanInfo->rSparseChannel.eBand = prScanDone->rSparseChannel.ucBand;
		prScanInfo->rSparseChannel.ucChannelNum = prScanDone->rSparseChannel.ucChannelNum;
		prScanInfo->fgIsSparseChannelValid = TRUE;
	}

	/* Full2Partial */
	if (prScanInfo->fgIsScanForFull2Partial &&
		prScanInfo->ucFull2PartialSeq == prScanDone->ucSeqNum) {
		prScanInfo->fgIsScanForFull2Partial = FALSE;
	}

	if (prScanInfo->eCurrentState == SCAN_STATE_SCANNING
		&& prScanDone->ucSeqNum == prScanParam->ucSeqNum) {
		struct NEIGHBOR_AP_INFO *prNeighborAPInfo;
		enum ENUM_MSG_ID msg;

		if (!LINK_IS_EMPTY(&prScanInfo->rNeighborAPInfoList)) {
			LINK_REMOVE_HEAD(&prScanInfo->rNeighborAPInfoList,
				prNeighborAPInfo, struct NEIGHBOR_AP_INFO *);

			/* copy before write */
			msg = prScanParam->eMsgId;

			kalMemCopy(prScanParam,	&prNeighborAPInfo->rScanParam,
				sizeof(prScanInfo->rScanParam));

			/* restore for later scan done event */
			prScanParam->ucSeqNum = prScanDone->ucSeqNum;
			prScanParam->eMsgId = msg;

			cnmMemFree(prAdapter, prNeighborAPInfo);

			/* go for next scan */
			scnFsmSteps(prAdapter, SCAN_STATE_SCANNING);
			return;
		}

		scanRemoveBssDescsByPolicy(prAdapter,
		       SCN_RM_POLICY_EXCLUDE_CONNECTED | SCN_RM_POLICY_TIMEOUT);

		/* generate scan-done event for caller */
		scnFsmGenerateScanDoneMsg(prAdapter,
			prScanParam->eMsgId, prScanParam->ucSeqNum,
			prScanParam->ucBssIndex,
			fgIsNewVersion && prScanDone->ucCurrentState != FW_SCAN_STATE_SCAN_DONE ?
			SCAN_STATUS_FAIL : SCAN_STATUS_DONE);

		/* switch to next pending scan */
		scnFsmSteps(prAdapter, SCAN_STATE_IDLE);
	} else {
		log_dbg(SCN, INFO, "Unexpected SCAN-DONE event: SeqNum = %d, Current State = %d\n",
			prScanDone->ucSeqNum,
			prScanInfo->eCurrentState);
	}
	/* SCAN NO AP RECOVERY is only for AIS and not OOB scan,
	 * FW report scan done, reset ScnTimeoutTimes and reset count to 0
	 */
	prScanInfo->ucScnTimeoutTimes = 0;
	prScanInfo->ucScnTimeoutSubsysResetCnt = 0;

}	/* end of scnEventScanDone */

/*----------------------------------------------------------------------------*/
/*!
 * \brief
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
void
scnFsmGenerateScanDoneMsg(IN struct ADAPTER *prAdapter,
	IN enum ENUM_MSG_ID eMsgId, IN uint8_t ucSeqNum, IN uint8_t ucBssIndex,
	IN enum ENUM_SCAN_STATUS eScanStatus)
{
	struct GLUE_INFO *glue = prAdapter->prGlueInfo;
	struct MSG_SCN_SCAN_DONE *prScanDoneMsg = NULL;
	struct MSG_SCN_SCAN_CANCEL *cancel = NULL;
	GLUE_SPIN_LOCK_DECLARATION();

	if (eMsgId == MID_AIS_SCN_SCAN_REQ_V2) {
		GLUE_ACQUIRE_SPIN_LOCK(glue, SPIN_LOCK_NET_DEV);
		if (glue->bl_scan_done &&
		    glue->bl_scan_done->ucBssIndex == ucBssIndex &&
		    glue->bl_scan_done->ucSeqNum == ucSeqNum) {
			prScanDoneMsg = glue->bl_scan_done;
			glue->bl_scan_done = NULL;
			cancel = glue->bl_scan_cancel;
			glue->bl_scan_cancel = NULL;
		}
		GLUE_RELEASE_SPIN_LOCK(glue, SPIN_LOCK_NET_DEV);
		if (cancel)
			cnmMemFree(prAdapter, cancel);
	}
	if (!prScanDoneMsg)
		prScanDoneMsg = cnmMemAlloc(prAdapter, RAM_TYPE_MSG,
					    sizeof(*prScanDoneMsg));
	/* An unrelated internal notification never consumes the STA
	 * request, even if its own allocation failed.
	 */
	if (!prScanDoneMsg) {
		if (eMsgId == MID_P2P_SCN_SCAN_REQ_V2 &&
		    ucBssIndex == prAdapter->ucP2PDevBssIdx &&
		    prAdapter->rWifiVar.prP2pDevFsmInfo &&
		    prAdapter->rWifiVar.prP2pDevFsmInfo->rScanReqInfo.ucSeqNumOfScnMsg ==
		    ucSeqNum)
			kalP2PIndicateScanDone(glue, 0xff, true);
		return;
	}

	switch (eMsgId) {
	case MID_AIS_SCN_SCAN_REQ:
	case MID_AIS_SCN_SCAN_REQ_V2:
		prScanDoneMsg->rMsgHdr.eMsgId = MID_SCN_AIS_SCAN_DONE;
		break;
	case MID_P2P_SCN_SCAN_REQ_V2:
		prScanDoneMsg->rMsgHdr.eMsgId = MID_SCN_P2P_SCAN_DONE;
		break;
	case MID_RLM_SCN_SCAN_REQ:
	case MID_RLM_SCN_SCAN_REQ_V2:
		prScanDoneMsg->rMsgHdr.eMsgId = MID_SCN_RLM_SCAN_DONE;
		break;
	default:
		log_dbg(SCN, ERROR, "Unexpected Network Type: %d\n");
		cnmMemFree(prAdapter, prScanDoneMsg);
		return;
	}

	prScanDoneMsg->ucSeqNum = ucSeqNum;
	prScanDoneMsg->ucBssIndex = ucBssIndex;
	prScanDoneMsg->eScanStatus = eScanStatus;

	mboxSendMsg(prAdapter, MBOX_ID_0,
		(struct MSG_HDR *) prScanDoneMsg, MSG_SEND_METHOD_BUF);

}	/* end of scnFsmGenerateScanDoneMsg() */

/*----------------------------------------------------------------------------*/
/*!
 * \brief        Query for most sparse channel
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
u_int8_t scnQuerySparseChannel(IN struct ADAPTER *prAdapter,
	enum ENUM_BAND *prSparseBand, uint8_t *pucSparseChannel)
{
	struct SCAN_INFO *prScanInfo;

	ASSERT(prAdapter);

	prScanInfo = &(prAdapter->rWifiVar.rScanInfo);

	if (prScanInfo->fgIsSparseChannelValid == TRUE) {
		if (prSparseBand)
			*prSparseBand = prScanInfo->rSparseChannel.eBand;

		if (pucSparseChannel) {
			*pucSparseChannel
				= prScanInfo->rSparseChannel.ucChannelNum;
		}

		return TRUE;
	} else {
		return FALSE;
	}
}

/*----------------------------------------------------------------------------*/
/*!
 * \brief        Event handler for schedule scan done event
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------*/
/*!
 * \brief        Function to check spilit scan enable or not
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------*/
/*!
 * \brief                 Check scan result Mdrdy is all zero or not
 * \param aucChannelMDRDYCnt       Channel Mdrdy result
 * \param ucChNum	  Scan channel count
 *
 * \return                void
 */
/*----------------------------------------------------------------------------*/
void
scnDoScanTimeoutRecoveryCheck(IN struct ADAPTER *prAdapter,
			IN uint8_t ucBssIndex)
{
	struct BSS_INFO *prAisBssInfo;
	struct SCAN_INFO *prScanInfo;
	struct WIFI_VAR *prWifiVar = &prAdapter->rWifiVar;

	prAisBssInfo = aisGetAisBssInfo(prAdapter, ucBssIndex);
	prScanInfo = &(prAdapter->rWifiVar.rScanInfo);

	if (!prAisBssInfo || !prWifiVar->ucScanNoApRecoverTh)
		return;
	prScanInfo->ucScnTimeoutTimes++;

	log_dbg(SCN, WARN, "ScanRecover:Conn(%d), ScnTimeoutCount(%d), Reset(%d)",
		prAisBssInfo->eConnectionState,
		prScanInfo->ucScnTimeoutTimes,
		prScanInfo->ucScnTimeoutSubsysResetCnt);

	/* If scanDoneTimeout count > 3 and no connection, do subsys reset */
	if (prScanInfo->ucScnTimeoutTimes >= prWifiVar->ucScanNoApRecoverTh) {
		if (prScanInfo->ucScnTimeoutSubsysResetCnt < 1 &&
		   prAisBssInfo->eConnectionState == MEDIA_STATE_DISCONNECTED) {
			prScanInfo->ucScnTimeoutSubsysResetCnt++;
			glSetRstReason(RST_SCAN_RECOVERY);
			GL_RESET_TRIGGER(prAdapter,
				RST_FLAG_CHIP_RESET);
		}
	}
}

enum ENUM_SCN_DONE_REASON {
	SCN_DONE_OK = 0,
	SCN_DONE_TIMEOUT,
	SCN_DONE_DRIVER_ABORT,
	SCN_DONE_NUM
};
