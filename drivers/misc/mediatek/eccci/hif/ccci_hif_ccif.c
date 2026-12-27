// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * CCIF for MD1 on the BL8000, generation 6297.
 * The external owner supplies and authenticates the LK memory layout.
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/sched/clock.h>
#include <linux/sizes.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include "bl8000-hif.h"
#include "ccci_hif_ccif.h"
#include "ccci_debug_info.h"
#include "ccci_platform.h"
#include "md_sys1_platform.h"
#include "modem_reg_base.h"
#ifdef FEATURE_SCP_CCCI_SUPPORT
#include "../fsm/ccci_fsm_scp.h"
#endif

/* Fixed data window and IRQ routes, Image +9008f8..+900c20. */
unsigned int devapc_check_flag;
DEFINE_SPINLOCK(devapc_flag_lock);

struct ccif_job {
	struct delayed_work work;
	unsigned int queue;
};

struct bl_ccif {
	struct md_ccif_ctrl ctrl;
	struct bl_hif_hw *hw;
	struct ccci_smem_region *region[RB_MAX];
	struct bl_ring ring[RB_MAX][QUEUE_NUM];
	struct workqueue_struct *workers;
	struct ccif_job jobs[QUEUE_NUM];
	struct delayed_work tx_wait;
	spinlock_t tx_lock;
	spinlock_t seq_lock;
	enum ringbuf_id bank;
	unsigned long paused;
	unsigned long waiting;
	bool live;
	bool irq0, irq1;
};

static struct bl_ccif cc;

/* +1a403a0, +1a403e0, +1a40420. Empty queues still consume 40 bytes. */
static const u8 rx_kib[QUEUE_NUM] = { 80, 80, 40, 80, 20, 20, 64, 0, 8 };
static const u8 tx_kib[QUEUE_NUM] = { 128, 40, 8, 40, 20, 20, 64, 0, 8 };
static const u8 exp_kib[QUEUE_NUM] = { 12, 32, 8, 0, 0, 0, 8 };

static int check_region(u32 user, u32 bytes, struct ccci_smem_region **out)
{
	struct ccci_smem_region *r;
	int ret;

	r = ccci_md_get_smem_by_user_id(MD_SYS1, user);
	if (!r || r->id != user || !r->base_ap_view_vir || r->size < bytes ||
	    !IS_ALIGNED(r->base_ap_view_phy, 8) ||
	    !IS_ALIGNED((unsigned long)r->base_ap_view_vir, 8) ||
	    r->base_md_view_phy > U32_MAX ||
	    r->size - 1 > U32_MAX - r->base_md_view_phy)
		return -ERANGE;
	ret = bl8000_md_smem_permit(user, r->base_ap_view_phy, r->size);
	if (!ret)
		*out = r;
	return ret;
}

static int ccif_regions(void)
{
	struct ccci_smem_region *r[3];
	int i, j, ret;

	ret = check_region(SMEM_USER_CCISM_MCU, 0xb4280, &r[RB_NORMAL]);
	if (!ret)
		ret = check_region(SMEM_USER_CCISM_MCU_EXP, 0x1e280, &r[RB_EXP]);
	if (!ret)
		ret = check_region(SMEM_USER_RAW_MDSS_DBG, 72, &r[2]);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(r); i++) {
		phys_addr_t base = r[i]->base_ap_view_phy;
		phys_addr_t end = base + r[i]->size;

		if (end <= base)
			return -ERANGE;
		for (j = 0; j < i; j++)
			if (base < r[j]->base_ap_view_phy + r[j]->size &&
			    end > r[j]->base_ap_view_phy)
				return -EINVAL;
	}
	cc.region[RB_NORMAL] = r[RB_NORMAL];
	cc.region[RB_EXP] = r[RB_EXP];
	return 0;
}

/* +8ff258/+8ff35c. Check BOTH windows before the first write and never
 * replace the LK region sizes with the number of bytes used by the AP.
 */
static int setup_bank(enum ringbuf_id bank)
{
	struct ccci_smem_region *r = cc.region[bank];
	bool normal = bank == RB_NORMAL;
	size_t used = 0;
	int i, ret;

	for (i = 0; i < QUEUE_NUM; i++) {
		u32 rx = (normal ? rx_kib[i] : exp_kib[i]) * SZ_1K;
		u32 tx = (normal ? tx_kib[i] : exp_kib[i]) * SZ_1K;

		ret = bl_ring_setup(&cc.ring[bank][i], r->base_ap_view_vir + used,
				    r->size - used, rx, tx);
		if (ret)
			return ret;
		used += CCCI_RINGBUF_CTL_LEN + rx + tx;
	}
	if (normal)
		cc.ctrl.total_smem_size = used;
	return 0;
}

static void queue_rx(unsigned int q, unsigned int delay)
{
	if (q < QUEUE_NUM && READ_ONCE(cc.live))
		mod_delayed_work(cc.workers, &cc.jobs[q].work, msecs_to_jiffies(delay));
}

/* The proxy consumes the skb on success and on DROP_PACKET. A full
 * user port retains the ring entry and retries via give_more().
 */
static int deliver(struct sk_buff *skb)
{
	struct ccci_header *h = (struct ccci_header *)skb->data;
	struct ccci_header header;
	unsigned long flags;
	short *prev;
	int ret;

	if (h->channel >= CCCI_MAX_CH_NUM) {
		ccci_free_skb(skb);
		return -EPROTO;
	}
	if (atomic_xchg(&cc.ctrl.wakeup_src, 0) && h->channel == CCCI_FS_RX)
		h->data[0] |= CCCI_FS_AP_CCCI_WAKEUP;
	header = *h;
	ret = ccci_port_recv_skb(MD_SYS1, CCIF_HIF_ID, skb, NORMAL_DATA);
	if (ret < 0 && ret != -CCCI_ERR_DROP_PACKET) {
		ccci_free_skb(skb);
		return ret;
	}
	spin_lock_irqsave(&cc.seq_lock, flags);
	prev = &cc.ctrl.traffic_info.seq_nums[IN][header.channel];
	if (header.assert_bit && *prev > 0 &&
	    ((header.seq_num - *prev) & 0x7fff) != 1)
		pr_warn_ratelimited("BL8000 CCIF: RX sequence discontinuity\n");
	*prev = header.seq_num;
	spin_unlock_irqrestore(&cc.seq_lock, flags);
	return 0;
}

static int receive_sram(void)
{
	const size_t bytes = offsetof(struct ccif_sram_layout, up_header);
	struct sk_buff *skb;
	unsigned int i;
	u32 *words;

	BUILD_BUG_ON(offsetof(struct ccif_sram_layout, up_header) != 0xf0);
	skb = ccci_alloc_skb(bytes, 1, 0);
	if (!skb)
		return -ENOMEM;
	words = (u32 *)skb_put(skb, bytes);
	for (i = 0; i < bytes / 4; i++)
		words[i] = ccif_read32(cc.hw->reg[0], APCCIF_CHDATA + i * 4);
	if (((struct ccci_header *)skb->data)->channel != CCCI_CONTROL_RX) {
		ccci_free_skb(skb);
		return -EPROTO;
	}
	return deliver(skb);
}

static void ccif_rx_work(struct work_struct *work)
{
	struct ccif_job *job = container_of(to_delayed_work(work), struct ccif_job, work);
	unsigned int q = job->queue;
	int budget = RX_BUDGET;
	int ret;

	if (!READ_ONCE(cc.live))
		return;
	if (q == D2H_SRAM) {
		ret = receive_sram();
		if (ret == -ENOMEM || ret == -CCCI_ERR_PORT_RX_FULL)
			queue_rx(q, 10);
		else if (ret)
			bl_hif_fault(CCIF_HIF_ID, ret);
		return;
	}
	while (budget-- && READ_ONCE(cc.live)) {
		struct bl_ring *ring = &cc.ring[READ_ONCE(cc.bank)][q];
		struct bl_packet pkt;
		struct sk_buff *skb;

		ret = bl_ring_peek(ring, &pkt);
		if (ret == -ENODATA || ret == -ENXIO)
			return;
		if (ret) {
			bl_hif_fault(CCIF_HIF_ID, ret);
			return;
		}
		skb = ccci_alloc_skb(pkt.len, 1, 0);
		if (!skb) {
			queue_rx(q, 10);
			return;
		}
		bl_ring_copy(ring, &pkt, skb_put(skb, pkt.len));
		ret = deliver(skb);
		if (ret == -CCCI_ERR_PORT_RX_FULL)
			return;
		if (ret) {
			bl_hif_fault(CCIF_HIF_ID, ret);
			return;
		}
		bl_ring_consume(ring, &pkt);
	}
	queue_rx(q, 0);
}

static irqreturn_t md_ccif_isr(int irq, void *data)
{
	u32 bits;
	unsigned int q;
	u64 now = local_clock();

	if (!READ_ONCE(cc.live))
		return IRQ_NONE;
	bits = ccif_read32(cc.hw->reg[0], APCCIF_RCHNUM) & GENMASK(15, 0);
	if (!bits)
		return IRQ_NONE;
	ccif_write32(cc.hw->reg[0], APCCIF_ACK, bits);
	for (q = 0; q < QUEUE_NUM; q++) {
		if (!(bits & BIT(q)))
			continue;
		ccif_debug_save_irq(q, now);
		if (q == AP_MD_CCB_WAKEUP)
			ccci_port_queue_status_notify(MD_SYS1, CCIF_HIF_ID, q, -1, RX_IRQ);
		else
			queue_rx(q, 0);
	}
	return IRQ_HANDLED;
}

static irqreturn_t md_cd_ccif_isr(int irq, void *data)
{
	u32 bits;

	if (!READ_ONCE(cc.live))
		return IRQ_NONE;
	bits = ccif_read32(cc.hw->reg[0], APCCIF_RCHNUM);
	if (!(bits & GENMASK(23, 16)))
		return IRQ_NONE;
	/* +9073e8 also ACKs bit 15. Leave it to IRQ0 here so a concurrent
	 * wakeup cannot consume the only notification for the HS1 SRAM.
	 */
	bits &= GENMASK(30, 16);
	ccif_write32(cc.hw->reg[0], APCCIF_ACK, bits);
	if (md_fsm_exp_info(MD_SYS1, bits))
		bl_hif_fault(CCIF_HIF_ID, -ENODEV);
	return IRQ_HANDLED;
}

static void kick(unsigned int channel)
{
	void __iomem *base = cc.hw->reg[0];

	ccif_write32(base, APCCIF_BUSY, BIT(channel));
	ccif_write32(base, APCCIF_TCHNUM, channel);
}

/* The MD advances the TX consumer in shared memory. There is no
 * dedicated TX-completion IRQ. Poll only while a writer is blocked.
 */
static void watch_for_room(unsigned int q)
{
	if (!READ_ONCE(cc.live))
		return;
	if (!test_and_set_bit(q, &cc.waiting))
		mod_delayed_work(cc.workers, &cc.tx_wait, msecs_to_jiffies(10));
}

static void ccif_tx_wait(struct work_struct *work)
{
	unsigned int q;

	for (q = 0; q < QUEUE_NUM && READ_ONCE(cc.live); q++) {
		int room;

		if (!test_and_clear_bit(q, &cc.waiting) || test_bit(q, &cc.paused))
			continue;
		room = bl_ring_room(&cc.ring[READ_ONCE(cc.bank)][q],
				    sizeof(struct ccci_header));
		if (!room)
			watch_for_room(q);
		else if (room > 0)
			ccci_port_queue_status_notify(MD_SYS1, CCIF_HIF_ID, q,
						      OUT, TX_IRQ);
		else if (room != -ENXIO)
			bl_hif_fault(CCIF_HIF_ID, room);
	}
}

static int md_ccif_op_send_skb(unsigned char id, int q, struct sk_buff *skb,
			       int from_pool, int blocking)
{
	struct ccci_header *h;
	unsigned long flags;
	unsigned long limit = jiffies + HZ;
	int ret;

	if (!skb || skb_is_nonlinear(skb) || skb->len < sizeof(*h) ||
	    q < 0 || q >= QUEUE_NUM)
		return -EINVAL;
	h = (struct ccci_header *)skb->data;
	if (h->channel >= CCCI_MAX_CH_NUM)
		return -EINVAL;
	do {
		struct bl_ring *ring;

		if (!bl_hif_running(id))
			return -ESHUTDOWN;
		spin_lock_irqsave(&cc.tx_lock, flags);
		if (!bl_hif_running(id) || bl8000_md_start_permit(MD_SYS1)) {
			spin_unlock_irqrestore(&cc.tx_lock, flags);
			return -ESHUTDOWN;
		}
		ring = &cc.ring[cc.bank][q];
		ret = test_bit(q, &cc.paused) ? 0 : bl_ring_room(ring, skb->len);
		if (ret > 0) {
			struct ccci_header save = *h;
			short *seq = &cc.ctrl.traffic_info.seq_nums[OUT][h->channel];
			short old = *seq;

			ccci_md_inc_tx_seq_num(MD_SYS1, &cc.ctrl.traffic_info, h);
			ret = bl_ring_send(ring, skb->data, skb->len);
			if (!ret) {
				/* BUSY already rings this queue. Never enqueue twice. */
				if (!(ccif_read32(cc.hw->reg[0], APCCIF_BUSY) & BIT(q)))
					kick(q);
			} else {
				*seq = old;
				*h = save;
			}
		} else if (!ret) {
			ret = -EBUSY;
		}
		spin_unlock_irqrestore(&cc.tx_lock, flags);
		if (ret != -EBUSY || !blocking || in_atomic() || irqs_disabled())
			break;
		if (msleep_interruptible(10))
			return -ERESTARTSYS;
	} while (time_before(jiffies, limit));
	if (ret == -EBUSY)
		watch_for_room(q);
	if (!ret) {
		if (from_pool)
			ccci_free_skb(skb);
		else
			dev_kfree_skb_any(skb);
	}
	return ret;
}

static int md_ccif_op_give_more(unsigned char id, unsigned char q)
{
	if (q >= QUEUE_NUM || !cc.ring[READ_ONCE(cc.bank)][q].rx)
		return -EINVAL;
	queue_rx(q, 0);
	return 0;
}

static int md_ccif_op_write_room(unsigned char id, unsigned char q)
{
	int room;

	if (q >= QUEUE_NUM)
		return -EINVAL;
	if (test_bit(q, &cc.paused))
		return 0;
	room = bl_ring_room(&cc.ring[READ_ONCE(cc.bank)][q], sizeof(struct ccci_header));
	if (!room)
		watch_for_room(q);
	return room;
}

static int md_ccif_start_queue(unsigned char id, unsigned char q, enum DIRECTION dir)
{
	if (q >= QUEUE_NUM || dir != OUT)
		return -EINVAL;
	clear_bit(q, &cc.paused);
	ccci_port_queue_status_notify(MD_SYS1, id, q, OUT, TX_IRQ);
	return 0;
}

static int md_ccif_stop_queue(unsigned char id, unsigned char q, enum DIRECTION dir)
{
	if (q >= QUEUE_NUM || dir != OUT)
		return -EINVAL;
	set_bit(q, &cc.paused);
	return 0;
}

/*
 * Image +906f88..907044. Keep the entire transfer within one HIF lease
 * instead of handing a pointer into SRAM back across a possible shutdown.
 * The last three words contain the platform reset trailer (+91b8c0).
 */
int bl_ccif_send_runtime(const void *data, unsigned int bytes)
{
	union {
		struct ap_query_md_feature v2;
		struct ap_query_md_feature_v2_1 v21;
		u32 words[sizeof(struct ap_query_md_feature) / 4];
	} query;
	struct ccci_mem_layout *m = ccci_md_get_mem(MD_SYS1);
	struct ccci_smem_region *r;
	unsigned long flags;
	unsigned int i;
	unsigned int base = APCCIF_CHDATA + 0xf0;
	void __iomem *ap = cc.hw->reg[0];
	int ret;

	BUILD_BUG_ON(sizeof(query.v2) < sizeof(query.v21));
	BUILD_BUG_ON(sizeof(query) + 0x100 > CCIF_SRAM_SIZE - 12);
	BUILD_BUG_ON(sizeof(query.v2) % 4 || sizeof(query.v21) % 4);
	if (!m || !data || (bytes != sizeof(query.v2) &&
			    bytes != sizeof(query.v21)))
		return -EINVAL;
	ret = check_region(SMEM_USER_RAW_RUNTIME_DATA,
			   CCCI_SMEM_SIZE_RUNTIME_AP + CCCI_SMEM_SIZE_RUNTIME_MD, &r);
	if (ret)
		return ret;
	memcpy(&query, data, bytes);
	if (query.v2.head_pattern != AP_FEATURE_QUERY_PATTERN ||
	    query.v2.ap_runtime_data_addr != r->base_md_view_phy ||
	    query.v2.ap_runtime_data_size != CCCI_SMEM_SIZE_RUNTIME_AP ||
	    query.v2.md_runtime_data_addr != r->base_md_view_phy +
					    CCCI_SMEM_SIZE_RUNTIME_AP ||
	    query.v2.md_runtime_data_size != CCCI_SMEM_SIZE_RUNTIME_MD ||
	    query.v2.set_md_mpu_start_addr !=
			m->md_bank4_noncacheable_total.base_md_view_phy ||
	    query.v2.set_md_mpu_total_size != m->md_bank4_noncacheable_total.size)
		return -ERANGE;
	if (bytes == sizeof(query.v21)) {
		if (query.v21.tail_pattern != AP_FEATURE_QUERY_PATTERN ||
		    query.v21.share_memory_support != MULTI_MD_MPU_SUPPORT ||
		    query.v21.cached_mpu_start_addr !=
				m->md_bank4_cacheable_total.base_md_view_phy ||
		    query.v21.cached_mpu_total_size != m->md_bank4_cacheable_total.size)
			return -EINVAL;
	} else if (query.v2.tail_pattern != AP_FEATURE_QUERY_PATTERN ||
		   query.v2.share_memory_support != INTERNAL_MODEM) {
		return -EINVAL;
	}

	spin_lock_irqsave(&cc.tx_lock, flags);
	ret = bl8000_md_start_permit(MD_SYS1);
	if (ret)
		goto out;
	if (!bl_hif_running(CCIF_HIF_ID) || cc.bank != RB_NORMAL) {
		ret = -ESHUTDOWN;
		goto out;
	}
	if (ccif_read32(ap, APCCIF_BUSY) & BIT(H2D_SRAM)) {
		ret = -EBUSY;
		goto out;
	}
	ccif_write32(ap, base, 0);
	ccif_write32(ap, base + 4, bytes + sizeof(struct ccci_header));
	ccif_write32(ap, base + 8, CCCI_CONTROL_TX);
	ccif_write32(ap, base + 12, MD_INIT_CHK_ID);
	for (i = 0; i < bytes / sizeof(u32); i++)
		ccif_write32(ap, base + 16 + i * 4, query.words[i]);
	wmb();
	ret = bl8000_md_start_permit(MD_SYS1);
	if (!ret && bl_hif_running(CCIF_HIF_ID))
		kick(H2D_SRAM);
	else
		ret = ret ?: -ESHUTDOWN;
out:
	spin_unlock_irqrestore(&cc.tx_lock, flags);
	return ret;
}

static void ccif_switch_bank(void)
{
	lockdep_assert_held(&cc.tx_lock);
	if (cc.bank == RB_EXP)
		return;
	spin_lock(&cc.seq_lock);
	ccci_reset_seq_num(&cc.ctrl.traffic_info);
	WRITE_ONCE(cc.bank, RB_EXP);
	cc.ctrl.ccif_state = HIFCCIF_STATE_EXCEPTION;
	spin_unlock(&cc.seq_lock);
}

void bl_ccif_exception(unsigned int stage)
{
	unsigned long flags;

	if (stage != HIF_EX_CLEARQ_DONE)
		return;
	spin_lock_irqsave(&cc.tx_lock, flags);
	ccif_switch_bank();
	spin_unlock_irqrestore(&cc.tx_lock, flags);
}

static int md_ccif_send_data(unsigned char id, int channel)
{
	unsigned long flags;
	int ret;

	/* SRAM has a dedicated typed sender. No general-purpose doorbell. */
	if (channel != H2D_EXCEPTION_ACK && channel != H2D_EXCEPTION_CLEARQ_ACK)
		return -EOPNOTSUPP;
	spin_lock_irqsave(&cc.tx_lock, flags);
	ret = bl8000_md_hif_permit(MD_SYS1);
	if (ret)
		goto out;
	if (!bl_hif_running(id)) {
		ret = -ESHUTDOWN;
		goto out;
	}
	if (ccif_read32(cc.hw->reg[0], APCCIF_BUSY) & BIT(channel)) {
		ret = -EBUSY;
		goto out;
	}
	if (channel == H2D_EXCEPTION_CLEARQ_ACK)
		ccif_switch_bank();
	kick(channel);
out:
	spin_unlock_irqrestore(&cc.tx_lock, flags);
	return ret;
}

static int ccif_debug(unsigned char id, enum ccci_hif_debug_flg cmd, int *value)
{
	if (cmd != CCCI_HIF_DEBUG_SET_WAKEUP)
		return -EOPNOTSUPP;
	atomic_set(&cc.ctrl.wakeup_src, !!*value);
	return 0;
}

static int md_ccif_op_dump_status(unsigned char id, enum MODEM_DUMP_FLAG flag,
				   void *buf, int length)
{
	if (buf)
		return -EOPNOTSUPP;
	bl_ccif_stats();
	return 0;
}

static void set_access(bool enabled)
{
	unsigned long flags;

	spin_lock_irqsave(&devapc_flag_lock, flags);
	devapc_check_flag = enabled;
	spin_unlock_irqrestore(&devapc_flag_lock, flags);
}

static int ccif_start(unsigned char id)
{
	int ret;

	ret = ccif_regions();
	if (!ret)
		ret = bl8000_md_start_permit(MD_SYS1);
	if (ret)
		return ret;
	ret = setup_bank(RB_EXP);
	if (!ret)
		ret = setup_bank(RB_NORMAL);
	if (ret)
		return ret;
	ccci_reset_seq_num(&cc.ctrl.traffic_info);
	ret = bl_hif_clocks(cc.hw, true);
	if (ret)
		return ret;
	set_access(true);
#ifdef FEATURE_SCP_CCCI_SUPPORT
	if (bl8000_md_scp_available()) {
		ret = bl8000_md_start_permit(MD_SYS1);
		if (!ret)
			ret = ccci_notify_set_scpmem();
		if (ret)
			return ret;
	}
#endif
	ret = bl8000_md_start_permit(MD_SYS1);
	if (ret)
		return ret;
	ret = ccci_reset_ccif_hw(MD_SYS1, AP_MD1_CCIF, cc.hw->reg[0],
				 cc.hw->reg[1], &cc.ctrl);
	if (ret)
		return ret;
	cc.ctrl.ccif_state = HIFCCIF_STATE_PWRON;
	WRITE_ONCE(cc.live, true);
	enable_irq(cc.hw->irq[0]);
	enable_irq(cc.hw->irq[1]);
	return 0;
}

static int ccif_stop(unsigned char id)
{
	int i, ret;

	if (READ_ONCE(cc.live)) {
		WRITE_ONCE(cc.live, false);
		disable_irq(cc.hw->irq[0]);
		disable_irq(cc.hw->irq[1]);
		cancel_delayed_work_sync(&cc.tx_wait);
		for (i = 0; i < QUEUE_NUM; i++)
			cancel_delayed_work_sync(&cc.jobs[i].work);
	}
	if (cc.hw->clocks) {
		ret = ccci_reset_ccif_hw(MD_SYS1, AP_MD1_CCIF, cc.hw->reg[0],
					 cc.hw->reg[1], &cc.ctrl);
		if (ret)
			return ret;
		/* Image +9065d8..90667c, exact MT6877 pericfg mapping. */
		ccif_write32(cc.hw->side[2], 0x200, 0);
		set_access(false);
		bl_hif_clocks(cc.hw, false);
	}
	if (cc.irq1)
		bl_hif_free_irq(cc.hw->irq[1], &cc);
	if (cc.irq0)
		bl_hif_free_irq(cc.hw->irq[0], &cc);
	if (cc.workers)
		destroy_workqueue(cc.workers);
	memset(&cc, 0, sizeof(cc));
	return 0;
}

struct ccci_hif_ops ccci_hif_ccif_ops = {
	.send_skb = md_ccif_op_send_skb,
	.give_more = md_ccif_op_give_more,
	.write_room = md_ccif_op_write_room,
	.start_queue = md_ccif_start_queue,
	.stop_queue = md_ccif_stop_queue,
	.dump_status = md_ccif_op_dump_status,
	.start = ccif_start,
	.stop = ccif_stop,
	.debug = ccif_debug,
	.send_data = md_ccif_send_data,
};

int bl_ccif_prepare(struct bl_hif_hw *hw)
{
	struct md_ccif_ctrl *ctrl = &cc.ctrl;
	int i, ret;

	BUILD_BUG_ON(sizeof(struct ccci_header) != 16);
	BUILD_BUG_ON(offsetof(struct ccif_sram_layout, ap_rt_data) != 0x100);
	ret = ccif_regions();
	if (ret)
		return ret;
	cc.hw = hw;
	ctrl->hif_id = CCIF_HIF_ID;
	ctrl->md_id = MD_SYS1;
	ctrl->sram_size = CCIF_SRAM_SIZE;
	ctrl->ap_ccif_irq0_id = hw->irq[0];
	ctrl->ap_ccif_irq1_id = hw->irq[1];
	ctrl->ccif_ap_base = hw->reg[0];
	ctrl->ccif_md_base = hw->reg[1];
	ctrl->md_ccif4_base = hw->side[0];
	ctrl->md_ccif5_base = hw->side[1];
	ctrl->plat_val.md_gen = MD_GENERATION;
	ctrl->plat_val.infra_ao_base = hw->infra;
	ctrl->plat_dev = hw->pdev;
	ctrl->ops = &ccci_hif_ccif_ops;
	ccif_debug_info_init();
	spin_lock_init(&cc.tx_lock);
	spin_lock_init(&cc.seq_lock);
	cc.workers = alloc_workqueue("ccif-md1", WQ_UNBOUND | WQ_HIGHPRI |
				     WQ_MEM_RECLAIM, QUEUE_NUM);
	if (!cc.workers)
		return -ENOMEM;
	INIT_DELAYED_WORK(&cc.tx_wait, ccif_tx_wait);
	for (i = 0; i < QUEUE_NUM; i++) {
		cc.jobs[i].queue = i;
		INIT_DELAYED_WORK(&cc.jobs[i].work, ccif_rx_work);
	}
	ret = bl_hif_request_irq(hw->irq[0], md_ccif_isr, &cc, "CCIF_AP_DATA");
	if (ret)
		goto fail;
	cc.irq0 = true;
	ret = bl_hif_request_irq(hw->irq[1], md_cd_ccif_isr, &cc, "CCIF_AP_EXP");
	if (ret)
		goto fail;
	cc.irq1 = true;
	ret = bl_hif_add(CCIF_HIF_ID, ctrl, ctrl->ops);
	if (!ret)
		return 0;
fail:
	ccif_stop(CCIF_HIF_ID);
	return ret;
}
