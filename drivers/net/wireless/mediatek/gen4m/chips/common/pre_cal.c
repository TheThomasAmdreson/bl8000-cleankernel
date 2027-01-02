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

/* The EEA module walks two different extents. wlanGetEpaElnaFromNvram
 * uses the control limit; wlanLoadManufactureData uses the first all-zero
 * header instead. Finish both walks before the first power grant.
 */
struct bl_cal_layout {
	u32 first, base;
	u32 off16, len16;
	u32 off21, len21;
	u32 total;
};

static int bl_cal_reject(struct bl8000_wlan_cal_status *status,
			 const char *reason, int error)
{
	status->detail = reason;
	return error;
}

static int bl_cal_parse(const u8 *p, size_t size,
			struct bl8000_wlan_cal_status *status,
			struct bl_cal_layout *layout)
{
	const u32 prefix = offsetof(struct WIFI_CFG_PARAM_STRUCT, ucTypeID0);
	const u32 header = sizeof(struct WIFI_NVRAM_TAG_FORMAT);
	u32 limit, off, bytes, expected = 7;
	u8 seen[32] = {};
	bool range = false, tail = false;

	BUILD_BUG_ON(offsetof(struct WIFI_CFG_PARAM_STRUCT, ucTypeID0) != 256);
	BUILD_BUG_ON(offsetof(struct WIFI_CFG_PARAM_STRUCT, ucSupportCoAnt) != 243);
	BUILD_BUG_ON(sizeof(struct WIFI_NVRAM_TAG_FORMAT) != 3);
	BUILD_BUG_ON(sizeof(struct CMD_NVRAM_FRAGMENT) != 1500);
	BUILD_BUG_ON(MAX_CFG_FILE_WIFI_REC_SIZE < BL8000_WLAN_CAL_BYTES + 3);
	BUILD_BUG_ON(MAX_CFG_FILE_WIFI_RECAL_SIZE != 512);

	if (!status)
		return -EINVAL;
	*status = (struct bl8000_wlan_cal_status){ .path = "none", .tail = "none" };
	*layout = (struct bl_cal_layout){};
	if (!p || size != BL8000_WLAN_CAL_BYTES)
		return bl_cal_reject(status, "size", -EMSGSIZE);
	if (p[prefix])
		return bl_cal_reject(status, "control", -EINVAL);
	if (get_unaligned_le16(p + prefix + 1) < 3)
		return bl_cal_reject(status, "control_length", -EINVAL);
	limit = prefix + get_unaligned_le16(p + prefix + 4);
	if (limit <= prefix || limit > size)
		return bl_cal_reject(status, "fem_limit", -EMSGSIZE);

	/* .text+1c0f4..1c204: header 0/0/0 ends the entire command
	 * stream. Never borrow bytes beyond the authorized record, infer
	 * a command length from the FEM span, or pad a partial TLV.
	 */
	for (off = prefix; off < size; off += bytes) {
		u8 id;

		if (size - off < header)
			return bl_cal_reject(status, "header", -EBADMSG);
		id = p[off];
		bytes = header + get_unaligned_le16(p + off + 1);
		if (!id && bytes == header) {
			/* A whole zero marker may straddle the FEM limit,
			 * but never the actual end of the source record.
			 */
			if (off < limit && limit - off < header)
				tail = true;
			break;
		}
		if (!id && off != prefix)
			return bl_cal_reject(status, "duplicate_control", -EBADMSG);
		if (bytes > size - off)
			return bl_cal_reject(status, "tlv_size", -EMSGSIZE);
		if (bytes + (off == prefix ? prefix : 0) > sizeof(struct CMD_NVRAM_FRAGMENT))
			return bl_cal_reject(status, "fragment", -EMSGSIZE);
		if (seen[id >> 3] & BIT(id & 7))
			return bl_cal_reject(status, "duplicate_tag", -EBADMSG);
		seen[id >> 3] |= BIT(id & 7);

		if (off >= limit) {
			/* An ordinary trailing TLV must not define, extend or
			 * duplicate the already closed calibration interval.
			 */
			if ((id >= 7 && id <= 10) || id == 16 || id == 21)
				return bl_cal_reject(status, "fem_cross", -EBADMSG);
			tail = true;
			continue;
		}
		if (bytes > limit - off)
			return bl_cal_reject(status, "fem_cross", -EMSGSIZE);

		/* EEA .rodata+77306, .text+15e4ac..15e568. Only 7 and 10
		 * delimit the opaque span. An 8 or 9, if present, belongs
		 * inside that span. Do not invent either of them.
		 */
		if (id >= 7 && id <= 10) {
			if (id == 7)
				layout->first = off;
			else if (!layout->first || layout->base)
				return bl_cal_reject(status, "fem_order", -EBADMSG);
			if (bytes == header && id != 10)
				return bl_cal_reject(status, "fem_empty", -EBADMSG);
			if (id != expected++)
				range = true;
			if (id == 10)
				layout->base = off - layout->first;
		} else if (id == 16 || id == 21) {
			if (!layout->base || bytes == header)
				return bl_cal_reject(status, "fem_aux", -EBADMSG);
			/* +15e58c appends 16 after the current length of 21.
			 * A later 21 at +15e604 would overwrite that same
			 * region. Never guess an order or send overwritten data.
			 */
			if (id == 21) {
				if (layout->len16)
					return bl_cal_reject(status, "fem_overlap", -EBADMSG);
				layout->off21 = off;
				layout->len21 = bytes;
			} else {
				layout->off16 = off;
				layout->len16 = bytes;
			}
		} else if (layout->first && !layout->base) {
			if (bytes == header)
				return bl_cal_reject(status, "fem_empty", -EBADMSG);
			range = true;
		}
	}
	if (off == size)
		return bl_cal_reject(status, "missing_end", -EBADMSG);
	if (!layout->base)
		return bl_cal_reject(status, "fem_missing", -EBADMSG);
	layout->total = ALIGN(layout->base + layout->len21 + layout->len16, 4);
	if (layout->total > MAX_CFG_FILE_WIFI_RECAL_SIZE)
		return bl_cal_reject(status, "fem_overflow", -E2BIG);
	status->end = off;
	status->detail = "ok";
	status->path = range ? (tail ? "both" : "range") : (tail ? "tail" : "plain");
	/* Only publish a category after validation of the entire stream.
	 * A terminal header starts below the FEM limit in the marker case.
	 */
	if (tail)
		status->tail = off < limit ? "marker" : "records";
	return 0;
}

int bl8000_wlan_cal_check(const u8 *record, size_t bytes,
			  struct bl8000_wlan_cal_status *status)
{
	struct bl_cal_layout layout;

	return bl_cal_parse(record, bytes, status, &layout);
}

static int bl_fem_record(void)
{
	struct bl8000_wlan_cal_status status;
	struct bl_cal_layout layout;
	int ret;

	ret = bl_cal_parse(g_aucNvram, BL8000_WLAN_CAL_BYTES, &status, &layout);
	if (ret)
		return ret;
	memcpy(g_aucNvram_OnlyPreCal, g_aucNvram + layout.first, layout.base);
	if (layout.len21)
		memcpy(g_aucNvram_OnlyPreCal + layout.base,
		       g_aucNvram + layout.off21, layout.len21);
	if (layout.len16)
		memcpy(g_aucNvram_OnlyPreCal + layout.base + layout.len21,
		       g_aucNvram + layout.off16, layout.len16);
	bl_precal_size = layout.total;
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
static int bl_phy_rsp(struct ADAPTER *ad, u8 seq, enum bl8000_wlan_stage *stage)
{
	u8 packet[24 + 8 + 8 + 4 + 16] __aligned(4) = {};
	struct INIT_WIFI_EVENT *event = (void *)(packet + 24);
	struct HAL_PHY_ACTION_TLV_HEADER *hdr = (void *)event->aucBuffer;
	struct HAL_PHY_ACTION_TLV *tlv = (void *)hdr->aucBuffer;
	struct INIT_EVENT_PHY_ACTION_RSP *result = (void *)tlv->aucBuffer;
	u32 got = 0, status;

	BUILD_BUG_ON(sizeof(*event) != 8 || sizeof(*hdr) != 8);
	BUILD_BUG_ON(sizeof(*tlv) != 4 || sizeof(*result) != 16);
	*stage = BL_WLAN_PHY_WAIT;
	if (ad->chip_info->rxd_size != 24 || ad->chip_info->init_event_size != 8)
		return -EINVAL;
	if (kalIsCardRemoved(ad->prGlueInfo) || fgIsBusAccessFailed)
		return -ENODEV;
	status = nicRxWaitResponseByWaitingInterval(ad, IMG_DL_STATUS_PORT_IDX,
			packet, sizeof(packet), &got, CFG_PRE_CAL_SLEEP_WAITING_INTERVAL,
			CFG_PRE_CAL_RX_RESPONSE_TIMEOUT);
	if (status != WLAN_STATUS_SUCCESS)
		return fgIsBusAccessFailed ? -EIO : -ETIMEDOUT;
	*stage = BL_WLAN_PHY_REPLY;
	if (got != sizeof(packet))
		return -EMSGSIZE;
	if (event->ucEID != INIT_EVENT_ID_PHY_ACTION ||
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
	enum bl8000_wlan_stage stage = BL_WLAN_PHY_TX;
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
		return bl8000_wlan_fail(BL_WLAN_PHY_TX, -ENOMEM);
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
	ret = status == WLAN_STATUS_SUCCESS ? bl_phy_rsp(ad, seq, &stage) : -EIO;
out:
	if (ret)
		bl8000_wlan_fail(stage, ret);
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
