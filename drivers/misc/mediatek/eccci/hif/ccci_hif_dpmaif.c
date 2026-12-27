// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * BL8000 / MT6297 DPMAIF. The AP owns the descriptor geometry, allocation
 * lifetime and buffer addresses. No packet contents or addresses in logs.
 */
#include <linux/bitops.h>
#include <linux/interrupt.h>
#include <linux/mm.h>
#include <linux/netdevice.h>
#include <linux/slab.h>
#include "bl8000-hif.h"
#include "ccci_hif_dpmaif.h"
#include "dpmaif_drv.h"

#define BAT_ENTRIES	DPMAIF_DL_BAT_ENTRY_SIZE
#define PIT_ENTRIES	DPMAIF_DL_PIT_ENTRY_SIZE
#define DRB_ENTRIES	DPMAIF_UL_DRB_ENTRY_SIZE
#define RX_BATCH	128

struct bl_dp_slot {
	void *buf;
	dma_addr_t dma;
	u32 bytes;
	bool mapped;
	bool posted;
	bool consumed;
};

struct bl_dp_bat {
	struct dpmaif_bat_request *req;
	struct bl_dp_slot *slot;
	u16 release, submit;
};

struct bl_dp_tx {
	struct work_struct done;
	struct bl_dp_slot *slot;
	struct dpmaif_tx_queue *queue;
	bool stopped;
};

struct bl_dp_rx {
	struct work_struct work;
	struct bl_dp_bat bat[2];
	struct sk_buff *skb;
	u32 dummy;
	u8 netif;
	bool message, drop, first, checksum, reload;
};

static struct {
	struct hif_dpmaif_ctrl ctrl;
	struct bl_hif_hw *hw;
	struct device *dev;
	struct workqueue_struct *workers;
	struct bl_dp_tx tx[DPMAIF_TXQ_NUM];
	struct bl_dp_rx rx;
	spinlock_t irq_lock;
	u32 banks[8], old_ctrl, old_protect;
	bool irq, live, settings, protect, touched, reset;
	atomic64_t rx_frames, tx_frames, rx_dropped;
} dp;

struct hif_dpmaif_ctrl *dpmaif_ctrl = &dp.ctrl;

static int table_alloc(size_t bytes, void **cpu, dma_addr_t *bus)
{
	*cpu = dma_zalloc_coherent(dp.dev, bytes, bus, GFP_KERNEL);
	if (!*cpu)
		return -ENOMEM;
	if (!bl_dma_range(*bus, bytes) || !IS_ALIGNED(*bus, 64)) {
		dma_free_coherent(dp.dev, bytes, *cpu, *bus);
		*cpu = NULL;
		return -ERANGE;
	}
	return 0;
}

static void slot_free(struct bl_dp_slot *s, enum dma_data_direction dir)
{
	if (s->mapped)
		dma_unmap_single(dp.dev, s->dma, s->bytes, dir);
	kfree(s->buf);
	memset(s, 0, sizeof(*s));
}

static int slot_map(struct bl_dp_slot *s, u32 bytes, enum dma_data_direction dir)
{
	s->bytes = bytes;
	s->dma = dma_map_single(dp.dev, s->buf, bytes, dir);
	if (dma_mapping_error(dp.dev, s->dma))
		return -EIO;
	s->mapped = true;
	if (!bl_dma_range(s->dma, bytes) ||
	    (dir == DMA_FROM_DEVICE && !IS_ALIGNED(s->dma, 64)))
		return -ERANGE;
	return 0;
}

/*
 * +8f4cb8: normal BAT 8192 x 1664, fragment BAT 8192 x 1920.
 * A persistent DMA mapping belongs to the AP until credited. Unlike the
 * old cached PIT, all tables are coherent and the payloads are synced
 * explicitly. Reserve one slot per BAT, including across a wrap.
 */
static int bat_alloc(struct bl_dp_bat *bat, struct dpmaif_bat_request *req,
		     unsigned int bytes)
{
	struct dpmaif_bat_t *table;
	unsigned int i;
	int ret;

	bat->req = req;
	ret = table_alloc(DPMAIF_DL_BAT_SIZE, &req->bat_base, &req->bat_phy_addr);
	if (ret)
		return ret;
	bat->slot = kvcalloc(BAT_ENTRIES, sizeof(*bat->slot), GFP_KERNEL);
	if (!bat->slot)
		return -ENOMEM;
	req->bat_size_cnt = BAT_ENTRIES;
	req->pkt_buf_sz = bytes;
	table = req->bat_base;
	for (i = 0; i < BAT_ENTRIES; i++) {
		struct bl_dp_slot *s = &bat->slot[i];

		s->buf = kzalloc(bytes, GFP_KERNEL);
		if (!s->buf)
			return -ENOMEM;
		ret = slot_map(s, bytes, DMA_FROM_DEVICE);
		if (ret)
			return ret;
		s->posted = i < BAT_ENTRIES - 1;
		table[i].p_buffer_addr = lower_32_bits(s->dma);
		table[i].buffer_addr_ext = upper_32_bits(s->dma);
		if (!(i % RX_BATCH)) {
			ret = bl8000_md_hif_permit(MD_SYS1);
			if (ret)
				return ret;
			cond_resched();
		}
	}
	bat->submit = BAT_ENTRIES - 1;
	return 0;
}

static void free_tables(void)
{
	struct dpmaif_rx_queue *rx = &dp.ctrl.rxq[0];
	unsigned int i, j;

	if (dp.rx.skb)
		ccci_free_skb(dp.rx.skb);
	for (i = 0; i < DPMAIF_TXQ_NUM; i++) {
		struct dpmaif_tx_queue *q = &dp.ctrl.txq[i];

		if (dp.tx[i].slot) {
			for (j = 0; j < DRB_ENTRIES; j++)
				slot_free(&dp.tx[i].slot[j], DMA_TO_DEVICE);
			kvfree(dp.tx[i].slot);
		}
		if (q->drb_base)
			dma_free_coherent(dp.dev, DPMAIF_UL_DRB_SIZE,
					  q->drb_base, q->drb_phy_addr);
	}
	for (i = 0; i < ARRAY_SIZE(dp.rx.bat); i++) {
		struct bl_dp_bat *bat = &dp.rx.bat[i];
		struct dpmaif_bat_request *r = bat->req;

		if (bat->slot) {
			for (j = 0; j < BAT_ENTRIES; j++)
				slot_free(&bat->slot[j], DMA_FROM_DEVICE);
			kvfree(bat->slot);
		}
		if (r && r->bat_base)
			dma_free_coherent(dp.dev, DPMAIF_DL_BAT_SIZE,
					  r->bat_base, r->bat_phy_addr);
	}
	if (rx->pit_base)
		dma_free_coherent(dp.dev, DPMAIF_DL_PIT_SIZE, rx->pit_base,
				  rx->pit_phy_addr);
}

/* MT6297 may complete BAT slots out of order. The oldest unfinished
 * buffer is the fence: only a contiguous run can be returned to the MD.
 */
static int bat_consume(struct bl_dp_bat *bat, u32 bid, u32 len)
{
	struct bl_dp_slot *s;

	if (bid >= BAT_ENTRIES)
		return -ERANGE;
	s = &bat->slot[bid];
	if (!s->mapped || !s->posted || s->consumed || !len || len > s->bytes)
		return -EBADMSG;
	if (!dp.rx.drop) {
		if (!dp.rx.skb || skb_tailroom(dp.rx.skb) < (int)len ||
		    dp.rx.skb->len + len > DPMAIF_HW_MTU_SIZE + sizeof(struct lhif_header))
			return -EMSGSIZE;
		/* REFINE_BAT_OFFSET_REMOVE: BID is the only array index.
		 * No DMA pointer from a PIT entry is ever dereferenced.
		 */
		dma_sync_single_for_cpu(dp.dev, s->dma, s->bytes, DMA_FROM_DEVICE);
		memcpy(skb_put(dp.rx.skb, len), s->buf, len);
		dma_sync_single_for_device(dp.dev, s->dma, s->bytes, DMA_FROM_DEVICE);
	}
	s->posted = false;
	s->consumed = true;
	return 0;
}

/* Keep the spare distinct from consumed slots. No BID reported twice
 * in a batch can become valid again before the BAT_ADD transaction.
 */
static int bat_release(struct bl_dp_bat *bat, u32 *credit)
{
	u32 n = 0;

	while (bat->slot[bat->release].consumed) {
		struct bl_dp_slot *slot = &bat->slot[bat->submit];

		if (++n >= BAT_ENTRIES || !slot->mapped || slot->posted || slot->consumed)
			return -EIO;
		slot->posted = true;
		bat->slot[bat->release].consumed = false;
		bat->submit = (bat->submit + 1) & (BAT_ENTRIES - 1);
		bat->release = (bat->release + 1) & (BAT_ENTRIES - 1);
	}
	*credit = n;
	return 0;
}

static bool net_index(unsigned int index)
{
	/* Image +9079f4 and +90d074. Index 8 is deliberately unused. */
	return index <= 21 && index != 8;
}

static void rx_complete(void)
{
	struct sk_buff *skb = dp.rx.skb;
	int ret;

	dp.rx.message = false;
	dp.rx.skb = NULL;
	if (dp.rx.drop) {
		if (skb)
			ccci_free_skb(skb);
		atomic64_inc(&dp.rx_dropped);
		return;
	}
	skb->ip_summed = dp.rx.checksum ? CHECKSUM_UNNECESSARY : CHECKSUM_NONE;
	mtk_ccci_add_dl_pkt_size(skb->len - sizeof(struct lhif_header));
	ret = ccci_port_recv_skb(MD_SYS1, DPMAIF_HIF_ID, skb, CLDMA_NET_DATA);
	if (ret < 0 && ret != -CCCI_ERR_DROP_PACKET)
		ccci_free_skb(skb);
	if (ret < 0)
		atomic64_inc(&dp.rx_dropped);
	else
		atomic64_inc(&dp.rx_frames);
}

static int rx_message(const struct dpmaifq_msg_pit *msg)
{
	struct lhif_header *lh;

	if (dp.rx.message)
		return -EBADMSG;
	dp.rx.message = true;
	dp.rx.first = true;
	dp.rx.netif = msg->channel_id;
	dp.rx.checksum = msg->check_sum == 0;
	dp.rx.drop = msg->dp || msg->error_bit || !net_index(dp.rx.netif);
	if (dp.rx.drop)
		return 0;
	dp.rx.skb = ccci_alloc_skb(DPMAIF_HW_MTU_SIZE + sizeof(*lh), 0, 1);
	if (!dp.rx.skb) {
		dp.rx.drop = true;
		return 0;
	}
	lh = (void *)skb_put(dp.rx.skb, sizeof(*lh));
	memset(lh, 0, sizeof(*lh));
	lh->netif = dp.rx.netif;
	lh->nw_type = msg->network_type;
	return 0;
}

static int rx_batch(struct dpmaif_rx_queue *rx, u32 count)
{
	struct dpmaifq_normal_pit *pit = rx->pit_base;
	u32 credit[2] = { 0 }, i;
	int ret;

	dma_rmb();
	for (i = 0; i < count; i++) {
		union {
			struct dpmaifq_normal_pit payload;
			struct dpmaifq_msg_pit message;
		} entry;
		struct dpmaifq_normal_pit *p = &entry.payload;

		memcpy(p, &pit[rx->pit_rd_idx], sizeof(*p));
		if (p->ig) {
			if (++dp.rx.dummy >= PIT_ENTRIES)
				return -EOVERFLOW;
			dp.rx.reload = !!(p->reserved2 & BIT(6));
		} else if (p->packet_type == DES_PT_MSG) {
			ret = rx_message(&entry.message);
			if (ret)
				return ret;
		} else {
			unsigned int frag = p->buffer_type;

			if (!dp.rx.message || (!!frag == dp.rx.first))
				return -EBADMSG;
			dp.rx.first = false;
			ret = bat_consume(&dp.rx.bat[frag], p->buffer_id,
					  p->data_len);
			if (ret)
				return ret;
			if (p->c_bit == PKT_LAST_ONE)
				rx_complete();
		}
		rx->pit_rd_idx = (rx->pit_rd_idx + 1) & (PIT_ENTRIES - 1);
	}
	ret = bat_release(&dp.rx.bat[0], &credit[0]);
	if (!ret)
		ret = bat_release(&dp.rx.bat[1], &credit[1]);
	if (!ret)
		ret = bl_dpmaif_refill(credit[1], credit[0], count);
	if (!ret && dp.rx.reload && dp.rx.dummy) {
		ret = bl_dpmaif_reload(dp.rx.dummy);
		if (ret > 0) {
			dp.rx.dummy = 0;
			dp.rx.reload = false;
			ret = 0;
		}
	}
	return ret;
}

static void dpmaif_rxq0_work(struct work_struct *work)
{
	struct dpmaif_rx_queue *rx = &dp.ctrl.rxq[0];
	unsigned long flags;
	u32 write, count;
	int ret;

	if (!READ_ONCE(dp.live))
		return;
	write = DPMA_READ_AO_DL(DPMAIF_AO_DL_PIT_STA2) & DPMAIF_DL_PIT_WRIDX_MSK;
	if (write >= PIT_ENTRIES) {
		bl_hif_fault(DPMAIF_HIF_ID, -EIO);
		return;
	}
	count = (write - rx->pit_rd_idx) & (PIT_ENTRIES - 1);
	if (count) {
		ret = rx_batch(rx, min_t(u32, count, RX_BATCH));
		if (ret) {
			bl_hif_fault(DPMAIF_HIF_ID, ret);
			return;
		}
		ccci_port_queue_status_notify(MD_SYS1, DPMAIF_HIF_ID, 0, IN, RX_FLUSH);
	}
	spin_lock_irqsave(&dp.irq_lock, flags);
	if (dp.live) {
		if (count > RX_BATCH)
			queue_work(dp.workers, &dp.rx.work);
		else {
			drv_dpmaif_clear_ip_busy();
			drv_dpmaif_unmask_dl_interrupt(0);
		}
	}
	spin_unlock_irqrestore(&dp.irq_lock, flags);
}

static int tx_room(struct dpmaif_tx_queue *q)
{
	return (q->drb_rel_rd_idx - q->drb_wr_idx - 1) & (DRB_ENTRIES - 1);
}

static void dpmaif_tx_done(struct work_struct *work)
{
	struct bl_dp_tx *tx = container_of(work, struct bl_dp_tx, done);
	struct dpmaif_tx_queue *q = tx->queue;
	unsigned long flags;
	unsigned int words, done, left;

	if (!READ_ONCE(dp.live))
		return;
	spin_lock_irqsave(&q->tx_lock, flags);
	words = drv_dpmaif_ul_get_ridx(q->index);
	done = (words / DPMAIF_UL_DRB_ENTRY_WORD - q->drb_rel_rd_idx) &
		(DRB_ENTRIES - 1);
	left = (q->drb_wr_idx - q->drb_rel_rd_idx) & (DRB_ENTRIES - 1);
	if (words >= DRB_ENTRIES * DPMAIF_UL_DRB_ENTRY_WORD ||
	    words % DPMAIF_UL_DRB_ENTRY_WORD || done > left) {
		spin_unlock_irqrestore(&q->tx_lock, flags);
		bl_hif_fault(DPMAIF_HIF_ID, -EIO);
		return;
	}
	dma_rmb();
	while (done--) {
		unsigned int idx = q->drb_rel_rd_idx;

		if (tx->slot[idx].mapped)
			slot_free(&tx->slot[idx], DMA_TO_DEVICE);
		q->drb_rel_rd_idx = (idx + 1) & (DRB_ENTRIES - 1);
	}
	if (tx->stopped && tx_room(q) >= 2) {
		tx->stopped = false;
		ccci_port_queue_status_notify(MD_SYS1, DPMAIF_HIF_ID,
					      q->index, OUT, TX_IRQ);
	}
	spin_unlock_irqrestore(&q->tx_lock, flags);
	spin_lock_irqsave(&dp.irq_lock, flags);
	if (dp.live) {
		drv_dpmaif_clear_ip_busy();
		drv_dpmaif_unmask_ul_interrupt(q->index);
	}
	spin_unlock_irqrestore(&dp.irq_lock, flags);
}

static irqreturn_t dpmaif_isr(int irq, void *data)
{
	unsigned long flags;
	u32 dl, ul;
	int i;

	spin_lock_irqsave(&dp.irq_lock, flags);
	if (!dp.live) {
		spin_unlock_irqrestore(&dp.irq_lock, flags);
		return IRQ_NONE;
	}
	dl = DPMA_READ_PD_MISC(DPMAIF_PD_AP_DL_L2TISAR0);
	dl &= ~DPMA_READ_AO_UL(NRL2_DPMAIF_AO_UL_APDL_L2TIMR0);
	ul = DPMA_READ_PD_MISC(DPMAIF_PD_AP_UL_L2TISAR0);
	ul &= ~DPMA_READ_AO_UL(NRL2_DPMAIF_AO_UL_AP_L2TIMR0);
	if ((ul || dl) && atomic_xchg(&dp.ctrl.wakeup_src, 0))
		pm_wakeup_event(dp.dev, 1000);
	drv_dpmaif_clear_ip_busy();
	if (ul)
		DPMA_WRITE_PD_MISC(DPMAIF_PD_AP_UL_L2TISAR0, ul);
	if (dl)
		DPMA_WRITE_PD_MISC(DPMAIF_PD_AP_DL_L2TISAR0, dl);
	if (dl & DPMAIF_DL_INT_QDONE_MSK) {
		drv_dpmaif_mask_dl_interrupt(0);
		queue_work(dp.workers, &dp.rx.work);
	}
	for (i = 0; i < DPMAIF_TXQ_NUM; i++) {
		if (ul & DPMAIF_UL_INT_DONE(i)) {
			drv_dpmaif_mask_ul_que_interrupt(i);
			queue_work(dp.workers, &dp.tx[i].done);
		}
	}
	spin_unlock_irqrestore(&dp.irq_lock, flags);
	if ((dl & AP_DL_L2INTR_ERR_En_Msk) || (ul & DPMAIF_UL_INT_ERR_MSK))
		bl_hif_fault(DPMAIF_HIF_ID, -EIO);
	return IRQ_HANDLED;
}

/* +8f6c38..8f7fe4. Flatten scatter-gather input to a private DMA
 * allocation. A failed map leaves the caller's skb and header untouched.
 * Message and payload are published as a pair; no descriptor can point
 * into a caller buffer after a failed or ambiguous doorbell.
 */
static int dpmaif_tx_send_skb(unsigned char id, int qno, struct sk_buff *skb,
			      int pool, int blocking)
{
	struct dpmaif_drb_msg msg = { .dtyp = DES_DTYP_MSG, .c_bit = 1 };
	struct dpmaif_drb_pd payload = { .dtyp = DES_DTYP_PD };
	struct ccci_header h;
	struct dpmaif_tx_queue *q;
	struct dpmaif_drb_pd *table;
	struct bl_dp_slot s = {};
	unsigned long flags;
	unsigned int idx, data, len;
	u8 version;
	int ret;

	if (!skb || qno < 0 || qno >= DPMAIF_TXQ_NUM ||
	    skb->len <= sizeof(h) || skb->len - sizeof(h) > DPMAIF_HW_MTU_SIZE ||
	    skb_copy_bits(skb, 0, &h, sizeof(h)) || !net_index(h.data[0]))
		return -EINVAL;
	len = skb->len - sizeof(h);
	s.buf = kmalloc(len, GFP_ATOMIC);
	if (!s.buf)
		return -ENOMEM;
	ret = skb_copy_bits(skb, sizeof(h), s.buf, len);
	if (ret)
		goto out;
	version = *(u8 *)s.buf >> 4;
	if ((version != 4 && version != 6) || len < (version == 4 ? 20 : 40)) {
		ret = -EPROTO;
		goto out;
	}
	msg.channel_id = h.data[0];
	msg.packet_len = len;
	if (skb->mark & BIT(31))
		msg.count_l = 0x1000;
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		msg.ipv4 = version == 4;
		msg.l4 = 1;
	}
	ret = slot_map(&s, len, DMA_TO_DEVICE);
	if (ret)
		goto out;
	payload.data_addr_ext = upper_32_bits(s.dma);
	payload.p_data_addr = lower_32_bits(s.dma);
	payload.data_len = len;

	q = &dp.ctrl.txq[qno];
	table = q->drb_base;
	spin_lock_irqsave(&q->tx_lock, flags);
	if (!READ_ONCE(dp.live) || !bl_hif_running(id) ||
	    bl8000_md_start_permit(MD_SYS1)) {
		spin_unlock_irqrestore(&q->tx_lock, flags);
		ret = -ESHUTDOWN;
		goto out;
	}
	if (tx_room(q) < 2) {
		dp.tx[qno].stopped = true;
		/* Serialize STOP with tx_done's wake decision. The driver's
		 * callback must only stop its netdev subqueues, never sleep.
		 */
		ccci_port_queue_status_notify(MD_SYS1, id, qno, OUT, TX_FULL);
		spin_unlock_irqrestore(&q->tx_lock, flags);
		ret = -EBUSY;
		goto out;
	}
	idx = q->drb_wr_idx;
	data = (idx + 1) & (DRB_ENTRIES - 1);
	if (dp.tx[qno].slot[data].mapped) {
		spin_unlock_irqrestore(&q->tx_lock, flags);
		ret = -EIO;
		bl_hif_fault(id, ret);
		goto out;
	}
	memcpy(&table[idx], &msg, sizeof(msg));
	table[data] = payload;
	dp.tx[qno].slot[data] = s;
	q->drb_wr_idx = (data + 1) & (DRB_ENTRIES - 1);
	ret = bl_dpmaif_doorbell(qno, 2);
	spin_unlock_irqrestore(&q->tx_lock, flags);
	if (ret) {
		/* The slot remains mapped until the owner proves hardware idle. */
		bl_hif_fault(id, ret);
		return ret;
	}
	mtk_ccci_add_ul_pkt_size(len);
	atomic64_inc(&dp.tx_frames);
	dev_kfree_skb_any(skb);
	return 0;
out:
	slot_free(&s, DMA_TO_DEVICE);
	return ret;
}

static int dpmaif_write_room(unsigned char id, unsigned char qno)
{
	struct dpmaif_tx_queue *q;
	unsigned long flags;
	int room;

	if (qno >= DPMAIF_TXQ_NUM)
		return -EINVAL;
	q = &dp.ctrl.txq[qno];
	spin_lock_irqsave(&q->tx_lock, flags);
	room = tx_room(q);
	spin_unlock_irqrestore(&q->tx_lock, flags);
	return room;
}

static int dpmaif_give_more(unsigned char id, unsigned char qno)
{
	if (qno || !READ_ONCE(dp.live))
		return -EINVAL;
	queue_work(dp.workers, &dp.rx.work);
	return 0;
}

void dpmaif_dump_reg(void)
{
	if (READ_ONCE(dp.live))
		pr_info_ratelimited("BL8000 DPMAIF tx=%lld rx=%lld dropped=%lld\n",
				    (long long)atomic64_read(&dp.tx_frames),
				    (long long)atomic64_read(&dp.rx_frames),
				    (long long)atomic64_read(&dp.rx_dropped));
}

static int dpmaif_dump_status(unsigned char id, enum MODEM_DUMP_FLAG flag,
			      void *buf, int length)
{
	if (buf)
		return -EOPNOTSUPP;
	dpmaif_dump_reg();
	return 0;
}

static int dpmaif_debug(unsigned char id, enum ccci_hif_debug_flg cmd, int *val)
{
	if (cmd != CCCI_HIF_DEBUG_SET_WAKEUP)
		return -EOPNOTSUPP;
	atomic_set(&dp.ctrl.wakeup_src, !!*val);
	return 0;
}

static int dpmaif_start(unsigned char id)
{
	void __iomem *mem = dp.hw->side[0];
	unsigned long flags;
	u32 value;
	int ret;

	ret = bl_dpmaif_banks(dp.banks);
	if (ret)
		return ret;
	/* Image +8efbe4..8efc00 uses the return status as the value. Keep
	 * every unrelated bit of this shared register and propagate errors.
	 */
	ret = regmap_read(dp.hw->infra, INFRA_DPMAIF_CTRL_REG, &dp.old_ctrl);
	if (ret)
		return ret;
	dp.settings = true;
	ret = regmap_update_bits(dp.hw->infra, INFRA_DPMAIF_CTRL_REG,
				 DPMAIF_IP_BUSY_MASK, BIT(12));
	if (ret)
		return ret;
	ret = bl_hif_clocks(dp.hw, true);
	if (ret)
		return ret;
	value = readl(mem);
	if (value == U32_MAX)
		return -EIO;
	dp.old_protect = value & INFRA_PROT_DPMAIF_BIT;
	dp.protect = true;
	writel(value | INFRA_PROT_DPMAIF_BIT, mem);
	mb();
	value = readl(mem);
	if (value == U32_MAX || !(value & INFRA_PROT_DPMAIF_BIT))
		return -EIO;
	ret = bl_dpmaif_claimable();
	if (!ret)
		ret = bl8000_md_start_permit(MD_SYS1);
	if (ret)
		return ret;
	dp.touched = true;
	ret = bl_dpmaif_hw_start(&dp.ctrl, dp.banks);
	if (ret)
		return ret;
	dp.ctrl.dpmaif_state = HIFDPMAIF_STATE_PWRON;
	spin_lock_irqsave(&dp.irq_lock, flags);
	WRITE_ONCE(dp.live, true);
	spin_unlock_irqrestore(&dp.irq_lock, flags);
	enable_irq(dp.hw->irq[0]);
	return 0;
}

static int dpmaif_pre_stop(unsigned char id)
{
	unsigned long flags;
	int i, ret;

	if (READ_ONCE(dp.live)) {
		spin_lock_irqsave(&dp.irq_lock, flags);
		WRITE_ONCE(dp.live, false);
		spin_unlock_irqrestore(&dp.irq_lock, flags);
		disable_irq(dp.hw->irq[0]);
		cancel_work_sync(&dp.rx.work);
		for (i = 0; i < DPMAIF_TXQ_NUM; i++)
			cancel_work_sync(&dp.tx[i].done);
	}
	if (dp.touched) {
		ret = bl_dpmaif_hw_idle();
		if (ret)
			return ret;
		dp.touched = false;
		dp.reset = true;
	}
	dp.ctrl.dpmaif_state = HIFDPMAIF_STATE_PWROFF;
	return 0;
}

static int dpmaif_stop(unsigned char id)
{
	int ret = dpmaif_pre_stop(id);

	if (ret)
		return ret;
	if (dp.hw->clocks)
		bl_hif_clocks(dp.hw, false);
	if (dp.protect) {
		void __iomem *mem = dp.hw->side[0];
		u32 value = readl(mem);
		u32 target = dp.reset ? 0 : dp.old_protect;

		if (value == U32_MAX)
			return -EIO;
		/* +8f2438 clears bit 10 on a completed run. Restore the
		 * previous state only when no DPMAIF register was touched.
		 */
		value = (value & ~INFRA_PROT_DPMAIF_BIT) | target;
		writel(value, mem);
		mb();
		value = readl(mem);
		if (value == U32_MAX || (value & INFRA_PROT_DPMAIF_BIT) != target)
			return -EIO;
		dp.protect = false;
	}
	if (dp.reset) {
		ret = bl_dpmaif_hw_reset(dp.hw->infra);
		if (ret)
			return ret;
		dp.reset = false;
	}
	if (dp.settings) {
		ret = regmap_update_bits(dp.hw->infra, INFRA_DPMAIF_CTRL_REG,
					 DPMAIF_IP_BUSY_MASK, dp.old_ctrl & DPMAIF_IP_BUSY_MASK);
		if (ret)
			return ret;
		dp.settings = false;
	}
	if (dp.irq)
		bl_hif_free_irq(dp.hw->irq[0], &dp);
	if (dp.workers)
		destroy_workqueue(dp.workers);
	bl_dpmaif_traffic_stop();
	free_tables();
	memset(&dp, 0, sizeof(dp));
	return 0;
}

struct ccci_hif_ops ccci_hif_dpmaif_ops = {
	.send_skb = dpmaif_tx_send_skb,
	.give_more = dpmaif_give_more,
	.write_room = dpmaif_write_room,
	.dump_status = dpmaif_dump_status,
	.start = dpmaif_start,
	.pre_stop = dpmaif_pre_stop,
	.stop = dpmaif_stop,
	.debug = dpmaif_debug,
};

int bl_dpmaif_prepare(struct bl_hif_hw *hw)
{
	struct hif_dpmaif_ctrl *c = &dp.ctrl;
	struct dpmaif_rx_queue *rx = &c->rxq[0];
	int i, ret;

	BUILD_BUG_ON(sizeof(struct dpmaif_drb_msg) != 8);
	BUILD_BUG_ON(sizeof(struct lhif_header) != 4);
	BUILD_BUG_ON(DPMAIF_PKT_SIZE != 1664 || DPMAIF_FRG_SIZE != 1920);
	BUILD_BUG_ON(sizeof(struct dpmaif_drb_pd) != 8);
	BUILD_BUG_ON(sizeof(struct dpmaif_bat_t) != 8);
	BUILD_BUG_ON(sizeof(struct dpmaifq_normal_pit) != 16);
	BUILD_BUG_ON(sizeof(struct dpmaifq_msg_pit) != 16);
	BUILD_BUG_ON(DPMAIF_RXQ_NUM != 1 || DPMAIF_TXQ_NUM != 4);
	BUILD_BUG_ON(BAT_ENTRIES != 8192 || PIT_ENTRIES != 16384 || DRB_ENTRIES != 2048);

	dp.hw = hw;
	dp.dev = &hw->pdev->dev;
	ret = bl_dpmaif_banks(dp.banks);
	if (ret)
		return ret;
	ret = dma_set_mask_and_coherent(dp.dev, BL_DMA_MASK);
	if (ret)
		return ret;
	c->plat_dev = hw->pdev;
	c->plat_val.infra_ao_base = hw->infra;
	c->hif_id = DPMAIF_HIF_ID;
	c->md_id = MD_SYS1;
	c->ops = &ccci_hif_dpmaif_ops;
	c->dpmaif_ao_ul_base = hw->reg[0];
	c->dpmaif_ao_dl_base = hw->reg[0] + 0x400;
	c->dpmaif_ao_md_dl_base = hw->reg[0] + 0x800;
	c->dpmaif_pd_ul_base = hw->reg[1];
	c->dpmaif_pd_dl_base = hw->reg[1] + 0x100;
	c->dpmaif_pd_rdma_base = hw->reg[1] + 0x200;
	c->dpmaif_pd_wdma_base = hw->reg[1] + 0x300;
	c->dpmaif_pd_misc_base = hw->reg[1] + 0x400;
	c->dpmaif_pd_md_misc_base = hw->reg[2];
	c->dpmaif_pd_sram_base = hw->reg[3];
	c->dpmaif_irq_id = hw->irq[0];
	spin_lock_init(&dp.irq_lock);
	INIT_WORK(&dp.rx.work, dpmaif_rxq0_work);
	for (i = 0; i < DPMAIF_TXQ_NUM; i++) {
		struct dpmaif_tx_queue *q = &c->txq[i];

		q->index = i;
		q->drb_size_cnt = DRB_ENTRIES;
		spin_lock_init(&q->tx_lock);
		dp.tx[i].queue = q;
		INIT_WORK(&dp.tx[i].done, dpmaif_tx_done);
	}
	dp.workers = alloc_workqueue("dpmaif-md1", WQ_UNBOUND | WQ_HIGHPRI |
				     WQ_MEM_RECLAIM, 5);
	if (!dp.workers)
		return -ENOMEM;
	ret = bl_hif_request_irq(hw->irq[0], dpmaif_isr, &dp, "DPMAIF_AP");
	if (ret)
		goto fail;
	dp.irq = true;
	rx->pit_size_cnt = PIT_ENTRIES;
	ret = table_alloc(DPMAIF_DL_PIT_SIZE, &rx->pit_base, &rx->pit_phy_addr);
	if (!ret)
		ret = bat_alloc(&dp.rx.bat[0], &rx->bat_req, DPMAIF_PKT_SIZE);
	if (!ret)
		ret = bat_alloc(&dp.rx.bat[1], &rx->bat_frag, DPMAIF_FRG_SIZE);
	for (i = 0; !ret && i < DPMAIF_TXQ_NUM; i++) {
		struct dpmaif_tx_queue *q = &c->txq[i];

		dp.tx[i].slot = kvcalloc(DRB_ENTRIES, sizeof(struct bl_dp_slot), GFP_KERNEL);
		if (!dp.tx[i].slot) {
			ret = -ENOMEM;
			break;
		}
		ret = table_alloc(DPMAIF_UL_DRB_SIZE, &q->drb_base, &q->drb_phy_addr);
	}
	if (!ret)
		ret = mtk_ccci_speed_monitor_init();
	if (!ret)
		ret = bl_hif_add(DPMAIF_HIF_ID, c, c->ops);
	if (!ret)
		return 0;
fail:
	dpmaif_stop(DPMAIF_HIF_ID);
	return ret;
}

int dpmaif_suspend_noirq(struct device *dev)
{
	return bl8000_hif_suspend_ready();
}

int dpmaif_resume_noirq(struct device *dev)
{
	return bl8000_hif_suspend_ready();
}
