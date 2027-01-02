// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * BL8000 MD1 only. See Documentation/bl8000/md-hif.rst.
 * A platform probe is never a request to start the radio.
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/pm.h>
#include <linux/sizes.h>
#include <linux/suspend.h>
#include "bl8000-hif.h"

void *ccci_hif[CCCI_HIF_NUM];
struct ccci_hif_ops *ccci_hif_op[CCCI_HIF_NUM];

enum bl_phase {
	BL_HIF_PASSIVE,
	BL_HIF_ALLOCATING,
	BL_HIF_PREPARED,
	BL_HIF_STARTING,
	BL_HIF_RUNNING,
	BL_HIF_PRESTOPPED,
	BL_HIF_STOPPING,
	BL_HIF_FAULTED,
};
static DEFINE_MUTEX(state_lock);
static DEFINE_SPINLOCK(io_lock);
static DECLARE_WAIT_QUEUE_HEAD(io_wait);
static atomic_t io_count[CCCI_HIF_NUM];
static struct bl_hif_hw links[CCCI_HIF_NUM];
static enum bl_phase phase;
static u32 sleeping;
static u32 ready;
static int failure;
static int wake_error;

struct bl_clock {
	const char *name;
	u32 id;
};

/* Image +1dd57d8. Entries 6 and 7 are looked up separately (+900aa8). */
static const struct bl_clock ccif_clk[] = {
	{ "infra-ccif-ap", 33 }, { "infra-ccif-md", 35 },
	{ "infra-ccif1-ap", 27 }, { "infra-ccif1-md", 28 },
	{ "infra-ccif4-md", 59 }, { "infra-ccif5-md", 54 },
	{ "infra-ccif2-ap", 55 }, { "infra-ccif2-md", 56 },
};
static const struct bl_clock dpmaif_clk[] = {
	{ "infra-dpmaif-clk", 58 }, { "infra-dpmaif-blk-clk", 38 },
};
static const resource_size_t ccif_addr[] = { 0x10209000, 0x1020a000 };
static const resource_size_t dpmaif_addr[] = {
	0x10014000, 0x1022d000, 0x1022c000, 0x1022e000,
};

static bool bl_supported(unsigned int id)
{
	return id == CCIF_HIF_ID ||
		(id == DPMAIF_HIF_ID && bl8000_md_data_enabled());
}

static bool cell(struct device_node *np, const char *name, u32 expected)
{
	u32 value;

	return np && of_property_count_u32_elems(np, name) == 1 &&
		!of_property_read_u32(np, name, &value) && value == expected;
}

static bool region(struct device_node *np, int index, resource_size_t start)
{
	struct resource r;

	return np && of_device_is_available(np) &&
		!of_address_to_resource(np, index, &r) && r.start == start &&
		resource_size(&r) == SZ_4K;
}

static int side_resource(struct bl_hif_hw *hw, int index, const char *path,
			 const char *compat, resource_size_t start)
{
	struct device_node *np = of_find_node_by_path(path);
	bool ok = region(np, 0, start) && of_device_is_compatible(np, compat);

	of_node_put(np);
	if (!ok)
		return -ENODEV;
	hw->side[index] = devm_ioremap(&hw->pdev->dev, start, SZ_4K);
	return hw->side[index] ? 0 : -ENOMEM;
}

static int bl_hif_layout(struct bl_hif_hw *hw, unsigned int id)
{
	struct device *dev = &hw->pdev->dev;
	struct device_node *np = dev->of_node;
	struct device_node *md, *infra;
	struct of_phandle_args spec;
	bool ccif = id == CCIF_HIF_ID;
	const struct bl_clock *table = ccif ? ccif_clk : dpmaif_clk;
	const resource_size_t *addr = ccif ? ccif_addr : dpmaif_addr;
	unsigned int clocks = ccif ? ARRAY_SIZE(ccif_clk) : ARRAY_SIZE(dpmaif_clk);
	unsigned int nr = ccif ? ARRAY_SIZE(ccif_addr) : ARRAY_SIZE(dpmaif_addr);
	unsigned int i, irqs = ccif ? 2 : 1;
	u32 cells[6];
	int index, ret = -ENODEV;

	if (!of_machine_is_compatible("mediatek,MT6877") || !np ||
	    !of_device_is_available(np) || np->parent != of_root)
		return -ENODEV;
	md = of_find_node_by_path("/mddriver");
	infra = md ? of_parse_phandle(md, "ccci-infracfg", 0) : NULL;
	if (!md || !of_device_is_available(md) ||
	    !of_device_is_compatible(md, "mediatek,mddriver") ||
	    !cell(md, "mediatek,md_id", MD_SYS1) ||
	    !cell(md, "mediatek,mdhif_type", BL_HIFS) ||
	    !cell(md, "mediatek,md_generation", 6297) ||
	    !cell(md, "mediatek,ap_plat_info", 6877) ||
	    !region(infra, 0, 0x10001000) ||
	    !of_device_is_compatible(infra, "mediatek,mt6877-infracfg_ao") ||
	    !cell(np, ccif ? "mediatek,sram_size" : "mediatek,dpmaif_capability",
		  ccif ? 512 : 14) ||
	    of_property_count_u32_elems(np, "reg") != nr * 4 ||
	    of_property_count_u32_elems(np, "interrupts") != irqs * 3 ||
	    of_property_read_u32_array(np, "interrupts", cells, irqs * 3) ||
	    of_property_count_strings(np, "clock-names") != clocks ||
	    of_count_phandle_with_args(np, "clocks", "#clock-cells") != clocks)
		goto out;
	for (i = 0; i < nr; i++)
		if (!region(np, i, addr[i]))
			goto out;
	for (i = 0; i < irqs; i++) {
		u32 spi = ccif ? 238 + i : 253;
		struct irq_data *data;

		if (cells[3 * i] || cells[3 * i + 1] != spi ||
		    cells[3 * i + 2] != IRQ_TYPE_LEVEL_HIGH)
			goto out;
		hw->irq[i] = platform_get_irq(hw->pdev, i);
		if (hw->irq[i] <= 0) {
			ret = hw->irq[i] ?: -EINVAL;
			goto out;
		}
		data = irq_get_irq_data(hw->irq[i]);
		if (!data || irqd_to_hwirq(data) != spi + 32)
			goto out;
	}
	for (i = 0; i < clocks; i++) {
		bool ok;

		index = of_property_match_string(np, "clock-names", table[i].name);
		if (index < 0 || of_parse_phandle_with_args(np, "clocks",
							    "#clock-cells", index, &spec))
			goto out;
		ok = spec.np == infra && spec.args_count == 1 &&
			spec.args[0] == table[i].id;
		of_node_put(spec.np);
		if (!ok)
			goto out;
		hw->clk[i] = devm_clk_get(dev, table[i].name);
		if (IS_ERR(hw->clk[i])) {
			ret = PTR_ERR(hw->clk[i]);
			goto out;
		}
	}
	hw->infra = syscon_regmap_lookup_by_phandle(md, "ccci-infracfg");
	if (IS_ERR(hw->infra)) {
		ret = PTR_ERR(hw->infra);
		goto out;
	}
	/* These pages are also described by the modem and syscon nodes.
	 * Map only the exact validated windows and never a userspace address.
	 * No register access or clock/IRQ enable occurs during probe.
	 */
	for (i = 0; i < nr; i++) {
		hw->reg[i] = devm_ioremap(dev, addr[i], SZ_4K);
		if (!hw->reg[i]) {
			ret = -ENOMEM;
			goto out;
		}
	}
	if (!ccif) {
		ret = side_resource(hw, 0, "/infracfg_ao_mem@10002000",
				    "mediatek,infracfg_ao_mem", 0x10002000);
		goto out;
	}
	/* The tree has two md_ccif4 compatibles. Image picks the first. */
	ret = side_resource(hw, 0, "/md_ccif4@1024d000", "mediatek,md_ccif4",
			    0x1024d000);
	if (!ret)
		ret = side_resource(hw, 1, "/md_ccif5@1025d000", "mediatek,md_ccif5",
				    0x1025d000);
	if (!ret)
		ret = side_resource(hw, 2, "/pericfg@10003000", "mediatek,pericfg",
				    0x10003000);
out:
	of_node_put(infra);
	of_node_put(md);
	return ret;
}

int bl_hif_request_irq(int irq, irq_handler_t fn, void *data, const char *name)
{
	int ret;

	/* Linux 4.19 predates IRQF_NO_AUTOEN. The line is dedicated and
	 * must not run while the parent is still preparing the clock domain.
	 */
	irq_set_status_flags(irq, IRQ_NOAUTOEN);
	ret = request_irq(irq, fn, IRQF_TRIGGER_NONE, name, data);
	irq_clear_status_flags(irq, IRQ_NOAUTOEN);
	if (ret)
		return ret;
	ret = enable_irq_wake(irq);
	if (ret)
		free_irq(irq, data);
	return ret;
}

/* Both handlers use permanent storage. Either the line was never
 * enabled or stop has masked it and waited for the handler. Keep the
 * exact cookie and the masked IRQ on failure: 4.19 restores wake_depth
 * if the provider rejects disable_irq_wake(). */
static int release_wake_line(struct bl_hif_hw *hw, unsigned int slot, void *data)
{
	int ret;

	lockdep_assert_held(&state_lock);
	ret = disable_irq_wake(hw->irq[slot]);
	if (ret) {
		hw->pending_wake[slot] = data;
		return ret;
	}
	hw->pending_wake[slot] = NULL;
	free_irq(hw->irq[slot], data);
	return 0;
}

void bl_hif_free_irq(struct bl_hif_hw *hw, unsigned int slot, void *data)
{
	int ret = release_wake_line(hw, slot, data);

	if (ret && !wake_error)
		WRITE_ONCE(wake_error, ret);
}

static int retry_wake_release(void)
{
	unsigned int id, i;
	int ret, error = 0;

	lockdep_assert_held(&state_lock);
	if (!wake_error)
		return 0;
	for (id = CCIF_HIF_ID; id <= DPMAIF_HIF_ID; id++) {
		struct bl_hif_hw *hw = &links[id];

		for (i = 0; i < ARRAY_SIZE(hw->pending_wake); i++) {
			if (!hw->pending_wake[i])
				continue;
			ret = release_wake_line(hw, i, hw->pending_wake[i]);
			error = error ?: ret;
		}
	}
	WRITE_ONCE(wake_error, error);
	return error;
}

int bl_hif_clocks(struct bl_hif_hw *hw, bool on)
{
	static const u8 ccif_on[] = { 6, 7, 0, 1, 2, 3, 4, 5 };
	static const u8 dp_on[] = { 0, 1 };
	bool ccif = hw == &links[CCIF_HIF_ID];
	const u8 *order = ccif ? ccif_on : dp_on;
	int i, nr = ccif ? ARRAY_SIZE(ccif_on) : ARRAY_SIZE(dp_on);
	int ret;

	if (!on) {
		/* +9067e8..906910: ACK 4/5 before their clock goes away.
		 * Only the first six entries are in the Image stop loop.
		 * Also balance this driver's two extra CCIF2 references.
		 */
		for (i = 0; i < nr; i++) {
			if (!(hw->clocks & BIT(i)))
				continue;
			if (ccif && (i == 4 || i == 5)) {
				usleep_range(1000, 1200);
				writel(0xff, hw->side[i - 4] + 0x14);
				mb();
			}
			clk_disable_unprepare(hw->clk[i]);
			hw->clocks &= ~BIT(i);
		}
		return 0;
	}
	if (hw->clocks)
		return -EBUSY;
	for (i = 0; i < nr; i++) {
		ret = clk_prepare_enable(hw->clk[order[i]]);
		if (ret)
			goto undo;
		hw->clocks |= BIT(order[i]);
	}
	return 0;
undo:
	while (i--)
		clk_disable_unprepare(hw->clk[order[i]]);
	hw->clocks = 0;
	return ret;
}

/* No public registration interface. Only the two fixed AP links can
 * become live, and only between prepare and a successful quiesce.
 */
int bl_hif_add(unsigned int id, void *controller, struct ccci_hif_ops *ops)
{
	lockdep_assert_held(&state_lock);
	if (!bl_supported(id) || !controller || !ops || !ops->start ||
	    !ops->stop || !ops->send_skb || phase != BL_HIF_ALLOCATING || ccci_hif[id])
		return -EINVAL;
	ccci_hif_op[id] = ops;
	ccci_hif[id] = controller;
	return 0;
}

static int hif_acquire(unsigned int id, struct ccci_hif_ops **ops)
{
	unsigned long flags;
	int ret;

	if (!bl_supported(id))
		return -EOPNOTSUPP;
	spin_lock_irqsave(&io_lock, flags);
	ret = failure ?: -ENOLINK;
	if ((ready & BIT(id)) && !failure) {
		atomic_inc(&io_count[id]);
		*ops = ccci_hif_op[id];
		ret = 0;
	}
	spin_unlock_irqrestore(&io_lock, flags);
	return ret;
}

static void hif_release(unsigned int id)
{
	if (atomic_dec_and_test(&io_count[id]))
		wake_up(&io_wait);
}

bool bl_hif_running(unsigned int id)
{
	return bl_supported(id) && (smp_load_acquire(&ready) & BIT(id)) &&
		!READ_ONCE(failure);
}

void bl_hif_fault(unsigned int id, int error)
{
	unsigned long flags;

	spin_lock_irqsave(&io_lock, flags);
	if (failure) {
		spin_unlock_irqrestore(&io_lock, flags);
		return;
	}
	error = error < 0 ? error : -EIO;
	WRITE_ONCE(failure, error);
	smp_store_release(&ready, 0);
	spin_unlock_irqrestore(&io_lock, flags);
	bl8000_md_request_stop(error);
	pr_err_ratelimited("BL8000 MD1 transport %u stopped (%d)\n", id, error);
}

static void hif_publish(u32 mask)
{
	unsigned long flags;

	spin_lock_irqsave(&io_lock, flags);
	smp_store_release(&ready, failure ? 0 : mask);
	spin_unlock_irqrestore(&io_lock, flags);
}

static int hif_drain(void)
{
	int id, ret, error = 0;

	lockdep_assert_held(&state_lock);
	if (phase == BL_HIF_PASSIVE)
		return retry_wake_release();
	WRITE_ONCE(phase, BL_HIF_STOPPING);
	hif_publish(0);
	if (!wait_event_timeout(io_wait,
				!atomic_read(&io_count[CCIF_HIF_ID]) &&
				!atomic_read(&io_count[DPMAIF_HIF_ID]), 2 * HZ)) {
		WRITE_ONCE(phase, BL_HIF_FAULTED);
		return -ETIMEDOUT;
	}
	for (id = CCIF_HIF_ID; id <= DPMAIF_HIF_ID; id++) {
		if (!ccci_hif[id])
			continue;
		ret = ccci_hif_op[id]->stop(id);
		if (ret) {
			error = error ?: ret;
			continue;
		}
		ccci_hif_op[id] = NULL;
		ccci_hif[id] = NULL;
	}
	WRITE_ONCE(phase, error ? BL_HIF_FAULTED : BL_HIF_PASSIVE);
	return error ?: wake_error;
}

int bl8000_hif_quiesce(unsigned int md_id)
{
	int ret;

	if (md_id != MD_SYS1)
		return -EOPNOTSUPP;
	mutex_lock(&state_lock);
	ret = hif_drain();
	mutex_unlock(&state_lock);
	return ret;
}

int bl8000_hif_prepare(unsigned int md_id)
{
	int ret;

	if (md_id != MD_SYS1)
		return -EOPNOTSUPP;
	mutex_lock(&state_lock);
	if (phase != BL_HIF_PASSIVE || wake_error || sleeping) {
		ret = -EBUSY;
		goto out;
	}
	if (!links[CCIF_HIF_ID].bound ||
	    (bl_supported(DPMAIF_HIF_ID) && !links[DPMAIF_HIF_ID].bound) ||
	    !get_modem_is_enabled(MD_SYS1)) {
		ret = -ENODEV;
		goto out;
	}
	ret = bl8000_md_hif_permit(md_id);
	if (ret)
		goto out;
	WRITE_ONCE(phase, BL_HIF_ALLOCATING);
	WRITE_ONCE(failure, 0);
	ret = dma_set_mask_and_coherent(&links[CCIF_HIF_ID].pdev->dev, BL_DMA_MASK);
	if (!ret)
		ret = bl_ccif_prepare(&links[CCIF_HIF_ID]);
#if IS_ENABLED(CONFIG_MTK_NET_CCMNI)
	if (!ret && bl_supported(DPMAIF_HIF_ID))
		ret = bl_dpmaif_prepare(&links[DPMAIF_HIF_ID]);
#endif
	if (!ret)
		ret = bl8000_md_hif_permit(md_id);
	if (ret) {
		int err = hif_drain();

		ret = err ?: ret;
	} else {
		WRITE_ONCE(phase, BL_HIF_PREPARED);
	}
out:
	mutex_unlock(&state_lock);
	return ret;
}

/* Image +8e4778..8e47f0 starts CCIF first. The conditional at
 * +8e47bc skips an absent DPMAIF. Select links at explicit prepare
 * and keep the same ownership and rollback until the last stop.
 */
static int hif_activate(void)
{
	int ret = 0, id;
	u32 mask = 0;

	mutex_lock(&state_lock);
	if (phase == BL_HIF_RUNNING) {
		ret = READ_ONCE(failure);
		goto out;
	}
	if (phase != BL_HIF_PREPARED || sleeping) {
		ret = -EACCES;
		goto out;
	}
	WRITE_ONCE(phase, BL_HIF_STARTING);
	for (id = CCIF_HIF_ID; id <= DPMAIF_HIF_ID; id++) {
		if (!bl_supported(id))
			continue;
		ret = bl8000_md_start_permit(MD_SYS1);
		if (!ret)
			ret = ccci_hif_op[id]->start(id);
		if (!ret)
			ret = READ_ONCE(failure);
		if (ret) {
			int err = hif_drain();

			ret = err ?: ret;
			goto out;
		}
		mask |= BIT(id);
	}
	ret = bl8000_md_start_permit(MD_SYS1);
	if (ret) {
		int err = hif_drain();

		ret = err ?: ret;
		goto out;
	}
	WRITE_ONCE(phase, BL_HIF_RUNNING);
	hif_publish(mask);
	ret = READ_ONCE(failure);
	if (ret) {
		int err = hif_drain();

		ret = err ?: ret;
	}
out:
	mutex_unlock(&state_lock);
	return ret;
}

int ccci_hif_start(unsigned char id)
{
	return bl_supported(id) ? hif_activate() : -EOPNOTSUPP;
}

int ccci_hif_stop(unsigned char id)
{
	return bl_supported(id) ? bl8000_hif_quiesce(MD_SYS1) : -EOPNOTSUPP;
}

int ccci_hif_state_notification(int md_id, unsigned char state)
{
	int ret = 0;

	if (md_id != MD_SYS1)
		return -EOPNOTSUPP;
	switch (state) {
	case BOOT_WAITING_FOR_HS1:
		return hif_activate();
	case EXCEPTION:
	case WAITING_TO_STOP:
		mutex_lock(&state_lock);
		if (phase == BL_HIF_RUNNING) {
			WRITE_ONCE(phase, BL_HIF_PRESTOPPED);
			hif_publish(BIT(CCIF_HIF_ID));
		}
		if (phase == BL_HIF_PRESTOPPED && ccci_hif[DPMAIF_HIF_ID]) {
			if (!wait_event_timeout(io_wait,
						!atomic_read(&io_count[DPMAIF_HIF_ID]), 2 * HZ))
				ret = -ETIMEDOUT;
			else
				ret = ccci_hif_op[DPMAIF_HIF_ID]->pre_stop(DPMAIF_HIF_ID);
		}
		mutex_unlock(&state_lock);
		return ret;
	case GATED:
		return bl8000_hif_quiesce(md_id);
	case INVALID:
	case RESET:
		return READ_ONCE(failure);
	case BOOT_WAITING_FOR_HS2:
	case READY:
		if (READ_ONCE(phase) != BL_HIF_RUNNING ||
		    !bl_hif_running(CCIF_HIF_ID) ||
		    (bl_supported(DPMAIF_HIF_ID) && !bl_hif_running(DPMAIF_HIF_ID)))
			return READ_ONCE(failure) ?: -ENOLINK;
		return 0;
	default:
		return -EINVAL;
	}
}

int ccci_hif_send_skb(unsigned char id, int qno, struct sk_buff *skb,
		      int pool, int blocking)
{
	struct ccci_hif_ops *ops;
	int ret = hif_acquire(id, &ops);

	if (ret)
		return ret;
	ret = ops->send_skb(id, qno, skb, pool, blocking);
	hif_release(id);
	return ret;
}

int ccci_hif_send_data(unsigned char id, int channel)
{
	struct ccci_hif_ops *ops;
	int ret = hif_acquire(id, &ops);

	if (ret)
		return ret;
	ret = ops->send_data ? ops->send_data(id, channel) : -EOPNOTSUPP;
	hif_release(id);
	return ret;
}

int ccci_hif_write_room(unsigned char id, unsigned char qno)
{
	struct ccci_hif_ops *ops;
	int ret = hif_acquire(id, &ops);

	if (ret)
		return ret;
	ret = ops->write_room ? ops->write_room(id, qno) : -EOPNOTSUPP;
	hif_release(id);
	return ret;
}

int ccci_hif_ask_more_request(unsigned char id, int qno)
{
	struct ccci_hif_ops *ops;
	int ret;

	if (qno < 0 || qno > U8_MAX)
		return -EINVAL;
	ret = hif_acquire(id, &ops);
	if (ret)
		return ret;
	ret = ops->give_more ? ops->give_more(id, qno) : -EOPNOTSUPP;
	hif_release(id);
	return ret;
}

int bl8000_ccif_runtime(const void *data, unsigned int bytes)
{
	struct ccci_hif_ops *ops;
	int ret = hif_acquire(CCIF_HIF_ID, &ops);

	if (ret)
		return ret;
	ret = bl_ccif_send_runtime(data, bytes);
	hif_release(CCIF_HIF_ID);
	return ret;
}

void ccci_hif_md_exception(unsigned int mask, unsigned char stage)
{
	struct ccci_hif_ops *ops;

	if ((mask & BIT(CCIF_HIF_ID)) && !hif_acquire(CCIF_HIF_ID, &ops)) {
		bl_ccif_exception(stage);
		hif_release(CCIF_HIF_ID);
	}
}

int ccci_hif_debug(unsigned char id, enum ccci_hif_debug_flg cmd,
		   int *value, int len)
{
	struct ccci_hif_ops *ops;
	int ret;

	if (!value || len < (int)sizeof(*value) || cmd != CCCI_HIF_DEBUG_SET_WAKEUP)
		return -EOPNOTSUPP;
	ret = hif_acquire(id, &ops);
	if (ret)
		return ret;
	ret = ops->debug ? ops->debug(id, cmd, value) : -EOPNOTSUPP;
	hif_release(id);
	return ret;
}

int ccci_hif_set_wakeup_src(unsigned char id, int value)
{
	if (value != 0 && value != 1)
		return -EINVAL;
	return ccci_hif_debug(id, CCCI_HIF_DEBUG_SET_WAKEUP, &value, sizeof(value));
}

int ccci_hif_dump_status(unsigned int mask, enum MODEM_DUMP_FLAG flag,
			 void *buf, int len)
{
	unsigned int id;
	int ret;

	if (!mask || (mask & ~BL_HIFS))
		return -EOPNOTSUPP;
	for (id = 1; id < CCCI_HIF_NUM; id++) {
		struct ccci_hif_ops *ops;

		if (!(mask & BIT(id)))
			continue;
		ret = hif_acquire(id, &ops);
		if (ret)
			return ret;
		ret = ops->dump_status(id, flag, buf, len);
		hif_release(id);
		if (ret)
			return ret;
	}
	return 0;
}

int ccci_hif_all_q_reset(unsigned int mask)
{
	/* This API is for the CLDMA path. CCIF ring switching is tied to
	 * the exception handshake and cannot be initiated by this call.
	 */
	return -EOPNOTSUPP;
}

void ccci_hif_start_queue(unsigned char id, unsigned int q, enum DIRECTION dir)
{
	struct ccci_hif_ops *ops;

	if (q > U8_MAX || hif_acquire(id, &ops))
		return;
	if (ops->start_queue)
		ops->start_queue(id, q, dir);
	hif_release(id);
}

bool bl8000_hif_quiesced(void)
{
	return READ_ONCE(phase) == BL_HIF_PASSIVE;
}

int bl8000_hif_wake_error(void)
{
	return READ_ONCE(wake_error);
}

int bl8000_hif_suspend_ready(void)
{
	return bl8000_hif_quiesced() && !bl8000_hif_wake_error() ? 0 : -EBUSY;
}

void ccci_hif_suspend(unsigned char md_id, unsigned int mask)
{
	if (md_id == MD_SYS1 && (mask & BL_HIFS) && bl8000_hif_suspend_ready())
		pm_system_wakeup();
}

void ccci_hif_resume(unsigned char md_id, unsigned int mask)
{
	if (md_id == MD_SYS1 && (mask & BL_HIFS) && bl8000_hif_suspend_ready())
		pr_warn_ratelimited("BL8000 MD1 resumed with transport active\n");
}

static int bl_hif_suspend(struct device *dev)
{
	struct bl_hif_hw *hw = dev_get_drvdata(dev);
	int ret;

	if (!mutex_trylock(&state_lock))
		return -EBUSY;
	ret = bl8000_hif_suspend_ready();
	if (!ret)
		sleeping |= BIT(hw - links);
	mutex_unlock(&state_lock);
	return ret;
}

static int bl_hif_resume(struct device *dev)
{
	struct bl_hif_hw *hw = dev_get_drvdata(dev);

	mutex_lock(&state_lock);
	sleeping &= ~BIT(hw - links);
	mutex_unlock(&state_lock);
	return 0;
}

static SIMPLE_DEV_PM_OPS(bl_hif_pm, bl_hif_suspend, bl_hif_resume);

static int bl_hif_probe(struct platform_device *pdev)
{
	unsigned int id = of_device_is_compatible(pdev->dev.of_node,
				"mediatek,ccci_ccif") ? CCIF_HIF_ID : DPMAIF_HIF_ID;
	struct bl_hif_hw *hw = &links[id];
	int ret = -EBUSY;

	mutex_lock(&state_lock);
	if (!hw->pdev) {
		hw->pdev = pdev;
		ret = bl_hif_layout(hw, id);
		if (ret)
			memset(hw, 0, sizeof(*hw));
		else {
			hw->bound = true;
			platform_set_drvdata(pdev, hw);
		}
	}
	mutex_unlock(&state_lock);
	return ret;
}

static void bl_hif_shutdown(struct platform_device *pdev)
{
	int ret = bl8000_md_shutdown_sync();

	if (ret)
		dev_err(&pdev->dev, "MD1 teardown not confirmed: %d\n", ret);
}

static int bl_hif_remove(struct platform_device *pdev)
{
	struct bl_hif_hw *hw = platform_get_drvdata(pdev);
	int ret;

	mutex_lock(&state_lock);
	hw->bound = false;
	ret = hif_drain();
	if (!ret)
		memset(hw, 0, sizeof(*hw));
	mutex_unlock(&state_lock);
	return ret;
}

static const struct of_device_id bl_hif_match[] = {
	{ .compatible = "mediatek,ccci_ccif" },
#if IS_ENABLED(CONFIG_MTK_NET_CCMNI)
	{ .compatible = "mediatek,dpmaif" },
#endif
	{}
};

static struct platform_driver bl_hif_driver = {
	.probe = bl_hif_probe,
	.remove = bl_hif_remove,
	.shutdown = bl_hif_shutdown,
	.driver = {
		.name = "bl8000-ccci-hif",
		.of_match_table = bl_hif_match,
		.suppress_bind_attrs = true,
		.pm = &bl_hif_pm,
	},
};
builtin_platform_driver(bl_hif_driver);
