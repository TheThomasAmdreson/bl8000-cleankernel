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
 * Id: //Department/DaVinci/BRANCHES/MT6620_WIFI_DRIVER_V2_3/mgmt/cnm_mem.c#2
 */

/*! \file   "cnm_mem.c"
 *    \brief  This file contain the management function of packet buffers and
 *    generic memory alloc/free functioin for mailbox message.
 *
 *    A data packet has a fixed size of buffer, but a management
 *    packet can be equipped with a variable size of buffer.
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

static uint8_t *apucStaRecType[STA_TYPE_INDEX_NUM] = {
	(uint8_t *) "LEGACY",
	(uint8_t *) "P2P",
	(uint8_t *) "BOW"
};

static uint8_t *apucStaRecRole[STA_ROLE_INDEX_NUM] = {
	(uint8_t *) "ADHOC",
	(uint8_t *) "CLIENT",
	(uint8_t *) "AP",
	(uint8_t *) "DLS"
};

/*******************************************************************************
 *                                 M A C R O S
 *******************************************************************************
 */

/*******************************************************************************
 *                   F U N C T I O N   D E C L A R A T I O N S
 *******************************************************************************
 */
static void cnmStaRoutinesForAbort(struct ADAPTER *prAdapter,
	struct STA_RECORD *prStaRec);

static void cnmStaRecHandleEventPkt(struct ADAPTER *prAdapter,
	struct CMD_INFO *prCmdInfo, uint8_t *pucEventBuf);

static void
cnmStaSendRemoveCmd(struct ADAPTER *prAdapter,
	enum ENUM_STA_REC_CMD_ACTION eActionType, uint8_t ucStaRecIndex,
	uint8_t ucBssIndex);

static void cnmStaRecCmdHeContentFill(
	struct STA_RECORD *prStaRec,
	struct CMD_UPDATE_STA_RECORD *prCmdContent);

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
struct MSDU_INFO *cnmPktAllocWrapper(struct ADAPTER *prAdapter,
	uint32_t u4Length, uint8_t *pucStr)
{
	struct MSDU_INFO *prMsduInfo;

	prMsduInfo = cnmPktAlloc(prAdapter, u4Length);
	log_dbg(MEM, LOUD, "Alloc MSDU_INFO[0x%p] by [%s]\n",
		prMsduInfo, pucStr);

	return prMsduInfo;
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
void cnmPktFreeWrapper(struct ADAPTER *prAdapter, struct MSDU_INFO *prMsduInfo,
	uint8_t *pucStr)
{
	log_dbg(MEM, LOUD, "Free MSDU_INFO[0x%p] by [%s]\n",
		prMsduInfo, pucStr);

	cnmPktFree(prAdapter, prMsduInfo);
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
struct MSDU_INFO *cnmPktAlloc(struct ADAPTER *prAdapter, uint32_t u4Length)
{
	struct MSDU_INFO *prMsduInfo;
	struct QUE *prQueList;

	KAL_SPIN_LOCK_DECLARATION();

	ASSERT(prAdapter);
	prQueList = &prAdapter->rTxCtrl.rFreeMsduInfoList;

	/* Get a free MSDU_INFO_T */
	KAL_ACQUIRE_SPIN_LOCK(prAdapter, SPIN_LOCK_TX_MSDU_INFO_LIST);
	QUEUE_REMOVE_HEAD(prQueList, prMsduInfo, struct MSDU_INFO *);
	KAL_RELEASE_SPIN_LOCK(prAdapter, SPIN_LOCK_TX_MSDU_INFO_LIST);

	if (prMsduInfo) {
		if (u4Length) {
			prMsduInfo->prPacket = cnmMemAlloc(prAdapter,
				RAM_TYPE_BUF, u4Length);
			prMsduInfo->eSrc = TX_PACKET_MGMT;

			if (prMsduInfo->prPacket == NULL) {
				KAL_ACQUIRE_SPIN_LOCK(prAdapter,
					SPIN_LOCK_TX_MSDU_INFO_LIST);
				QUEUE_INSERT_TAIL(prQueList,
					&prMsduInfo->rQueEntry);
				KAL_RELEASE_SPIN_LOCK(prAdapter,
					SPIN_LOCK_TX_MSDU_INFO_LIST);
				prMsduInfo = NULL;
			}
		} else {
			prMsduInfo->prPacket = NULL;
		}
	}

	return prMsduInfo;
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
void cnmPktFree(struct ADAPTER *prAdapter, struct MSDU_INFO *prMsduInfo)
{
	struct QUE *prQueList;

	KAL_SPIN_LOCK_DECLARATION();

	ASSERT(prAdapter);

	if (!prMsduInfo)
		return;

	prQueList = &prAdapter->rTxCtrl.rFreeMsduInfoList;

	/* ASSERT(prMsduInfo->prPacket); */
	if (prMsduInfo->prPacket) {
		cnmMemFree(prAdapter, prMsduInfo->prPacket);
		prMsduInfo->prPacket = NULL;
	}

	KAL_ACQUIRE_SPIN_LOCK(prAdapter, SPIN_LOCK_TX_MSDU_INFO_LIST);
	QUEUE_INSERT_TAIL(prQueList, &prMsduInfo->rQueEntry);
	KAL_RELEASE_SPIN_LOCK(prAdapter, SPIN_LOCK_TX_MSDU_INFO_LIST);
}

/*----------------------------------------------------------------------------*/
/*!
 * \brief This function is used to initial the MGMT/MSG memory pool.
 *
 * \param (none)
 *
 * \return (none)
 */
/*----------------------------------------------------------------------------*/
void cnmMemInit(struct ADAPTER *prAdapter)
{
	struct BUF_INFO *prBufInfo;

	/* Initialize Management buffer pool */
	prBufInfo = &prAdapter->rMgtBufInfo;
	kalMemZero(prBufInfo, sizeof(prAdapter->rMgtBufInfo));
	prBufInfo->pucBuf = prAdapter->pucMgtBufCached;

	/* Setup available memory blocks. 1 indicates FREE */
	prBufInfo->rFreeBlocksBitmap = (uint32_t) BITS(0,
		MAX_NUM_OF_BUF_BLOCKS - 1);

	/* Initialize Message buffer pool */
	prBufInfo = &prAdapter->rMsgBufInfo;
	kalMemZero(prBufInfo, sizeof(prAdapter->rMsgBufInfo));
	prBufInfo->pucBuf = &prAdapter->aucMsgBuf[0];

	/* Setup available memory blocks. 1 indicates FREE */
	prBufInfo->rFreeBlocksBitmap = (uint32_t) BITS(0,
		MAX_NUM_OF_BUF_BLOCKS - 1);

	return;

}	/* end of cnmMemInit() */

/*----------------------------------------------------------------------------*/
/*!
 * \brief Allocate MGMT/MSG memory pool.
 *
 * \param[in] eRamType       Target RAM type.
 *                           TCM blk_sz= 16bytes, BUF blk_sz= 256bytes
 * \param[in] u4Length       Length of the buffer to allocate.
 *
 * \retval !NULL    Pointer to the start address of allocated memory.
 * \retval NULL     Fail to allocat memory
 */
/*----------------------------------------------------------------------------*/
void *cnmMemAlloc(IN struct ADAPTER *prAdapter, IN enum ENUM_RAM_TYPE eRamType,
	IN uint32_t u4Length)
{
	struct BUF_INFO *prBufInfo;
	uint32_t rRequiredBitmap;
	uint32_t u4BlockNum;
	uint32_t i, u4BlkSzInPower;
	void *pvMemory;
	enum ENUM_SPIN_LOCK_CATEGORY_E eLockBufCat;

	KAL_SPIN_LOCK_DECLARATION();

	ASSERT(prAdapter);

	if (u4Length == 0) {
		log_dbg(MEM, WARN,
			"%s: Length to be allocated is ZERO, skip!\n",
			__func__);
		return NULL;
	}

	if (eRamType == RAM_TYPE_MSG && u4Length <= 256) {
		prBufInfo = &prAdapter->rMsgBufInfo;
		u4BlkSzInPower = MSG_BUF_BLOCK_SIZE_IN_POWER_OF_2;

		u4BlockNum = (u4Length + MSG_BUF_BLOCK_SIZE - 1)
			>> MSG_BUF_BLOCK_SIZE_IN_POWER_OF_2;

		ASSERT(u4BlockNum <= MAX_NUM_OF_BUF_BLOCKS);
	} else {
		eRamType = RAM_TYPE_BUF;

		prBufInfo = &prAdapter->rMgtBufInfo;
		u4BlkSzInPower = MGT_BUF_BLOCK_SIZE_IN_POWER_OF_2;

		u4BlockNum = (u4Length + MGT_BUF_BLOCK_SIZE - 1)
			>> MGT_BUF_BLOCK_SIZE_IN_POWER_OF_2;

		ASSERT(u4BlockNum <= MAX_NUM_OF_BUF_BLOCKS);
	}

	if (eRamType == RAM_TYPE_MSG)
		eLockBufCat = SPIN_LOCK_MSG_BUF;
	else
		eLockBufCat = SPIN_LOCK_MGT_BUF;

	KAL_ACQUIRE_SPIN_LOCK(prAdapter, eLockBufCat);

	if ((u4BlockNum > 0) && (u4BlockNum <= MAX_NUM_OF_BUF_BLOCKS)) {

		/* Convert number of block into bit cluster */
		rRequiredBitmap = BITS(0, u4BlockNum - 1);

		for (i = 0; i <= (MAX_NUM_OF_BUF_BLOCKS - u4BlockNum); i++) {

			/* Have available memory blocks */
			if ((prBufInfo->rFreeBlocksBitmap & rRequiredBitmap)
				== rRequiredBitmap) {

				/* Clear corresponding bits of allocated
				 * memory blocks
				 */
				prBufInfo->rFreeBlocksBitmap
					&= ~rRequiredBitmap;

				/* Store how many blocks be allocated */
				prBufInfo->aucAllocatedBlockNum[i]
					= (uint8_t) u4BlockNum;

				KAL_RELEASE_SPIN_LOCK(prAdapter, eLockBufCat);

				/* Return the start address of
				 * allocated memory
				 */
				return (void *) (prBufInfo->pucBuf
					+ (i << u4BlkSzInPower));
			}

			rRequiredBitmap <<= 1;
		}
	}

	/* kalMemAlloc() shall not included in spin_lock */
	KAL_RELEASE_SPIN_LOCK(prAdapter, eLockBufCat);

	pvMemory = (void *) kalMemAlloc(u4Length, PHY_MEM_TYPE);
	if (!pvMemory)
		DBGLOG(MEM, WARN, "kmalloc fail: %u\n", u4Length);

	return pvMemory;

}	/* end of cnmMemAlloc() */

/*----------------------------------------------------------------------------*/
/*!
 * \brief Release memory to MGT/MSG memory pool.
 *
 * \param pucMemory  Start address of previous allocated memory
 *
 * \return (none)
 */
/*----------------------------------------------------------------------------*/
void cnmMemFree(IN struct ADAPTER *prAdapter, IN void *pvMemory)
{
	struct BUF_INFO *prBufInfo;
	uint32_t u4BlockIndex;
	uint32_t rAllocatedBlocksBitmap;
	enum ENUM_RAM_TYPE eRamType;
	enum ENUM_SPIN_LOCK_CATEGORY_E eLockBufCat;

	KAL_SPIN_LOCK_DECLARATION();

	ASSERT(prAdapter);

	if (!pvMemory)
		return;

	/* Judge it belongs to which RAM type */
	if (((unsigned long) pvMemory
		>= (unsigned long)&prAdapter->aucMsgBuf[0])
		&& ((unsigned long) pvMemory
		<= (unsigned long)&prAdapter->aucMsgBuf[MSG_BUFFER_SIZE - 1])) {

		prBufInfo = &prAdapter->rMsgBufInfo;
		u4BlockIndex = ((unsigned long) pvMemory
			- (unsigned long) prBufInfo->pucBuf)
			>> MSG_BUF_BLOCK_SIZE_IN_POWER_OF_2;
		ASSERT(u4BlockIndex < MAX_NUM_OF_BUF_BLOCKS);
		eRamType = RAM_TYPE_MSG;
	} else if (((unsigned long) pvMemory
		>= (unsigned long) prAdapter->pucMgtBufCached)
		&& ((unsigned long) pvMemory
		<= ((unsigned long) prAdapter->pucMgtBufCached
		 + MGT_BUFFER_SIZE - 1))) {
		prBufInfo = &prAdapter->rMgtBufInfo;
		u4BlockIndex = ((unsigned long) pvMemory
			- (unsigned long) prBufInfo->pucBuf)
			>> MGT_BUF_BLOCK_SIZE_IN_POWER_OF_2;
		ASSERT(u4BlockIndex < MAX_NUM_OF_BUF_BLOCKS);
		eRamType = RAM_TYPE_BUF;
	} else {
		/* For Linux, it is supported because size is not needed */
		kalMemFree(pvMemory, PHY_MEM_TYPE, 0);

		return;
	}

	if (eRamType == RAM_TYPE_MSG)
		eLockBufCat = SPIN_LOCK_MSG_BUF;
	else
		eLockBufCat = SPIN_LOCK_MGT_BUF;

	KAL_ACQUIRE_SPIN_LOCK(prAdapter, eLockBufCat);

	/* Convert number of block into bit cluster */
	ASSERT(prBufInfo->aucAllocatedBlockNum[u4BlockIndex] > 0);

	rAllocatedBlocksBitmap
		= BITS(0, prBufInfo->aucAllocatedBlockNum[u4BlockIndex] - 1);
	rAllocatedBlocksBitmap <<= u4BlockIndex;

	/* Clear saved block count for this memory segment */
	prBufInfo->aucAllocatedBlockNum[u4BlockIndex] = 0;

	/* Set corresponding bit of released memory block */
	prBufInfo->rFreeBlocksBitmap |= rAllocatedBlocksBitmap;

	KAL_RELEASE_SPIN_LOCK(prAdapter, eLockBufCat);

	return;

}	/* end of cnmMemFree() */

/*----------------------------------------------------------------------------*/
/*!
 * \brief
 *
 * \param[in]
 *
 * \return none
 */
/*----------------------------------------------------------------------------*/
void cnmStaRecInit(struct ADAPTER *prAdapter)
{
	struct STA_RECORD *prStaRec;
	uint16_t i;

	for (i = 0; i < CFG_STA_REC_NUM; i++) {
		prStaRec = &prAdapter->arStaRec[i];

		prStaRec->ucIndex = (uint8_t) i;
		prStaRec->fgIsInUse = FALSE;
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
struct STA_RECORD *cnmStaRecAlloc(struct ADAPTER *prAdapter,
	enum ENUM_STA_TYPE eStaType, uint8_t ucBssIndex, uint8_t *pucMacAddr)
{
	struct STA_RECORD *prStaRec;
	uint16_t i, k;

	ASSERT(prAdapter);

	for (i = 0; i < CFG_STA_REC_NUM; i++) {
		prStaRec = &prAdapter->arStaRec[i];

		if (!prStaRec->fgIsInUse) {
			kalMemZero(prStaRec, sizeof(struct STA_RECORD));
			prStaRec->ucIndex = (uint8_t) i;
			prStaRec->ucBssIndex = ucBssIndex;
			prStaRec->fgIsInUse = TRUE;

			prStaRec->eStaType = eStaType;
			prStaRec->ucBssIndex = ucBssIndex;

			/* Initialize the SN caches for duplicate detection */
			for (k = 0; k < TID_NUM + 1; k++) {
				prStaRec->au2CachedSeqCtrl[k] = 0xFFFF;
				prStaRec->afgIsIgnoreAmsduDuplicate[k] = FALSE;
				prStaRec->au2AmsduInvalidSN[k] = 0xFFFF;
				prStaRec->afgIsAmsduInvalid[k] = FALSE;
			}

			/* Initialize SW TX queues in STA_REC */
			for (k = 0; k < STA_WAIT_QUEUE_NUM; k++)
				LINK_INITIALIZE(&prStaRec->arStaWaitQueue[k]);

			for (k = 0; k < NUM_OF_PER_STA_TX_QUEUES; k++) {
				QUEUE_INITIALIZE(
					&prStaRec->arTxQueue[k]);
				QUEUE_INITIALIZE(
					&prStaRec->arPendingTxQueue[k]);
				prStaRec->aprTargetQueue[k]
					= &prStaRec->arPendingTxQueue[k];
			}

			prStaRec->ucAmsduEnBitmap = 0;
			prStaRec->ucMaxMpduCount = 0;
			prStaRec->u4MaxMpduLen = 0;
			prStaRec->u4MinMpduLen = 0;

#if DSCP_SUPPORT
			qosMapSetInit(prStaRec);
#endif
			break;
		}
	}

	/* Sync to chip to allocate WTBL resource */
	if (i < CFG_STA_REC_NUM) {
		COPY_MAC_ADDR(prStaRec->aucMacAddr, pucMacAddr);
		if (secPrivacySeekForEntry(prAdapter, prStaRec)) {
			cnmStaSendUpdateCmd(prAdapter, prStaRec, NULL, FALSE);
			nicTxInitPktPID(prAdapter, prStaRec->ucWlanIndex);
		}
	} else {
		prStaRec = NULL;
	}

	return prStaRec;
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
void cnmStaRecFree(struct ADAPTER *prAdapter, struct STA_RECORD *prStaRec)
{
	uint8_t ucStaRecIndex, ucBssIndex;

	ASSERT(prAdapter);

	if (!prStaRec)
		return;

	log_dbg(CNM, INFO, "cnmStaRecFree %d\n", prStaRec->ucIndex);

	ucStaRecIndex = prStaRec->ucIndex;
	ucBssIndex = prStaRec->ucBssIndex;

	if (prStaRec->fgIsInUse) {
		nicFreePendingTxMsduInfo(prAdapter, prStaRec->ucWlanIndex,
				MSDU_REMOVE_BY_WLAN_INDEX);

		cnmStaRoutinesForAbort(prAdapter, prStaRec);

		cnmStaSendRemoveCmd(prAdapter, STA_REC_CMD_ACTION_STA,
			ucStaRecIndex, ucBssIndex);
	} else {
		log_dbg(CNM, ERROR, "prStaRec is not in use\n");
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
static void cnmStaRoutinesForAbort(struct ADAPTER *prAdapter,
	struct STA_RECORD *prStaRec)
{
	ASSERT(prAdapter);

	if (!prStaRec)
		return;

	/* To do: free related resources, e.g. timers, buffers, etc */
	cnmTimerStopTimer(prAdapter, &prStaRec->rTxReqDoneOrRxRespTimer);
	cnmTimerStopTimer(prAdapter, &prStaRec->rDeauthTxDoneTimer);
	prStaRec->fgTransmitKeyExist = FALSE;

	prStaRec->fgSetPwrMgtBit = FALSE;

	if (prStaRec->pucAssocReqIe) {
		kalMemFree(prStaRec->pucAssocReqIe,
			VIR_MEM_TYPE, prStaRec->u2AssocReqIeLen);
		prStaRec->pucAssocReqIe = NULL;
		prStaRec->u2AssocReqIeLen = 0;
	}

	qmDeactivateStaRec(prAdapter, prStaRec);

	/* Update the driver part table setting */
	secPrivacyFreeSta(prAdapter, prStaRec);

	prStaRec->fgIsInUse = FALSE;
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
void cnmStaFreeAllStaByNetwork(struct ADAPTER *prAdapter, uint8_t ucBssIndex,
	uint8_t ucStaRecIndexExcluded)
{
	struct BSS_INFO *prBssInfo;
	struct STA_RECORD *prStaRec;
	uint16_t i;
	enum ENUM_STA_REC_CMD_ACTION eAction;

	if (ucBssIndex > prAdapter->ucHwBssIdNum)
		return;

	for (i = 0; i < CFG_STA_REC_NUM; i++) {
		prStaRec = (struct STA_RECORD *) &prAdapter->arStaRec[i];

		if (prStaRec->fgIsInUse && prStaRec->ucBssIndex == ucBssIndex
			&& i != ucStaRecIndexExcluded)
			cnmStaRoutinesForAbort(prAdapter, prStaRec);
	}	/* end of for loop */

	if (test_bit(GLUE_FLAG_HALT_BIT, &prAdapter->prGlueInfo->ulFlag))
		return;
	if (ucStaRecIndexExcluded < CFG_STA_REC_NUM)
		eAction = STA_REC_CMD_ACTION_BSS_EXCLUDE_STA;
	else
		eAction = STA_REC_CMD_ACTION_BSS;

	cnmStaSendRemoveCmd(prAdapter,
		eAction,
		ucStaRecIndexExcluded, ucBssIndex);

	/* To do: Confirm if it is invoked here or other location, but it should
	 *        be invoked after state sync of STA_REC
	 * Update system operation parameters for AP mode
	 */
	prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter, ucBssIndex);
	if (prAdapter->fgIsP2PRegistered
		&& prBssInfo->eCurrentOPMode == OP_MODE_ACCESS_POINT) {
		rlmUpdateParamsForAP(prAdapter, prBssInfo, FALSE);
	}
}

struct STA_RECORD *cnmGetStaRecByIndexWithoutInUseCheck(
	struct ADAPTER *prAdapter,
	uint8_t ucIndex)
{
	struct STA_RECORD *prStaRec;

	ASSERT(prAdapter);

	if (ucIndex < CFG_STA_REC_NUM)
		prStaRec = &prAdapter->arStaRec[ucIndex];
	else
		prStaRec = NULL;

	return prStaRec;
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
struct STA_RECORD *cnmGetStaRecByIndex(struct ADAPTER *prAdapter,
	uint8_t ucIndex)
{
	struct STA_RECORD *prStaRec;

	prStaRec = cnmGetStaRecByIndexWithoutInUseCheck(prAdapter, ucIndex);

	if (prStaRec && prStaRec->fgIsInUse == FALSE)
		prStaRec = NULL;

	return prStaRec;
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief Get STA_RECORD_T by Peer MAC Address(Usually TA).
 *
 * @param[in] pucPeerMacAddr      Given Peer MAC Address.
 *
 * @retval   Pointer to STA_RECORD_T, if found. NULL, if not found
 */
/*----------------------------------------------------------------------------*/
struct STA_RECORD *cnmGetStaRecByAddress(struct ADAPTER *prAdapter,
	uint8_t ucBssIndex, uint8_t *pucPeerMacAddr)
{
	struct STA_RECORD *prStaRec;
	uint16_t i;

	ASSERT(prAdapter);

	if (!pucPeerMacAddr)
		return NULL;

	for (i = 0; i < CFG_STA_REC_NUM; i++) {
		prStaRec = &prAdapter->arStaRec[i];

		if (prStaRec->fgIsInUse
			&& prStaRec->ucBssIndex == ucBssIndex
			&& EQUAL_MAC_ADDR(
				prStaRec->aucMacAddr, pucPeerMacAddr)) {
			break;
		}
	}

	return (i < CFG_STA_REC_NUM) ? prStaRec : NULL;
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief This function will change the ucStaState of STA_RECORD_T and also do
 *        event indication to HOST to sync the STA_RECORD_T in driver.
 *
 * @param[in] prStaRec       Pointer to the STA_RECORD_T
 * @param[in] u4NewState     New STATE to change.
 *
 * @return (none)
 */
/*----------------------------------------------------------------------------*/
void cnmStaRecChangeState(struct ADAPTER *prAdapter, struct STA_RECORD *prStaRec
	, uint8_t ucNewState)
{
	u_int8_t fgNeedResp;

	if (!prAdapter)
		return;

	if (!prStaRec) {
		log_dbg(MEM, WARN, "%s: StaRec is NULL, skip!\n", __func__);
		return;
	}

	if (!prStaRec->fgIsInUse) {
		log_dbg(MEM, WARN, "%s: StaRec[%u] is not in use, skip!\n",
			__func__, prStaRec->ucIndex);
		return;
	}

	/* Do nothing when following state transitions happen,
	 * other 6 conditions should be sync to FW, including 1-->1, 3-->3
	 */
	if ((ucNewState == STA_STATE_2 && prStaRec->ucStaState != STA_STATE_3)
		|| (ucNewState == STA_STATE_1
		&& prStaRec->ucStaState == STA_STATE_2)) {
		prStaRec->ucStaState = ucNewState;
		return;
	}

	fgNeedResp = FALSE;
	if (ucNewState == STA_STATE_3) {
		/* secFsmEventStart(prAdapter, prStaRec); */
		if (ucNewState != prStaRec->ucStaState) {
			fgNeedResp = TRUE;
		}
	} else {
		if (ucNewState != prStaRec->ucStaState
			&& prStaRec->ucStaState == STA_STATE_3)
			qmDeactivateStaRec(prAdapter, prStaRec);
		fgNeedResp = FALSE;
	}
	prStaRec->ucStaState = ucNewState;

	cnmStaSendUpdateCmd(prAdapter, prStaRec, NULL, fgNeedResp);

	/* To do: Confirm if it is invoked here or other location, but it should
	 *        be invoked after state sync of STA_REC
	 * Update system operation parameters for AP mode
	 */
	if (prAdapter->fgIsP2PRegistered && (IS_STA_IN_P2P(prStaRec))) {
		struct BSS_INFO *prBssInfo;

		prBssInfo = GET_BSS_INFO_BY_INDEX(prAdapter,
			prStaRec->ucBssIndex);

		if (prBssInfo->eCurrentOPMode == OP_MODE_ACCESS_POINT)
			rlmUpdateParamsForAP(prAdapter, prBssInfo, FALSE);
	}
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief
 *
 * @param[in]
 *
 * @return (none)
 */
/*----------------------------------------------------------------------------*/
static void cnmStaRecHandleEventPkt(struct ADAPTER *prAdapter,
	struct CMD_INFO *prCmdInfo, uint8_t *pucEventBuf)
{
	struct EVENT_ACTIVATE_STA_REC *prEventContent;
	struct STA_RECORD *prStaRec;

	prEventContent = (struct EVENT_ACTIVATE_STA_REC *) pucEventBuf;
	prStaRec = cnmGetStaRecByIndex(prAdapter, prEventContent->ucStaRecIdx);

	if (prStaRec && prStaRec->ucStaState == STA_STATE_3 &&
		!kalMemCmp(&prStaRec->aucMacAddr[0],
			&prEventContent->aucMacAddr[0], MAC_ADDR_LEN)) {

		qmActivateStaRec(prAdapter, prStaRec);
	}

}

/*----------------------------------------------------------------------------*/
/*!
 * @brief
 *
 * @param[in]
 *
 * @return (none)
 */
/*----------------------------------------------------------------------------*/
void cnmStaSendUpdateCmd(struct ADAPTER *prAdapter, struct STA_RECORD *prStaRec,
	struct TXBF_PFMU_STA_INFO *prTxBfPfmuStaInfo, u_int8_t fgNeedResp)
{
	struct CMD_UPDATE_STA_RECORD *prCmdContent;
	uint32_t rStatus;

	if (!prAdapter)
		return;

	if (!prStaRec) {
		log_dbg(MEM, WARN, "%s: StaRec is NULL, skip!\n", __func__);
		return;
	}

	if (!prStaRec->fgIsInUse) {
		log_dbg(MEM, WARN, "%s: StaRec[%u] is not in use, skip!\n",
			__func__, prStaRec->ucIndex);
		return;
	}

	/* To do: come out a mechanism to limit one STA_REC sync once for AP
	 *        mode to avoid buffer empty case when many STAs are associated
	 *        simultaneously.
	 */

	/* To do: how to avoid 2 times of allocated memory. Use Stack?
	 *        One is here, the other is in wlanSendQueryCmd()
	 */
	prCmdContent = cnmMemAlloc(prAdapter, RAM_TYPE_BUF,
		sizeof(struct CMD_UPDATE_STA_RECORD));

	/* To do: exception handle */
	if (!prCmdContent) {
		log_dbg(MEM, WARN, "%s: CMD_ID_UPDATE_STA_RECORD command allocation failed\n",
			__func__);

		return;
	}

	/* Reset command buffer */
	kalMemZero(prCmdContent, sizeof(struct CMD_UPDATE_STA_RECORD));

	if (prTxBfPfmuStaInfo) {
		memcpy(&prCmdContent->u2PfmuId, prTxBfPfmuStaInfo,
			sizeof(struct TXBF_PFMU_STA_INFO));
	}

	prCmdContent->ucStaIndex = prStaRec->ucIndex;
	prCmdContent->ucStaType = (uint8_t) prStaRec->eStaType;
	kalMemCopy(&prCmdContent->aucMacAddr[0], &prStaRec->aucMacAddr[0],
		MAC_ADDR_LEN);
	prCmdContent->u2AssocId = prStaRec->u2AssocId;
	prCmdContent->u2ListenInterval = prStaRec->u2ListenInterval;
	prCmdContent->ucBssIndex = prStaRec->ucBssIndex;

	prCmdContent->ucDesiredPhyTypeSet = prStaRec->ucDesiredPhyTypeSet;
	prCmdContent->u2DesiredNonHTRateSet = prStaRec->u2DesiredNonHTRateSet;
	prCmdContent->u2BSSBasicRateSet = prStaRec->u2BSSBasicRateSet;
	prCmdContent->ucMcsSet = prStaRec->ucMcsSet;
	prCmdContent->ucSupMcs32 = (uint8_t) prStaRec->fgSupMcs32;
	prCmdContent->u2HwDefaultFixedRateCode
		= prStaRec->u2HwDefaultFixedRateCode;

	/* Size is SUP_MCS_RX_BITMASK_OCTET_NUM */
	kalMemCopy(prCmdContent->aucRxMcsBitmask, prStaRec->aucRxMcsBitmask,
		sizeof(prCmdContent->aucRxMcsBitmask));
	prCmdContent->u2RxHighestSupportedRate
		= prStaRec->u2RxHighestSupportedRate;
	prCmdContent->u4TxRateInfo = prStaRec->u4TxRateInfo;

	prCmdContent->u2HtCapInfo = prStaRec->u2HtCapInfo;
	prCmdContent->ucNeedResp = (uint8_t) fgNeedResp;

	if (prAdapter->rWifiVar.eRateSetting != FIXED_RATE_NONE) {
		/* override rate configuration */
		nicUpdateRateParams(prAdapter,
			prAdapter->rWifiVar.eRateSetting,
			&(prCmdContent->ucDesiredPhyTypeSet),
			&(prCmdContent->u2DesiredNonHTRateSet),
			&(prCmdContent->u2BSSBasicRateSet),
			&(prCmdContent->ucMcsSet),
			&(prCmdContent->ucSupMcs32),
			&(prCmdContent->u2HtCapInfo));
	}

	prCmdContent->ucIsQoS = prStaRec->fgIsQoS;
	prCmdContent->ucIsUapsdSupported = prStaRec->fgIsUapsdSupported;
	prCmdContent->ucStaState = prStaRec->ucStaState;
	prCmdContent->ucAmpduParam = prStaRec->ucAmpduParam;
	prCmdContent->u2HtExtendedCap = prStaRec->u2HtExtendedCap;
	prCmdContent->u4TxBeamformingCap = prStaRec->u4TxBeamformingCap;
	prCmdContent->ucAselCap = prStaRec->ucAselCap;
	prCmdContent->ucRCPI = prStaRec->ucRCPI;

	prCmdContent->u4VhtCapInfo = prStaRec->u4VhtCapInfo;
	prCmdContent->u2VhtRxMcsMap = prStaRec->u2VhtRxMcsMap;
	prCmdContent->u2VhtRxHighestSupportedDataRate
		= prStaRec->u2VhtRxHighestSupportedDataRate;
	prCmdContent->u2VhtTxMcsMap = prStaRec->u2VhtTxMcsMap;
	prCmdContent->u2VhtTxHighestSupportedDataRate
		= prStaRec->u2VhtTxHighestSupportedDataRate;
	prCmdContent->ucVhtOpMode = prStaRec->ucVhtOpMode;

	prCmdContent->ucUapsdAc
		= prStaRec->ucBmpTriggerAC | (prStaRec->ucBmpDeliveryAC << 4);
	prCmdContent->ucUapsdSp = prStaRec->ucUapsdSp;

	prCmdContent->ucWlanIndex = prStaRec->ucWlanIndex;
	prCmdContent->ucBMCWlanIndex = WTBL_RESERVED_ENTRY;

	prCmdContent->ucTrafficDataType = prStaRec->ucTrafficDataType;
	prCmdContent->ucTxGfMode = prStaRec->ucTxGfMode;
	prCmdContent->ucTxSgiMode = prStaRec->ucTxSgiMode;
	prCmdContent->ucTxStbcMode = prStaRec->ucTxStbcMode;
	prCmdContent->u4FixedPhyRate = prStaRec->u4FixedPhyRate;
	prCmdContent->u2MaxLinkSpeed = prStaRec->u2MaxLinkSpeed;
	prCmdContent->u2MinLinkSpeed = prStaRec->u2MinLinkSpeed;
	prCmdContent->u4Flags = prStaRec->u4Flags;
	if (IS_FEATURE_ENABLED(prAdapter->rWifiVar.ucMtkOui)) {
		if (IS_FEATURE_ENABLED(
			prAdapter->rWifiVar.ucGbandProbe256QAM)) {
			prCmdContent->u4Flags
				|= MTK_SYNERGY_CAP_SUPPORT_24G_MCS89_PROBING;
		}
	}
	prCmdContent->ucTxAmpdu = prAdapter->rWifiVar.ucAmpduTx;
	prCmdContent->ucRxAmpdu = prAdapter->rWifiVar.ucAmpduRx;

	/* AMSDU in AMPDU global configuration */
	prCmdContent->ucTxAmsduInAmpdu = prAdapter->rWifiVar.ucAmsduInAmpduTx;
	prCmdContent->ucRxAmsduInAmpdu = prAdapter->rWifiVar.ucAmsduInAmpduRx;

	/* prStaRec->ucDesiredPhyTypeSet firm in */
		/* bssDetermineStaRecPhyTypeSet() in advance */
	if (prStaRec->ucDesiredPhyTypeSet & PHY_TYPE_SET_802_11AX) {
		/* HE peer AMSDU in AMPDU configuration */
		prCmdContent->ucTxAmsduInAmpdu &=
			prAdapter->rWifiVar.ucHeAmsduInAmpduTx;
		prCmdContent->ucRxAmsduInAmpdu &=
		prAdapter->rWifiVar.ucHeAmsduInAmpduRx;
	} else
	if ((prStaRec->ucDesiredPhyTypeSet & PHY_TYPE_SET_802_11AC) ||
		(prStaRec->u4Flags & MTK_SYNERGY_CAP_SUPPORT_24G_MCS89)) {
		/* VHT pear AMSDU in AMPDU configuration */
		prCmdContent->ucTxAmsduInAmpdu
			&= prAdapter->rWifiVar.ucVhtAmsduInAmpduTx;
		prCmdContent->ucRxAmsduInAmpdu
			&= prAdapter->rWifiVar.ucVhtAmsduInAmpduRx;
	} else if (prStaRec->ucDesiredPhyTypeSet & PHY_TYPE_SET_802_11N) {
		/* HT peer AMSDU in AMPDU configuration */
		prCmdContent->ucTxAmsduInAmpdu
			&= prAdapter->rWifiVar.ucHtAmsduInAmpduTx;
		prCmdContent->ucRxAmsduInAmpdu
			&= prAdapter->rWifiVar.ucHtAmsduInAmpduRx;
	}

	prCmdContent->u4TxMaxAmsduInAmpduLen
		= prAdapter->rWifiVar.u4TxMaxAmsduInAmpduLen;
	if (prStaRec->ucDesiredPhyTypeSet & PHY_TYPE_SET_802_11AX) {
		prCmdContent->rBaSize.rHeBaSize.u2RxBaSize =
				prAdapter->rWifiVar.u2RxHeBaSize;
		prCmdContent->rBaSize.rHeBaSize.u2TxBaSize =
				prAdapter->rWifiVar.u2TxHeBaSize;
	} else
	{
		prCmdContent->rBaSize.rHtVhtBaSize.ucTxBaSize
			= prAdapter->rWifiVar.ucTxBaSize;

		if (prStaRec->ucDesiredPhyTypeSet & PHY_TYPE_SET_802_11AC)
			prCmdContent->rBaSize.rHtVhtBaSize.ucRxBaSize
				= prAdapter->rWifiVar.ucRxVhtBaSize;
		else
			prCmdContent->rBaSize.rHtVhtBaSize.ucRxBaSize
				= prAdapter->rWifiVar.ucRxHtBaSize;
	}

	/* RTS Policy */
	if (IS_FEATURE_ENABLED(prAdapter->rWifiVar.ucSigTaRts)) {
		if (IS_FEATURE_ENABLED(prAdapter->rWifiVar.ucDynBwRts))
			prCmdContent->ucRtsPolicy = RTS_POLICY_DYNAMIC_BW;
		else
			prCmdContent->ucRtsPolicy = RTS_POLICY_STATIC_BW;
	} else
		prCmdContent->ucRtsPolicy = RTS_POLICY_LEGACY;

	if (fgEfuseCtrlAxOn == 1) {
	cnmStaRecCmdHeContentFill(prStaRec, prCmdContent);
	}

	log_dbg(REQ, TRACE, "Update StaRec[%u] WIDX[%u] State[%u] Type[%u] BssIdx[%u] AID[%u]\n",
		prCmdContent->ucStaIndex,
		prCmdContent->ucWlanIndex,
		prCmdContent->ucStaState,
		prCmdContent->ucStaType,
		prCmdContent->ucBssIndex,
		prCmdContent->u2AssocId);

	log_dbg(REQ, TRACE, "Update StaRec[%u] QoS[%u] UAPSD[%u]\n",
		prCmdContent->ucStaIndex,
		prCmdContent->ucIsQoS,
		prCmdContent->ucIsUapsdSupported);

	rStatus = wlanSendSetQueryCmd(prAdapter,	/* prAdapter */
		CMD_ID_UPDATE_STA_RECORD,		/* ucCID */
		TRUE,					/* fgSetQuery */
		fgNeedResp,				/* fgNeedResp */
		FALSE,					/* fgIsOid */
		fgNeedResp ? cnmStaRecHandleEventPkt : NULL, NULL,
		/* pfCmdTimeoutHandler */
		sizeof(struct CMD_UPDATE_STA_RECORD),	/* u4SetQueryInfoLen */
		(uint8_t *) prCmdContent,	/* pucInfoBuffer */
		NULL,				/* pvSetQueryBuffer */
		0				/* u4SetQueryBufferLen */
	);

	cnmMemFree(prAdapter, prCmdContent);

	if (rStatus != WLAN_STATUS_PENDING) {
		log_dbg(MEM, WARN,
			"%s: CMD_ID_UPDATE_STA_RECORD result 0x%08x\n",
			__func__, rStatus);
	}
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief
 *
 * @param[in]
 *
 * @return (none)
 */
/*----------------------------------------------------------------------------*/
static void
cnmStaSendRemoveCmd(struct ADAPTER *prAdapter,
	enum ENUM_STA_REC_CMD_ACTION eActionType,
	uint8_t ucStaRecIndex, uint8_t ucBssIndex)
{
	struct CMD_REMOVE_STA_RECORD rCmdContent;
	uint32_t rStatus;

	ASSERT(prAdapter);

	rCmdContent.ucActionType = (uint8_t) eActionType;
	rCmdContent.ucStaIndex = ucStaRecIndex;
	rCmdContent.ucBssIndex = ucBssIndex;
	rCmdContent.ucReserved = 0;

	rStatus = wlanSendSetQueryCmd(prAdapter,	/* prAdapter */
		CMD_ID_REMOVE_STA_RECORD,		/* ucCID */
		TRUE,	/* fgSetQuery */
		FALSE,	/* fgNeedResp */
		FALSE,	/* fgIsOid */
		NULL,	/* pfCmdDoneHandler */
		NULL,	/* pfCmdTimeoutHandler */
		sizeof(struct CMD_REMOVE_STA_RECORD),	/* u4SetQueryInfoLen */
		(uint8_t *) &rCmdContent,		/* pucInfoBuffer */
		NULL,	/* pvSetQueryBuffer */
		0	/* u4SetQueryBufferLen */
	    );

	if (rStatus != WLAN_STATUS_PENDING) {
		log_dbg(MEM, WARN,
			"%s: CMD_ID_REMOVE_STA_RECORD result 0x%08x\n",
			__func__, rStatus);
	}
}

uint8_t *cnmStaRecGetTypeString(enum ENUM_STA_TYPE eStaType)
{
	uint8_t *pucTypeString = NULL;

	if (eStaType & STA_TYPE_LEGACY_MASK)
		pucTypeString = apucStaRecType[STA_TYPE_LEGACY_INDEX];
	if (eStaType & STA_TYPE_P2P_MASK)
		pucTypeString = apucStaRecType[STA_TYPE_P2P_INDEX];
	if (eStaType & STA_TYPE_BOW_MASK)
		pucTypeString = apucStaRecType[STA_TYPE_BOW_INDEX];

	return pucTypeString;
}

uint8_t *cnmStaRecGetRoleString(enum ENUM_STA_TYPE eStaType)
{
	uint8_t *pucRoleString = NULL;

	if (eStaType & STA_TYPE_ADHOC_MASK) {
		pucRoleString = apucStaRecRole[
			STA_ROLE_ADHOC_INDEX - STA_ROLE_BASE_INDEX];
	}
	if (eStaType & STA_TYPE_CLIENT_MASK) {
		pucRoleString = apucStaRecRole[
			STA_ROLE_CLIENT_INDEX - STA_ROLE_BASE_INDEX];
	}
	if (eStaType & STA_TYPE_AP_MASK) {
		pucRoleString = apucStaRecRole[
			STA_ROLE_AP_INDEX - STA_ROLE_BASE_INDEX];
	}
	if (eStaType & STA_TYPE_DLS_MASK) {
		pucRoleString = apucStaRecRole[
			STA_ROLE_DLS_INDEX - STA_ROLE_BASE_INDEX];
	}

	return pucRoleString;
}

/*----------------------------------------------------------------------------*/
/*!
 * @brief
 *
 * @param[in]
 *
 * @return (none)
 */
/*----------------------------------------------------------------------------*/

static void cnmStaRecCmdHeContentFill(
	struct STA_RECORD *prStaRec,
	struct CMD_UPDATE_STA_RECORD *prCmdContent)
{
	prCmdContent->ucVersion = CMD_UPDATE_STAREC_VER1;
	memcpy(prCmdContent->ucHeMacCapInfo, prStaRec->ucHeMacCapInfo,
		HE_MAC_CAP_BYTE_NUM);
	memcpy(prCmdContent->ucHePhyCapInfo, prStaRec->ucHePhyCapInfo,
		HE_PHY_CAP_BYTE_NUM);

	prCmdContent->u2HeRxMcsMapBW80 =
		CPU_TO_LE16(prStaRec->u2HeRxMcsMapBW80);
	prCmdContent->u2HeTxMcsMapBW80 =
		CPU_TO_LE16(prStaRec->u2HeTxMcsMapBW80);
	prCmdContent->u2HeRxMcsMapBW160 =
		CPU_TO_LE16(prStaRec->u2HeRxMcsMapBW160);
	prCmdContent->u2HeTxMcsMapBW160 =
		CPU_TO_LE16(prStaRec->u2HeTxMcsMapBW160);
	prCmdContent->u2HeRxMcsMapBW80P80 =
		CPU_TO_LE16(prStaRec->u2HeRxMcsMapBW80P80);
	prCmdContent->u2HeTxMcsMapBW80P80 =
		CPU_TO_LE16(prStaRec->u2HeTxMcsMapBW80P80);
}
