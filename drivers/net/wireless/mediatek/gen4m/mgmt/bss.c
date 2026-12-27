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
 * Id: //Department/DaVinci/BRANCHES/MT6620_WIFI_DRIVER_V2_3/mgmt/bss.c#7
 */

/*! \file   "bss.c"
 *    \brief  This file contains the functions for creating BSS(AP)/IBSS(AdHoc)
 *
 *   This file contains the functions for BSS(AP)/IBSS(AdHoc).
 *   We may create a BSS/IBSS network, or merge with exist IBSS network
 *   and sending Beacon Frame or reply the Probe Response Frame
 *   for received Probe Request Frame.
 */

/******************************************************************************
 *                         C O M P I L E R   F L A G S
 ******************************************************************************
 */

/******************************************************************************
 *                    E X T E R N A L   R E F E R E N C E S
 ******************************************************************************
 */
/* BL8000 SOC5_0 station profile, adapted under GPLv2 from MediaTek
 * Gen4m, Motorola Mobility e98a79d085446a96344450da24282c2881fcef63.
 * Disabled interfaces are not registered by this built-in driver.
 */
#include "precomp.h"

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

const uint8_t *apucNetworkType[NETWORK_TYPE_NUM] = {
	(uint8_t *) "AIS",
	(uint8_t *) "P2P",
	(uint8_t *) "BOW",
	(uint8_t *) "MBSS"
};

const uint8_t *apucNetworkOpMode[] = {
	(uint8_t *) "INFRASTRUCTURE",
	(uint8_t *) "IBSS",
	(uint8_t *) "ACCESS_POINT",
	(uint8_t *) "P2P_DEVICE",
	(uint8_t *) "BOW",
	(uint8_t *) "NAN"
};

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

/******************************************************************************
 *                              F U N C T I O N S
 ******************************************************************************
 */
/*---------------------------------------------------------------------------*/
/* Routines for all Operation Modes                                          */
/*---------------------------------------------------------------------------*/

/*---------------------------------------------------------------------------*/
/*!
 * @brief This function will decide PHY type set of STA_RECORD_T by given
 *        BSS_DESC_T for Infrastructure or AdHoc Mode.
 *
 * @param[in] prAdapter              Pointer to the Adapter structure.
 * @param[in] prBssDesc              Received Beacon/ProbeResp from this STA
 * @param[out] prStaRec              StaRec to be decided PHY type set
 *
 * @retval   VOID
 */
/*---------------------------------------------------------------------------*/
void bssDetermineStaRecPhyTypeSet(IN struct ADAPTER *prAdapter,
				  IN struct BSS_DESC *prBssDesc,
				  OUT struct STA_RECORD *prStaRec)
{
	struct WIFI_VAR *prWifiVar = &prAdapter->rWifiVar;
	uint8_t ucHtOption = FEATURE_ENABLED;
	uint8_t ucVhtOption = FEATURE_ENABLED;
	struct BSS_INFO *prBssInfo;
	uint8_t ucHeOption = FEATURE_ENABLED;

	/* 802.11 AX blacklist */
	if (queryAxBlacklist(prAdapter, prBssDesc->aucBSSID,
			     prStaRec->ucBssIndex, BLACKLIST_AX_TO_AC)) {
		DBGLOG(BSS, INFO,
		    "BSSID " MACSTR " is in AX blacklist!\n",
		    MAC2STR(prBssDesc->aucBSSID));
		prStaRec->ucPhyTypeSet =
			prBssDesc->ucPhyTypeSet &= ~PHY_TYPE_BIT_HE;
	} else
		prStaRec->ucPhyTypeSet = prBssDesc->ucPhyTypeSet;

	prStaRec->ucVhtCapNumSoundingDimensions =
	    prBssDesc->ucVhtCapNumSoundingDimensions;
	prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter,
			prStaRec->ucBssIndex);

	/* Decide AIS PHY type set */
	if (prStaRec->eStaType == STA_TYPE_LEGACY_AP) {
		struct CONNECTION_SETTINGS *prConnSettings;
		enum ENUM_WEP_STATUS eEncStatus;

		prConnSettings =
			aisGetConnSettings(prAdapter, prStaRec->ucBssIndex);

		eEncStatus = prConnSettings->eEncStatus;

		if (!(eEncStatus == ENUM_ENCRYPTION3_ENABLED ||
		      eEncStatus == ENUM_ENCRYPTION3_KEY_ABSENT ||
		      eEncStatus == ENUM_ENCRYPTION_DISABLED ||
		      eEncStatus == ENUM_ENCRYPTION4_ENABLED ||
		      eEncStatus == ENUM_ENCRYPTION4_KEY_ABSENT
		     )) {
			DBGLOG(BSS, INFO,
			       "Ignore the HT/VHT Bit for TKIP as pairwise cipher configed!\n");
			prStaRec->ucPhyTypeSet &=
			    ~(PHY_TYPE_BIT_HT | PHY_TYPE_BIT_VHT);
			prStaRec->ucPhyTypeSet &= ~(PHY_TYPE_BIT_HE);
		}

		ucHtOption = prWifiVar->ucStaHt;
		ucVhtOption = prWifiVar->ucStaVht;
		if (fgEfuseCtrlAxOn == 1)
			ucHeOption = prWifiVar->ucStaHe;
	}
	/* Decide P2P GC PHY type set */

	/* Set HT/VHT capability from Feature Option */
	if (IS_FEATURE_DISABLED(ucHtOption))
		prStaRec->ucPhyTypeSet &= ~PHY_TYPE_BIT_HT;
	else if (IS_FEATURE_FORCE_ENABLED(ucHtOption))
		prStaRec->ucPhyTypeSet |= PHY_TYPE_BIT_HT;

	if (IS_FEATURE_DISABLED(ucVhtOption))
		prStaRec->ucPhyTypeSet &= ~PHY_TYPE_BIT_VHT;
	else if (IS_FEATURE_FORCE_ENABLED(ucVhtOption))
		prStaRec->ucPhyTypeSet |= PHY_TYPE_BIT_VHT;
	else if (prBssInfo->eBand == BAND_2G4 &&
		IS_FEATURE_DISABLED(prWifiVar->ucVhtIeIn2g)) {
		prStaRec->ucPhyTypeSet &= ~PHY_TYPE_BIT_VHT;
	}

	if (fgEfuseCtrlAxOn == 1) {
	if (IS_FEATURE_DISABLED(ucHeOption))
		prStaRec->ucPhyTypeSet &= ~PHY_TYPE_BIT_HE;
	else if (IS_FEATURE_FORCE_ENABLED(ucHeOption))
		prStaRec->ucPhyTypeSet |= PHY_TYPE_BIT_HE;
	}

	prStaRec->ucDesiredPhyTypeSet =
	    prStaRec->ucPhyTypeSet & prAdapter->rWifiVar.ucAvailablePhyTypeSet;

}

/*---------------------------------------------------------------------------*/
/*!
 * @brief This function will create or reset a STA_RECORD_T by given BSS_DESC_T
 *        for Infrastructure or AdHoc Mode.
 *
 * @param[in] prAdapter              Pointer to the Adapter structure.
 * @param[in] eStaType               Assign STA Type for this STA_RECORD_T
 * @param[in] eNetTypeIndex          Assign Net Type Index for this
 *                                   STA_RECORD_T
 * @param[in] prBssDesc              Received Beacon/ProbeResp from this STA
 *
 * @retval   Pointer to STA_RECORD_T
 */
/*---------------------------------------------------------------------------*/
struct STA_RECORD *bssCreateStaRecFromBssDesc(IN struct ADAPTER *prAdapter,
					      IN enum ENUM_STA_TYPE eStaType,
					      IN uint8_t ucBssIndex,
					      IN struct BSS_DESC *prBssDesc)
{
	struct STA_RECORD *prStaRec;
	uint8_t ucNonHTPhyTypeSet;
	struct CONNECTION_SETTINGS *prConnSettings;

	prConnSettings = aisGetConnSettings(prAdapter, ucBssIndex);

	/* 4 <1> Get a valid STA_RECORD_T */
	prStaRec =
	    cnmGetStaRecByAddress(prAdapter, ucBssIndex, prBssDesc->aucSrcAddr);
	if (!prStaRec) {
		prStaRec =
		    cnmStaRecAlloc(prAdapter, eStaType, ucBssIndex,
				   prBssDesc->aucSrcAddr);

		if (!prStaRec) {
			DBGLOG(BSS, WARN,
			       "STA_REC entry is full, cannot acquire new entry for ["
			       MACSTR "]!!\n", MAC2STR(prBssDesc->aucSrcAddr));
			return NULL;
		}

		prStaRec->ucStaState = STA_STATE_1;
		prStaRec->ucJoinFailureCount = 0;
		/* TODO(Kevin): If this is an old entry,
		 * we may also reset the ucJoinFailureCount to 0.
		 */
	}
	/* 4 <2> Update information from BSS_DESC_T to current P_STA_RECORD_T */
	prStaRec->u2CapInfo = prBssDesc->u2CapInfo;

	prStaRec->u2OperationalRateSet = prBssDesc->u2OperationalRateSet;
	prStaRec->u2BSSBasicRateSet = prBssDesc->u2BSSBasicRateSet;

	bssDetermineStaRecPhyTypeSet(prAdapter, prBssDesc, prStaRec);

	ucNonHTPhyTypeSet =
	    prStaRec->ucDesiredPhyTypeSet & PHY_TYPE_SET_802_11ABG;

	/* Check for Target BSS's non HT Phy Types */
	if (ucNonHTPhyTypeSet) {

		if (ucNonHTPhyTypeSet & PHY_TYPE_BIT_ERP) {
			prStaRec->ucNonHTBasicPhyType = PHY_TYPE_ERP_INDEX;
		} else if (ucNonHTPhyTypeSet & PHY_TYPE_BIT_OFDM) {
			prStaRec->ucNonHTBasicPhyType = PHY_TYPE_OFDM_INDEX;
		} else {/* if (ucNonHTPhyTypeSet & PHY_TYPE_HR_DSSS_INDEX) */

			prStaRec->ucNonHTBasicPhyType = PHY_TYPE_HR_DSSS_INDEX;
		}

		prStaRec->fgHasBasicPhyType = TRUE;
	} else {
		/* Use mandatory for 11N only BSS */
		{
			/* TODO(Kevin): which value should we set
			 *    for 11n ? ERP ?
			 */
			prStaRec->ucNonHTBasicPhyType = PHY_TYPE_HR_DSSS_INDEX;
		}

		prStaRec->fgHasBasicPhyType = FALSE;
	}

	/* Update non HT Desired Rate Set */
	prStaRec->u2DesiredNonHTRateSet =
	    (prStaRec->
	     u2OperationalRateSet & prConnSettings->u2DesiredNonHTRateSet);

	/* 4 <3> Update information from BSS_DESC_T to current P_STA_RECORD_T */
	if (IS_AP_STA(prStaRec)) {
		/* do not need to parse IE for DTIM,
		 * which have been parsed before inserting into struct BSS_DESC
		 */
		if (prBssDesc->ucDTIMPeriod)
			prStaRec->ucDTIMPeriod = prBssDesc->ucDTIMPeriod;
		else
			prStaRec->ucDTIMPeriod = 0;
		/* Means that TIM was not parsed. */

	}
	/* 4 <4> Update default value */
	prStaRec->fgDiagnoseConnection = FALSE;

	/* 4 <5> Update default value for other Modules */
	/* Determine WMM related parameters for STA_REC */
	mqmProcessScanResult(prAdapter, prBssDesc, prStaRec);

	/* 4 <6> Update Tx Rate */
	/* Update default Tx rate */
	nicTxUpdateStaRecDefaultRate(prAdapter, prStaRec);

	return prStaRec;

}				/* end of bssCreateStaRecFromBssDesc() */

/*---------------------------------------------------------------------------*/
/*!
 * @brief This function will compose the Null Data frame.
 *
 * @param[in] prAdapter              Pointer to the Adapter structure.
 * @param[in] pucBuffer              Pointer to the frame buffer.
 * @param[in] prStaRec               Pointer to the STA_RECORD_T.
 *
 * @return (none)
 */
/*---------------------------------------------------------------------------*/
void bssComposeNullFrame(IN struct ADAPTER *prAdapter, IN uint8_t *pucBuffer,
			 IN struct STA_RECORD *prStaRec)
{
	struct WLAN_MAC_HEADER *prNullFrame;
	struct BSS_INFO *prBssInfo;
	uint16_t u2FrameCtrl;
	uint8_t ucBssIndex;

	ucBssIndex = prStaRec->ucBssIndex;
	prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter, ucBssIndex);
	prNullFrame = (struct WLAN_MAC_HEADER *)pucBuffer;

	/* 4 <1> Decide the Frame Control Field */
	u2FrameCtrl = MAC_FRAME_NULL;

	if (IS_AP_STA(prStaRec)) {
		u2FrameCtrl |= MASK_FC_TO_DS;

		if (prStaRec->fgSetPwrMgtBit)
			u2FrameCtrl |= MASK_FC_PWR_MGT;

	} else if (IS_CLIENT_STA(prStaRec)) {
		u2FrameCtrl |= MASK_FC_FROM_DS;
	} else if (IS_DLS_STA(prStaRec)) {
		/* TODO(Kevin) */
	} else {
		/* NOTE(Kevin): We won't send Null frame for IBSS */
		ASSERT(0);
		return;
	}

	/* 4 <2> Compose the Null frame */
	/* Fill the Frame Control field. */
	/* WLAN_SET_FIELD_16(&prNullFrame->u2FrameCtrl, u2FrameCtrl); */
	prNullFrame->u2FrameCtrl = u2FrameCtrl;
	/* NOTE(Kevin): Optimized for ARM */

	/* Fill the Address 1 field with Target Peer Address. */
	COPY_MAC_ADDR(prNullFrame->aucAddr1, prStaRec->aucMacAddr);

	/* Fill the Address 2 field with our MAC Address. */
	COPY_MAC_ADDR(prNullFrame->aucAddr2, prBssInfo->aucOwnMacAddr);

	/* Fill the Address 3 field with Target BSSID. */
	COPY_MAC_ADDR(prNullFrame->aucAddr3, prBssInfo->aucBSSID);

	/* Clear the SEQ/FRAG_NO field(HW won't overide the FRAG_NO,
	 * so we need to clear it).
	 */
	prNullFrame->u2SeqCtrl = 0;

	return;

}				/* end of bssComposeNullFrameHeader() */

/*---------------------------------------------------------------------------*/
/*!
 * @brief This function will compose the QoS Null Data frame.
 *
 * @param[in] prAdapter              Pointer to the Adapter structure.
 * @param[in] pucBuffer              Pointer to the frame buffer.
 * @param[in] prStaRec               Pointer to the STA_RECORD_T.
 * @param[in] ucUP                   User Priority.
 * @param[in] fgSetEOSP              Set the EOSP bit.
 *
 * @return (none)
 */
/*---------------------------------------------------------------------------*/
void
bssComposeQoSNullFrame(IN struct ADAPTER *prAdapter,
		       IN uint8_t *pucBuffer, IN struct STA_RECORD *prStaRec,
		       IN uint8_t ucUP, IN u_int8_t fgSetEOSP)
{
	struct WLAN_MAC_HEADER_QOS *prQoSNullFrame;
	struct BSS_INFO *prBssInfo;
	uint16_t u2FrameCtrl;
	uint16_t u2QosControl;
	uint8_t ucBssIndex;

	ucBssIndex = prStaRec->ucBssIndex;
	prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter, ucBssIndex);
	prQoSNullFrame = (struct WLAN_MAC_HEADER_QOS *)pucBuffer;

	/* 4 <1> Decide the Frame Control Field */
	u2FrameCtrl = MAC_FRAME_QOS_NULL;

	if (IS_AP_STA(prStaRec)) {
		u2FrameCtrl |= MASK_FC_TO_DS;

		if (prStaRec->fgSetPwrMgtBit)
			u2FrameCtrl |= MASK_FC_PWR_MGT;

	} else if (IS_CLIENT_STA(prStaRec)) {
		u2FrameCtrl |= MASK_FC_FROM_DS;
	} else if (IS_DLS_STA(prStaRec)) {
		/* TODO(Kevin) */
	} else {
		/* NOTE(Kevin): We won't send QoS Null frame for IBSS */
		ASSERT(0);
		return;
	}

	/* 4 <2> Compose the QoS Null frame */
	/* Fill the Frame Control field. */
	/* WLAN_SET_FIELD_16(&prQoSNullFrame->u2FrameCtrl, u2FrameCtrl); */
	prQoSNullFrame->u2FrameCtrl = u2FrameCtrl;
	/* NOTE(Kevin): Optimized for ARM */

	/* Fill the Address 1 field with Target Peer Address. */
	COPY_MAC_ADDR(prQoSNullFrame->aucAddr1, prStaRec->aucMacAddr);

	/* Fill the Address 2 field with our MAC Address. */
	COPY_MAC_ADDR(prQoSNullFrame->aucAddr2, prBssInfo->aucOwnMacAddr);

	/* Fill the Address 3 field with Target BSSID. */
	COPY_MAC_ADDR(prQoSNullFrame->aucAddr3, prBssInfo->aucBSSID);

	/* Clear the SEQ/FRAG_NO field(HW won't overide the FRAG_NO,
	 * so we need to clear it).
	 */
	prQoSNullFrame->u2SeqCtrl = 0;

	u2QosControl = (uint16_t) (ucUP & WMM_QC_UP_MASK);

	if (fgSetEOSP)
		u2QosControl |= WMM_QC_EOSP;

	/* WLAN_SET_FIELD_16(&prQoSNullFrame->u2QosCtrl, u2QosControl); */
	prQoSNullFrame->u2QosCtrl = u2QosControl;
	/* NOTE(Kevin): Optimized for ARM */

	return;

}				/* end of bssComposeQoSNullFrameHeader() */

/*---------------------------------------------------------------------------*/
/*!
 * @brief Send the Null Frame
 *
 * @param[in] prAdapter          Pointer to the Adapter structure.
 * @param[in] prStaRec           Pointer to the STA_RECORD_T
 * @param[in] pfTxDoneHandler    TX Done call back function
 *
 * @retval WLAN_STATUS_RESOURCE  No available resources to send frame.
 * @retval WLAN_STATUS_SUCCESS   Succe]ss.
 */
/*---------------------------------------------------------------------------*/
uint32_t
bssSendNullFrame(IN struct ADAPTER *prAdapter, IN struct STA_RECORD *prStaRec,
		 IN PFN_TX_DONE_HANDLER pfTxDoneHandler)
{
	struct MSDU_INFO *prMsduInfo;
	uint16_t u2EstimatedFrameLen;

	/* 4 <1> Allocate a PKT_INFO_T for Null Frame */
	/* Init with MGMT Header Length */
	u2EstimatedFrameLen = MAC_TX_RESERVED_FIELD + WLAN_MAC_HEADER_LEN;

	/* Allocate a MSDU_INFO_T */
	prMsduInfo = cnmMgtPktAlloc(prAdapter, u2EstimatedFrameLen);
	if (prMsduInfo == NULL) {
		DBGLOG(BSS, WARN, "No PKT_INFO_T for sending Null Frame.\n");
		return WLAN_STATUS_RESOURCES;
	}
	/* 4 <2> Compose Null frame in MSDU_INfO_T. */
	bssComposeNullFrame(prAdapter,
			    (uint8_t *) ((unsigned long)prMsduInfo->prPacket +
					 MAC_TX_RESERVED_FIELD), prStaRec);
	TX_SET_MMPDU(prAdapter,
		     prMsduInfo,
		     prStaRec->ucBssIndex,
		     prStaRec->ucIndex, WLAN_MAC_HEADER_LEN,
		     WLAN_MAC_HEADER_LEN, pfTxDoneHandler, MSDU_RATE_MODE_AUTO);

	/* 4 <4> Inform TXM  to send this Null frame. */
	nicTxEnqueueMsdu(prAdapter, prMsduInfo);

	return WLAN_STATUS_SUCCESS;

}				/* end of bssSendNullFrame() */

/*---------------------------------------------------------------------------*/
/*!
 * @brief Send the QoS Null Frame
 *
 * @param[in] prAdapter          Pointer to the Adapter structure.
 * @param[in] prStaRec           Pointer to the STA_RECORD_T
 * @param[in] pfTxDoneHandler    TX Done call back function
 *
 * @retval WLAN_STATUS_RESOURCE  No available resources to send frame.
 * @retval WLAN_STATUS_SUCCESS   Success.
 */
/*---------------------------------------------------------------------------*/
uint32_t
bssSendQoSNullFrame(IN struct ADAPTER *prAdapter,
		    IN struct STA_RECORD *prStaRec, IN uint8_t ucUP,
		    IN PFN_TX_DONE_HANDLER pfTxDoneHandler)
{
	struct MSDU_INFO *prMsduInfo;
	uint16_t u2EstimatedFrameLen;

	/* 4 <1> Allocate a PKT_INFO_T for Null Frame */
	/* Init with MGMT Header Length */
	u2EstimatedFrameLen = MAC_TX_RESERVED_FIELD + WLAN_MAC_HEADER_QOS_LEN;

	/* Allocate a MSDU_INFO_T */
	prMsduInfo = cnmMgtPktAlloc(prAdapter, u2EstimatedFrameLen);
	if (prMsduInfo == NULL) {
		DBGLOG(BSS, WARN, "No PKT_INFO_T for sending Null Frame.\n");
		return WLAN_STATUS_RESOURCES;
	}
	/* 4 <2> Compose Null frame in MSDU_INfO_T. */
	bssComposeQoSNullFrame(prAdapter,
			       (uint8_t
				*) ((unsigned long)(prMsduInfo->prPacket) +
				    MAC_TX_RESERVED_FIELD), prStaRec, ucUP,
			       FALSE);

	TX_SET_MMPDU(prAdapter,
		     prMsduInfo,
		     prStaRec->ucBssIndex,
		     prStaRec->ucIndex,
		     WLAN_MAC_HEADER_QOS_LEN, WLAN_MAC_HEADER_QOS_LEN,
		     pfTxDoneHandler, MSDU_RATE_MODE_AUTO);

	/* 4 <4> Inform TXM  to send this Null frame. */
	nicTxEnqueueMsdu(prAdapter, prMsduInfo);

	return WLAN_STATUS_SUCCESS;

}				/* end of bssSendQoSNullFrame() */

void bssCreateStaRecFromAuth(IN struct ADAPTER *prAdapter)
{

}

void bssUpdateStaRecFromAssocReq(IN struct ADAPTER *prAdapter)
{

}

int8_t bssGetRxNss(IN struct ADAPTER *prAdapter,
	IN struct BSS_DESC *prBssDesc)
{
	uint8_t  ucIeByte = 0;
	int8_t   ucBssNss = 0;
	uint8_t  *pucRxMcsBitMaskIe;
	const uint8_t *pucIe;

	if (!prAdapter || !prBssDesc) {
		DBGLOG(BSS, INFO, "GetRxNss Param Error!\n");
		return -EINVAL;
	}

	pucIe = kalFindIeMatchMask(
		ELEM_ID_HT_CAP,
		&prBssDesc->aucIEBuf[0],
		prBssDesc->u2IELength,
		NULL, 0, 0, NULL);

	if (!pucIe)
		return 1;

	pucRxMcsBitMaskIe =
		&((struct IE_HT_CAP *)pucIe)->
		rSupMcsSet.aucRxMcsBitmask[0];
	do {
		ucIeByte = pucRxMcsBitMaskIe[ucBssNss];
		if (ucIeByte)
			ucBssNss++;
		if (ucBssNss == 8)
			return ucBssNss;
	} while (ucIeByte != 0);

	return ucBssNss;
}

void bssProcessErTxModeEvent(IN struct ADAPTER *prAdapter,
	IN struct WIFI_EVENT *prEvent)
{
	struct BSS_INFO *prBssInfo;
	struct EVENT_ER_TX_MODE *prErTxMode;

	prErTxMode = (struct EVENT_ER_TX_MODE *) (prEvent->aucBuffer);
	prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter, prErTxMode->ucBssInfoIdx);

	prBssInfo->ucErMode = prErTxMode->ucErMode;

	DBGLOG_LIMITED(BSS, WARN,
		"Receive ER Tx mode event,BSS[%d],Mode[0x%x]\n",
		prErTxMode->ucBssInfoIdx, prErTxMode->ucErMode);
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief get IOT AP handle action.
 *
 * @param[in] prBssDesc
 *
 * @return ENUM_WLAN_IOT_AP_HANDLE_ACTION
 */
/*----------------------------------------------------------------------------*/
uint32_t bssGetIotApAction(IN struct ADAPTER *prAdapter,
	IN struct BSS_DESC *prBssDesc)
{
	uint8_t  ucCnt = 0;
	int8_t   ucBssNss;
	uint8_t  *pucMask;
	uint16_t u2MatchFlag;
	const  uint8_t *pucIes;
	const  uint8_t *pucIe;
	struct WLAN_IOT_AP_RULE_T *prIotApRule;

	if (!prAdapter || !prBssDesc) {
		DBGLOG(BSS, INFO, "GetIotApAction Param Error!\n");
		return -EINVAL;
	}
	/*To make sure one Bss only parse once*/
	if (prBssDesc->fgIotApActionValid)
		return prBssDesc->ucIotApAct;

	prBssDesc->fgIotApActionValid = TRUE;
	prBssDesc->ucIotApAct = WLAN_IOT_AP_VOID;

	pucIes = &prBssDesc->aucIEBuf[0];
	for (ucCnt = 0; ucCnt < CFG_IOT_AP_RULE_MAX_CNT; ucCnt++) {
		prIotApRule = &prAdapter->rIotApRule[ucCnt];
		u2MatchFlag = prIotApRule->u2MatchFlag;

		/*No need to match empty rule*/
		if (prIotApRule->u2MatchFlag == 0)
			continue;

		/*Check if default rule is allowed*/
		if (!prAdapter->rWifiVar.fgEnDefaultIotApRule &&
			(prIotApRule->ucVersion & BIT(7)))
			continue;

		/*Match Vendor OUI*/
		if (u2MatchFlag & BIT(WLAN_IOT_AP_FG_OUI)) {
			pucIe = kalFindIeMatchMask(
				WLAN_EID_VENDOR_SPECIFIC,
				pucIes, prBssDesc->u2IELength,
				prIotApRule->aVendorOui,
				MAC_OUI_LEN, 2, NULL);
			if (!pucIe)
				continue;
			/*Match!, Fall through*/
		}

		/*Match Vendor Data rule*/
		if (u2MatchFlag & BIT(WLAN_IOT_AP_FG_DATA)) {
			pucMask =
				u2MatchFlag & BIT(WLAN_IOT_AP_FG_DATA_MASK) ?
				&prIotApRule->aVendorDataMask[0] : NULL;
			pucIe = kalFindIeMatchMask(
				WLAN_EID_VENDOR_SPECIFIC,
				pucIes, prBssDesc->u2IELength,
				prIotApRule->aVendorData,
				prIotApRule->ucDataLen, 5, pucMask);
			if (!pucIe)
				continue;
			/*Match!, Fall through*/
		}

		/*Match BSSID rule*/
		if (u2MatchFlag & BIT(WLAN_IOT_AP_FG_BSSID)) {
			pucMask =
				u2MatchFlag & BIT(WLAN_IOT_AP_FG_BSSID_MASK) ?
				&prIotApRule->aBssidMask[0] : NULL;
			if (kalMaskMemCmp(&prBssDesc->aucBSSID,
				&prIotApRule->aBssid,
				pucMask,
				MAC_ADDR_LEN))
				continue;
			/*Match!, Fall through*/
		}

		/*Match Rx NSS rule*/
		if (u2MatchFlag & BIT(WLAN_IOT_AP_FG_NSS)) {
			ucBssNss = bssGetRxNss(prAdapter, prBssDesc);
			if (ucBssNss < 0)
				DBGLOG(BSS, TRACE,
					"IOTAP Nss=%d invalid", ucBssNss);
			if (ucBssNss != prIotApRule->ucNss)
				continue;
			/*Match!, Fall through*/
		}

		/*Match HT type rule*/
		if (u2MatchFlag & BIT(WLAN_IOT_AP_FG_HT)) {
			if (prBssDesc->fgIsVHTPresent) {
				if (prIotApRule->ucHtType != 2)
					continue;
			} else if (prBssDesc->fgIsHTPresent) {
				if (prIotApRule->ucHtType != 1)
					continue;
			} else {
				if (prIotApRule->ucHtType != 0)
					continue;
			}
			/*Matched, Fall through*/
		}

		/*Match Band Rule*/
		if (u2MatchFlag & BIT(WLAN_IOT_AP_FG_BAND)) {
			if (prBssDesc->eBand != prIotApRule->ucBand)
				continue;
			/*Matched, Fall through*/
		}
		/*All match, set the actions*/
		prBssDesc->ucIotApAct = prIotApRule->ucAction;
	}
	return prBssDesc->ucIotApAct;
}
