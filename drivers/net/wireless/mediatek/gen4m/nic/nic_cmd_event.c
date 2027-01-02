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
 * Id: //Department/DaVinci/BRANCHES/
 *     MT6620_WIFI_DRIVER_V2_3/nic/nic_cmd_event.c#3
 */

/*! \file   nic_cmd_event.c
 *    \brief  Callback functions for Command packets.
 *
 *	Various Event packet handlers which will be setup in the callback
 *  function of a command packet.
 */

/*******************************************************************************
 *                         C O M P I L E R   F L A G S
 *******************************************************************************
 */

/*******************************************************************************
 *                    E X T E R N A L   R E F E R E N C E S
 *******************************************************************************
 */
/* BL8000 kernel 4.19.191, SOC5_0 AXI station profile.
 * MediaTek Gen4m, Motorola Mobility e98a79d085446a96344450da24282c2881fcef63.
 * Adapted under GPLv2. Factory symbol matches are in the NIC review table.
 */
#include "precomp.h"
#include "bl8000_wlan.h"
#include <asm/unaligned.h>

/*******************************************************************************
 *                              C O N S T A N T S
 *******************************************************************************
 */
const struct NIC_CAPABILITY_V2_REF_TABLE
	gNicCapabilityV2InfoTable[] = {
	{TAG_CAP_COEX_FEATURE, nicCmdEventQueryNicCoexFeature},
	{TAG_CAP_SINGLE_SKU, rlmDomainExtractSingleSkuInfoFromFirmware},
	{TAG_CAP_CSUM_OFFLOAD, nicCmdEventQueryNicCsumOffload},
	{TAG_CAP_HW_VERSION, nicCfgChipCapHwVersion},
	{TAG_CAP_SW_VERSION, nicCfgChipCapSwVersion},
	{TAG_CAP_MAC_ADDR, nicCfgChipCapMacAddr},
	{TAG_CAP_PHY_CAP, nicCfgChipCapPhyCap},
	{TAG_CAP_MAC_CAP, nicCfgChipCapMacCap},
	{TAG_CAP_HW_ADIE_VERSION, nicCfgChipAdieHwVersion},
	{TAG_CAP_PSE_RX_QUOTA, nicCfgChipPseRxQuota},

	{TAG_CAP_CASAN_LOAD_TYPE, nicCmdEventCasanLoadType},
};

/*******************************************************************************
 *                             D A T A   T Y P E S
 *******************************************************************************
 */

/*******************************************************************************
 *                            P U B L I C   D A T A
 *******************************************************************************
 */

uint8_t fgEfuseCtrlAxOn = 1; /* run time control if support AX by efuse */

/*******************************************************************************
 *                            F U N C T I O N   D A T A
 *******************************************************************************
 */

void nicCmdEventSetCommon(IN struct ADAPTER *prAdapter,
	IN struct CMD_INFO *prCmdInfo, IN uint8_t *pucEventBuf)
{
	ASSERT(prAdapter);
	ASSERT(prCmdInfo);

	if (prCmdInfo->fgIsOid) {
		/* Update Set Information Length */
		kalOidComplete(prAdapter->prGlueInfo, prCmdInfo,
	    prCmdInfo->u4InformationBufferLength, WLAN_STATUS_SUCCESS);
	}
}

void nicCmdEventSetIpAddress(IN struct ADAPTER *prAdapter,
	IN struct CMD_INFO *prCmdInfo, IN uint8_t *pucEventBuf)
{
	uint32_t u4Count;

	ASSERT(prAdapter);
	ASSERT(prCmdInfo);

	u4Count = (prCmdInfo->u4SetInfoLen - OFFSET_OF(
			   struct CMD_SET_NETWORK_ADDRESS_LIST, arNetAddress))
		  / sizeof(struct CMD_IPV4_NETWORK_ADDRESS);

	if (prCmdInfo->fgIsOid) {
		/* Update Set Information Length */
		kalOidComplete(prAdapter->prGlueInfo,
			prCmdInfo,
			OFFSET_OF(struct PARAM_NETWORK_ADDRESS_LIST,
			arAddress) + u4Count *
			(OFFSET_OF(struct PARAM_NETWORK_ADDRESS, aucAddress) +
				sizeof(struct PARAM_NETWORK_ADDRESS_IP)),
			WLAN_STATUS_SUCCESS);
	}

}
/* fos_change begin */

void nicCmdEventQueryLinkQuality(IN struct ADAPTER
				 *prAdapter, IN struct CMD_INFO *prCmdInfo,
				 IN uint8_t *pucEventBuf)
{
	struct EVENT_LINK_QUALITY *prLinkQuality;
	struct PARAM_LINK_SPEED_EX *prLinkSpeed;
	struct GLUE_INFO *prGlueInfo;
	uint32_t u4QueryInfoLen;
	uint32_t i;

	ASSERT(prAdapter);
	ASSERT(prCmdInfo);

	prLinkQuality = (struct EVENT_LINK_QUALITY *) pucEventBuf;
	prLinkSpeed = (struct PARAM_LINK_SPEED_EX *)
		prCmdInfo->pvInformationBuffer;

	if (!prLinkSpeed || prCmdInfo->u4InformationBufferLength < sizeof(*prLinkSpeed)) {
		if (prCmdInfo->fgIsOid)
			kalOidComplete(prAdapter->prGlueInfo, prCmdInfo, 0, WLAN_STATUS_FAILURE);
		return;
	}
	for (i = 0; i < ARRAY_SIZE(prLinkSpeed->rLq) &&
	     i < ARRAY_SIZE(prLinkQuality->rLq); ++i) {
		prLinkSpeed->rLq[i].u2TxLinkSpeed
			= prLinkQuality->rLq[i].u2LinkSpeed * 5000;

		/* ranged from (-128 ~ 30) in unit of dBm */
		prLinkSpeed->rLq[i].cRssi
			= prLinkQuality->rLq[i].cRssi;

		DBGLOG(REQ, TRACE,
			"ucBssIdx = %d, TxRate = %u, signal = %d\n",
			i, prLinkSpeed->rLq[i].u2TxLinkSpeed,
			prLinkSpeed->rLq[i].cRssi);
	}
	u4QueryInfoLen = sizeof(struct PARAM_LINK_SPEED_EX);

	if (prCmdInfo->fgIsOid) {
		prGlueInfo = prAdapter->prGlueInfo;
		kalOidComplete(prGlueInfo, prCmdInfo,
			       u4QueryInfoLen, WLAN_STATUS_SUCCESS);
	}
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief This routine is in response of OID_GEN_LINK_SPEED query request
 *
 * @param prAdapter      Pointer to the Adapter structure.
 * @param prCmdInfo      Pointer to the pending command info
 * @param pucEventBuf
 *
 * @retval none
 */
/*----------------------------------------------------------------------------*/
void nicCmdEventQueryLinkSpeed(IN struct ADAPTER *prAdapter,
	IN struct CMD_INFO *prCmdInfo, IN uint8_t *pucEventBuf)
{
	struct LINK_QUALITY *prLinkQuality;
	struct GLUE_INFO *prGlueInfo;
	uint32_t u4QueryInfoLen;
	uint32_t *pu4LinkSpeed;

	ASSERT(prAdapter);
	ASSERT(prCmdInfo);

	prLinkQuality = (struct LINK_QUALITY *) pucEventBuf;

	prGlueInfo = prAdapter->prGlueInfo;
	pu4LinkSpeed = (uint32_t *) (prCmdInfo->pvInformationBuffer);
	if (!pu4LinkSpeed || prCmdInfo->u4InformationBufferLength < sizeof(*pu4LinkSpeed)) {
		if (prCmdInfo->fgIsOid)
			kalOidComplete(prGlueInfo, prCmdInfo, 0, WLAN_STATUS_FAILURE);
		return;
	}
	*pu4LinkSpeed = prLinkQuality->u2LinkSpeed * 5000;

	u4QueryInfoLen = sizeof(uint32_t);

	if (prCmdInfo->fgIsOid)
		kalOidComplete(prGlueInfo, prCmdInfo,
			       u4QueryInfoLen, WLAN_STATUS_SUCCESS);
}

void nicCmdEventQueryLinkSpeedEx(struct ADAPTER *ad, struct CMD_INFO *cmd,
				uint8_t *payload)
{
	const struct EVENT_LINK_QUALITY *ev = (void *)payload;
	struct PARAM_LINK_SPEED_EX *out = cmd->pvInformationBuffer;
	unsigned int i;

	if (!cmd->fgIsOid)
		return;
	if (!ev || !out || cmd->u4InformationBufferLength < sizeof(*out)) {
		kalOidComplete(ad->prGlueInfo, cmd, 0, WLAN_STATUS_FAILURE);
		return;
	}
	memset(out, 0, sizeof(*out));
	/* No optional receive-rate monitor. The firmware reports TX in
	 * units of 500 kb/s and the OID reports in units of 100 b/s.
	 */
	for (i = 0; i < ARRAY_SIZE(out->rLq) && i < ARRAY_SIZE(ev->rLq); ++i) {
		out->rLq[i].u2TxLinkSpeed = ev->rLq[i].u2LinkSpeed * 5000;
		out->rLq[i].cRssi = ev->rLq[i].cRssi;
	}
	kalOidComplete(ad->prGlueInfo, cmd, sizeof(*out), WLAN_STATUS_SUCCESS);
}

void nicCmdEventQueryStatistics(IN struct ADAPTER
				*prAdapter, IN struct CMD_INFO *prCmdInfo,
				IN uint8_t *pucEventBuf)
{
	struct PARAM_802_11_STATISTICS_STRUCT *prStatistics;
	struct EVENT_STATISTICS *prEventStatistics;
	struct GLUE_INFO *prGlueInfo;
	uint32_t u4QueryInfoLen;

	ASSERT(prAdapter);
	ASSERT(prCmdInfo);

	prEventStatistics = (struct EVENT_STATISTICS *) pucEventBuf;

	prGlueInfo = prAdapter->prGlueInfo;

	u4QueryInfoLen = sizeof(struct
				PARAM_802_11_STATISTICS_STRUCT);
	prStatistics = (struct PARAM_802_11_STATISTICS_STRUCT *)
		       prCmdInfo->pvInformationBuffer;

	if (!prStatistics || prCmdInfo->u4InformationBufferLength < sizeof(*prStatistics)) {
		if (prCmdInfo->fgIsOid)
			kalOidComplete(prGlueInfo, prCmdInfo, 0, WLAN_STATUS_FAILURE);
		return;
	}
	prStatistics->rTransmittedFragmentCount =
		prEventStatistics->rTransmittedFragmentCount;
	prStatistics->rMulticastTransmittedFrameCount =
		prEventStatistics->rMulticastTransmittedFrameCount;
	prStatistics->rFailedCount =
		prEventStatistics->rFailedCount;
	prStatistics->rRetryCount = prEventStatistics->rRetryCount;
	prStatistics->rMultipleRetryCount =
		prEventStatistics->rMultipleRetryCount;
	prStatistics->rRTSSuccessCount =
		prEventStatistics->rRTSSuccessCount;
	prStatistics->rRTSFailureCount =
		prEventStatistics->rRTSFailureCount;
	prStatistics->rACKFailureCount =
		prEventStatistics->rACKFailureCount;
	prStatistics->rFrameDuplicateCount =
		prEventStatistics->rFrameDuplicateCount;
	prStatistics->rReceivedFragmentCount =
		prEventStatistics->rReceivedFragmentCount;
	prStatistics->rMulticastReceivedFrameCount =
		prEventStatistics->rMulticastReceivedFrameCount;
	prStatistics->rFCSErrorCount =
		prEventStatistics->rFCSErrorCount;

	if (prCmdInfo->fgIsOid)
		kalOidComplete(prGlueInfo, prCmdInfo,
			       u4QueryInfoLen, WLAN_STATUS_SUCCESS);
}

void nicCmdEventQueryMcastAddr(IN struct ADAPTER *prAdapter,
	IN struct CMD_INFO *prCmdInfo, IN uint8_t *pucEventBuf)
{
	uint32_t u4QueryInfoLen;
	struct GLUE_INFO *prGlueInfo;
	struct CMD_MAC_MCAST_ADDR *prEventMacMcastAddr;

	ASSERT(prAdapter);
	ASSERT(prCmdInfo);
	ASSERT(pucEventBuf);

	/* 4 <2> Update information of OID */
	if (prCmdInfo->fgIsOid) {
		prGlueInfo = prAdapter->prGlueInfo;
		prEventMacMcastAddr = (struct CMD_MAC_MCAST_ADDR *) (
					      pucEventBuf);

		if (!prCmdInfo->pvInformationBuffer ||
		    prEventMacMcastAddr->u4NumOfGroupAddr >
		    ARRAY_SIZE(prEventMacMcastAddr->arAddress)) {
			kalOidComplete(prGlueInfo, prCmdInfo, 0, WLAN_STATUS_FAILURE);
			return;
		}
		u4QueryInfoLen = prEventMacMcastAddr->u4NumOfGroupAddr *
				 MAC_ADDR_LEN;

		/* buffer length check */
		if (prCmdInfo->u4InformationBufferLength < u4QueryInfoLen) {
			kalOidComplete(prGlueInfo, prCmdInfo,
				u4QueryInfoLen, WLAN_STATUS_BUFFER_TOO_SHORT);
		} else {
			kalMemCopy(prCmdInfo->pvInformationBuffer,
				prEventMacMcastAddr->arAddress,
				prEventMacMcastAddr->u4NumOfGroupAddr *
					MAC_ADDR_LEN);

			kalOidComplete(prGlueInfo, prCmdInfo,
				       u4QueryInfoLen, WLAN_STATUS_SUCCESS);
		}
	}
}

void nicCmdEventSetMediaStreamMode(IN struct ADAPTER
				   *prAdapter, IN struct CMD_INFO *prCmdInfo,
				   IN uint8_t *pucEventBuf)
{
	struct PARAM_MEDIA_STREAMING_INDICATION
		rParamMediaStreamIndication;

	ASSERT(prAdapter);
	ASSERT(prCmdInfo);

	if (prCmdInfo->fgIsOid) {
		/* Update Set Information Length */
		kalOidComplete(prAdapter->prGlueInfo,
			       prCmdInfo, prCmdInfo->u4SetInfoLen,
			       WLAN_STATUS_SUCCESS);
	}

	rParamMediaStreamIndication.rStatus.eStatusType =
		ENUM_STATUS_TYPE_MEDIA_STREAM_MODE;
	rParamMediaStreamIndication.eMediaStreamMode =
		prAdapter->rWlanInfo.eLinkAttr.ucMediaStreamMode == 0 ?
		ENUM_MEDIA_STREAM_OFF : ENUM_MEDIA_STREAM_ON;

	kalIndicateStatusAndComplete(prAdapter->prGlueInfo,
		WLAN_STATUS_MEDIA_SPECIFIC_INDICATION,
		(void *)&rParamMediaStreamIndication,
		sizeof(struct PARAM_MEDIA_STREAMING_INDICATION),
		AIS_DEFAULT_INDEX);
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief This function is called when command by OID/ioctl has been timeout
 *
 * @param prAdapter          Pointer to the Adapter structure.
 * @param prCmdInfo          Pointer to the command information
 *
 * @return TRUE
 *         FALSE
 */
/*----------------------------------------------------------------------------*/
void nicOidCmdTimeoutCommon(IN struct ADAPTER *prAdapter,
			    IN struct CMD_INFO *prCmdInfo)
{
	ASSERT(prAdapter);

	if (prCmdInfo->fgIsOid)
		kalOidComplete(prAdapter->prGlueInfo, prCmdInfo,
			       0, WLAN_STATUS_FAILURE);

	if (prAdapter->fgIsPostponeTxEAPOLM3)
		prAdapter->fgIsPostponeTxEAPOLM3 = FALSE;
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief This function is a generic command timeout handler
 *
 * @param pfnOidHandler      Pointer to the OID handler
 *
 * @return none
 */
/*----------------------------------------------------------------------------*/
void nicCmdTimeoutCommon(IN struct ADAPTER *prAdapter,
			 IN struct CMD_INFO *prCmdInfo)
{
	ASSERT(prAdapter);
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief This function is called when event for query STA link status
 *        has been retrieved
 *
 * @param prAdapter          Pointer to the Adapter structure.
 * @param prCmdInfo          Pointer to the command information
 * @param pucEventBuf        Pointer to the event buffer
 *
 * @return none
 *
 */
/*----------------------------------------------------------------------------*/
/* Only fields exposed by cfg80211 and the internal per-AC counters. */
void nicCmdEventQueryStaStatistics(struct ADAPTER *ad, struct CMD_INFO *cmd,
				  uint8_t *payload)
{
	const struct EVENT_STA_STATISTICS *ev = (void *)payload;
	struct PARAM_GET_STA_STATISTICS *out = cmd->pvInformationBuffer;
	struct STA_RECORD *sta;
	unsigned int ac;
	uint32_t rc = WLAN_STATUS_FAILURE;

	if (!out || cmd->u4InformationBufferLength < sizeof(*out) ||
	    !ev || !(ev->u4Flags & BIT(0)))
		goto done;
	out->ucPer = ev->ucPer;
	out->ucRcpi = ev->ucRcpi;
	out->u4PhyMode = ev->u4PhyMode;
	out->u2LinkSpeed = ev->u2LinkSpeed;
	out->u4TxFailCount = ev->u4TxFailCount;
	out->u4TxLifeTimeoutCount = ev->u4TxLifeTimeoutCount;
	out->u4TransmitCount = ev->u4TransmitCount;
	out->u4TransmitFailCount = ev->u4TransmitFailCount;
	sta = cnmGetStaRecByIndex(ad, ev->ucStaRecIdx);
	for (ac = 0; ac < WMM_AC_INDEX_NUM; ++ac) {
		out->arLinkStatistics[ac].u4TxFailMsdu =
			ev->arLinkStatistics[ac].u4TxFailMsdu;
		out->arLinkStatistics[ac].u4TxRetryMsdu =
			ev->arLinkStatistics[ac].u4TxRetryMsdu;
		if (sta) {
			sta->arLinkStatistics[ac].u4TxFailMsdu =
				ev->arLinkStatistics[ac].u4TxFailMsdu;
			sta->arLinkStatistics[ac].u4TxRetryMsdu =
				ev->arLinkStatistics[ac].u4TxRetryMsdu;
		}
	}
	rc = WLAN_STATUS_SUCCESS;
done:
	if (cmd->fgIsOid)
		kalOidComplete(ad->prGlueInfo, cmd,
			       rc == WLAN_STATUS_SUCCESS ? sizeof(*out) : 0, rc);
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief This function is called when event for query LTE safe channels
 *        has been retrieved
 *
 * @param prAdapter          Pointer to the Adapter structure.
 * @param prCmdInfo          Pointer to the command information
 * @param pucEventBuf        Pointer to the event buffer
 *
 * @return none
 */
/*----------------------------------------------------------------------------*/

uint32_t nicEventQueryTxResourceEntry(IN struct ADAPTER *prAdapter,
				      IN uint8_t *pucEventBuf)
{
	struct NIC_TX_RESOURCE *prTxResource;
	uint32_t version = *((uint32_t *)pucEventBuf);

	prAdapter->fgIsNicTxReousrceValid = TRUE;

	if (version & NIC_TX_RESOURCE_REPORT_VERSION_PREFIX)
		return nicEventQueryTxResource(prAdapter, pucEventBuf);

	/* 6632, 7668 ways */
	prAdapter->nicTxReousrce.txResourceInit = NULL;

	prTxResource = (struct NIC_TX_RESOURCE *)pucEventBuf;
	prAdapter->nicTxReousrce.u4CmdTotalResource =
		prTxResource->u4CmdTotalResource;
	prAdapter->nicTxReousrce.u4CmdResourceUnit =
		prTxResource->u4CmdResourceUnit;
	prAdapter->nicTxReousrce.u4DataTotalResource =
		prTxResource->u4DataTotalResource;
	prAdapter->nicTxReousrce.u4DataResourceUnit =
		prTxResource->u4DataResourceUnit;

	DBGLOG(INIT, INFO,
	       "nicCmdEventQueryNicTxResource: u4CmdTotalResource = %x\n",
	       prAdapter->nicTxReousrce.u4CmdTotalResource);
	DBGLOG(INIT, INFO,
	       "nicCmdEventQueryNicTxResource: u4CmdResourceUnit = %x\n",
	       prAdapter->nicTxReousrce.u4CmdResourceUnit);
	DBGLOG(INIT, INFO,
	       "nicCmdEventQueryNicTxResource: u4DataTotalResource = %x\n",
	       prAdapter->nicTxReousrce.u4DataTotalResource);
	DBGLOG(INIT, INFO,
	       "nicCmdEventQueryNicTxResource: u4DataResourceUnit = %x\n",
	       prAdapter->nicTxReousrce.u4DataResourceUnit);

	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCmdEventQueryNicCoexFeature(IN struct ADAPTER *prAdapter,
					IN uint8_t *pucEventBuf)
{
	struct NIC_COEX_FEATURE *prCoexFeature =
		(struct NIC_COEX_FEATURE *)pucEventBuf;

	prAdapter->u4FddMode = prCoexFeature->u4FddMode;

	DBGLOG(INIT, INFO,
	       "nicCmdEventQueryNicCoexFeature: u4FddMode = %x\n",
	       prAdapter->u4FddMode);

	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCmdEventQueryNicCsumOffload(IN struct ADAPTER *prAdapter,
					IN uint8_t *pucEventBuf)
{
	struct NIC_CSUM_OFFLOAD *prChecksumOffload =
		(struct NIC_CSUM_OFFLOAD *)pucEventBuf;

	prAdapter->fgIsSupportCsumOffload =
		prChecksumOffload->ucIsSupportCsumOffload;

	DBGLOG(INIT, INFO,
	       "nicCmdEventQueryNicCsumOffload: ucIsSupportCsumOffload = %x\n",
	       prAdapter->fgIsSupportCsumOffload);

	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCfgChipCapHwVersion(IN struct ADAPTER *prAdapter,
				IN uint8_t *pucEventBuf)
{
	struct mt66xx_chip_info *prChipInfo = NULL;
	struct CAP_HW_VERSION *prHwVer =
		(struct CAP_HW_VERSION *)pucEventBuf;

	ASSERT(prAdapter);
	prChipInfo = prAdapter->chip_info;
	ASSERT(prChipInfo);

	prAdapter->rVerInfo.u2FwProductID = prHwVer->u2ProductID;
	prChipInfo->u4ChipIpConfig = prHwVer->u4ConfigId;
	prChipInfo->u4ChipIpVersion = prHwVer->u4TopIpID;

	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCfgChipAdieHwVersion(IN struct ADAPTER *prAdapter,
	IN uint8_t *pucEventBuf)
{
	struct mt66xx_chip_info *prChipInfo = NULL;
	struct CAP_HW_ADIE_VERSION *prAdieHwVer =
		(struct CAP_HW_ADIE_VERSION *)pucEventBuf;

	ASSERT(prAdapter);
	prChipInfo = prAdapter->chip_info;
	ASSERT(prChipInfo);

	prChipInfo->u2ADieChipVersion = prAdieHwVer->u2ProductID;
	DBGLOG(INIT, INFO, "A DieID = 0x%x\n", prAdieHwVer->u2ProductID);
	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCfgChipCapSwVersion(IN struct ADAPTER *prAdapter,
				IN uint8_t *pucEventBuf)
{
	struct CAP_SW_VERSION *prSwVer =
		(struct CAP_SW_VERSION *)pucEventBuf;

	prAdapter->rVerInfo.u2FwOwnVersion = prSwVer->u2FwVersion;
	prAdapter->rVerInfo.ucFwBuildNumber =
		prSwVer->u2FwBuildNumber;
	kalMemCopy(prAdapter->rVerInfo.aucFwBranchInfo,
		   prSwVer->aucBranchInfo, 4);
	kalMemCopy(prAdapter->rVerInfo.aucFwDateCode,
		   prSwVer->aucDateCode, 16);

	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCfgChipCapMacAddr(IN struct ADAPTER *prAdapter,
			      IN uint8_t *pucEventBuf)
{
	struct CAP_MAC_ADDR *prMacAddr = (struct CAP_MAC_ADDR *)pucEventBuf;
	uint8_t aucZeroMacAddr[] = NULL_MAC_ADDR;

	COPY_MAC_ADDR(prAdapter->rWifiVar.aucPermanentAddress,
		      prMacAddr->aucMacAddr);
	COPY_MAC_ADDR(prAdapter->rWifiVar.aucMacAddress,
		      prMacAddr->aucMacAddr);
	prAdapter->fgIsEmbbededMacAddrValid = (u_int8_t) (
			!IS_BMCAST_MAC_ADDR(prMacAddr->aucMacAddr) &&
			!EQUAL_MAC_ADDR(aucZeroMacAddr, prMacAddr->aucMacAddr));

	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCfgChipCapPhyCap(IN struct ADAPTER *prAdapter,
			     IN uint8_t *pucEventBuf)
{
	struct CAP_PHY_CAP *prPhyCap = (struct CAP_PHY_CAP *)pucEventBuf;

	if (!prPhyCap->ucNss || !prAdapter->rWifiVar.ucNSS)
		return WLAN_STATUS_FAILURE;
	prAdapter->rWifiVar.ucStaVht &= prPhyCap->ucVht;
	prAdapter->rWifiVar.ucApVht &= prPhyCap->ucVht;
	prAdapter->rWifiVar.ucP2pGoVht &= prPhyCap->ucVht;
	prAdapter->rWifiVar.ucP2pGcVht &= prPhyCap->ucVht;

	prAdapter->fgIsHw5GBandDisabled = !prPhyCap->uc5gBand;
	prAdapter->rWifiVar.ucNSS = (prPhyCap->ucNss >
		prAdapter->rWifiVar.ucNSS) ?
		(prAdapter->rWifiVar.ucNSS):(prPhyCap->ucNss);

	if (!prPhyCap->ucDbdc) {
		prAdapter->rWifiVar.eDbdcMode = ENUM_DBDC_MODE_DISABLED;

	} else if (prPhyCap->ucWifiPath
		== (WLAN_FLAG_2G4_WF0 | WLAN_FLAG_5G_WF1)) {
		prAdapter->rWifiVar.eDbdcMode = ENUM_DBDC_MODE_STATIC;

	}
	prAdapter->rWifiVar.ucTxLdpc &= prPhyCap->ucTxLdpc;

	prAdapter->rWifiVar.ucRxLdpc &= prPhyCap->ucRxLdpc;

	prAdapter->rWifiVar.ucTxStbc &= prPhyCap->ucTxStbc;

	prAdapter->rWifiVar.ucRxStbc &= prPhyCap->ucRxStbc;

	if ((prPhyCap->ucWifiPath != 0xF) && (prPhyCap->ucWifiPath != 0x3)) {
		/* May be legal settings in the future */
		DBGLOG(INIT, ERROR, "illegle ucWifiPath %x\n",
			prPhyCap->ucWifiPath);
	} else { /* 0xF = 2*2, 0x3 = 1*1 */
		 DBGLOG(INIT, TRACE, "ucWifiPath %x\n",
			prPhyCap->ucWifiPath);
	}
	/* Overwirte driver default setting here */
	prAdapter->rWifiFemCfg.u2WifiPath = prPhyCap->ucWifiPath;

	prAdapter->rWifiVar.ucStaHe &= prPhyCap->ucHe;
	prAdapter->rWifiVar.ucApHe &= prPhyCap->ucHe;
	prAdapter->rWifiVar.ucP2pGoHe &= prPhyCap->ucHe;
	prAdapter->rWifiVar.ucP2pGcHe &= prPhyCap->ucHe;
	prAdapter->rWifiVar.ucApBandwidth = min_t(u8,
		prAdapter->rWifiVar.ucApBandwidth, prPhyCap->ucMaxBandwidth);
	prAdapter->rWifiVar.ucAp5gBandwidth = min_t(u8,
		prAdapter->rWifiVar.ucAp5gBandwidth, prPhyCap->ucMaxBandwidth);
	prAdapter->rWifiVar.ucP2p5gBandwidth = min_t(u8,
		prAdapter->rWifiVar.ucP2p5gBandwidth, prPhyCap->ucMaxBandwidth);

	fgEfuseCtrlAxOn = !!(prAdapter->rWifiVar.ucStaHe & BIT(0));
	/* Overwrite bandwidth settings by phy capability */
	if (prAdapter->rWifiVar.ucStaBandwidth > prPhyCap->ucMaxBandwidth) {
		prAdapter->rWifiVar.ucStaBandwidth = prPhyCap->ucMaxBandwidth;

	}

	if (prAdapter->rWifiVar.ucSta5gBandwidth > prPhyCap->ucMaxBandwidth) {
		prAdapter->rWifiVar.ucSta5gBandwidth = prPhyCap->ucMaxBandwidth;

	}

	DBGLOG(INIT, TRACE,
		"Vht [%u] He[%u] 5gBand [%d], Nss [%d], Dbdc [%d], bw [%d]\n",
			prPhyCap->ucVht,
			prPhyCap->ucHe,
			prPhyCap->uc5gBand,
			prPhyCap->ucNss,
			prPhyCap->ucDbdc,
			prPhyCap->ucMaxBandwidth);

	DBGLOG(INIT, TRACE,
		"TxLdpc [%u], RxLdpc [%u], StbcTx [%u], StbcRx [%u], WifiPath [%x]\n",
			prPhyCap->ucTxLdpc,
			prPhyCap->ucRxLdpc,
			prPhyCap->ucTxStbc,
			prPhyCap->ucRxStbc,
			prPhyCap->ucWifiPath);

	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCfgChipPseRxQuota(IN struct ADAPTER *prAdapter,
				IN uint8_t *pucEventBuf)
{
	struct CAP_PSE_RX_QUOTA *prPseCap =
	(struct CAP_PSE_RX_QUOTA *)pucEventBuf;
	uint8_t ucMaxBand = prAdapter->rWifiVar.ucNSS;
	uint32_t u4MaxQuotaBytes = 0;
	uint32_t u4MaxPktSize = 0;

	if (IS_FEATURE_DISABLED(prAdapter->rWifiVar.ucRxQuotaInfoEn)) {
		DBGLOG(INIT, INFO, "RxQuotaInfoEn disabled.");
		return WLAN_STATUS_SUCCESS;
	}

	if (prPseCap->u4MaxQuotaBytes < RX_QUOTA_MAGIC_NUM) {
		DBGLOG(INIT, ERROR, "invalid u4MaxQuotaBytes:%d\n",
			prPseCap->u4MaxQuotaBytes);
		return WLAN_STATUS_SUCCESS;
	}

	if (!ucMaxBand)
		return WLAN_STATUS_FAILURE;
	u4MaxQuotaBytes = prPseCap->u4MaxQuotaBytes - RX_QUOTA_MAGIC_NUM;
	u4MaxPktSize = u4MaxQuotaBytes/ucMaxBand;
	if (u4MaxPktSize < 3000) {
		/* disable AMSDU */
		prAdapter->rWifiVar.ucAmsduInAmpduRx = FEATURE_DISABLED;
		DBGLOG(INIT, INFO, "Disable AMSDU\n");
	} else if (u4MaxPktSize < 7000) {
		/* MAX RX MPDU len = 3K */
		prAdapter->rWifiVar.ucRxMaxMpduLen = 0;
	} else if (u4MaxPktSize < 11000) {
		/* MAX RX MPDU len = 7K */
		prAdapter->rWifiVar.ucRxMaxMpduLen = 1;
	} else {
		/* MAX RX MPDU len = 11K */
		prAdapter->rWifiVar.ucRxMaxMpduLen = 2;
	}
	DBGLOG(INIT, INFO,
		"u4MaxQuotaBytes:%d u4MaxPktSize:%d ucRxMaxMpduLen:%d\n",
		prPseCap->u4MaxQuotaBytes, u4MaxPktSize,
		prAdapter->rWifiVar.ucRxMaxMpduLen);

	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCmdEventCasanLoadType(IN struct ADAPTER *prAdapter,
					IN uint8_t *pucEventBuf)
{

	struct CAP_CASAN_LOAD_TYPE_T *prLoadType =
		(struct CAP_CASAN_LOAD_TYPE_T *)pucEventBuf;

	prAdapter->u4CasanLoadType = prLoadType->u4CasanLoadType;

	DBGLOG(INIT, INFO,
	       "Casan load type = %x\n",
	       prAdapter->u4CasanLoadType);

	return WLAN_STATUS_SUCCESS;
}

uint32_t nicCfgChipCapMacCap(IN struct ADAPTER *prAdapter,
			     IN uint8_t *pucEventBuf)
{
	struct CAP_MAC_CAP *prMacCap = (struct CAP_MAC_CAP *)pucEventBuf;

	if (!prMacCap->ucHwBssIdNum || prMacCap->ucHwBssIdNum > MAX_BSSID_NUM ||
	    !prMacCap->ucWtblEntryNum || prMacCap->ucWtblEntryNum > WTBL_SIZE)
		return WLAN_STATUS_FAILURE;

	/* Preserve the reserved last BSS slot in the Gen4m command ABI.
	 * Allocate the device context only on explicit AP or Direct use.
	 */
	if (prMacCap->ucHwBssIdNum > 0
	    && prMacCap->ucHwBssIdNum <= MAX_BSSID_NUM) {
		prAdapter->ucHwBssIdNum = prMacCap->ucHwBssIdNum;
		prAdapter->ucP2PDevBssIdx = prAdapter->ucHwBssIdNum;
		prAdapter->aprBssInfo[prAdapter->ucP2PDevBssIdx] =
			&prAdapter->rWifiVar.rP2pDevInfo;
	}

	if (prMacCap->ucWtblEntryNum > 0
	    && prMacCap->ucWtblEntryNum <= WTBL_SIZE) {
		prAdapter->ucWtblEntryNum = prMacCap->ucWtblEntryNum;
		prAdapter->ucTxDefaultWlanIndex = prAdapter->ucWtblEntryNum
						  - 1;
	}

	prAdapter->ucWmmSetNum = prMacCap->ucWmmSet > 0 ?
		prMacCap->ucWmmSet : 1;
	DBGLOG(INIT, INFO,
		"ucHwBssIdNum: %d, ucWtblEntryNum: %d, ucWmmSetNum: %d.\n",
			prMacCap->ucHwBssIdNum,
			prMacCap->ucWtblEntryNum,
			prMacCap->ucWmmSet);

	return WLAN_STATUS_SUCCESS;
}

struct nicTxRsrcEvtHdlr nicTxRsrcEvtHdlrTbl[] = {
	{NIC_TX_RESOURCE_REPORT_VERSION_1,
	nicEventQueryTxResource_v1,
	nicTxResourceUpdate_v1},
};

uint32_t nicEventQueryTxResource(IN struct ADAPTER
				 *prAdapter, IN uint8_t *pucEventBuf)
{
	uint32_t i, i_max;
	uint32_t version = *((uint32_t *)(pucEventBuf));

	i_max = sizeof(nicTxRsrcEvtHdlrTbl) / sizeof(
			struct nicTxRsrcEvtHdlr);
	for (i = 0; i < i_max; i += 2) {
		if (version == nicTxRsrcEvtHdlrTbl[i].u4Version) {
			/* assign callback to do the resource init. */
			prAdapter->nicTxReousrce.txResourceInit =
				nicTxRsrcEvtHdlrTbl[i].nicTxResourceInit;

			return nicTxRsrcEvtHdlrTbl[i].nicEventTxResource(
				prAdapter, pucEventBuf);
		}
	}

	/* invalid version, cannot find the handler */
	DBGLOG(INIT, ERROR,
	       "nicEventQueryTxResource(): Invaalid version.\n");
	prAdapter->nicTxReousrce.txResourceInit = NULL;

	return WLAN_STATUS_NOT_SUPPORTED;
}

uint32_t nicEventQueryTxResource_v1(IN struct ADAPTER
				    *prAdapter, IN uint8_t *pucEventBuf)
{
	struct tx_resource_report_v1 *pV1 =
		(struct tx_resource_report_v1 *)pucEventBuf;
	uint16_t page_size;

	/* PSE */
	page_size = pV1->u4PlePsePageSize & 0xFFFF;
	prAdapter->nicTxReousrce.u4CmdTotalResource =
		pV1->u4HifCmdPsePageQuota;
	prAdapter->nicTxReousrce.u4CmdResourceUnit = page_size;
	prAdapter->nicTxReousrce.u4DataTotalResource =
		pV1->u4HifDataPsePageQuota;
	prAdapter->nicTxReousrce.u4DataResourceUnit = page_size;

	/* PLE */
	page_size = (pV1->u4PlePsePageSize >> 16) & 0xFFFF;
	prAdapter->nicTxReousrce.u4CmdTotalResourcePle =
		pV1->u4HifCmdPlePageQuota;
	prAdapter->nicTxReousrce.u4CmdResourceUnitPle = page_size;
	prAdapter->nicTxReousrce.u4DataTotalResourcePle =
		pV1->u4HifDataPlePageQuota;
	prAdapter->nicTxReousrce.u4DataResourceUnitPle = page_size;

	/* PpTxAddCnt */
	prAdapter->nicTxReousrce.ucPpTxAddCnt = pV1->ucPpTxAddCnt;

	/* enable PLE resource control flag */
	if (!prAdapter->nicTxReousrce.u4DataTotalResourcePle)
		prAdapter->rTxCtrl.rTc.fgNeedPleCtrl = FALSE;
	else
		prAdapter->rTxCtrl.rTc.fgNeedPleCtrl =
			NIC_TX_RESOURCE_CTRL_PLE;
	return WLAN_STATUS_SUCCESS;
}

/* BL8000 .rodata+0x70d88 (21 slots), .text+0x60288.
 * Keep only the boot and station policy handlers. Unknown records are
 * skipped by their verified lengths. In particular an address advertised
 * in an optional record never becomes an AP mapping.
 */
static unsigned int bl_cap_size(uint32_t tag)
{
	switch (tag) {
	case TAG_CAP_COEX_FEATURE:
		return sizeof(struct NIC_COEX_FEATURE);
	case TAG_CAP_SINGLE_SKU:
		return offsetof(struct SINGLE_SKU_INFO, isEfuseValid) + 1;
	case TAG_CAP_CSUM_OFFLOAD:
		return sizeof(struct NIC_CSUM_OFFLOAD);
	case TAG_CAP_HW_VERSION:
		return sizeof(struct CAP_HW_VERSION);
	case TAG_CAP_SW_VERSION:
		return sizeof(struct CAP_SW_VERSION);
	case TAG_CAP_MAC_ADDR:
		return MAC_ADDR_LEN;
	case TAG_CAP_PHY_CAP:
		return sizeof(struct CAP_PHY_CAP);
	case TAG_CAP_MAC_CAP:
		return sizeof(struct CAP_MAC_CAP);
	case TAG_CAP_HW_ADIE_VERSION:
		return sizeof(uint16_t);
	case TAG_CAP_PSE_RX_QUOTA:
		return sizeof(struct CAP_PSE_RX_QUOTA);
	case TAG_CAP_CASAN_LOAD_TYPE:
		return sizeof(struct CAP_CASAN_LOAD_TYPE_T);
	default:
		return 0;
	}
}

/* Both pinned N9 variants answer 0x8a with a fixed 20-element layout.
 * V10 file +0x1b70c -> +0xa2378, EEA +0x1b84c -> +0xa4e0c.
 * The 12-byte firmware records hold tag, body size and writer address.
 * Only the first two fields are part of the event header. */
static const struct {
	uint8_t tag;
	uint8_t bytes;
} bl_n9_v2[] = {
	{ 0, 28 }, { 4, 4 }, { 5, 20 }, { 6, 24 }, { 7, 8 },
	{ 8, 12 }, { 9, 4 }, { 10, 12 }, { 11, 12 }, { 12, 4 },
	{ 13, 4 }, { 14, 44 }, { 16, 36 }, { 17, 36 }, { 18, 8 },
	{ 20, 20 }, { 21, 12 }, { 25, 4 }, { 29, 4 }, { 30, 4 },
};

uint32_t nicCmdEventQueryNicCapabilityV2(struct ADAPTER *ad,
					struct WIFI_EVENT *event, uint32_t bytes)
{
	struct EVENT_NIC_CAPABILITY_V2 *caps;
	struct bl8000_wlan_caps report = {
		.firmware = bl8000_wlan_n9_profile(),
	};
	int board;
	uint8_t *payload[TAG_CAP_TOTAL] = {};
	uint8_t order[ARRAY_SIZE(gNicCapabilityV2InfoTable)] = {};
	struct mt66xx_chip_info *chip;
	uint32_t config, version;
	uint16_t adie;
	uint8_t ax;
	uint8_t *p;
	uint32_t i, j, left, size, tag, len, ret, count = 0;

	BUILD_BUG_ON(sizeof(struct WIFI_EVENT) != 12);
	BUILD_BUG_ON(sizeof(struct EVENT_NIC_CAPABILITY_V2) != 4);
	BUILD_BUG_ON(sizeof(struct NIC_CAPABILITY_V2_ELEMENT) != 8);
	BUILD_BUG_ON(EVENT_ID_NIC_CAPABILITY_V2 != 0xec);
	BUILD_BUG_ON(TAG_CAP_SINGLE_SKU != 3 || TAG_CAP_PHY_CAP != 8);
	BUILD_BUG_ON(TAG_CAP_MAC_CAP != 9 || ARRAY_SIZE(bl_n9_v2) != 20);
	BUILD_BUG_ON(ARRAY_SIZE(gNicCapabilityV2InfoTable) > 255);
	if (!ad || !ad->chip_info || !ad->prGlueInfo || !event || bytes < sizeof(*event) ||
	    event->ucEID != EVENT_ID_NIC_CAPABILITY_V2 ||
	    event->u2PacketLength > bytes ||
	    event->u2PacketLength < sizeof(*event) + sizeof(*caps))
		goto malformed;
	caps = (void *)event->aucBuffer;
	report.count = caps->u2TotalElementNum;
	report.bytes = event->u2PacketLength;
	p = caps->aucBuffer;
	left = event->u2PacketLength - sizeof(*event) - sizeof(*caps);
	for (i = 0; i < caps->u2TotalElementNum; ++i) {
		if (left < 8)
			goto malformed;
		tag = get_unaligned_le32(p);
		len = get_unaligned_le32(p + 4);
		left -= 8;
		p += 8;
		if (!report.mismatch && (i >= ARRAY_SIZE(bl_n9_v2) ||
		    tag != bl_n9_v2[i].tag || len != bl_n9_v2[i].bytes))
			report.mismatch = i + 1;
		report.sku |= tag == TAG_CAP_SINGLE_SKU;
		report.phy |= tag == TAG_CAP_PHY_CAP;
		report.mac |= tag == TAG_CAP_MAC_CAP;
		if (len > left)
			goto malformed;
		size = bl_cap_size(tag);
		if (size) {
			if (tag >= ARRAY_SIZE(payload) || len < size || payload[tag] ||
			    !IS_ALIGNED((unsigned long)p, sizeof(uint32_t)) ||
			    count >= ARRAY_SIZE(order))
				goto malformed;
			for (j = 0; j < ARRAY_SIZE(gNicCapabilityV2InfoTable); j++)
				if (gNicCapabilityV2InfoTable[j].tag_type == tag)
					break;
			if (j == ARRAY_SIZE(gNicCapabilityV2InfoTable) ||
			    !gNicCapabilityV2InfoTable[j].hdlr)
				goto malformed;
			order[count++] = j;
			payload[tag] = p;
		}
		left -= len;
		p += len;
	}
	if (!report.mismatch && (report.count != ARRAY_SIZE(bl_n9_v2) || left))
		report.mismatch = i + 1;
	if (!payload[TAG_CAP_PHY_CAP] || !payload[TAG_CAP_MAC_CAP]) {
		report.result = "required";
		bl8000_wlan_note_caps(&report);
		bl8000_wlan_fail(BL_WLAN_CAP_REQUIRED, -ENODATA);
		return WLAN_STATUS_FAILURE;
	}
	/* Never reinterpret a malformed Single SKU or an arbitrary shorter
	 * response as the other protocol. Only the two pinned files and
	 * the exact, unpadded N9 payload can select the subband path. */
	if (!report.sku && (!report.firmware || report.mismatch ||
	    report.bytes != 476 || report.count != ARRAY_SIZE(bl_n9_v2))) {
		report.result = "unsupported";
		bl8000_wlan_note_caps(&report);
		bl8000_wlan_fail(BL_WLAN_CAP_PROFILE, -EPROTO);
		return WLAN_STATUS_FAILURE;
	}
	report.profile = report.sku ? "sku" : "n9";

	/* +602e8..+60344 dispatches in event order. Complete all layout
	 * validation first. On failure this private adapter is destroyed
	 * before registration. Undo the fields shared with the next one.
	 */
	chip = ad->chip_info;
	config = chip->u4ChipIpConfig;
	version = chip->u4ChipIpVersion;
	adie = chip->u2ADieChipVersion;
	ax = fgEfuseCtrlAxOn;
	for (i = 0; i < count; i++) {
		j = order[i];
		tag = gNicCapabilityV2InfoTable[j].tag_type;
		ret = gNicCapabilityV2InfoTable[j].hdlr(ad, payload[tag]);
		if (ret != WLAN_STATUS_SUCCESS) {
			report.result = "apply";
			bl8000_wlan_fail(BL_WLAN_CAP_APPLY,
					 ret == WLAN_STATUS_NOT_SUPPORTED ? -EOPNOTSUPP : -EINVAL);
			goto undo;
		}
	}
	if (!report.sku) {
		board = bl8000_wlan_select_n9(ad);
		if (board) {
			report.result = "board";
			ret = WLAN_STATUS_FAILURE;
			bl8000_wlan_fail(BL_WLAN_N9_BOARD, board);
			goto undo;
		}
	}
	report.result = "ready";
	bl8000_wlan_note_caps(&report);
	return WLAN_STATUS_SUCCESS;
undo:
	chip->u4ChipIpConfig = config;
	chip->u4ChipIpVersion = version;
	chip->u2ADieChipVersion = adie;
	fgEfuseCtrlAxOn = ax;
	rlmDomainResetCtrlInfo(TRUE);
	bl8000_wlan_note_caps(&report);
	return ret;
malformed:
	report.result = "format";
	bl8000_wlan_note_caps(&report);
	bl8000_wlan_fail(BL_WLAN_CAP_FORMAT, -EBADMSG);
	return WLAN_STATUS_FAILURE;
}

void nicEventLinkQuality(IN struct ADAPTER *prAdapter,
			 IN struct WIFI_EVENT *prEvent)
{
	struct CMD_INFO *prCmdInfo;
	uint8_t ucBssIndex = AIS_DEFAULT_INDEX;

	ASSERT(prAdapter);

	/*only support ais query */
	{
		struct BSS_INFO *prBssInfo;

		for (ucBssIndex = 0; ucBssIndex < prAdapter->ucHwBssIdNum;
		     ucBssIndex++) {
			prBssInfo = prAdapter->aprBssInfo[ucBssIndex];
			if (prBssInfo && IS_BSS_AIS(prBssInfo) &&
			    prBssInfo->fgIsInUse) {
				nicUpdateLinkQuality(prAdapter, ucBssIndex,
				(struct EVENT_LINK_QUALITY *)
				(prEvent->aucBuffer));
			}
		}
	}

	/* command response handling */
	prCmdInfo = nicGetPendingCmdInfo(prAdapter,
					 prEvent->ucSeqNum);

	DBGLOG(RX, TRACE, "prCmdInfo=%p", prCmdInfo);
	if (prCmdInfo != NULL) {
		DBGLOG(RX, TRACE, "Calling prCmdInfo->pfCmdDoneHandler=%ps",
				prCmdInfo->pfCmdDoneHandler);
		if (prCmdInfo->pfCmdDoneHandler)
			prCmdInfo->pfCmdDoneHandler(prAdapter, prCmdInfo,
						    prEvent->aucBuffer);
		else if (prCmdInfo->fgIsOid)
			kalOidComplete(prAdapter->prGlueInfo,
				prCmdInfo,
				0, WLAN_STATUS_SUCCESS);
		/* return prCmdInfo */
		cmdBufFreeCmdInfo(prAdapter, prCmdInfo);
	}
}

/* .text+0x60c20. Retain the link's A-MSDU update, TWT time query and
 * ordinary extended command completion. No generic payload forwarding.
 */
void nicEventLayer0ExtMagic(struct ADAPTER *ad, struct WIFI_EVENT *event)
{
	struct EXT_EVENT_MAX_AMSDU_LENGTH_UPDATE *update;
	struct STA_RECORD *sta;
	struct CMD_INFO *cmd;
	uint8_t idx;
	uint32_t len;

	if (event->u2PacketLength < sizeof(*event))
		return;
	len = event->u2PacketLength - sizeof(*event);
	switch (event->ucExtenEID) {
	case EXT_EVENT_ID_MAX_AMSDU_LENGTH_UPDATE:
		if (len < sizeof(*update))
			return;
		update = (void *)event->aucBuffer;
		idx = secGetStaIdxByWlanIdx(ad, update->ucWlanIdx);
		if (idx == STA_REC_INDEX_NOT_FOUND)
			return;
		sta = cnmGetStaRecByIndex(ad, idx);
		if (sta && (!sta->ucMaxMpduCount || sta->ucMaxMpduCount > update->ucAmsduLen))
			sta->ucMaxMpduCount = update->ucAmsduLen;
		return;
	case EXT_EVENT_ID_MAC_INFO:
		if (len < sizeof(struct EXT_EVENT_MAC_INFO_T))
			return;
		break;
	case EXT_EVENT_ID_CMD_RESULT:
		break;
	default:
		return;
	}

	cmd = nicGetPendingCmdInfo(ad, event->ucSeqNum);
	if (!cmd)
		return;
	if (cmd->ucCID != CMD_ID_LAYER_0_EXT_MAGIC_NUM) {
		if (cmd->fgIsOid)
			kalOidComplete(ad->prGlueInfo, cmd, 0, WLAN_STATUS_FAILURE);
	} else if (event->ucExtenEID == EXT_EVENT_ID_MAC_INFO && cmd->pfCmdDoneHandler) {
		cmd->pfCmdDoneHandler(ad, cmd, event->aucBuffer);
	} else if (cmd->fgIsOid) {
		kalOidComplete(ad->prGlueInfo, cmd, 0,
			       cmd->fgSetQuery ? WLAN_STATUS_SUCCESS : WLAN_STATUS_FAILURE);
	}
	cmdBufFreeCmdInfo(ad, cmd);
}

void nicEventMicErrorInfo(IN struct ADAPTER *prAdapter,
			  IN struct WIFI_EVENT *prEvent)
{
	uint8_t ucBssIndex = AIS_DEFAULT_INDEX;
	struct EVENT_MIC_ERR_INFO *prMicError;
	/* P_PARAM_AUTH_EVENT_T prAuthEvent; */
	struct STA_RECORD *prStaRec;
	struct PARAM_BSSID_EX *prCurrBssid =
		aisGetCurrBssId(prAdapter,
		ucBssIndex);

	DBGLOG(RSN, EVENT, "EVENT_ID_MIC_ERR_INFO\n");

	prMicError = (struct EVENT_MIC_ERR_INFO *) (
			     prEvent->aucBuffer);
	prStaRec = cnmGetStaRecByAddress(prAdapter,
			 ucBssIndex,
			 prCurrBssid->arMacAddress);
	ASSERT(prStaRec);

	if (prStaRec)
		rsnTkipHandleMICFailure(prAdapter, prStaRec,
					(u_int8_t) prMicError->u4Flags);
	else
		DBGLOG(RSN, INFO, "No STA rec!!\n");
}

void nicEventScanDone(IN struct ADAPTER *prAdapter,
		      IN struct WIFI_EVENT *prEvent)
{
	scnEventScanDone(prAdapter,
			 (struct EVENT_SCAN_DONE *) (prEvent->aucBuffer), TRUE);
}

void nicEventSleepyNotify(IN struct ADAPTER *prAdapter,
			  IN struct WIFI_EVENT *prEvent)
{
	struct EVENT_SLEEPY_INFO *prEventSleepyNotify;

	prEventSleepyNotify = (struct EVENT_SLEEPY_INFO *) (
				      prEvent->aucBuffer);

	prAdapter->fgWiFiInSleepyState = (u_int8_t) (
			prEventSleepyNotify->ucSleepyState);

	if (prEventSleepyNotify->ucSleepyState)
		kalSetFwOwnEvent2Hif(prAdapter->prGlueInfo);
}

void nicEventStatistics(IN struct ADAPTER *prAdapter,
			IN struct WIFI_EVENT *prEvent)
{
	struct CMD_INFO *prCmdInfo;

	/* buffer statistics for further query */
	prAdapter->fgIsStatValid = TRUE;
	prAdapter->rStatUpdateTime = kalGetTimeTick();
	kalMemCopy(&prAdapter->rStatStruct, prEvent->aucBuffer,
		   sizeof(struct EVENT_STATISTICS));

	/* command response handling */
	prCmdInfo = nicGetPendingCmdInfo(prAdapter,
					 prEvent->ucSeqNum);

	if (prCmdInfo != NULL) {
		if (prCmdInfo->pfCmdDoneHandler)
			prCmdInfo->pfCmdDoneHandler(prAdapter, prCmdInfo,
						    prEvent->aucBuffer);
		else if (prCmdInfo->fgIsOid)
			kalOidComplete(prAdapter->prGlueInfo,
				prCmdInfo,
				0, WLAN_STATUS_SUCCESS);
		/* return prCmdInfo */
		cmdBufFreeCmdInfo(prAdapter, prCmdInfo);
	}
}

/*----------------------------------------------------------------------------*/
/*!
* \brief    This function is to decide if the beacon time out is reasonable
*                by the TRX and some known factors
*
* \param[in] prAdapter  Pointer of ADAPTER_T
*
* \return true	if the beacon timeout event is valid after policy checking
*         false	if the beacon timeout event needs to be ignored
*/
/*----------------------------------------------------------------------------*/
bool nicBeaconTimeoutFilterPolicy(IN struct ADAPTER *prAdapter,
	uint8_t ucBcnTimeoutReason, uint8_t *ucDisconnectReason,
	uint8_t ucBssIdx)
{
	struct RX_CTRL	*prRxCtrl;
	struct TX_CTRL	*prTxCtrl;
	OS_SYSTIME	u4CurrentTime;
	bool		bValid = true;
	uint32_t	u4MonitorWindow;
	struct BSS_INFO *prBssInfo = (struct BSS_INFO *) NULL;

	ASSERT(prAdapter);
	u4MonitorWindow = CFG_BEACON_TIMEOUT_FILTER_DURATION_DEFAULT_VALUE;

	prRxCtrl = &prAdapter->rRxCtrl;
	ASSERT(prRxCtrl);

	prTxCtrl = &prAdapter->rTxCtrl;
	ASSERT(prTxCtrl);

	GET_BOOT_SYSTIME(&u4CurrentTime);

	DBGLOG(NIC, INFO,
			"u4MonitorWindow: %d, u4CurrentTime: %d, u4LastRxTime: %d, u4LastTxTime: %d",
			u4MonitorWindow, u4CurrentTime,
			prRxCtrl->u4LastRxTime[ucBssIdx],
			prTxCtrl->u4LastTxTime[ucBssIdx]);

	prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter, ucBssIdx);

	if (IS_BSS_AIS(prBssInfo)) {
		if (ucBcnTimeoutReason == BEACON_TIMEOUT_REASON_HIGH_PER) {
			bValid = true;
		} else if (!CHECK_FOR_TIMEOUT(u4CurrentTime,
			prRxCtrl->u4LastRxTime[ucBssIdx],
			SEC_TO_SYSTIME(MSEC_TO_SEC(u4MonitorWindow)))) {
			/* Policy 1, if RX in the past duration (in ms) */
			if (scanBeaconTimeoutFilterPolicyForAis(
					prAdapter, ucBssIdx)) {
				DBGLOG(NIC, INFO, "Driver find better TX AP");
				*ucDisconnectReason =
				       DISCONNECT_REASON_CODE_RADIO_LOST_TX_ERR;
			} else {
				DBGLOG(NIC, INFO, "RX in the past duration");
				bValid = false;
			}
		}
	}
	else if (IS_BSS_P2P(prBssInfo)) {
		if (!CHECK_FOR_TIMEOUT(u4CurrentTime,
			prRxCtrl->u4LastRxTime[ucBssIdx],
			SEC_TO_SYSTIME(MSEC_TO_SEC(u4MonitorWindow)))) {
			DBGLOG(NIC, INFO,
				"Policy 1 hit, RX in the past duration");
			bValid = false;
		}
	}

	DBGLOG(NIC, INFO, "valid beacon time out event?: %d", bValid);

	return bValid;
}

void nicEventBeaconTimeout(IN struct ADAPTER *prAdapter,
			   IN struct WIFI_EVENT *prEvent)
{
	DBGLOG(NIC, INFO, "EVENT_ID_BSS_BEACON_TIMEOUT\n");

	if (prAdapter->fgDisBcnLostDetection == FALSE) {
		struct BSS_INFO *prBssInfo = (struct BSS_INFO *) NULL;
		struct EVENT_BSS_BEACON_TIMEOUT *prEventBssBeaconTimeout;

		prEventBssBeaconTimeout = (struct EVENT_BSS_BEACON_TIMEOUT
					   *) (prEvent->aucBuffer);

		if (prEventBssBeaconTimeout->ucBssIndex >=
		    prAdapter->ucHwBssIdNum)
			return;

		DBGLOG(NIC, INFO, "Reason code: %d\n",
		       prEventBssBeaconTimeout->ucReasonCode);
/* fos_change begin */

		prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter,
			prEventBssBeaconTimeout->ucBssIndex);

		if (IS_BSS_AIS(prBssInfo)) {
			uint8_t ucDisconnectReason =
				DISCONNECT_REASON_CODE_RADIO_LOST;

			if (nicBeaconTimeoutFilterPolicy(prAdapter,
				prEventBssBeaconTimeout->ucReasonCode,
				&ucDisconnectReason,
				prBssInfo->ucBssIndex))
				aisBssBeaconTimeout_impl(prAdapter,
					prEventBssBeaconTimeout->ucReasonCode,
					ucDisconnectReason,
					prBssInfo->ucBssIndex);
		}
		else if (prBssInfo->eNetworkType == NETWORK_TYPE_P2P) {
			uint8_t ucDisconnectReason =
				DISCONNECT_REASON_CODE_RADIO_LOST;

			if (nicBeaconTimeoutFilterPolicy(prAdapter,
					prEventBssBeaconTimeout->ucReasonCode,
					&ucDisconnectReason,
					prEventBssBeaconTimeout->ucBssIndex))
				p2pRoleFsmRunEventBeaconTimeout(prAdapter,
					prBssInfo);
		}
		else {
			DBGLOG(RX, ERROR,
			       "EVENT_ID_BSS_BEACON_TIMEOUT: (ucBssIndex = %d)\n",
			       prEventBssBeaconTimeout->ucBssIndex);
		}
	}

}

void nicEventUpdateNoaParams(IN struct ADAPTER *prAdapter,
			     IN struct WIFI_EVENT *prEvent)
{
	if (prAdapter->fgIsP2PRegistered) {
		struct EVENT_UPDATE_NOA_PARAMS *prEventUpdateNoaParam;

		prEventUpdateNoaParam = (struct EVENT_UPDATE_NOA_PARAMS *) (
						prEvent->aucBuffer);

		if (!bl_role_bss(prAdapter->prGlueInfo, prEventUpdateNoaParam->ucBssIndex) ||
		    prEventUpdateNoaParam->ucNoATimingCount >
		    ARRAY_SIZE(prEventUpdateNoaParam->arEventNoaTiming))
			return;
		if (GET_BSS_INFO_BY_INDEX(prAdapter,
				prEventUpdateNoaParam->ucBssIndex)->eNetworkType
					== NETWORK_TYPE_P2P) {

			p2pProcessEvent_UpdateNOAParam(prAdapter,
				prEventUpdateNoaParam->ucBssIndex,
				prEventUpdateNoaParam);
		} else {
			ASSERT(0);
		}
	}
}

void nicEventStaAgingTimeout(IN struct ADAPTER *prAdapter,
			     IN struct WIFI_EVENT *prEvent)
{
	if (prAdapter->fgDisStaAgingTimeoutDetection == FALSE) {
		struct EVENT_STA_AGING_TIMEOUT *prEventStaAgingTimeout;
		struct STA_RECORD *prStaRec;
		struct BSS_INFO *prBssInfo = (struct BSS_INFO *) NULL;

		prEventStaAgingTimeout = (struct EVENT_STA_AGING_TIMEOUT *)
					 (prEvent->aucBuffer);
		prStaRec = cnmGetStaRecByIndex(prAdapter,
			prEventStaAgingTimeout->ucStaRecIdx);
		if (!prStaRec || !bl_role_bss(prAdapter->prGlueInfo, prStaRec->ucBssIndex) ||
		    prAdapter->aprBssInfo[prStaRec->ucBssIndex]->eCurrentOPMode !=
			    OP_MODE_ACCESS_POINT)
			return;

		DBGLOG(NIC, INFO, "EVENT_ID_STA_AGING_TIMEOUT: STA[%u] "
		       MACSTR "\n",
		       prEventStaAgingTimeout->ucStaRecIdx,
		       MAC2STR(prStaRec->aucMacAddr));

		prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter,
						  prStaRec->ucBssIndex);

		bssRemoveClient(prAdapter, prBssInfo, prStaRec);

		if (prAdapter->fgIsP2PRegistered) {
			p2pFuncDisconnect(prAdapter, prBssInfo, prStaRec, FALSE,
					  REASON_CODE_DISASSOC_INACTIVITY);
		}

	}
	/* gDisStaAgingTimeoutDetection */
}

void nicEventApObssStatus(IN struct ADAPTER *prAdapter,
			  IN struct WIFI_EVENT *prEvent)
{
	if (bl_role_bss(prAdapter->prGlueInfo,
			((struct EVENT_AP_OBSS_STATUS *)prEvent->aucBuffer)->ucBssIndex))
		rlmHandleObssStatusEventPkt(prAdapter,
			(struct EVENT_AP_OBSS_STATUS *) prEvent->aucBuffer);
}

void nicEventRoamingStatus(IN struct ADAPTER *prAdapter,
			   IN struct WIFI_EVENT *prEvent)
{
	struct CMD_ROAMING_TRANSIT *prTransit;

	prTransit = (struct CMD_ROAMING_TRANSIT *) (
			    prEvent->aucBuffer);

	/* Default path */
	if (!IS_BSS_INDEX_AIS(prAdapter, prTransit->ucBssidx)) {
		DBGLOG(NIC, LOUD,
			"Use default, invalid index = %d\n",
			prTransit->ucBssidx);
		prTransit->ucBssidx = AIS_DEFAULT_INDEX;
	}

	roamingFsmProcessEvent(prAdapter, prTransit);
}

void nicEventSendDeauth(IN struct ADAPTER *prAdapter,
			IN struct WIFI_EVENT *prEvent)
{
	struct SW_RFB rSwRfb = {};

	DBGLOG(NIC, INFO, "%s\n", __func__);

	/* receive packets without StaRec */
	rSwRfb.pvHeader = (struct WLAN_MAC_HEADER *)prEvent->aucBuffer;
	if (authSendDeauthFrame(prAdapter, NULL, NULL, &rSwRfb,
			REASON_CODE_CLASS_3_ERR,
			(PFN_TX_DONE_HANDLER) NULL) == WLAN_STATUS_SUCCESS) {

		DBGLOG(RX, ERROR, "Send Deauth Error\n");
	}
}

void nicEventAddPkeyDone(IN struct ADAPTER *prAdapter,
			 IN struct WIFI_EVENT *prEvent)
{
	struct EVENT_ADD_KEY_DONE_INFO *prKeyDone;
	struct STA_RECORD *prStaRec = NULL;
	uint8_t ucKeyId;

	prKeyDone = (struct EVENT_ADD_KEY_DONE_INFO *) (
			    prEvent->aucBuffer);

	DBGLOG(RSN, INFO, "EVENT_ID_ADD_PKEY_DONE BSSIDX=%d " MACSTR
	       "\n",
	       prKeyDone->ucBSSIndex, MAC2STR(prKeyDone->aucStaAddr));

	if (prKeyDone->ucBSSIndex >= prAdapter->ucHwBssIdNum ||
	    (!IS_BSS_INDEX_AIS(prAdapter, prKeyDone->ucBSSIndex) &&
	     !bl_role_bss(prAdapter->prGlueInfo, prKeyDone->ucBSSIndex)))
		return;
	prStaRec = cnmGetStaRecByAddress(prAdapter,
					 prKeyDone->ucBSSIndex,
					 prKeyDone->aucStaAddr);

	if (!IS_BSS_INDEX_AIS(prAdapter, prKeyDone->ucBSSIndex)) {
		/* The firmware reports the exact BSS and peer at .text+61ae4.
		 * Only the AIS WEP path can fall back to a BSSID lookup. */
		if (!prStaRec || !prStaRec->fgIsInUse ||
		    prStaRec->ucBssIndex != prKeyDone->ucBSSIndex ||
		    !prStaRec->fgTransmitKeyExist ||
		    !bl_role_confirm(prAdapter->prGlueInfo->prDevHandler,
				     prKeyDone->aucStaAddr))
			return;
		bl8000_role_note(BL_ROLE_KEY_READY, 0);
	} else if (!prStaRec) {
		ucKeyId =
			aisGetAisSpecBssInfo(prAdapter,
			prKeyDone->ucBSSIndex)->ucKeyAlgorithmId;
		if ((ucKeyId == CIPHER_SUITE_WEP40)
		    || (ucKeyId == CIPHER_SUITE_WEP104)) {
			DBGLOG(RX, INFO, "WEP, ucKeyAlgorithmId= %d\n",
				ucKeyId);
			prStaRec = cnmGetStaRecByAddress(prAdapter,
					prKeyDone->ucBSSIndex,
					prAdapter->rWifiVar.arBssInfoPool[
					prKeyDone->ucBSSIndex].aucBSSID);
			if (!prStaRec) {
				DBGLOG(RX, INFO,
					"WEP, AddPKeyDone, ucBSSIndex %d, Addr "
					MACSTR ", StaRec is NULL\n",
					prKeyDone->ucBSSIndex,
					MAC2STR(prAdapter->rWifiVar
					.arBssInfoPool[prKeyDone->
					ucBSSIndex].aucBSSID));
			}
		} else {
			DBGLOG(RX, INFO,
			       "AddPKeyDone, ucBSSIndex %d, Addr "
			       MACSTR ", StaRec is NULL\n",
			       prKeyDone->ucBSSIndex,
			       MAC2STR(prKeyDone->aucStaAddr));
		}
	}
	if (prStaRec) {
		DBGLOG(RSN, INFO, "STA " MACSTR " Add Key Done!!\n",
		       MAC2STR(prStaRec->aucMacAddr));
		bl8000_join_note(BL_JOIN_KEY_DONE, 0);
		prStaRec->fgIsTxKeyReady = TRUE;
		qmUpdateStaRec(prAdapter, prStaRec);
	}

	if (prAdapter->fgIsPostponeTxEAPOLM3) {
		prAdapter->fgIsPostponeTxEAPOLM3 = FALSE;
		DBGLOG(RX, INFO,
			"[Passpoint] PTK is installed and ready!\n");
	}
}

void nicEventUpdateCoexPhyrate(IN struct ADAPTER *prAdapter,
			       IN struct WIFI_EVENT *prEvent)
{
	uint8_t i, j;
	struct EVENT_UPDATE_COEX_PHYRATE *prEventUpdateCoexPhyrate;

	ASSERT(prAdapter);

	DBGLOG(NIC, LOUD, "%s\n", __func__);

	prEventUpdateCoexPhyrate = (struct EVENT_UPDATE_COEX_PHYRATE
				    *)(prEvent->aucBuffer);

	/* This event indicate HW BSS, need to covert to SW BSS */
	for (i = 0; i < (prAdapter->ucHwBssIdNum + 1); i++) {
		for (j = 0; j < (MAX_BSSID_NUM + 1); j++) {
			if (prAdapter->aprBssInfo[j]->ucOwnMacIndex == i) {
				prAdapter->aprBssInfo[j]->u4CoexPhyRateLimit =
				  prEventUpdateCoexPhyrate->au4PhyRateLimit[i];

				DBGLOG_LIMITED(NIC, INFO,
				  "Coex:BSS[%d]R:%d, OwnMacID:%d\n", j,
				  prAdapter->aprBssInfo[j]->u4CoexPhyRateLimit,
				  prAdapter->aprBssInfo[j]->ucOwnMacIndex);
			}
		}
	}

	prAdapter->ucSmarGearSupportSisoOnly =
		prEventUpdateCoexPhyrate->ucSupportSisoOnly;
	prAdapter->ucSmartGearWfPathSupport =
		prEventUpdateCoexPhyrate->ucWfPathSupport;

	DBGLOG_LIMITED(NIC, INFO, "Smart Gear SISO:%d, WF:%d\n",
	       prAdapter->ucSmarGearSupportSisoOnly,
	       prAdapter->ucSmartGearWfPathSupport);
}

void nicEventUpdateCoexStatus(IN struct ADAPTER *prAdapter,
			      IN struct WIFI_EVENT *prEvent)
{
	struct EVENT_COEX_STATUS *prEventCoexStatus;
	struct STA_RECORD *prStaRec;
	struct BSS_DESC *prBssDesc;
	struct BSS_INFO *prBssInfo;
	struct CMD_ADDBA_REJECT rAddBaReject;

	enum ENUM_COEX_MODE eCoexMode = COEX_NONE_BT;
	uint32_t rStatus = WLAN_STATUS_SUCCESS;
	uint8_t ucBssIndex = AIS_DEFAULT_INDEX;
	bool fgIsBAND2G4Coex = FALSE;
	bool fgHitBlackList = FALSE;

	ASSERT(prAdapter);

	DBGLOG(NIC, LOUD, "%s\n", __func__);

	prEventCoexStatus = (struct EVENT_COEX_STATUS *)(prEvent->aucBuffer);

	eCoexMode = prEventCoexStatus->ucCoexMode;
	fgIsBAND2G4Coex = prEventCoexStatus->fgIsBAND2G4Coex;

	DBGLOG(NIC, TRACE, "[BTon:%d BTPrf:0x%x BTRssi=%d Mode:%d Flag:%d]\n",
	       prEventCoexStatus->ucBtOnOff,
	       prEventCoexStatus->u2BtProfile,
	       prEventCoexStatus->ucBtRssi,
	       prEventCoexStatus->ucCoexMode,
	       prEventCoexStatus->fgIsBAND2G4Coex);
	/*AIS only feature*/
	for (; ucBssIndex < KAL_AIS_NUM; ucBssIndex++) {
		prBssInfo = aisGetAisBssInfo(prAdapter, ucBssIndex);
		prBssDesc = aisGetTargetBssDesc(prAdapter, ucBssIndex);
		prStaRec = aisGetStaRecOfAP(prAdapter, ucBssIndex);
		if (!prBssInfo || !prStaRec || !prBssDesc)
			continue;
		fgHitBlackList = (bssGetIotApAction(prAdapter, prBssDesc) ==
				  WLAN_IOT_AP_COEX_DIS_RX_AMPDU);
		/**
		 * 1. Previouse mode is not TDD
		 * 2. Coex mode in Event = TDD
		 * 3. CoexFlag in Event is TRUE
		 * 4. Bss Band is 2G
		 * 5. BssDesc hit Blacklist
		 */
		if (prBssInfo->eCoexMode != COEX_TDD_MODE &&
		    eCoexMode == COEX_TDD_MODE &&
		    fgIsBAND2G4Coex == TRUE &&
		    prBssInfo->eBand == BAND_2G4 &&
		    fgHitBlackList == TRUE) {
			/*Set Rx BA size=1*/
			prAdapter->rWifiVar.ucRxHtBaSize = 1;
			prAdapter->rWifiVar.ucRxVhtBaSize = 1;
			cnmStaSendUpdateCmd(prAdapter, prStaRec, NULL, FALSE);
			rAddBaReject.fgEnable = TRUE;
			rAddBaReject.fgApply = TRUE;
			rStatus = wlanSendSetQueryCmd(prAdapter,
				CMD_ID_ADDBA_REJECT,
				TRUE, FALSE, FALSE, NULL, NULL,
				sizeof(struct CMD_ADDBA_REJECT),
				(uint8_t *) &rAddBaReject, NULL, 0);
			DBGLOG(NIC, INFO, "Set Rx BA size=1 [%u]\n", rStatus);
		} else if (prBssInfo->eCoexMode == COEX_TDD_MODE &&
			   eCoexMode != COEX_TDD_MODE &&
			   prBssInfo->eBand == BAND_2G4 &&
			   fgHitBlackList == TRUE) {
			/*restore Tx BA size setting*/
			prAdapter->rWifiVar.ucRxHtBaSize =
				WLAN_LEGACY_MAX_BA_SIZE;
			prAdapter->rWifiVar.ucRxVhtBaSize =
				WLAN_LEGACY_MAX_BA_SIZE;
			cnmStaSendUpdateCmd(prAdapter, prStaRec, NULL, FALSE);
			rAddBaReject.fgEnable = TRUE;
			rAddBaReject.fgApply = TRUE;
			rStatus = wlanSendSetQueryCmd(prAdapter,
				CMD_ID_ADDBA_REJECT,
				TRUE, FALSE, FALSE, NULL, NULL,
				sizeof(struct CMD_ADDBA_REJECT),
				(uint8_t *) &rAddBaReject, NULL, 0);
			DBGLOG(NIC, INFO, "Reset Rx BA size [%u]\n", rStatus);
		}
		/*Record current coex mode to Ais BssInfo*/
		prBssInfo->eCoexMode = eCoexMode;
	}

}

void nicCmdEventSetAddKey(IN struct ADAPTER *prAdapter,
		IN struct CMD_INFO *prCmdInfo, IN uint8_t *pucEventBuf)
{
	struct WIFI_CMD *prWifiCmd = NULL;
	struct CMD_802_11_KEY *prCmdKey = NULL;
	struct GLUE_INFO *prGlueInfo = NULL;
	struct GL_DETECT_REPLAY_INFO *prDetRplyInfo = NULL;

	ASSERT(prAdapter);
	ASSERT(prCmdInfo);

	if (prCmdInfo->fgIsOid) {
		/* Update Set Information Length */
		kalOidComplete(prAdapter->prGlueInfo,
			       prCmdInfo,
			       prCmdInfo->u4InformationBufferLength,
			       WLAN_STATUS_SUCCESS);
	}

	prGlueInfo = prAdapter->prGlueInfo;

	if (pucEventBuf) {
		prWifiCmd = (struct WIFI_CMD *) (pucEventBuf);
		prCmdKey = (struct CMD_802_11_KEY *) (prWifiCmd->aucBuffer);

		if (!IS_BSS_INDEX_AIS(prAdapter,
			prCmdKey->ucBssIdx))
			return;

		/* AIS only */
		if (!prCmdKey->ucKeyType &&
			prCmdKey->ucKeyId >= 0 && prCmdKey->ucKeyId < 4) {
			/* Only save data broadcast key info.
			*  ucKeyType == 1 means unicast key
			*  ucKeyId == 4 or ucKeyId == 5 means it is a PMF key
			*/
			prDetRplyInfo = aisGetDetRplyInfo(prAdapter,
				prCmdKey->ucBssIdx);

			prDetRplyInfo->ucCurKeyId = prCmdKey->ucKeyId;
			prDetRplyInfo->ucKeyType = prCmdKey->ucKeyType;
			prDetRplyInfo->arReplayPNInfo[
				prCmdKey->ucKeyId].fgRekey = TRUE;
			prDetRplyInfo->arReplayPNInfo[
				prCmdKey->ucKeyId].fgFirstPkt = TRUE;
			DBGLOG(NIC, TRACE,
				"[%d] Keyid is %d, ucKeyType is %d\n",
				prCmdKey->ucBssIdx,
				prCmdKey->ucKeyId, prCmdKey->ucKeyType);
		}
	}
}
void nicOidCmdTimeoutSetAddKey(IN struct ADAPTER *prAdapter,
			       IN struct CMD_INFO *prCmdInfo)
{
	ASSERT(prAdapter);

	DBGLOG(NIC, WARN, "Wlan setaddkey timeout.\n");
	if (prCmdInfo->fgIsOid)
		kalOidComplete(prAdapter->prGlueInfo, prCmdInfo,
			       0, WLAN_STATUS_FAILURE);

	if (prAdapter->fgIsPostponeTxEAPOLM3)
		prAdapter->fgIsPostponeTxEAPOLM3 = FALSE;
}

void nicEventHandleDelayBar(IN struct ADAPTER *prAdapter,
		      IN struct WIFI_EVENT *prEvent)
{
	struct EVENT_BAR_DELAY *prEventStoredBAR;
	struct SW_RFB *prRetSwRfb;
	struct QUE rReturnedQue;
	struct QUE *prReturnedQue;
	int i = 0;

	prEventStoredBAR = (struct EVENT_BAR_DELAY *)(
				prEvent->aucBuffer);

	if (unlikely(prEventStoredBAR == NULL)) {
		DBGLOG(NIC, WARN, "prEventStoredBAR is NULL\n");
		return;
	}

	if (unlikely(prEventStoredBAR->ucEvtVer != 0)) {
		DBGLOG(NIC, WARN, "not be handle, ucEvtVer:%u\n",
			prEventStoredBAR->ucEvtVer);
		return;
	}

	if (unlikely(prEventStoredBAR->ucBaNum >
		BAR_DELAY_INDICATION_BA_MAX)) {
		DBGLOG(NIC, WARN, "not be handle, ucBaNum:%u\n",
			prEventStoredBAR->ucBaNum);
		return;
	}

	prReturnedQue = &rReturnedQue;
	QUEUE_INITIALIZE(prReturnedQue);
	for (i = 0; i < prEventStoredBAR->ucBaNum; i++) {
		if (prEventStoredBAR->rBAR[i].ucTid >= CFG_RX_MAX_BA_TID_NUM)
			continue;
		/* always add 1 since cnt=0 for 1st stored in fw */
		prEventStoredBAR->rBAR[i].ucStoredBARCount++;

		DBGLOG(NIC, INFO,
			"[Id:StaId:Tid:SSN:StoredCnt]:[%d:%d:%d:%d:%d]\n",
			i,
			prEventStoredBAR->rBAR[i].ucStaRecIdx,
			prEventStoredBAR->rBAR[i].ucTid,
			prEventStoredBAR->rBAR[i].u2SSN,
			prEventStoredBAR->rBAR[i].ucStoredBARCount);

		qmHandleRxReorderWinShift(prAdapter,
			prEventStoredBAR->rBAR[i].ucStaRecIdx,
			prEventStoredBAR->rBAR[i].ucTid,
			prEventStoredBAR->rBAR[i].u2SSN,
			prReturnedQue);

		RX_ADD_CNT(&prAdapter->rRxCtrl, RX_BAR_DELAY_COUNT,
			prEventStoredBAR->rBAR[i].ucStoredBARCount
			);
	}

	if (QUEUE_IS_NOT_EMPTY(prReturnedQue)) {
		QM_TX_SET_NEXT_MSDU_INFO((struct SW_RFB *)
			QUEUE_GET_TAIL(prReturnedQue), NULL);
	}

	prRetSwRfb = (struct SW_RFB *) QUEUE_GET_HEAD(
				prReturnedQue);
	if (prRetSwRfb != NULL)
		nicRxIndicatePackets(prAdapter, prRetSwRfb);
}
