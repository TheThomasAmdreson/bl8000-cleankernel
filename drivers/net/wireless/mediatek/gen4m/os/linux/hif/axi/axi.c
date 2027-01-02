// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2010, 2016 MediaTek Inc.
 * BL8000 AXI HIF, adapted under GPLv2 from Gen4m Linux axi.c
 * (Motorola e98a79d085446a96344450da24282c2881fcef63) and the factory
 * module .text+0xdb2e0..0xdcf18. Single platform device, WMT serialized.
 */
#include "gl_os.h"
#include "hif_pdma.h"
#include "precomp.h"
#include "mt66xx_reg.h"
#include "bl8000_wlan.h"
#include <bl8000_wmt.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/mt6877-emi.h>

#define BL_WIFI_BASE 0x18000000U
#define BL_WIFI_SIZE 0x700000U
#define BL_POOL_SIZE MT6877_WLAN_POOL_BYTES
#define BL_TX_BYTES ALIGN(AXI_TX_MAX_SIZE_PER_FRAME + 32U, 8)

static probe_card pfWlanProbe;
static remove_card pfWlanRemove;
struct platform_device *g_prPlatDev;
static struct GLUE_INFO *irq_glue;
static void __iomem *csr;
static int main_irq, sw_irq;
static bool probed;
/* The failed callback already freed its private wiphy and netdev. */
static bool probe_unwound;
static bool driver_registered;
enum bl_pool_owner {
	BL_POOL_NONE,
	BL_POOL_PLATFORM,
	BL_POOL_DRIVER,
};
static enum bl_pool_owner pool_attached;
static DEFINE_MUTEX(axi_bind_lock);

static struct HIF_PREALLOC_MEM grMem;
static struct bl_pool_chunk {
	dma_addr_t dma;
	void *cpu;
	size_t bytes;
} chunks[5];
static const u32 bl_chunk_sizes[] = {
	0x800000, 0x400000, 0x200000, 0x100000, 0x20000,
};

static struct mt66xx_chip_info *bl_chip(void)
{
	return mt66xx_driver_data_soc5_0.chip_info;
}

struct mt66xx_hif_driver_data *get_platform_driver_data(void)
{
	struct platform_device *pdev = READ_ONCE(g_prPlatDev);

	return pdev ? platform_get_drvdata(pdev) : NULL;
}

void glGetChipInfo(void **out)
{
	if (out)
		*out = get_platform_driver_data() ? bl_chip() : NULL;
}

struct mt66xx_chip_info *glGetChipInfoV2(void)
{
	return get_platform_driver_data() ? bl_chip() : NULL;
}

struct mt66xx_hif_driver_data *glGetDriverData(void)
{
	return get_platform_driver_data();
}

void glGetDev(void *ctx, struct device **dev)
{
	if (dev)
		*dev = ctx && ctx == g_prPlatDev ? &g_prPlatDev->dev : NULL;
}

void glGetHifDev(struct GL_HIF_INFO *hif, struct device **dev)
{
	if (dev)
		*dev = hif ? hif->prDmaDev : NULL;
}

static int carve(struct HIF_MEM *slots, u32 count, u32 bytes)
{
	u32 i, n = ALIGN(bytes, 8);

	if (!n || grMem.u4Offset > BL_POOL_SIZE ||
	    count > (BL_POOL_SIZE - grMem.u4Offset) / n)
		return -ENOSPC;
	for (i = 0; i < count; ++i) {
		slots[i].pa = grMem.pucRsvMemBase + grMem.u4Offset;
		slots[i].va = grMem.pucRsvMemVirBase + grMem.u4Offset;
		grMem.u4Offset += n;
	}
	return 0;
}

static int bl_pool_layout(void)
{
	u32 i, count;

	/* .bss+15b38, size 0x143c0. HE80 has 2 data rings per band pair,
	 * one event ring and two TX free-done RX rings.
	 */
	BUILD_BUG_ON(sizeof(grMem) != 0x143c0);
	BUILD_BUG_ON(NUM_OF_RX_RING != 5 || NUM_OF_TX_RING != 5);
	BUILD_BUG_ON(TX_RING_SIZE != 1024 || RX_RING0_SIZE != 1024 ||
		     RX_RING1_SIZE != 16 || HIF_TX_MSDU_TOKEN_NUM != 2048);
	BUILD_BUG_ON(CFG_RX_MAX_PKT_SIZE != 0x930 || RX_BUFFER_AGGRESIZE != 0xf00);
	BUILD_BUG_ON(AXI_TX_CMD_BUFF_SIZE != 4096);
	if (carve(grMem.rTxDesc, NUM_OF_TX_RING, TX_RING_SIZE * TXD_SIZE))
		return -ENOSPC;
	for (i = 0; i < NUM_OF_RX_RING; ++i) {
		count = i == RX_RING_DATA_IDX_0 || i == RX_RING_DATA1_IDX_2 ?
			RX_RING0_SIZE : RX_RING1_SIZE;
		if (carve(&grMem.rRxDesc[i], 1, count * RXD_SIZE))
			return -ENOSPC;
	}
	if (carve(grMem.rTxCmdBuf, TX_RING_SIZE, AXI_TX_CMD_BUFF_SIZE) ||
	    carve(grMem.rRxDataBuf, RX_RING0_SIZE, CFG_RX_MAX_PKT_SIZE) ||
	    carve(grMem.rRxEventBuf, RX_RING1_SIZE, RX_BUFFER_AGGRESIZE) ||
	    carve(grMem.rRxData1Buf, RX_RING0_SIZE, RX_BUFFER_AGGRESIZE) ||
	    carve(grMem.rTxFreeDoneEvent0Buf, RX_RING1_SIZE, RX_BUFFER_AGGRESIZE) ||
	    carve(grMem.rTxFreeDoneEvent1Buf, RX_RING1_SIZE, RX_BUFFER_AGGRESIZE) ||
	    carve(grMem.rMsduBuf, HIF_TX_MSDU_TOKEN_NUM, BL_TX_BYTES))
		return -ENOSPC;
	return 0;
}

/* of_platform_device_create_pdata() already assigns memory-region[0]
 * on this 4.19 tree, just like the factory Image at +0xdf2c64. The
 * assignment is not an allocation. Reuse only this exact pool. A
 * second successful init would add another entry to the OF release
 * list even if dma_assign_coherent_memory() rejected a replacement. */
static int bl_pool_attach(struct device *dev, const struct reserved_mem *rmem)
{
	int ret;

	if (pool_attached != BL_POOL_NONE)
		return -EBUSY;
	if (dev->dma_mem) {
		if (!rmem->priv || dev->dma_mem != rmem->priv)
			return -EBUSY;
		pool_attached = BL_POOL_PLATFORM;
		return 0;
	}

	ret = of_reserved_mem_device_init(dev);
	if (ret)
		return ret;
	if (!rmem->priv || dev->dma_mem != rmem->priv) {
		of_reserved_mem_device_release(dev);
		return -ENODEV;
	}
	pool_attached = BL_POOL_DRIVER;
	return 0;
}

static void bl_pool_free(struct device *dev)
{
	int i;

	for (i = ARRAY_SIZE(chunks) - 1; i >= 0; --i) {
		struct bl_pool_chunk *c = &chunks[i];

		if (c->cpu) {
			memzero_explicit(c->cpu, c->bytes);
			dma_free_coherent(dev, c->bytes, c->cpu, c->dma);
		}
	}
	memset(chunks, 0, sizeof(chunks));
	memset(&grMem, 0, sizeof(grMem));
	/* The chunks belong to AXI. The original OF assignment does not. */
	if (pool_attached == BL_POOL_DRIVER)
		of_reserved_mem_device_release(dev);
	pool_attached = BL_POOL_NONE;
}

/* Recheck the complete allocation before each cold start, resume and
 * recovery. No firmware SET is allowed through this path. */
static int bl_pool_verify(void)
{
	u32 i, offset = 0;

	if (!pool_attached || !g_prPlatDev || !grMem.u4Offset ||
	    grMem.u4Offset > BL_POOL_SIZE || grMem.u4RsvMemSize != BL_POOL_SIZE ||
	    grMem.pucRsvMemBase != chunks[0].dma ||
	    grMem.pucRsvMemVirBase != chunks[0].cpu)
		return -ESTALE;
	for (i = 0; i < ARRAY_SIZE(chunks); ++i) {
		const struct bl_pool_chunk *c = &chunks[i];

		if (!c->cpu || c->bytes != bl_chunk_sizes[i] ||
		    c->dma != grMem.pucRsvMemBase + offset ||
		    c->cpu != grMem.pucRsvMemVirBase + offset)
			return -ESTALE;
		offset += c->bytes;
	}
	return mt6877_emi_verify_wlan(&g_prPlatDev->dev, chunks[0].dma, offset);
}

static int bl_pool_alloc(struct device *dev)
{
	enum bl8000_wlan_stage step = BL_WLAN_POOL_ALLOC;
	const struct reserved_mem *rmem;
	u32 i, offset = 0;
	int ret;

	rmem = mt6877_emi_wlan_reservation(dev);
	if (!rmem)
		return bl8000_wlan_fail(BL_WLAN_POOL_RESERVE, -EINVAL);
	ret = bl_pool_attach(dev, rmem);
	if (ret)
		return bl8000_wlan_fail(BL_WLAN_POOL_ATTACH, ret);
	bl8000_wlan_stage(step);
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto fail;
	/* Linux 4.19 allocates power-of-two extents from this exclusive
	 * no-map pool. Only adjacent CPU and DMA ranges are accepted.
	 */
	BUILD_BUG_ON(ARRAY_SIZE(chunks) != ARRAY_SIZE(bl_chunk_sizes));
	for (i = 0; i < ARRAY_SIZE(chunks); ++i) {
		struct bl_pool_chunk *c = &chunks[i];

		c->bytes = bl_chunk_sizes[i];
		c->cpu = dma_alloc_coherent(dev, c->bytes, &c->dma, GFP_KERNEL);
		if (!c->cpu) {
			ret = -ENOMEM;
			goto fail;
		}
		if (c->dma != rmem->base + offset ||
		    c->cpu != chunks[0].cpu + offset) {
			ret = -ERANGE;
			goto fail;
		}
		offset += c->bytes;
	}
	grMem.pucRsvMemBase = chunks[0].dma;
	grMem.pucRsvMemVirBase = chunks[0].cpu;
	grMem.u4RsvMemSize = offset;
	/* OEM mtk_axi_probe .text+0xdbae8: cover the full DT reservation
	 * before carving descriptors or registering either callback. */
	step = BL_WLAN_POOL_BIND;
	bl8000_wlan_stage(step);
	ret = offset == BL_POOL_SIZE ?
		mt6877_emi_bind_wlan(dev, chunks[0].dma, offset) : -ERANGE;
	if (ret)
		goto fail;
	step = BL_WLAN_POOL_LAYOUT;
	bl8000_wlan_stage(step);
	ret = bl_pool_layout();
	if (!ret)
		return 0;
fail:
	bl8000_wlan_fail(step, ret);
	bl_pool_free(dev);
	return ret;
}

/* Snapshot assignment and cached EMI evidence in bind -> EMI lock order.
 * No SMC, DMA operation, or device access. Owner means the current OF
 * assignment, independently of who installed the EMI rule at boot. */
int bl8000_wlan_memory_status(char *buf, size_t size)
{
	const char *owner;
	unsigned int i, count = 0;
	int len;

	if (size < 256)
		return -ENOSPC;
	mutex_lock(&axi_bind_lock);
	owner = pool_attached == BL_POOL_PLATFORM ? "platform" :
		pool_attached == BL_POOL_DRIVER ? "driver" : "none";
	for (i = 0; i < ARRAY_SIZE(chunks); i++)
		if (chunks[i].cpu)
			count++;
	len = mt6877_emi_wlan_status(buf, size);
	if (len > 0 && (size_t)len < size && buf[len - 1] == '\n') {
		len--;
		len += scnprintf(buf + len, size - len, " pool=%s chunks=%u\n",
				 owner, count);
	} else {
		len = -EIO;
	}
	mutex_unlock(&axi_bind_lock);
	return len;
}

static void bl_bind_buf(struct RTMP_DMABUF *buf, struct HIF_MEM *slot, u32 max)
{
	buf->AllocVa = NULL;
	if (!slot || !slot->va || !buf->AllocSize || buf->AllocSize > max)
		return;
	buf->AllocVa = slot->va;
	buf->AllocPa = slot->pa;
	memset(buf->AllocVa, 0, buf->AllocSize);
}

static void axiAllocTxDesc(struct GL_HIF_INFO *h, struct RTMP_DMABUF *buf, u32 n)
{
	bl_bind_buf(buf, n < NUM_OF_TX_RING ? &grMem.rTxDesc[n] : NULL,
		    TX_RING_SIZE * TXD_SIZE);
}

static void axiAllocRxDesc(struct GL_HIF_INFO *h, struct RTMP_DMABUF *buf, u32 n)
{
	u32 count = n == RX_RING_DATA_IDX_0 || n == RX_RING_DATA1_IDX_2 ?
		    RX_RING0_SIZE : RX_RING1_SIZE;

	bl_bind_buf(buf, n < NUM_OF_RX_RING ? &grMem.rRxDesc[n] : NULL,
		    count * RXD_SIZE);
}

static bool axiAllocTxCmdBuf(struct RTMP_DMABUF *buf, u32 ring, u32 idx)
{
	if (ring != TX_RING_CMD_IDX_3 && ring != TX_RING_FWDL_IDX_4)
		return ring < NUM_OF_TX_RING;
	if (idx >= TX_RING_SIZE)
		return false;
	buf->AllocSize = AXI_TX_CMD_BUFF_SIZE;
	bl_bind_buf(buf, &grMem.rTxCmdBuf[idx], AXI_TX_CMD_BUFF_SIZE);
	return buf->AllocVa != NULL;
}

static void axiAllocTxDataBuf(struct MSDU_TOKEN_ENTRY *token, u32 idx)
{
	if (idx >= HIF_TX_MSDU_TOKEN_NUM) {
		token->prPacket = NULL;
		return;
	}
	token->prPacket = grMem.rMsduBuf[idx].va;
	token->rDmaAddr = grMem.rMsduBuf[idx].pa;
}

static void *axiAllocRxBuf(struct GL_HIF_INFO *h, struct RTMP_DMABUF *buf,
			   u32 ring, u32 idx)
{
	struct HIF_MEM *slots;
	u32 count = RX_RING1_SIZE, max = RX_BUFFER_AGGRESIZE;

	switch (ring) {
	case RX_RING_DATA_IDX_0:
		slots = grMem.rRxDataBuf;
		count = RX_RING0_SIZE;
		max = CFG_RX_MAX_PKT_SIZE;
		break;
	case RX_RING_EVT_IDX_1:
		slots = grMem.rRxEventBuf;
		break;
	case RX_RING_DATA1_IDX_2:
		slots = grMem.rRxData1Buf;
		count = RX_RING0_SIZE;
		break;
	case RX_RING_TXDONE0_IDX_3:
		slots = grMem.rTxFreeDoneEvent0Buf;
		break;
	case RX_RING_TXDONE1_IDX_4:
		slots = grMem.rTxFreeDoneEvent1Buf;
		break;
	default:
		return NULL;
	}
	bl_bind_buf(buf, idx < count ? &slots[idx] : NULL, max);
	return buf->AllocVa;
}

static bool axiCopyCmd(struct GL_HIF_INFO *h, struct RTMP_DMACB *cell,
		       void *unused, void *a, u32 len_a, void *b, u32 len_b)
{
	struct RTMP_DMABUF *buf = &cell->DmaBuf;

	if (!buf->AllocVa || (!a && len_a) || (!b && len_b) ||
	    len_a > buf->AllocSize || len_b > buf->AllocSize - len_a)
		return false;
	if (len_a)
		memcpy(buf->AllocVa, a, len_a);
	if (len_b)
		memcpy(buf->AllocVa + len_a, b, len_b);
	cell->PacketPa = buf->AllocPa;
	dma_wmb();
	return true;
}

static bool axiCopyEvent(struct GL_HIF_INFO *h, struct RTMP_DMACB *cell,
			 struct RXD_STRUCT *desc, struct RTMP_DMABUF *buf,
			 u8 *dst, u32 len)
{
	u32 bytes = desc->SDLen0;

	if (!buf->AllocVa || !dst || !bytes || bytes > len || bytes > buf->AllocSize)
		return false;
	dma_rmb();
	memcpy(dst, buf->AllocVa, bytes);
	if (bytes < len)
		memset(dst + bytes, 0, len - bytes);
	return true;
}

static bool axiCopyTxData(struct MSDU_TOKEN_ENTRY *token, void *src, u32 len)
{
	if (!token->prPacket || !src || !len || len > BL_TX_BYTES)
		return false;
	memcpy(token->prPacket, src, len);
	dma_wmb();
	return true;
}

static bool axiCopyRxData(struct GL_HIF_INFO *h, struct RTMP_DMACB *cell,
			  struct RTMP_DMABUF *buf, struct SW_RFB *rfb)
{
	struct RXD_STRUCT *desc = (void *)cell->AllocVa;
	struct sk_buff *skb = rfb->pvPacket;
	u32 n = desc->SDLen0;

	if (!buf->AllocVa || !skb || !skb->data || !n || n > buf->AllocSize ||
	    n > CFG_RX_MAX_PKT_SIZE || n > skb_end_pointer(skb) - skb->data)
		return false;
	dma_rmb();
	memcpy(skb->data, buf->AllocVa, n);
	return true;
}

void glSetHifInfo(struct GLUE_INFO *glue, unsigned long cookie)
{
	struct GL_HIF_INFO *h = &glue->rHifInfo;
	struct HIF_MEM_OPS *ops = &h->rMemOps;

	h->pdev = (struct platform_device *)cookie;
	h->prDmaDev = &h->pdev->dev;
	h->CSRBaseAddress = (void __force *)csr;
	SET_NETDEV_DEV(glue->prDevHandler, h->prDmaDev);
	glue->u4InfType = MT_DEV_INF_AXI;
	h->fgIsPowerOff = true;
	h->fgIsDumpLog = false;
	memset(ops, 0, sizeof(*ops));
	ops->allocTxDesc = axiAllocTxDesc;
	ops->allocRxDesc = axiAllocRxDesc;
	ops->allocTxCmdBuf = axiAllocTxCmdBuf;
	ops->allocTxDataBuf = axiAllocTxDataBuf;
	ops->allocRxBuf = axiAllocRxBuf;
	ops->copyCmd = axiCopyCmd;
	ops->copyEvent = axiCopyEvent;
	ops->copyTxData = axiCopyTxData;
	ops->copyRxData = axiCopyRxData;
}

void glClearHifInfo(struct GLUE_INFO *glue)
{
	struct GL_HIF_INFO *h = &glue->rHifInfo;

	if (irq_glue == glue)
		glBusFreeIrq(glue->prDevHandler, glue);
	h->CSRBaseAddress = NULL;
	h->prDmaDev = NULL;
	h->pdev = NULL;
}

u_int8_t glBusInit(void *data)
{
	return data && data == g_prPlatDev && csr && pool_attached &&
	       bl8000_wlan_owns_power();
}

void glBusRelease(void *data)
{
	/* The coherent pool belongs to the platform device. */
	dma_wmb();
}

u_int8_t glIsReadClearReg(uint32_t reg)
{
	return TRUE;
}

void glSetPowerState(struct GLUE_INFO *glue, uint32_t mode)
{
	/* Legacy D-state notification, no independent AXI switch exists. */
	if (glue)
		glue->rHifInfo.fgIsPowerOff = (mode != ParamDeviceStateD0);
}

static irqreturn_t mtk_axi_interrupt(int irq, void *cookie)
{
	struct GLUE_INFO *glue = cookie;

	if (!glue || !glue->prAdapter || !bl8000_wlan_owns_power())
		return IRQ_NONE;
	halDisableInterrupt(glue->prAdapter);
	if (!test_bit(GLUE_FLAG_HALT_BIT, &glue->ulFlag))
		kalSetIntEvent(glue);
	return IRQ_HANDLED;
}

static irqreturn_t mtk_sw_int_thread_handler(int irq, void *cookie)
{
	struct ADAPTER *ad = cookie;

	if (!ad || !ad->prGlueInfo || !bl8000_wlan_owns_power())
		return IRQ_NONE;
	if (test_bit(GLUE_FLAG_HALT_BIT, &ad->prGlueInfo->ulFlag) ||
	    !asicConnac2xSwIntHandler(ad))
		disable_irq_nosync(irq);
	return IRQ_HANDLED;
}

int32_t glBusSetIrq(void *data, void *isr, void *cookie)
{
	struct GLUE_INFO *glue = cookie;
	struct GL_HIF_INFO *h;
	int ret;

	if (!data || !glue || !glue->prAdapter || irq_glue ||
	    !bl8000_wlan_owns_power() || main_irq <= 0 || sw_irq <= 0)
		return bl8000_wlan_fail(BL_WLAN_IRQ, -EINVAL);
	h = &glue->rHifInfo;
	h->bl_irq_quiet = false;
	h->u4IrqId = main_irq;
	h->u4IrqId_1 = sw_irq;
	ret = request_irq(main_irq, mtk_axi_interrupt, 0, "bl8000-wlan", glue);
	if (ret)
		goto failed;
	/* The factory top half masks SPI 478 until the thread has handled
	 * PCCIF. IRQF_ONESHOT provides the same lifetime on this dedicated IRQ.
	 */
	ret = request_threaded_irq(sw_irq, NULL, mtk_sw_int_thread_handler,
				   IRQF_ONESHOT, "bl8000-wlan-sw", glue->prAdapter);
	if (ret) {
		free_irq(main_irq, glue);
		goto failed;
	}
	irq_glue = glue;
	return 0;
failed:
	h->u4IrqId = 0;
	h->u4IrqId_1 = 0;
	return bl8000_wlan_fail(BL_WLAN_IRQ, ret);
}

void bl8000_wlan_irq_quiet(struct GLUE_INFO *glue)
{
	if (!glue || irq_glue != glue || glue->rHifInfo.bl_irq_quiet)
		return;
	WRITE_ONCE(glue->rHifInfo.bl_irq_quiet, true);
	disable_irq(sw_irq);
	disable_irq(main_irq);
}

void glBusFreeIrq(void *data, void *cookie)
{
	struct GLUE_INFO *glue = cookie;

	if (!glue || irq_glue != glue)
		return;
	bl8000_wlan_irq_quiet(glue);
	free_irq(sw_irq, glue->prAdapter);
	free_irq(main_irq, glue);
	irq_glue = NULL;
	glue->rHifInfo.u4IrqId = 0;
	glue->rHifInfo.u4IrqId_1 = 0;
}

/* The entire probe/remove pair is serialized by WMT. No callback from
 * here may wait for the reset worker that is currently calling WMT.
 */
int hifAxiRemove(void)
{
	int ret, stopped = 0;
	unsigned int i;

	bl8000_wlan_reset_live(false);
	bl8000_wlan_stage(BL_WLAN_QUIESCE);
	if (probed) {
		pfWlanRemove();
		/* The original remove callback is void. A failed station
		 * shutdown must veto automatic restart even after WM and PG
		 * have both been safely released. A second stop can confirm
		 * this already released state without replaying remove. */
		stopped = bl8000_sta_stop_result();
		probed = false;
	} else if (probe_unwound) {
		stopped = bl8000_sta_stop_result();
		probe_unwound = false;
	}
	if (irq_glue || bl_chip()->bus_info->rSwWfdmaInfo.pucIoremapAddr)
		return bl8000_wlan_fail(BL_WLAN_QUIESCE, -EBUSY);
	bl8000_wlan_fw_release();
	bl8000_wlan_cal_clear();
	ret = bl8000_wlan_rf_off();
	if (ret)
		return ret;
	if (bl8000_wlan_owns_power()) {
		ret = asicConnac2xPwrOffWmMcu(bl_chip());
		if (ret)
			return ret;
	}
	/* Do not clear or release any descriptor while hardware can own it. */
	for (i = 0; i < ARRAY_SIZE(chunks); ++i)
		if (chunks[i].cpu)
			memzero_explicit(chunks[i].cpu, chunks[i].bytes);
	WRITE_ONCE(fgIsResetting, FALSE);
	bl8000_wlan_stage(BL_WLAN_OFF);
	return stopped;
}

static int hifAxiProbe(void)
{
	int ret;

	if (!g_prPlatDev || !pfWlanProbe || !pfWlanRemove ||
	    !pool_attached || !csr)
		return -ENODEV;
	if (probed || probe_unwound || irq_glue || bl8000_wlan_owns_power() ||
	    bl8000_wlan_owns_rf())
		return -EBUSY;
	bl8000_wlan_begin(BL_WLAN_CAL_FILE);
	ret = bl8000_wlan_cal_prepare();
	if (ret)
		return ret;
	ret = bl8000_wlan_fw_prepare(&g_prPlatDev->dev);
	if (ret) {
		bl8000_wlan_cal_clear();
		return ret;
	}
	bl8000_wlan_stage(BL_WLAN_POOL_VERIFY);
	ret = bl_pool_verify();
	if (ret) {
		bl8000_wlan_fw_release();
		bl8000_wlan_cal_clear();
		return bl8000_wlan_fail(BL_WLAN_POOL_VERIFY, ret);
	}
	ret = asicConnac2xPwrOnWmMcu(bl_chip());
	if (ret) {
		/* Without a grant the callback owns only the RAM staging.
		 * After PG, WMT is the sole owner of the remove callback.
		 */
		if (!bl8000_wlan_owns_power() && !bl8000_wlan_owns_rf()) {
			bl8000_wlan_fw_release();
			bl8000_wlan_cal_clear();
		}
		return ret;
	}
	bl8000_wlan_stage(BL_WLAN_PROBE);
	ret = pfWlanProbe(g_prPlatDev, &mt66xx_driver_data_soc5_0);
	bl8000_wlan_fw_release();
	if (ret) {
		probe_unwound = true;
		if (ret < -MAX_ERRNO || ret > 0)
			ret = -EIO;
		return bl8000_wlan_fail(BL_WLAN_PROBE, ret);
	}
	probed = true;
	if (mt6877_emi_wlan_faulted())
		return bl8000_wlan_fail(BL_WLAN_POOL_FAULT, -EIO);
	if (READ_ONCE(g_NvramFsm) != NVRAM_STATE_SEND_TO_FW ||
	    !irq_glue || !irq_glue->u4ReadyFlag ||
	    !bl_chip()->bus_info->rSwWfdmaInfo.pucIoremapAddr)
		return bl8000_wlan_fail(BL_WLAN_AXI_READY, -ENODATA);
	bl8000_wlan_reset_live(true);
	ret = bl8000_wlan_last_error();
	if (ret)
		return ret;
	bl8000_wlan_stage(BL_WLAN_ON);
	return 0;
}

static int bl_resources(struct platform_device *pdev)
{
	struct device_node *node = pdev->dev.of_node;
	struct resource res;
	u32 cells[6];
	int ret;

	if (!node || !of_device_is_compatible(node, "mediatek,wifi"))
		return -ENODEV;
	ret = of_address_to_resource(node, 0, &res);
	if (ret)
		return ret;
	if (res.start != BL_WIFI_BASE || resource_size(&res) != BL_WIFI_SIZE ||
	    of_property_count_u32_elems(node, "interrupts") != ARRAY_SIZE(cells) ||
	    of_property_read_u32_array(node, "interrupts", cells, ARRAY_SIZE(cells)) ||
	    cells[0] || cells[1] != 0x1cf || cells[2] != IRQ_TYPE_LEVEL_HIGH ||
	    cells[3] || cells[4] != 0x1de || cells[5] != IRQ_TYPE_LEVEL_HIGH)
		return -EINVAL;
	main_irq = platform_get_irq(pdev, 0);
	if (main_irq <= 0)
		return main_irq ?: -EINVAL;
	sw_irq = platform_get_irq(pdev, 1);
	if (sw_irq <= 0 || sw_irq == main_irq)
		return sw_irq < 0 ? sw_irq : -EINVAL;
	/* Parent infrastructure and Wi-Fi intentionally share this aperture.
	 * Do not claim the entire 7 MiB against conninfra. The actual accesses
	 * are gated by power ownership and the SOC5_0 map.
	 */
	csr = devm_ioremap(&pdev->dev, res.start, resource_size(&res));
	return csr ? 0 : -ENOMEM;
}

static int mtk_axi_probe(struct platform_device *pdev)
{
	struct MTK_WCN_WLAN_CB_INFO ops = {
		.wlan_probe_cb = hifAxiProbe,
		.wlan_remove_cb = hifAxiRemove,
	};
	struct sub_drv_ops_cb cb = {
		.rst_cb = {
			.pre_whole_chip_rst = bl8000_wlan_reset_pre,
			.post_whole_chip_rst = bl8000_wlan_reset_post,
		},
	};
	int ret;

	mutex_lock(&axi_bind_lock);
	if (g_prPlatDev) {
		ret = -EBUSY;
		goto out;
	}
	bl8000_wlan_begin(BL_WLAN_AXI);
	ret = bl_resources(pdev);
	if (ret)
		goto fail;
	ret = bl_pool_alloc(&pdev->dev);
	if (ret)
		goto fail;
	bl_chip()->pdev = pdev;
	bl_chip()->CSRBaseAddress = (void __force *)csr;
	platform_set_drvdata(pdev, &mt66xx_driver_data_soc5_0);
	WRITE_ONCE(g_prPlatDev, pdev);
	ret = conninfra_sub_drv_ops_register(CONNDRV_TYPE_WIFI, &cb);
	if (ret) {
		bl8000_wlan_fail(BL_WLAN_CONN_CALLBACK, ret);
		goto clear;
	}
	ret = mtk_wcn_wlan_reg(&ops);
	if (ret) {
		bl8000_wlan_fail(BL_WLAN_WMT_CALLBACK, ret);
		conninfra_sub_drv_ops_unregister(CONNDRV_TYPE_WIFI);
		goto clear;
	}
	bl8000_wlan_stage(BL_WLAN_OFF);
	goto out;
clear:
	WRITE_ONCE(g_prPlatDev, NULL);
	platform_set_drvdata(pdev, NULL);
	bl_chip()->pdev = NULL;
	bl_chip()->CSRBaseAddress = NULL;
	bl_pool_free(&pdev->dev);
fail:
	csr = NULL;
	bl8000_wlan_fail(BL_WLAN_AXI, ret);
out:
	mutex_unlock(&axi_bind_lock);
	return ret;
}

static int mtk_axi_remove(struct platform_device *pdev)
{
	int ret;

	mutex_lock(&axi_bind_lock);
	ret = mtk_wcn_wlan_unreg();
	if (ret)
		goto out;
	ret = conninfra_sub_drv_ops_unregister(CONNDRV_TYPE_WIFI);
	if (ret)
		goto out;
	WRITE_ONCE(g_prPlatDev, NULL);
	platform_set_drvdata(pdev, NULL);
	bl_chip()->pdev = NULL;
	bl_chip()->CSRBaseAddress = NULL;
	csr = NULL;
	bl_pool_free(&pdev->dev);
out:
	mutex_unlock(&axi_bind_lock);
	return ret;
}

static int mtk_axi_suspend(struct platform_device *pdev, pm_message_t state)
{
	if (bl8000_wlan_owns_power() || bl8000_wlan_owns_rf() ||
	    READ_ONCE(probed) || READ_ONCE(irq_glue))
		return -EBUSY;
	return 0;
}

static const struct of_device_id mtk_axi_of_ids[] = {
	{ .compatible = "mediatek,wifi" },
	{}
};

static struct platform_driver mtk_axi_driver = {
	.driver = {
		.name = "wlan",
		.owner = THIS_MODULE,
		.of_match_table = mtk_axi_of_ids,
		.suppress_bind_attrs = true,
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
	},
	.probe = mtk_axi_probe,
	.remove = mtk_axi_remove,
	.suspend = mtk_axi_suspend,
};

uint32_t glRegisterBus(probe_card probe, remove_card remove)
{
	int ret;

	if (!probe || !remove || driver_registered)
		return WLAN_STATUS_FAILURE;
	pfWlanProbe = probe;
	pfWlanRemove = remove;
	bl8000_wlan_begin(BL_WLAN_AXI);
	ret = platform_driver_register(&mtk_axi_driver);
	if (!ret) {
		/* __driver_attach() ignores driver_probe_device() errors.
		 * The sole AXI device must finish both callback registrations
		 * before WMT can mark Gen4m loaded. Leave an unsuccessful bind
		 * retryable by the next explicit start, without a power cycle.
		 */
		mutex_lock(&axi_bind_lock);
		if (!g_prPlatDev)
			ret = bl8000_wlan_last_error() ?: -ENODEV;
		mutex_unlock(&axi_bind_lock);
		/* Unregistration may invoke remove(), which takes this lock. */
		if (ret)
			platform_driver_unregister(&mtk_axi_driver);
	}
	if (ret) {
		pfWlanProbe = NULL;
		pfWlanRemove = NULL;
		bl8000_wlan_fail(BL_WLAN_AXI, ret);
		return WLAN_STATUS_FAILURE;
	}
	driver_registered = true;
	return WLAN_STATUS_SUCCESS;
}

void glUnregisterBus(remove_card remove)
{
	if (!driver_registered)
		return;
	/* Built-in, no manual unbind. exitWlan runs only after WMT drains
	 * recovery, blocks new starts and confirms a clean synchronous stop.
	 */
	if (probed || irq_glue || bl8000_wlan_owns_power() || bl8000_wlan_owns_rf()) {
		bl8000_wlan_fail(BL_WLAN_QUIESCE, -EBUSY);
		return;
	}
	platform_driver_unregister(&mtk_axi_driver);
	driver_registered = false;
	pfWlanProbe = NULL;
	pfWlanRemove = NULL;
}
