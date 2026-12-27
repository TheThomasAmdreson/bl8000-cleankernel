// SPDX-License-Identifier: GPL-2.0-only
/* Blackview BL8000, RISC-V SCP handoff and watchdog. */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/of_address.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-emi.h>

#ifdef CONFIG_BL8000_MD_SCP
#include <linux/soc/mediatek/mt6877-md.h>
#endif
#include "scp.h"

#define SCP_READY_TIMEOUT	(3 * HZ)
#define SCP_SETTLE_DELAY	(2 * HZ)
#define SCP_MAX_TIMEOUTS	10
#define SCP_MAX_RESETS		100000

/* Single built-in controller. It is published only after probe succeeds. */
static struct mt6877_scp *controller;
static ATOMIC_NOTIFIER_HEAD(scp_notifiers);

bool mt6877_scp_ready(void)
{
	struct mt6877_scp *scp = smp_load_acquire(&controller);

	return scp && READ_ONCE(scp->state) == SCP_ONLINE;
}

int mt6877_scp_mem(unsigned int id, phys_addr_t *pa, void __iomem **va,
		    size_t *size)
{
	struct mt6877_scp *scp = smp_load_acquire(&controller);
	struct scp_block *block;

	if (!scp)
		return -ENODEV;
	if (id >= SCP_BLOCKS || !pa || !va || !size)
		return -EINVAL;
#ifdef CONFIG_BL8000_NANOHUB
	/* Block 2 is exclusively owned by the NanoHub FIFO in this build. */
	if (id == SCP_SENSOR_BLOCK)
		return -EBUSY;
#endif
	block = &scp->blocks[id];
	if (!block->size)
		return -ENOENT;
	*pa = block->start;
	*va = block->base;
	*size = block->size;
	return 0;
}

int mt6877_scp_register_notifier(struct notifier_block *nb)
{
	return atomic_notifier_chain_register(&scp_notifiers, nb);
}

int mt6877_scp_unregister_notifier(struct notifier_block *nb)
{
	return atomic_notifier_chain_unregister(&scp_notifiers, nb);
}

#ifdef CONFIG_BL8000_MD_SCP
/* Image +8d9314 and +8d96a4. Both pins are native, not NanoHub
 * messages. Reject other layouts without affecting the rest of SCP.
 */
static bool scp_md_transport(struct mt6877_scp *scp)
{
	struct scp_pin *tx = &scp->tx[SCP_MD_OUT];
	struct scp_pin *rx = &scp->rx[SCP_MD_IN];

	return tx->id == SCP_MD_OUT && tx->box == 1 && tx->bit == 0 &&
	       tx->words == 2 && !tx->ack &&
	       rx->id == SCP_MD_IN && rx->box == 1 && rx->bit == 9 &&
	       rx->words == 2 && !rx->ack && scp->mbox[1].rx[9] == rx;
}

u32 mt6877_scp_md_epoch(void)
{
	struct mt6877_scp *scp = smp_load_acquire(&controller);
	unsigned long flags;
	u32 epoch;

	if (!scp || !scp_md_transport(scp))
		return 0;
	spin_lock_irqsave(&scp->state_lock, flags);
	epoch = scp->state == SCP_ONLINE ? scp->md_epoch : 0;
	spin_unlock_irqrestore(&scp->state_lock, flags);
	return epoch;
}

void scp_md_rx(struct mt6877_scp *scp, const u32 data[2])
{
	struct mt6877_scp_md_event ev;
	unsigned long flags;

	/* Only CCCI_OP_SCP_STATE from MD_SYS1. The 16-bit ID and
	 * 16-bit opcode occupy a single little-endian mailbox word.
	 */
	if (scp != smp_load_acquire(&controller) || !scp_md_transport(scp) ||
	    data[0] ||
	    (data[1] != 1 && data[1] != 2))
		return;
	spin_lock_irqsave(&scp->state_lock, flags);
	ev.epoch = scp->state == SCP_ONLINE ? scp->md_epoch : 0;
	ev.submission = scp->md_submission;
	spin_unlock_irqrestore(&scp->state_lock, flags);
	if (!ev.epoch)
		return;
	ev.state = data[1];
	atomic_notifier_call_chain(&scp_notifiers, MT6877_SCP_CCCI, &ev);
}

static int scp_md_tx(u32 epoch, u32 operation, u32 data, u32 *submission)
{
	struct mt6877_scp *scp = smp_load_acquire(&controller);
	const u32 msg[] = { operation << 16, data };
	int ret;

	if (!scp || !epoch || mt6877_scp_md_epoch() != epoch)
		return -ESTALE;
	ret = bl8000_md_start_permit(0);
	if (ret)
		return ret;
	mutex_lock(&scp->tx_lock);
	ret = scp_md_send_locked(scp, epoch, msg);
	if (!ret && submission)
		*submission = scp->md_submission;
	mutex_unlock(&scp->tx_lock);
	return ret;
}

int mt6877_scp_md_state(u32 epoch, unsigned int state)
{
	/* +8d9b04..+8d9b18 and +8d9da0 use MD_STATE_FOR_USER. */
	if (state != 2 && state != 3)
		return -EINVAL;
	return scp_md_tx(epoch, 1, state, NULL);
}

int mt6877_scp_md_init(u32 epoch, phys_addr_t address, u32 *submission)
{
	int ret;

	if (!submission || !address || !IS_ALIGNED(address, sizeof(u32)) ||
	    address > U32_MAX - (SZ_32K - 1))
		return -ERANGE;
	ret = bl8000_md_smem_permit(16, address, SZ_32K);
	return ret ?: scp_md_tx(epoch, 2, lower_32_bits(address), submission);
}
#endif

void scp_legacy_rx(struct mt6877_scp *scp, struct mt6877_scp_message *msg)
{
#ifdef CONFIG_BL8000_NANOHUB
	/* INIT_DONE can precede completion of AP clock synchronization. */
	if (!msg->channel && (msg->id == 1 || msg->id == 3))
		scp_sensors_receive(scp, msg);
#endif
	if (READ_ONCE(scp->state) == SCP_ONLINE)
		atomic_notifier_call_chain(&scp_notifiers, MT6877_SCP_LEGACY, msg);
}

int mt6877_scp_send_legacy(unsigned int channel, unsigned int id,
			   const void *payload, size_t size)
{
	struct mt6877_scp *scp = smp_load_acquire(&controller);
	u32 msg[SCP_LEGACY_TX_WORDS] = { 0 };

	if (!scp || READ_ONCE(scp->state) != SCP_ONLINE)
		return -ENODEV;
	if (channel > 1 || id < 1 || id > 4 || !payload)
		return -EINVAL;
	/* The BL8000 client owns legacy channel zero. In particular the
	 * ID 2 receipt is unsequenced, so a second writer is unsafe.
	 */
	if (IS_ENABLED(CONFIG_BL8000_NANOHUB) && !channel)
		return -EBUSY;
	if (size > sizeof(msg) - 2 * sizeof(u32))
		return -EMSGSIZE;
	msg[0] = id;
	msg[1] = size;
	memcpy(&msg[2], payload, size);
	return scp_ipi_send(scp, scp->legacy[channel], msg, ARRAY_SIZE(msg), 0);
}

static void scp_disable_wake(void *data)
{
	int *irq = data;

	disable_irq_wake(*irq);
}

int scp_request_irq(struct mt6877_scp *scp, int irq, irq_handler_t handler,
		    irq_handler_t thread, const char *name, void *data)
{
	unsigned long flags = thread ? IRQF_ONESHOT : 0;
	int *saved;
	int ret;

	if (irq <= 0)
		return irq ? irq : -EINVAL;
	saved = devm_kmalloc(scp->dev, sizeof(*saved), GFP_KERNEL);
	if (!saved)
		return -ENOMEM;
	*saved = irq;

	ret = devm_request_threaded_irq(scp->dev, irq, handler, thread, flags,
					name, data);
	if (ret)
		return ret;
	ret = enable_irq_wake(irq);
	if (ret) {
		dev_warn(scp->dev, "%s cannot wake the AP (%d)\n", name, ret);
		return 0;
	}
	return devm_add_action_or_reset(scp->dev, scp_disable_wake, saved);
}

static void scp_start(struct mt6877_scp *scp)
{
	void __iomem *core = scp->core[0];
	unsigned long flags;

#ifdef CONFIG_BL8000_NANOHUB
	scp_sensors_restart(scp);
#endif
	spin_lock_irqsave(&scp->state_lock, flags);
	scp->logger_requested = false;
	scp->log_attempts = 0;
	scp->settle_retried = false;
	scp->state = SCP_BOOTING;
	writel(lower_32_bits(scp->shared.start), core + SCP_CORE_MEM_BASE);
	writel(scp->shared.size, core + SCP_CORE_MEM_SIZE);
	writel(1, core + SCP_CORE_START);
	mb();
	queue_delayed_work(scp->wq, &scp->timeout_work, SCP_READY_TIMEOUT);
	spin_unlock_irqrestore(&scp->state_lock, flags);
}

static void scp_stop_cores(struct mt6877_scp *scp, bool wdt)
{
	writel(1, scp->core[0] + SCP_CORE_RESET);
	writel(1, scp->core[1] + SCP_CORE_RESET);
	if (wdt) {
		writel(1, scp->core[0] + SCP_CORE_WFI);
		writel(1, scp->core[1] + SCP_CORE_WFI);
	}
	readl(scp->core[0] + SCP_CORE_RESET);
	readl(scp->core[1] + SCP_CORE_RESET);
}

/* No unbounded restarts or loading from addresses supplied by a failed SCP. */
static void scp_failed(struct mt6877_scp *scp, int ret)
{
	unsigned long flags;

	spin_lock_irqsave(&scp->state_lock, flags);
	scp->state = SCP_FAILED;
	spin_unlock_irqrestore(&scp->state_lock, flags);
	scp_stop_cores(scp, false);
	scp_boot_clock(scp, false);
	if (scp->resource)
		scp_resource_req(scp, 0);
	mtk_pm_qos_remove_request(&scp->vcore_req);
	pm_relax(scp->dev);
	dev_err(scp->dev, "SCP held in reset (%d)\n", ret);
}

void scp_request_reset(struct mt6877_scp *scp, enum scp_reset_reason reason)
{
	unsigned long flags;

	spin_lock_irqsave(&scp->state_lock, flags);
	if (scp->state == SCP_BOOTING ||
	    (reason != SCP_RESET_TIMEOUT &&
	     (scp->state == SCP_SYNCING || scp->state == SCP_ONLINE))) {
		scp->state = SCP_RESETTING;
		scp->reason = reason;
		if (scp->ack_id >= 0)
			complete(&scp->ack);
		queue_work(scp->wq, &scp->reset_work);
	}
	spin_unlock_irqrestore(&scp->state_lock, flags);
}

static void scp_ready_timeout_work(struct work_struct *work)
{
	struct mt6877_scp *scp = container_of(to_delayed_work(work),
					      struct mt6877_scp, timeout_work);

	if (READ_ONCE(scp->state) == SCP_BOOTING)
		scp_request_reset(scp, SCP_RESET_TIMEOUT);
}

/*
 * +8a9494 polls CORE0 + 0x54 up to 200 times. The WDT-only path also
 * waits for bit 1 in +0x70 in 50 intervals of 20 ms (+8a7ec4).
 */
static int scp_wait_wfi(struct mt6877_scp *scp)
{
	void __iomem *core = scp->core[0];
	int i;

	for (i = 0; i < 200; i++) {
		if (readl(core + SCP_CORE_WFI) == 0x34)
			break;
		usleep_range(1000, 1100);
	}
	return i == 200 ? -ETIMEDOUT : 0;
}

static int scp_wait_sleep(struct mt6877_scp *scp)
{
	void __iomem *core = scp->core[0];
	int i;

	for (i = 0; i < 50; i++) {
		if (readl(core + SCP_CORE_SLEEP) & BIT(1))
			return 0;
		msleep(20);
	}
	return -ETIMEDOUT;
}

static void scp_reset_work(struct work_struct *work)
{
	struct mt6877_scp *scp = container_of(work, struct mt6877_scp,
					      reset_work);
	bool wdt = scp->reason == SCP_RESET_WDT;
	int ret;

	if (READ_ONCE(scp->state) != SCP_RESETTING)
		return;

	cancel_delayed_work(&scp->timeout_work);
	cancel_delayed_work(&scp->settle_work);
	cancel_delayed_work(&scp->log_work);
	atomic_notifier_call_chain(&scp_notifiers, MT6877_SCP_STOP, NULL);
	pm_stay_awake(scp->dev);
	mutex_lock(&scp->tx_lock);
	if (++scp->resets > SCP_MAX_RESETS ||
	    (scp->reason == SCP_RESET_TIMEOUT &&
	     ++scp->timeouts > SCP_MAX_TIMEOUTS)) {
		ret = -ETIMEDOUT;
		goto failed;
	}

	ret = scp_wait_wfi(scp);
	if (ret)
		goto failed;
	ret = scp_resource_req(scp, 1);
	if (ret)
		goto failed;
	ret = scp_boot_clock(scp, true);
	if (ret)
		goto failed;

	if (wdt) {
		ret = scp_wait_sleep(scp);
		if (ret)
			goto failed;
	}
	scp_stop_cores(scp, wdt);
	ret = scp_restore_image(scp);
	if (ret)
		goto failed;
	scp_start(scp);
	mutex_unlock(&scp->tx_lock);
	return;

failed:
	scp_failed(scp, ret);
	mutex_unlock(&scp->tx_lock);
}

static irqreturn_t scp_watchdog(int irq, void *data)
{
	struct mt6877_scp *scp = data;
	void __iomem *core = scp->core[0];
	u32 status = readl(core + SCP_CORE_WDT);

	/* Both IPC lines are wired, but core_nums=1 even with two harts. */
	if (READ_ONCE(scp->state) != SCP_RESETTING) {
		udelay(2000);
		dev_err_ratelimited(scp->dev,
				    "SCP WDT IRQ %d status %#x sleep %#x harts %#x/%#x\n",
				    irq, status, readl(core + SCP_CORE_SLEEP),
				    readl(core + 0x80), readl(core + 0x160));
	}
	if (status)
		writel(1, core + SCP_CORE_WDT);
	scp_request_reset(scp, SCP_RESET_WDT);
	return IRQ_HANDLED;
}

void scp_ready_ipi(struct mt6877_scp *scp, u32 size)
{
	unsigned long flags;

	/* +8a9ebc compares the READY word to scp_sramSize. */
	if (size != scp->tcm_size) {
		dev_err_ratelimited(scp->dev, "SCP READY size %#x, expected %#zx\n",
				    size, scp->tcm_size);
		return;
	}

	spin_lock_irqsave(&scp->state_lock, flags);
	if (scp->state == SCP_BOOTING) {
		scp->state = SCP_SYNCING;
		cancel_delayed_work(&scp->timeout_work);
		queue_work(scp->wq, &scp->ready_work);
	}
	spin_unlock_irqrestore(&scp->state_lock, flags);
}

static void scp_settle_work(struct work_struct *work)
{
	struct mt6877_scp *scp = container_of(to_delayed_work(work),
					      struct mt6877_scp, settle_work);
	int ret;

	if (READ_ONCE(scp->state) != SCP_ONLINE)
		return;
	/* The reset and frequency transitions share the device wake source. */
	pm_stay_awake(scp->dev);
	mutex_lock(&scp->tx_lock);
	ret = scp_sync_boot_opp(scp);
	mutex_unlock(&scp->tx_lock);
	pm_relax(scp->dev);
	if (READ_ONCE(scp->state) != SCP_ONLINE) {
		if (ret)
			dev_warn(scp->dev, "SCP handoff interrupted: %d\n", ret);
		return;
	}
	if (!ret) {
		dev_info(scp->dev, "SCP handoff to %u MHz confirmed\n",
			 scp->opp.mhz);
		return;
	}
	/* The DVFSRC platform driver registers at late_initcall. */
	if (ret == -EPROBE_DEFER && !scp->settle_retried) {
		scp->settle_retried = true;
		queue_delayed_work(scp->wq, &scp->settle_work, SCP_SETTLE_DELAY);
		return;
	}
	dev_err(scp->dev, "SCP handoff to %u MHz failed: %d (CURRENT %#x)\n",
		scp->opp.mhz, ret, readl(scp->core[0] + SCP_CORE_CURRENT));
}

static void scp_ready_work(struct work_struct *work)
{
	struct mt6877_scp *scp = container_of(work, struct mt6877_scp,
					      ready_work);
	unsigned long flags;
	int ret;

	if (READ_ONCE(scp->state) != SCP_SYNCING)
		return;
	writel(0xff, scp->cfg + SCP_CFG_SPM_CLR);
	ret = scp_sync_calibration(scp);
	if (READ_ONCE(scp->state) != SCP_SYNCING)
		return;
	if (ret) {
		dev_err(scp->dev, "SCP clock handoff failed (%d)\n", ret);
		scp_failed(scp, ret);
		return;
	}

	scp_boot_clock(scp, false);
	spin_lock_irqsave(&scp->state_lock, flags);
	if (scp->state != SCP_SYNCING) {
		spin_unlock_irqrestore(&scp->state_lock, flags);
		return;
	}
	scp->state = SCP_ONLINE;
#ifdef CONFIG_BL8000_MD_SCP
	scp->md_epoch = scp->md_epoch + 1 ?: 1;
#endif
	if (scp->logger_requested)
		queue_delayed_work(scp->wq, &scp->log_work, 0);
	spin_unlock_irqrestore(&scp->state_lock, flags);

	atomic_notifier_call_chain(&scp_notifiers, MT6877_SCP_READY, NULL);
	scp_resource_req(scp, 0);
	queue_delayed_work(scp->wq, &scp->settle_work, SCP_SETTLE_DELAY);
}

static void scp_wq_destroy(void *data)
{
	destroy_workqueue(data);
}

static void scp_wakeup_disable(void *data)
{
	device_init_wakeup(data, false);
}

static void __iomem *scp_map(struct platform_device *pdev, const char *name,
			    size_t size)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res || resource_size(res) < size)
		return ERR_PTR(-EINVAL);

	return devm_ioremap_resource(&pdev->dev, res);
}

/* INFRACFG and TOPCKGEN are shared with their CCF providers. */
static void __iomem *scp_map_syscon(struct mt6877_scp *scp, const char *compat)
{
	struct device_node *np;
	struct resource res;
	int ret;

	np = of_find_compatible_node(NULL, NULL, compat);
	if (!np)
		return NULL;
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret || resource_size(&res) < SZ_4K)
		return NULL;

	return devm_ioremap(scp->dev, res.start, SZ_4K);
}

static int scp_map_resources(struct platform_device *pdev, struct mt6877_scp *scp)
{
	struct device_node *np = pdev->dev.of_node;
	const char *str;
	u32 value;

	if (of_property_read_string(np, "core_0", &str) || strcmp(str, "enable") ||
	    of_property_read_u32(np, "core_nums", &value) || value != 1 ||
	    of_property_read_u32(np, "twohart", &value) || value != 1 ||
	    of_property_read_string(np, "secure_dump", &str) ||
	    strcmp(str, "disable") ||
	    of_property_read_u32(np, "scp_sramSize", &value) || value != SZ_1M)
		return -EINVAL;
	scp->tcm_size = value;

	scp->sram = scp_map(pdev, "scp_sram_base", value);
	if (IS_ERR(scp->sram))
		return PTR_ERR(scp->sram);
	scp->cfg = scp_map(pdev, "scp_cfgreg", SZ_4K);
	if (IS_ERR(scp->cfg))
		return PTR_ERR(scp->cfg);
	scp->clkreg = scp_map(pdev, "scp_clkreg", SZ_4K);
	if (IS_ERR(scp->clkreg))
		return PTR_ERR(scp->clkreg);
	scp->core[0] = scp_map(pdev, "scp_cfgreg_core0", SZ_4K);
	if (IS_ERR(scp->core[0]))
		return PTR_ERR(scp->core[0]);
	scp->core[1] = scp_map(pdev, "scp_cfgreg_core1", SZ_4K);
	if (IS_ERR(scp->core[1]))
		return PTR_ERR(scp->core[1]);

	scp->infra = scp_map_syscon(scp, "mediatek,scpinfra");
	scp->top = scp_map_syscon(scp, "mediatek,mt6877-topckgen");
	return scp->infra && scp->top ? 0 : -ENODEV;
}

static int mt6877_scp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_scp *scp;
	int ret, irq;

	if (READ_ONCE(controller))
		return -EBUSY;

	scp = devm_kzalloc(dev, sizeof(*scp), GFP_KERNEL);
	if (!scp)
		return -ENOMEM;
	scp->dev = dev;
	spin_lock_init(&scp->state_lock);

	ret = scp_map_resources(pdev, scp);
	if (ret)
		return ret;
	ret = scp_memory_init(scp);
	if (ret) {
		dev_err(dev, "invalid SCP shared memory or LK handoff (%d)\n", ret);
		return ret;
	}

	scp->wq = alloc_ordered_workqueue("mt6877-scp", WQ_MEM_RECLAIM);
	if (!scp->wq)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, scp_wq_destroy, scp->wq);
	if (ret)
		return ret;

	INIT_DELAYED_WORK(&scp->timeout_work, scp_ready_timeout_work);
	INIT_DELAYED_WORK(&scp->settle_work, scp_settle_work);
	INIT_WORK(&scp->ready_work, scp_ready_work);
	INIT_WORK(&scp->reset_work, scp_reset_work);

	ret = device_init_wakeup(dev, true);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, scp_wakeup_disable, dev);
	if (ret)
		return ret;
	irq = platform_get_irq_byname(pdev, "ipc0");
	ret = scp_request_irq(scp, irq, NULL, scp_watchdog, "SCP IPC0", scp);
	if (ret)
		return ret;
	irq = platform_get_irq_byname(pdev, "ipc1");
	ret = scp_request_irq(scp, irq, NULL, scp_watchdog, "SCP IPC1", scp);
	if (ret)
		return ret;
	ret = scp_ipi_init(pdev, scp);
	if (ret)
		return ret;

	ret = scp_clocks_init(scp);
	if (ret)
		return ret;
	ret = mt6877_emi_protect_scp(scp->shared.start, scp->shared.size);
	/* +1be5378 drops the temporary reference before reset_scp. */
	scp_boot_clock(scp, false);
	if (ret)
		goto release;
	ret = scp_boot_clock(scp, true);
	if (ret)
		goto release;
	platform_set_drvdata(pdev, scp);
	smp_store_release(&controller, scp);
	atomic_notifier_call_chain(&scp_notifiers, MT6877_SCP_STOP, NULL);
	scp_start(scp);
	return 0;

release:
	scp_resource_req(scp, 0);
	return ret;
}

static const struct of_device_id mt6877_scp_match[] = {
	{ .compatible = "mediatek,scp" },
	{ }
};

static struct platform_driver mt6877_scp_driver = {
	.probe = mt6877_scp_probe,
	.driver = {
		.name = "scp",
		.of_match_table = mt6877_scp_match,
		.suppress_bind_attrs = true,
	},
};

static int __init mt6877_scp_init(void)
{
	return platform_driver_register(&mt6877_scp_driver);
}
device_initcall_sync(mt6877_scp_init);
