// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 MediaTek Inc.
 * BL8000 AXI command ring. Gen4m sw_wfdma.c (Motorola e98a79d08544),
 * BL8000 wlan_drv_gen4m.ko .text+0xda59c..0xdb0e4 and .data+0xb488.
 */
#include "precomp.h"
#include "bl8000_wlan.h"
#include <linux/io.h>

#define BL_SW_OFFSET 0x2bcc00U
#define BL_SW_SOURCE 0x7c0537fcU

/* Single built-in SOC5_0 controller. Lock order is caller TX lock then
 * bl_sw_lock. The provider owns and unmaps the window only after quiesce.
 */
static DEFINE_SPINLOCK(bl_sw_lock);
static int bl_sw_error;
static bool bl_backup_valid;

static struct SW_WFDMA_INFO *bl_sw(struct GLUE_INFO *glue)
{
	return &glue->prAdapter->chip_info->bus_info->rSwWfdmaInfo;
}

static struct SW_WFDMAD __iomem *bl_ring(struct SW_WFDMA_INFO *sw)
{
	return (struct SW_WFDMAD __iomem *)sw->pucIoremapAddr;
}

static void bl_sw_fault(int err)
{
	if (!READ_ONCE(bl_sw_error)) {
		WRITE_ONCE(bl_sw_error, err);
		bl8000_wlan_fail(BL_WLAN_CMD_WINDOW, err);
		glSetRstReason(RST_ACCESS_REG_FAIL);
		kalSetRstEvent();
	}
}

int bl8000_wlan_cmd_error(void)
{
	return READ_ONCE(bl_sw_error);
}

static void bl_sw_zero_locked(struct SW_WFDMA_INFO *sw)
{
	struct SW_WFDMAD __iomem *ring = bl_ring(sw);

	sw->u4CpuIdx = 0;
	sw->u4DmaIdx = 0;
	writel(0, &ring->u4DrvIdx);
	writel(0, &ring->u4FwIdx);
	memset_io(ring->aucBuf, 0, sizeof(ring->aucBuf));
	wmb();
}

void halSwWfdmaInit(struct GLUE_INFO *glue)
{
	struct SW_WFDMA_INFO *sw = bl_sw(glue);
	void __iomem *window = NULL;
	unsigned long flags;
	u32 addr = ~0U, bus, offset;
	int ret = -EINVAL;

	BUILD_BUG_ON(sizeof(struct SW_WFDMAD) != 6408);
	BUILD_BUG_ON(SW_WFDMA_EMI_SIZE != 6408);
	BUILD_BUG_ON(SW_WFDMA_CMD_NUM != 4 || SW_WFDMA_CMD_PKT_SIZE != 1600);
	BUILD_BUG_ON(TX_RING_SIZE != 1024);
	bl8000_wlan_stage(BL_WLAN_CMD_WINDOW);
	if (sw->pucIoremapAddr) {
		bl_sw_fault(-EBUSY);
		return;
	}
	WRITE_ONCE(bl_sw_error, 0);
	if (!sw->fgIsEnSwWfdma || !bl8000_wlan_owns_power() ||
	    sw->u4EmiOffsetAddr != BL_SW_SOURCE || sw->u4MaxCnt != TX_RING_SIZE ||
	    sw->u4EmiOffsetBase || sw->u4EmiOffsetMask != 0xffffff ||
	    sw->u4EmiOffset != BL_SW_OFFSET ||
	    !sw->rOps.triggerInt)
		goto failed;
	if (!halChipToStaticMapBusAddr(glue->prAdapter->chip_info, BL_SW_SOURCE, &bus) ||
	    bus != 0x537fc || !kalDevRegRead(glue, BL_SW_SOURCE, &addr) ||
	    addr == ~0U || addr == HIF_DEADFEED_VALUE || fgIsBusAccessFailed) {
		ret = -EIO;
		goto failed;
	}
	/* Factory masks the LK-published offset and keeps the configured default
	 * only when that masked value is zero. conninfra bounds and reserves the
	 * resulting window inside its validated EMI aperture.
	 */
	offset = (addr & sw->u4EmiOffsetMask) | sw->u4EmiOffsetBase;
	if (!offset)
		offset = sw->u4EmiOffset;
	pr_info("BL8000 Wi-Fi SW-WFDMA window: register=%#x offset=%#x size=%#x\n",
		addr, offset, SW_WFDMA_EMI_SIZE);
	ret = conninfra_wlan_cmd_window(offset, SW_WFDMA_EMI_SIZE, &window);
	if (ret || !window) {
		ret = ret ?: -ENXIO;
		goto failed;
	}
	spin_lock_irqsave(&bl_sw_lock, flags);
	sw->u4PortIdx = TX_RING_CMD_IDX_3;
	WRITE_ONCE(sw->u4EmiOffset, offset);
	sw->pucIoremapAddr = (void __force *)window;
	sw->prDmad = (struct SW_WFDMAD __force *)window;
	bl_backup_valid = false;
	bl_sw_zero_locked(sw);
	spin_unlock_irqrestore(&bl_sw_lock, flags);
	return;
failed:
	WRITE_ONCE(bl_sw_error, ret);
	bl8000_wlan_fail(BL_WLAN_CMD_WINDOW, ret);
}

void halSwWfdmaUninit(struct GLUE_INFO *glue)
{
	struct SW_WFDMA_INFO *sw = bl_sw(glue);
	unsigned long flags;

	spin_lock_irqsave(&bl_sw_lock, flags);
	sw->pucIoremapAddr = NULL;
	sw->prDmad = NULL;
	/* The live offset belongs to this session. On restart read the
	 * peer again, retaining the factory fallback only for zero. */
	WRITE_ONCE(sw->u4EmiOffset, BL_SW_OFFSET);
	bl_backup_valid = false;
	memzero_explicit(&sw->rBackup, sizeof(sw->rBackup));
	spin_unlock_irqrestore(&bl_sw_lock, flags);
}

void halSwWfdmaReset(struct SW_WFDMA_INFO *sw)
{
	unsigned long flags;

	spin_lock_irqsave(&bl_sw_lock, flags);
	if (bl_ring(sw) && !bl_sw_error)
		bl_sw_zero_locked(sw);
	spin_unlock_irqrestore(&bl_sw_lock, flags);
}

void halSwWfdmaBackup(struct GLUE_INFO *glue)
{
	struct SW_WFDMA_INFO *sw = bl_sw(glue);
	unsigned long flags;

	spin_lock_irqsave(&bl_sw_lock, flags);
	bl_backup_valid = false;
	if (bl_ring(sw) && !bl_sw_error) {
		sw->u4CpuIdxBackup = sw->u4CpuIdx;
		sw->u4DmaIdxBackup = sw->u4DmaIdx;
		memcpy_fromio(&sw->rBackup, bl_ring(sw), sizeof(sw->rBackup));
		if (sw->rBackup.u4DrvIdx < SW_WFDMA_CMD_NUM &&
		    sw->rBackup.u4FwIdx < SW_WFDMA_CMD_NUM &&
		    sw->u4CpuIdxBackup < TX_RING_SIZE && sw->u4DmaIdxBackup < TX_RING_SIZE)
			bl_backup_valid = true;
		else
			bl_sw_fault(-EPROTO);
	}
	spin_unlock_irqrestore(&bl_sw_lock, flags);
}

/* One slot is always reserved. A full ring waits for the peer IRQ. */
static int bl_sw_put(struct GLUE_INFO *glue, const void *src, u32 len)
{
	struct SW_WFDMA_INFO *sw = bl_sw(glue);
	struct SW_WFDMAD __iomem *ring = bl_ring(sw);
	u32 drv, fw, next;

	if (!src || !len || len > SW_WFDMA_CMD_PKT_SIZE)
		return -EMSGSIZE;
	drv = readl(&ring->u4DrvIdx);
	fw = readl(&ring->u4FwIdx);
	if (drv >= SW_WFDMA_CMD_NUM || fw >= SW_WFDMA_CMD_NUM)
		return -EPROTO;
	next = (drv + 1) % SW_WFDMA_CMD_NUM;
	if (next == fw)
		return -EAGAIN;
	memcpy_toio(ring->aucBuf[drv], src, len);
	wmb();
	writel(next, &ring->u4DrvIdx);
	wmb();
	return 0;
}

void halSwWfdmaRestore(struct GLUE_INFO *glue)
{
	struct SW_WFDMA_INFO *sw = bl_sw(glue);
	struct SW_WFDMAD *old = &sw->rBackup;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&bl_sw_lock, flags);
	if (!bl_ring(sw) || bl_sw_error || !bl_backup_valid)
		goto out;
	bl_backup_valid = false;
	sw->u4CpuIdx = sw->u4CpuIdxBackup;
	sw->u4DmaIdx = sw->u4DmaIdxBackup;
	while (old->u4FwIdx != old->u4DrvIdx) {
		ret = bl_sw_put(glue, old->aucBuf[old->u4FwIdx], SW_WFDMA_CMD_PKT_SIZE);
		if (ret) {
			bl_sw_fault(ret);
			break;
		}
		old->u4FwIdx = (old->u4FwIdx + 1) % SW_WFDMA_CMD_NUM;
		sw->rOps.triggerInt(glue);
	}
	memzero_explicit(old, sizeof(*old));
out:
	spin_unlock_irqrestore(&bl_sw_lock, flags);
}

void halSwWfdmaGetCidx(struct GLUE_INFO *glue, uint32_t *idx)
{
	*idx = READ_ONCE(bl_sw(glue)->u4CpuIdx);
}

void halSwWfdmaGetDidx(struct GLUE_INFO *glue, uint32_t *idx)
{
	*idx = smp_load_acquire(&bl_sw(glue)->u4DmaIdx);
}

static bool bl_sw_send_locked(struct GLUE_INFO *glue)
{
	struct SW_WFDMA_INFO *sw = bl_sw(glue);
	struct RTMP_TX_RING *tx = &glue->rHifInfo.TxRing[TX_RING_CMD_IDX_3];
	bool pending = false;

	if (bl_sw_error || !bl_ring(sw))
		return false;
	while (sw->u4DmaIdx != sw->u4CpuIdx) {
		struct RTMP_DMACB *cell;
		struct TXD_STRUCT *desc;
		int ret;

		if (sw->u4DmaIdx >= TX_RING_SIZE || sw->u4CpuIdx >= TX_RING_SIZE) {
			bl_sw_fault(-EPROTO);
			return false;
		}
		cell = &tx->Cell[sw->u4DmaIdx];
		desc = (struct TXD_STRUCT *)cell->AllocVa;
		if (!desc || !cell->DmaBuf.AllocVa) {
			bl_sw_fault(-ENXIO);
			return false;
		}
		ret = bl_sw_put(glue, cell->DmaBuf.AllocVa, desc->SDLen0);
		if (ret == -EAGAIN)
			return true;
		if (ret) {
			bl_sw_fault(ret);
			return false;
		}
		desc->DMADONE = 1;
		smp_store_release(&sw->u4DmaIdx, (sw->u4DmaIdx + 1) % TX_RING_SIZE);
		sw->rOps.triggerInt(glue);
		pending = true;
	}
	return pending;
}

void halSwWfdmaSetCidx(struct GLUE_INFO *glue, uint32_t idx)
{
	unsigned long flags;

	spin_lock_irqsave(&bl_sw_lock, flags);
	if (idx >= TX_RING_SIZE)
		bl_sw_fault(-ERANGE);
	else {
		WRITE_ONCE(bl_sw(glue)->u4CpuIdx, idx);
		bl_sw_send_locked(glue);
	}
	spin_unlock_irqrestore(&bl_sw_lock, flags);
}

bool halSwWfdmaWriteCmd(struct GLUE_INFO *glue)
{
	unsigned long flags;
	bool pending;

	spin_lock_irqsave(&bl_sw_lock, flags);
	pending = bl_sw_send_locked(glue);
	spin_unlock_irqrestore(&bl_sw_lock, flags);
	return pending;
}

bool halSwWfdmaProcessDmaDone(struct GLUE_INFO *glue)
{
	if (bl8000_wlan_cmd_error())
		return false;
	halWpdmaProcessCmdDmaDone(glue, TX_RING_CMD_IDX_3);
	return halSwWfdmaWriteCmd(glue);
}
