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
 ** Id: //Department/DaVinci/BRANCHES/MT6620_WIFI_DRIVER_V2_3/mgmt/aaa_fsm.c#3 $
 */

/*! \file   "aaa_fsm.c"
 *    \brief  This file defines the FSM for AAA MODULE.
 *
 *    This file defines the FSM for AAA MODULE.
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

void aaaFsmRunEventTxReqTimeOut(IN struct ADAPTER *prAdapter,
		IN unsigned long plParamPtr)
{
	struct STA_RECORD *prStaRec = (struct STA_RECORD *) plParamPtr;
	struct BSS_INFO *prBssInfo;

	if (!prStaRec)
		return;

	prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter, prStaRec->ucBssIndex);

	DBGLOG(AAA, LOUD,
		"EVENT-TIMER: TX REQ TIMEOUT, Current Time = %d\n",
		kalGetTimeTick());

	switch (prStaRec->eAuthAssocState) {
	case AAA_STATE_SEND_AUTH2:
		DBGLOG(AAA, ERROR,
			       "LOST EVENT ,Auth Tx done disappear for (%d)Ms\n",
			TU_TO_MSEC(TX_AUTHENTICATION_RESPONSE_TIMEOUT_TU));

		prStaRec->eAuthAssocState = AA_STATE_IDLE;

		/* NOTE(Kevin): Change to STATE_1 */
		cnmStaRecChangeState(prAdapter, prStaRec, STA_STATE_1);

			if (prBssInfo->eNetworkType == NETWORK_TYPE_P2P)
				p2pRoleFsmRunEventAAATxFail(prAdapter,
					prStaRec, prBssInfo);
		break;

	default:
		return;
	}

}				/* end of saaFsmRunEventTxReqTimeOut() */

/*---------------------------------------------------------------------------*/
/*!
 * @brief This function will process the Rx Auth Request Frame and then
 *        trigger AAA FSM.
 *
 * @param[in] prAdapter          Pointer to the Adapter structure.
 * @param[in] prSwRfb            Pointer to the SW_RFB_T structure.
 *
 * @return (none)
 */
/*---------------------------------------------------------------------------*/
void aaaFsmRunEventRxAuth(IN struct ADAPTER *prAdapter,
		IN struct SW_RFB *prSwRfb)
{
	struct BSS_INFO *prBssInfo = (struct BSS_INFO *) NULL;
	struct STA_RECORD *prStaRec = (struct STA_RECORD *) NULL;
	uint16_t u2StatusCode;
	u_int8_t fgReplyAuth = FALSE;
	struct WLAN_AUTH_FRAME *prAuthFrame = (struct WLAN_AUTH_FRAME *) NULL;

	ASSERT(prAdapter);

	do {
		prAuthFrame = (struct WLAN_AUTH_FRAME *) prSwRfb->pvHeader;

		DBGLOG(AAA, INFO,
			"SA: " MACSTR ", bssid: " MACSTR ", %d %d sta: %d\n",
			MAC2STR(prAuthFrame->aucSrcAddr),
			MAC2STR(prAuthFrame->aucBSSID),
			prAuthFrame->u2AuthTransSeqNo,
			prAuthFrame->u2AuthAlgNum,
			prSwRfb->ucStaRecIdx);

		prBssInfo = p2pFuncBSSIDFindBssInfo(prAdapter,
			prAuthFrame->aucBSSID);

		/* 4 <1> Check P2P network conditions */

		/* if (prBssInfo && prAdapter->fgIsP2PRegistered) */
		/* modify coding sytle to reduce indent */

		if (!prAdapter->fgIsP2PRegistered)
			goto bow_proc;

		if (prBssInfo && prBssInfo->fgIsNetActive) {

			/* 4 <1.1> Validate Auth Frame
			 * by Auth Algorithm/Transation Seq
			 */
			if (WLAN_STATUS_SUCCESS ==
				authProcessRxAuthFrame(prAdapter,
					prSwRfb,
					prBssInfo,
					&u2StatusCode)) {

				if (u2StatusCode == STATUS_CODE_SUCCESSFUL) {
					DBGLOG(AAA, TRACE,
						"process RxAuth status success\n");
					/* 4 <1.2> Validate Auth Frame
					 * for Network Specific Conditions
					 */
					fgReplyAuth = p2pFuncValidateAuth(
						prAdapter,
						prBssInfo,
						prSwRfb,
						&prStaRec,
						&u2StatusCode);

					if (prBssInfo->u4RsnSelectedAKMSuite ==
						RSN_AKM_SUITE_SAE)
						break;
					if (prBssInfo->u4RsnSelectedAKMSuite ==
						RSN_AKM_SUITE_OWE)
						break;

					/* AP PMF, if PMF connection,
					 * ignore Rx auth
					 */
					/* Certification 4.3.3.4 */

					if (prAdapter->rWifiVar
						.fgSapAuthPolicy ==
						P2P_AUTH_POLICY_RESET)
						DBGLOG(P2P, INFO,
							"Ignore PMF check\n");
					else if (rsnCheckBipKeyInstalled(
						prAdapter,
						prStaRec)) {
						DBGLOG(AAA, INFO,
							"Drop RxAuth\n");
						return;
					}
				} else {
					fgReplyAuth = TRUE;
				}
				break;
			}
		}

bow_proc:

		/* 4 <2> Check BOW network conditions */

		return;
	} while (FALSE);

	if (prStaRec) {
		/* update RCPI */
		ASSERT(prSwRfb->prRxStatusGroup3);
		prStaRec->ucRCPI = nicRxGetRcpiValueFromRxv(
			prAdapter,
			RCPI_MODE_MAX,
			prSwRfb);
	}
	/* 4 <3> Update STA_RECORD_T and
	 * reply Auth_2(Response to Auth_1) Frame
	 */
	if (fgReplyAuth) {

		if (prStaRec) {

			if (u2StatusCode == STATUS_CODE_SUCCESSFUL) {
				if (prStaRec->eAuthAssocState
					!= AA_STATE_IDLE) {

					DBGLOG(AAA, WARN,
						"Previous AuthAssocState (%d) != IDLE.\n",
						prStaRec->eAuthAssocState);
				}

				prStaRec->eAuthAssocState =
					AAA_STATE_SEND_AUTH2;
			} else {
				prStaRec->eAuthAssocState = AA_STATE_IDLE;

				/* NOTE(Kevin): Change to STATE_1 */
				cnmStaRecChangeState(prAdapter,
					prStaRec, STA_STATE_1);
			}

			/* Update the record join time. */
			GET_CURRENT_SYSTIME(&prStaRec->rUpdateTime);

			/* Update Station Record - Status/Reason Code */
			prStaRec->u2StatusCode = u2StatusCode;

			prStaRec->ucAuthAlgNum = prAuthFrame->u2AuthAlgNum;
		} else {
			/* NOTE(Kevin): We should have STA_RECORD_T
			 * if the status code was successful
			 */
			ASSERT(!(u2StatusCode == STATUS_CODE_SUCCESSFUL));
		}

		if (prBssInfo->u4RsnSelectedAKMSuite ==
			RSN_AKM_SUITE_SAE) {
			kalP2PIndicateRxMgmtFrame(prAdapter,
				prAdapter->prGlueInfo,
				prSwRfb,
				FALSE,
				(uint8_t)prBssInfo->u4PrivateData);
			DBGLOG(AAA, INFO, "Forward RxAuth\n");
			return;
		} else if (prBssInfo->u4RsnSelectedAKMSuite ==
			RSN_AKM_SUITE_OWE) {
			kalP2PIndicateRxMgmtFrame(prAdapter,
				prAdapter->prGlueInfo,
				prSwRfb,
				FALSE,
				(uint8_t)prBssInfo->u4PrivateData);
			DBGLOG(AAA, INFO, "[OWE] Forward RxAuth\n");
			return;
		}

		/* NOTE: Ignore the return status for AAA */
		/* 4 <4> Reply  Auth */
		authSendAuthFrame(prAdapter,
			prStaRec,
			prBssInfo->ucBssIndex,
			prSwRfb,
			AUTH_TRANSACTION_SEQ_2,
			u2StatusCode);

		/*sta_rec might be removed
		 * when client list full, skip timer setting
		 */
		/*
		 * check if prStaRec valid as authSendAuthFrame may free
		 * StaRec when TX resource is not enough
		 */
		if (prStaRec && prStaRec->fgIsInUse) {
			cnmTimerStopTimer(prAdapter,
				&prStaRec->rTxReqDoneOrRxRespTimer);
			/*ToDo:Init Timer to check get
			 * Auth Txdone avoid sta_rec not clear
			 */
			cnmTimerInitTimer(prAdapter,
				&prStaRec->rTxReqDoneOrRxRespTimer,
				(PFN_MGMT_TIMEOUT_FUNC)
				aaaFsmRunEventTxReqTimeOut,
				(unsigned long) prStaRec);

			cnmTimerStartTimer(prAdapter,
				&prStaRec->rTxReqDoneOrRxRespTimer,
				TU_TO_MSEC(
					TX_AUTHENTICATION_RESPONSE_TIMEOUT_TU));
		}

	} else if (prStaRec)
		cnmStaRecFree(prAdapter, prStaRec);
}				/* end of aaaFsmRunEventRxAuth() */

/*---------------------------------------------------------------------------*/
/*!
 * @brief This function will process
 *    the Rx (Re)Association Request Frame and then
 *    trigger AAA FSM.
 *
 * @param[in] prAdapter          Pointer to the Adapter structure.
 * @param[in] prSwRfb            Pointer to the SW_RFB_T structure.
 *
 * @retval WLAN_STATUS_SUCCESS           Always return success
 */
/*---------------------------------------------------------------------------*/
uint32_t aaaFsmRunEventRxAssoc(IN struct ADAPTER *prAdapter,
		IN struct SW_RFB *prSwRfb)
{
	struct BSS_INFO *prBssInfo;
	struct STA_RECORD *prStaRec = (struct STA_RECORD *) NULL;
	uint16_t u2StatusCode = STATUS_CODE_RESERVED;
	u_int8_t fgReplyAssocResp = FALSE;
	u_int8_t fgSendSAQ = FALSE;
	struct WLAN_ASSOC_REQ_FRAME *prAssocReqFrame =
			(struct WLAN_ASSOC_REQ_FRAME *) NULL;

	ASSERT(prAdapter);
	ASSERT(prSwRfb);

	do {
		prAssocReqFrame =
			(struct WLAN_ASSOC_REQ_FRAME *) prSwRfb->pvHeader;

		/* 4 <1> Check if we have the STA_RECORD_T
		 * for incoming Assoc Req
		 */
		prStaRec = cnmGetStaRecByIndex(prAdapter, prSwRfb->ucStaRecIdx);

		/* No Wtbl handling */
		if (!prStaRec) {
			secHandleNoWtbl(prAdapter, prSwRfb);
			prStaRec = prSwRfb->prStaRec;
		}

		/* We should have the corresponding Sta Record. */
		if ((!prStaRec) || (!prStaRec->fgIsInUse)) {
			/* Not to reply association response
			 * with failure code due to lack of STA_REC
			 */
			DBGLOG(AAA, TRACE,
				"get sta fail, wlan idx: %d, sta index: %d\n",
				prSwRfb->ucWlanIdx,
				prSwRfb->ucStaRecIdx);
			break;
		}

		DBGLOG(AAA, INFO,
			"SA: " MACSTR ", bssid: " MACSTR ", sta idx: %d\n",
			MAC2STR(prAssocReqFrame->aucSrcAddr),
			MAC2STR(prAssocReqFrame->aucBSSID),
			prSwRfb->ucStaRecIdx);

		if (!IS_CLIENT_STA(prStaRec)) {
			DBGLOG(AAA, ERROR,
				"error sta type, skip process rx assoc\n");
			break;
		}

		DBGLOG(AAA, TRACE,
			"RxAssoc enter ucStaState:%d, eAuthassocState:%d\n",
			prStaRec->ucStaState, prStaRec->eAuthAssocState);

		if (prStaRec->ucStaState == STA_STATE_3) {
			/* Do Reassocation */
		} else if ((prStaRec->ucStaState == STA_STATE_2) &&
			(prStaRec->eAuthAssocState == AAA_STATE_SEND_AUTH2)) {
			/* Normal case */
		} else {
			DBGLOG(AAA, WARN,
				"Previous AuthAssocState (%d) != SEND_AUTH2.\n",
				prStaRec->eAuthAssocState);

			/* Maybe Auth Response TX fail,
			 * but actually it success.
			 */
			cnmStaRecChangeState(prAdapter, prStaRec, STA_STATE_2);
		}

		/* update RCPI */
		ASSERT(prSwRfb->prRxStatusGroup3);
		prStaRec->ucRCPI =
			nicRxGetRcpiValueFromRxv(
				prAdapter, RCPI_MODE_MAX, prSwRfb);

		/* 4 <2> Check P2P network conditions */
		if ((prAdapter->fgIsP2PRegistered)
			&& (IS_STA_IN_P2P(prStaRec))) {

			prBssInfo =
				GET_BSS_INFO_BY_INDEX(prAdapter,
					prStaRec->ucBssIndex);

			if (prBssInfo->fgIsNetActive) {

				/* 4 <2.1> Validate Assoc Req Frame and
				 * get Status Code
				 */
				/* Check if for this BSSID */
				if (WLAN_STATUS_SUCCESS ==
				    assocProcessRxAssocReqFrame(prAdapter,
						prSwRfb, &u2StatusCode)) {

					if (u2StatusCode
						== STATUS_CODE_SUCCESSFUL) {
						/* 4 <2.2>
						 * Validate Assoc Req Frame
						 * for Network Specific
						 * Conditions
						 */
						fgReplyAssocResp =
						    p2pFuncValidateAssocReq(
								prAdapter,
								prSwRfb,
								(uint16_t *)
								&u2StatusCode);
					} else {
						fgReplyAssocResp = TRUE;
					}

					break;
				}
			}
		}

		/* 4 <3> Check BOW network conditions */

		return WLAN_STATUS_SUCCESS;	/* To release the SW_RFB_T */
	} while (FALSE);

	/* 4 <4> Update STA_RECORD_T and reply Assoc Resp Frame */
	if (fgReplyAssocResp) {
		uint16_t u2IELength;
		uint8_t *pucIE;

		cnmTimerStopTimer(prAdapter,
			&prStaRec->rTxReqDoneOrRxRespTimer);

		if ((((struct WLAN_ASSOC_REQ_FRAME *)
			(prSwRfb->pvHeader))->u2FrameCtrl & MASK_FRAME_TYPE) ==
		    MAC_FRAME_REASSOC_REQ) {

			u2IELength = prSwRfb->u2PacketLen -
			    (uint16_t)
			    OFFSET_OF(struct WLAN_REASSOC_REQ_FRAME,
			    aucInfoElem[0]);

			pucIE = ((struct WLAN_REASSOC_REQ_FRAME *)
				(prSwRfb->pvHeader))->aucInfoElem;
		} else {
			u2IELength = prSwRfb->u2PacketLen -
				(uint16_t)
				OFFSET_OF(struct WLAN_ASSOC_REQ_FRAME,
				aucInfoElem[0]);

			pucIE = ((struct WLAN_ASSOC_REQ_FRAME *)
				(prSwRfb->pvHeader))->aucInfoElem;
		}

		rlmProcessAssocReq(prAdapter, prSwRfb, pucIE, u2IELength);

		/* 4 <4.1> Assign Association ID */
		if (u2StatusCode == STATUS_CODE_SUCCESSFUL) {

			if ((prAdapter->fgIsP2PRegistered)
				&& (IS_STA_IN_P2P(prStaRec))) {
				prBssInfo =
					GET_BSS_INFO_BY_INDEX(prAdapter,
						prStaRec->ucBssIndex);
				if (p2pRoleFsmRunEventAAAComplete(prAdapter,
					prStaRec, prBssInfo)
					== WLAN_STATUS_SUCCESS) {
					prStaRec->u2AssocId =
						bssAssignAssocID(prStaRec);
					/* prStaRec->eAuthAssocState
					 * = AA_STATE_IDLE;
					 */
					/* NOTE(Kevin): for TX done */
					prStaRec->eAuthAssocState =
						AAA_STATE_SEND_ASSOC2;
					/* NOTE(Kevin):
					 * Method A:
					 * Change to STATE_3
					 * before handle TX Done
					 */
					/* cnmStaRecChangeState(prAdapter,
					 * prStaRec, STA_STATE_3);
					 */
				} else {
					/* Client List FULL. */
					u2StatusCode = STATUS_CODE_REQ_DECLINED;

					/* Invalid Association ID */
					prStaRec->u2AssocId = 0;

					/* If(Re)association fail,
					 * remove sta record and
					 * use class error to handle sta
					 */
					prStaRec->eAuthAssocState =
						AA_STATE_IDLE;

					/* NOTE(Kevin):
					 * Better to change state here,
					 * not at TX Done
					 */
					cnmStaRecChangeState(prAdapter,
						prStaRec, STA_STATE_2);
				}
			}

		} else {

			/* AP PMF */
			/* don't change state,
			 * just send assoc resp
			 * (NO need TX done, TIE + code30)
			 * and then SAQ
			 */
			if (u2StatusCode
				== STATUS_CODE_ASSOC_REJECTED_TEMPORARILY) {
				DBGLOG(AAA, INFO, "AP send SAQ\n");
				fgSendSAQ = TRUE;
			} else
			{
				/* Invalid Association ID */
				prStaRec->u2AssocId = 0;

				/* If (Re)association fail, remove sta record
				 * and use class error to handle sta
				 */
				prStaRec->eAuthAssocState = AA_STATE_IDLE;
				/* Remove from client list if it was previously
				 * associated
				 */
				if ((prStaRec->ucStaState > STA_STATE_1) &&
				     prAdapter->fgIsP2PRegistered &&
				     (IS_STA_IN_P2P(prStaRec))) {
					struct BSS_INFO *prBssInfo = NULL;

					prBssInfo = GET_BSS_INFO_BY_INDEX(
					    prAdapter,
					    prStaRec->ucBssIndex);
					if (prBssInfo) {
						DBGLOG(AAA, INFO,
						    "Remove client\n");
						bssRemoveClient(
						    prAdapter,
						    prBssInfo,
						    prStaRec);
					}
				}

				/* NOTE(Kevin):
				 * Better to change state here, not at TX Done
				 */
				cnmStaRecChangeState(prAdapter,
					prStaRec, STA_STATE_2);
			}
		}

		/* Update the record join time. */
		GET_CURRENT_SYSTIME(&prStaRec->rUpdateTime);

		/* Update Station Record - Status/Reason Code */
		prStaRec->u2StatusCode = u2StatusCode;

		/* NOTE: Ignore the return status for AAA */
		/* 4 <4.2> Reply  Assoc Resp */
		if (prBssInfo->u4RsnSelectedAKMSuite ==
			RSN_AKM_SUITE_OWE) {
			kalP2PIndicateRxMgmtFrame(prAdapter,
				prAdapter->prGlueInfo,
				prSwRfb,
				FALSE,
				(uint8_t)prBssInfo->u4PrivateData);
			DBGLOG(AAA, INFO, "[OWE] Forward RxAssoc\n");
		} else
			assocSendReAssocRespFrame(prAdapter, prStaRec);

		/* AP PMF */
		if (fgSendSAQ) {
			/* if PMF connection, and return code 30, send SAQ */
			rsnApStartSaQuery(prAdapter, prStaRec);
		}

	}

	return WLAN_STATUS_SUCCESS;

}				/* end of aaaFsmRunEventRxAssoc() */

/*---------------------------------------------------------------------------*/
/*!
 * @brief This function will handle TxDone(Auth2/AssocReq) Event of AAA FSM.
 *
 * @param[in] prAdapter      Pointer to the Adapter structure.
 * @param[in] prMsduInfo     Pointer to the MSDU_INFO_T.
 * @param[in] rTxDoneStatus  Return TX status of the Auth1/Auth3/AssocReq frame.
 *
 * @retval WLAN_STATUS_SUCCESS
 */
/*---------------------------------------------------------------------------*/
uint32_t
aaaFsmRunEventTxDone(IN struct ADAPTER *prAdapter,
		IN struct MSDU_INFO *prMsduInfo,
		IN enum ENUM_TX_RESULT_CODE rTxDoneStatus)
{
	struct STA_RECORD *prStaRec;
	struct BSS_INFO *prBssInfo;

	ASSERT(prAdapter);
	ASSERT(prMsduInfo);

	DBGLOG(AAA, INFO,
		"EVENT-TX DONE [status: %d][seq: %d]: Current Time = %d\n",
		rTxDoneStatus,
		prMsduInfo->ucTxSeqNum,
		kalGetTimeTick());

	prStaRec = cnmGetStaRecByIndex(prAdapter, prMsduInfo->ucStaRecIndex);

	/* For the case of replying ERROR STATUS CODE */
	if ((!prStaRec) || (!prStaRec->fgIsInUse))
		return WLAN_STATUS_SUCCESS;

	ASSERT(prStaRec->ucBssIndex <= prAdapter->ucHwBssIdNum);

	prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter, prStaRec->ucBssIndex);

	DBGLOG(AAA, TRACE, "TxDone ucStaState:%d, eAuthAssocState:%d\n",
		prStaRec->ucStaState, prStaRec->eAuthAssocState);

	switch (prStaRec->eAuthAssocState) {
	case AAA_STATE_SEND_AUTH2:
		/* Strictly check the outgoing frame is matched
		 * with current AA STATE
		 */
		if (authCheckTxAuthFrame(prAdapter,
			prMsduInfo, AUTH_TRANSACTION_SEQ_2)
			!= WLAN_STATUS_SUCCESS)
			break;

		cnmTimerStopTimer(prAdapter,
			&prStaRec->rTxReqDoneOrRxRespTimer);

		if (prStaRec->u2StatusCode == STATUS_CODE_SUCCESSFUL) {
			if (rTxDoneStatus == TX_RESULT_SUCCESS) {

				/* NOTE(Kevin):
				 * Change to STATE_2 at TX Done
				 */
				cnmStaRecChangeState(prAdapter,
					prStaRec, STA_STATE_2);
				/* Error handle if can not
				 * complete the ASSOC flow
				 */
				cnmTimerStartTimer(prAdapter,
					&prStaRec->rTxReqDoneOrRxRespTimer,
					TU_TO_MSEC(TX_ASSOCIATE_TIMEOUT_TU));
			} else {

				prStaRec->eAuthAssocState =
					AA_STATE_IDLE;

				/* NOTE(Kevin): Change to STATE_1 */
				cnmStaRecChangeState(prAdapter,
					prStaRec, STA_STATE_1);

				if (prBssInfo->eNetworkType
					== NETWORK_TYPE_P2P)
					p2pRoleFsmRunEventAAATxFail(
						prAdapter,
						prStaRec, prBssInfo);
			}

		}
		/* NOTE(Kevin): Ignore the TX Done Event of
		 * Auth Frame with Error Status Code
		 */

		break;

	case AAA_STATE_SEND_ASSOC2:
		{
			/* Strictly check the outgoing frame is matched
			 * with current SAA STATE
			 */
			if (assocCheckTxReAssocRespFrame(prAdapter,
				prMsduInfo) != WLAN_STATUS_SUCCESS)
				break;

			if (prStaRec->u2StatusCode == STATUS_CODE_SUCCESSFUL) {
				if (rTxDoneStatus == TX_RESULT_SUCCESS) {

					prStaRec->eAuthAssocState =
						AA_STATE_IDLE;

					/* NOTE(Kevin):
					 * Change to STATE_3 at TX Done
					 */
					if (prBssInfo->eNetworkType
						== NETWORK_TYPE_P2P)
						p2pRoleFsmRunEventAAASuccess(
							prAdapter,
							prStaRec,
							prBssInfo);

				} else {

					prStaRec->eAuthAssocState =
						AAA_STATE_SEND_AUTH2;

					/* NOTE(Kevin): Change to STATE_2 */
					cnmStaRecChangeState(prAdapter,
						prStaRec, STA_STATE_2);

					if (prBssInfo->eNetworkType
						== NETWORK_TYPE_P2P)
						p2pRoleFsmRunEventAAATxFail(
							prAdapter,
							prStaRec,
							prBssInfo);

				}
			}
			/* NOTE(Kevin): Ignore the TX Done Event of
			 * Auth Frame with Error Status Code
			 */
		}
		break;

	case AA_STATE_IDLE:
		/* 2013-08-27 frog:  Do nothing.
		 * Somtimes we may send Assoc Resp twice.
		 * (Rx Assoc Req before the first Assoc TX Done)
		 * The AssocState is changed to IDLE after first TX done.
		 * Free station record when IDLE is seriously wrong.
		 */
		/* 2017-01-12 Do nothing only when STA is in state 3 */
		/* Free the StaRec if found any unexpected status */
		if (prStaRec->ucStaState != STA_STATE_3)
			cnmStaRecFree(prAdapter, prStaRec);
		break;

	default:
		break;		/* Ignore other cases */
	}

	DBGLOG(AAA, TRACE, "TxDone end ucStaState:%d, eAuthAssocState:%d\n",
		prStaRec->ucStaState, prStaRec->eAuthAssocState);

	return WLAN_STATUS_SUCCESS;

}				/* end of aaaFsmRunEventTxDone() */

/* TODO(Kevin): following code will be modified and move to AIS FSM */
