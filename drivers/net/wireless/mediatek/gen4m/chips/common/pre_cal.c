// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 MediaTek Inc.
 * BL8000 SOC5_0 cold PHY calibration, based on Gen4m pre_cal.c
 * (Motorola e98a79d085446a96344450da24282c2881fcef63) and the BL8000
 * module, .text+0x15e048..0x15ed48. No userspace radio-control entry.
 */
#include "precomp.h"
#include "bl8000_wlan.h"
#include <bl8000_wmt.h>
#include <connfem_api.h>
#include <asm/unaligned.h>

struct bl_com_fem {
	u32 id;
	struct connfem_epaelna_pin_info pins;
};

static unsigned int bl_precal_size;

/* Validate the same fragments the normal Gen4m loader later consumes.
 * Tag zero is appended to the fixed 256-byte prefix in the first command.
 * A three-byte zero terminator must be accessible to that loader.
 */
static int bl_fem_record(void)
{
	const u8 *p = g_aucNvram;
	const u32 prefix = offsetof(struct WIFI_CFG_PARAM_STRUCT, ucTypeID0);
	unsigned int limit, off, first = 0, base = 0;
	unsigned int section16 = 0, len16 = 0, section21 = 0, len21 = 0;
	unsigned int total, bytes, next = 7;
	u8 id;

	BUILD_BUG_ON(offsetof(struct WIFI_CFG_PARAM_STRUCT, ucTypeID0) != 256);
	BUILD_BUG_ON(offsetof(struct WIFI_CFG_PARAM_STRUCT, ucSupportCoAnt) != 243);
	BUILD_BUG_ON(sizeof(struct WIFI_NVRAM_TAG_FORMAT) != 3);
	BUILD_BUG_ON(MAX_CFG_FILE_WIFI_REC_SIZE < BL8000_WLAN_CAL_BYTES + 3);
	BUILD_BUG_ON(MAX_CFG_FILE_WIFI_RECAL_SIZE != 512);

	if (p[prefix] || get_unaligned_le16(p + prefix + 1) < 3)
		return -EINVAL;
	limit = prefix + get_unaligned_le16(p + prefix + 4);
	if (limit <= prefix || limit > BL8000_WLAN_CAL_BYTES)
		return -EMSGSIZE;

	/* .text+15e4ac. The actual jump table at .rodata+76e2e
	 * dispatches tags 7, 10, 16 and 21. Moto omits tag 16.
	 */
	off = prefix;
	while (off < limit) {
		if (limit - off < 3)
			return -EBADMSG;
		id = p[off];
		bytes = 3U + get_unaligned_le16(p + off + 1);
		if (!id && bytes == 3)
			break;
		if (bytes > limit - off ||
		    bytes + (off == prefix ? prefix : 0) >
				sizeof(struct CMD_NVRAM_FRAGMENT))
			return -EMSGSIZE;
		if (!id && off != prefix)
			return -EBADMSG;
		if (first && !base && id != next)
			return -EBADMSG;
		if (id >= 7 && id <= 10) {
			if (id != next++)
				return -EBADMSG;
			if (id == 7)
				first = off;
			if (id == 10)
				base = off - first;
		} else if (id == 16) {
			if (!base || len16)
				return -EBADMSG;
			section16 = off;
			len16 = bytes;
		} else if (id == 21) {
			if (!base || len21)
				return -EBADMSG;
			section21 = off;
			len21 = bytes;
		}
		off += bytes;
	}
	if (!base || p[off] || p[off + 1] || p[off + 2])
		return -EBADMSG;

	/* +15e5f8 and +15e58c place 21 at the end of 7..9 and 16
	 * after 21. Keep complete TLVs regardless of the record order.
	 */
	total = ALIGN(base + len21 + len16, 4);
	if (total > MAX_CFG_FILE_WIFI_RECAL_SIZE)
		return -E2BIG;
	memcpy(g_aucNvram_OnlyPreCal, p + first, base);
	if (len21)
		memcpy(g_aucNvram_OnlyPreCal + base, p + section21, len21);
	if (len16)
		memcpy(g_aucNvram_OnlyPreCal + base + len21,
		       p + section16, len16);
	bl_precal_size = total;
	return 0;
}

void bl8000_wlan_cal_clear(void)
{
	WRITE_ONCE(g_NvramFsm, NVRAM_STATE_INIT);
	bl_precal_size = 0;
	memzero_explicit(g_aucNvram_OnlyPreCal, MAX_CFG_FILE_WIFI_RECAL_SIZE);
	memzero_explicit(g_aucNvram, MAX_CFG_FILE_WIFI_REC_SIZE);
}

int bl8000_wlan_cal_prepare(void)
{
	int ret;

	bl8000_wlan_stage(BL_WLAN_CAL_FILE);
	bl8000_wlan_cal_clear();
	ret = bl8000_wmt_calibration(g_aucNvram, BL8000_WLAN_CAL_BYTES);
	if (!ret)
		ret = bl_fem_record();
	if (ret) {
		bl8000_wlan_cal_clear();
		return bl8000_wlan_fail(BL_WLAN_CAL_FILE, ret);
	}
	WRITE_ONCE(g_NvramFsm, NVRAM_STATE_READY);
	return 0;
}

static u8 *bl_phy_append(u8 *pos, u16 tag, const void *p, u16 bytes)
{
	put_unaligned_le16(tag, pos);
	put_unaligned_le16(bytes, pos + 2);
	memcpy(pos + 4, p, bytes);
	return pos + 4 + bytes;
}

/* The only live command in this single-radio configuration is the
 * factory cold-start FORCE_CAL. No offsets supplied by the device
 * are used for mapping or restoring a previous calibration.
 */
static int bl_phy_rsp(struct ADAPTER *ad, u8 seq)
{
	u8 packet[24 + 8 + 8 + 4 + 16] __aligned(4) = {};
	struct INIT_WIFI_EVENT *event = (void *)(packet + 24);
	struct HAL_PHY_ACTION_TLV_HEADER *hdr = (void *)event->aucBuffer;
	struct HAL_PHY_ACTION_TLV *tlv = (void *)hdr->aucBuffer;
	struct INIT_EVENT_PHY_ACTION_RSP *result = (void *)tlv->aucBuffer;
	u32 got = 0, status;

	BUILD_BUG_ON(sizeof(*event) != 8 || sizeof(*hdr) != 8);
	BUILD_BUG_ON(sizeof(*tlv) != 4 || sizeof(*result) != 16);
	if (ad->chip_info->rxd_size != 24 || ad->chip_info->init_event_size != 8)
		return -EINVAL;
	if (kalIsCardRemoved(ad->prGlueInfo) || fgIsBusAccessFailed)
		return -ENODEV;
	status = nicRxWaitResponseByWaitingInterval(ad, IMG_DL_STATUS_PORT_IDX,
			packet, sizeof(packet), &got, CFG_PRE_CAL_SLEEP_WAITING_INTERVAL,
			CFG_PRE_CAL_RX_RESPONSE_TIMEOUT);
	if (status != WLAN_STATUS_SUCCESS)
		return -ETIMEDOUT;
	if (got != sizeof(packet) || event->ucEID != INIT_EVENT_ID_PHY_ACTION ||
	    event->ucSeqNum != seq ||
	    hdr->u4MagicNum != HAL_PHY_ACTION_MAGIC_NUM ||
	    hdr->ucVersion != HAL_PHY_ACTION_VERSION || hdr->ucTagNums != 1 ||
	    hdr->u2BufLength != sizeof(*tlv) + sizeof(*result) ||
	    tlv->u2Tag != HAL_PHY_ACTION_TAG_CAL ||
	    tlv->u2BufLength != sizeof(*result) ||
	    result->ucEvent != HAL_PHY_ACTION_CAL_FORCE_CAL_RSP)
		return -EPROTO;
	return result->ucStatus == HAL_PHY_ACTION_STATUS_SUCCESS ? 0 : -EIO;
}

static int bl_force_cal(struct ADAPTER *ad)
{
	struct connfem_epaelna_fem_info info = {};
	struct connfem_epaelna_laa_pin_info laa = {};
	struct bl_com_fem fem = {};
	struct INIT_CMD_PHY_ACTION_CAL cal = {
		.ucCmd = HAL_PHY_ACTION_CAL_FORCE_CAL_REQ,
	};
	struct HAL_PHY_ACTION_TLV_HEADER *hdr = NULL;
	struct CMD_INFO *cmd;
	u32 size, status, data_len = bl_precal_size;
	u8 *p, seq = 0;
	int ret;

	BUILD_BUG_ON(sizeof(info) != 136 || sizeof(fem) != 104);
	BUILD_BUG_ON(sizeof(laa) != 40 || sizeof(cal) != 4);
	BUILD_BUG_ON(HAL_PHY_ACTION_TAG_LAA != 3);
	BUILD_BUG_ON(INIT_CMD_ID_PHY_ACTION != 8 || INIT_EVENT_ID_PHY_ACTION != 5);
	BUILD_BUG_ON(sizeof(struct INIT_HIF_TX_HEADER) +
		     sizeof(struct INIT_HIF_TX_HEADER_PENDING_FOR_HW_32BYTES) != 64);

	if (READ_ONCE(g_NvramFsm) != NVRAM_STATE_READY ||
	    !data_len || data_len > MAX_CFG_FILE_WIFI_RECAL_SIZE)
		return -ENODATA;
	ret = connfem_epaelna_get_fem_info(&info);
	if (!ret)
		ret = connfem_epaelna_get_pin_info(&fem.pins);
	if (!ret)
		ret = connfem_epaelna_laa_get_pin_info(&laa); /* +15e844 */
	if (ret)
		return ret;
	if (fem.pins.count > ARRAY_SIZE(fem.pins.pin) ||
	    laa.count > ARRAY_SIZE(laa.pin) || laa.chip_id != 0x6877)
		return -EINVAL;
	fem.id = info.id;

	/* .text+15e898 and +15eb44. The wire request contains 4 TLVs
	 * and 0xa4 + n bytes of TLV data, followed by no padding.
	 */
	size = 64 + sizeof(*hdr) + 4 * sizeof(struct HAL_PHY_ACTION_TLV) +
	       sizeof(cal) + data_len + sizeof(fem) + sizeof(laa);
	cmd = cmdBufAllocateCmdInfo(ad, size);
	if (!cmd)
		return -ENOMEM;
	cmd->u2InfoBufLen = size;
	memset(cmd->pucInfoBuffer, 0, size);
	NIC_FILL_CMD_TX_HDR(ad, cmd->pucInfoBuffer, cmd->u2InfoBufLen,
			   INIT_CMD_ID_PHY_ACTION, INIT_CMD_PACKET_TYPE_ID,
			   &seq, FALSE, (void **)&hdr, TRUE, 0, S2D_INDEX_CMD_H2N);
	ret = -EINVAL;
	if ((u8 *)hdr != cmd->pucInfoBuffer + 64)
		goto out;
	hdr->u4MagicNum = HAL_PHY_ACTION_MAGIC_NUM;
	hdr->ucTagNums = 4;
	hdr->ucVersion = HAL_PHY_ACTION_VERSION;
	hdr->u2BufLength = size - 64 - sizeof(*hdr);
	p = bl_phy_append(hdr->aucBuffer, HAL_PHY_ACTION_TAG_CAL, &cal, sizeof(cal));
	p = bl_phy_append(p, HAL_PHY_ACTION_TAG_NVRAM, g_aucNvram_OnlyPreCal, data_len);
	p = bl_phy_append(p, HAL_PHY_ACTION_TAG_COM_FEM, &fem, sizeof(fem));
	p = bl_phy_append(p, HAL_PHY_ACTION_TAG_LAA, &laa, sizeof(laa));
	if (p != cmd->pucInfoBuffer + size)
		goto out;
	status = nicTxAcquireResource(ad, TC0_INDEX,
				      nicTxGetPageCount(ad, size, TRUE), TRUE);
	if (status == WLAN_STATUS_RESOURCES &&
	    nicTxPollingResource(ad, TC0_INDEX) == WLAN_STATUS_SUCCESS)
		status = nicTxAcquireResource(ad, TC0_INDEX,
					      nicTxGetPageCount(ad, size, TRUE), TRUE);
	if (status != WLAN_STATUS_SUCCESS) {
		ret = -ENOSPC;
		goto out;
	}
	status = nicTxInitCmd(ad, cmd, ad->chip_info->u2TxInitCmdPort);
	ret = status == WLAN_STATUS_SUCCESS ? bl_phy_rsp(ad, seq) : -EIO;
out:
	memzero_explicit(cmd->pucInfoBuffer, size);
	cmdBufFreeCmdInfo(ad, cmd);
	return ret;
}

uint32_t wlanPhyAction(struct ADAPTER *ad)
{
	int ret;

	bl8000_wlan_stage(BL_WLAN_PHY);
	if (!ad || !ad->prGlueInfo || !ad->chip_info ||
	    !bl8000_wlan_owns_power())
		ret = -ENODEV;
	else
		ret = bl_force_cal(ad);
	if (ret) {
		bl8000_wlan_fail(BL_WLAN_PHY, ret);
		return WLAN_STATUS_FAILURE;
	}
	return WLAN_STATUS_SUCCESS;
}
