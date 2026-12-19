// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 CPU power manager. Image +0x872868..+0x873788, +0x1be0d5c
 * and +0x1be0ff0..+0x1be13ec. This driver communicates with the firmware
 * already running on MCUPM. It never replaces firmware.
 */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/mt6877-emi.h>
#include <linux/soc/mediatek/mt6877-mcupm.h>

#include "mt6877-timesync.h"

#define MCUPM_NBOX		8
#define MCUPM_NWORDS		40
#define MCUPM_RX		20
#define MCUPM_MAX_REPLY		4
#define MCUPM_PLT_MAGIC		0x504c5401
#define MCUPM_LOG_MAGIC		0x504c5402
#define MCUPM_PLT		0
#define MCUPM_DVFS		1
#define MCUPM_QUEUE		16
#define MCUPM_TIMEOUT		2000

/* Image +0x1dbb8a8 (stride 88) and +0x1dbbb68 (stride 112).
 * Channel, IRQ bit and box number coincide. Every RX offset is 20 words.
 */
static const u8 mcupm_tx_len[MCUPM_NBOX] = { 4, 4, 9, 3, 3, 1, 4, 4 };
static const u8 mcupm_rx_len[MCUPM_NBOX] = { 1, 4, 1, 1, 1, 4, 1, 1 };
static const size_t block_size[] = { 0x100100, 0x400000, 0x1000, 0x1000 };
static phys_addr_t share_phys;
static size_t share_size;

struct mcupm_box {
	void __iomem *base;
	unsigned int index;
	struct mutex mutex;
	spinlock_t lock;
	struct completion ready;
	struct work_struct work;
	struct mutex rx_mutex;
	mt6877_mcupm_rx_fn callback;
	void *priv;
	u32 log[MCUPM_QUEUE][MCUPM_MAX_REPLY];
	unsigned int head;
	unsigned int tail;
	u32 reply[MCUPM_MAX_REPLY];
	enum { MCU_IDLE, MCU_WAIT_ACK, MCU_ACK, MCU_LATE } state;
	struct mt6877_mcupm *parent;
};

struct mt6877_mcupm {
	struct device *dev;
	struct mcupm_box box[MCUPM_NBOX];
	void __iomem *set;
	void __iomem *clr;
	void __iomem *send;
	void __iomem *recv;
	void __iomem *share;
	struct mtk_fw_time time;
	bool service;
};

static struct mt6877_mcupm *mcu;
static DEFINE_MUTEX(service_lock);
static bool service_due;

static int mcupm_start_service(struct mt6877_mcupm *p);

static int __init mcupm_reserve_mem_of_init(struct reserved_mem *rmem)
{
	size_t need = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(block_size); i++)
		need += block_size[i];
	if (!rmem->base || rmem->size < need ||
	    rmem->base + rmem->size > BIT_ULL(32))
		return -EINVAL;
	share_phys = rmem->base;
	share_size = rmem->size;
	return 0;
}
RESERVEDMEM_OF_DECLARE(mt6877_mcupm, "mediatek,reserve-memory-mcupm_share",
		       mcupm_reserve_mem_of_init);

int mt6877_mcupm_mem(unsigned int id, phys_addr_t *pa, void __iomem **va,
		     size_t *size)
{
	struct mt6877_mcupm *p = smp_load_acquire(&mcu);
	unsigned int i;
	size_t offset = 0;

	if (!p || !p->share)
		return -EPROBE_DEFER;
	if (id >= ARRAY_SIZE(block_size))
		return -EINVAL;
	for (i = 0; i < id; i++)
		offset += block_size[i];
	if (pa)
		*pa = share_phys + offset;
	if (va)
		*va = p->share + offset;
	if (size)
		*size = block_size[id];
	return 0;
}

/* +0x9ec9c0 reads firmware state from word 8 of mailbox 3. */
bool mtk_mcupm_is_ready(void)
{
	struct mt6877_mcupm *p = smp_load_acquire(&mcu);
	u32 state;

	if (!p)
		return false;
	state = readl(p->box[3].base + 8 * sizeof(u32));
	return (state | 1) == 3;
}

bool mt6877_mcupm_transport_ready(void)
{
	return !!smp_load_acquire(&mcu);
}

/* mtk_wait_mbox_init_done +0x9eca28 and mtk_notify_subsys_ap_ready
 * +0x9ecaf0. This handshake uses the SRAM words directly, not an IPI.
 */
int mt6877_mcupm_lpm_ready(void)
{
	struct mt6877_mcupm *p = smp_load_acquire(&mcu);
	struct mcupm_box *box;
	unsigned long flags;
	int ret = 0;

	if (!p)
		return -EPROBE_DEFER;
	box = &p->box[3];
	spin_lock_irqsave(&box->lock, flags);
	if (readl(box->base + 8 * 4) != 1 ||
	    (readl(p->send) & BIT(3)) || box->state != MCU_IDLE) {
		ret = -EAGAIN;
		goto out;
	}
	writel(2, box->base + 7 * 4);
	mb();
	writel(2, box->base + 6 * 4);
	mb();
	writel(15, box->base + 4 * 4);
	mb();
	writel(0x6360, box->base);
	mb();
out:
	spin_unlock_irqrestore(&box->lock, flags);
	return ret;
}

bool mt6877_mcupm_service_ready(void)
{
	struct mt6877_mcupm *p = smp_load_acquire(&mcu);

	return p && smp_load_acquire(&p->service);
}

int mt6877_mcupm_read(unsigned int id, unsigned int offset, u32 *words,
		      size_t nwords)
{
	struct mt6877_mcupm *p = smp_load_acquire(&mcu);
	unsigned int i;

	if (!p)
		return -EPROBE_DEFER;
	if (!words || id >= MCUPM_NBOX || !nwords ||
	    nwords > mcupm_tx_len[id] || offset > MCUPM_NWORDS - nwords)
		return -EINVAL;
	for (i = 0; i < nwords; i++)
		words[i] = readl(p->box[id].base + (offset + i) * sizeof(u32));
	return 0;
}

/* Ripi_cpu_dvfs_thread +0x879578..+0x8795d0. A pair of valid CSRAM
 * journal offsets is a firmware notification, even during an INIT RPC.
 */
static bool mcupm_dvfs_log(const u32 *words)
{
	return words[0] - 0x3d0U < 0xbb8U && words[1] - 0x3d0U < 0xbb8U;
}

static void mcupm_rx_work(struct work_struct *work)
{
	struct mcupm_box *box = container_of(work, struct mcupm_box, work);
	u32 words[MCUPM_MAX_REPLY];
	unsigned long flags;

	for (;;) {
		mutex_lock(&box->rx_mutex);
		spin_lock_irqsave(&box->lock, flags);
		if (!box->callback || box->tail == box->head) {
			spin_unlock_irqrestore(&box->lock, flags);
			mutex_unlock(&box->rx_mutex);
			break;
		}
		memcpy(words, box->log[box->tail], sizeof(words));
		box->tail = (box->tail + 1) % MCUPM_QUEUE;
		spin_unlock_irqrestore(&box->lock, flags);
		box->callback(words, mcupm_rx_len[box->index], box->priv);
		mutex_unlock(&box->rx_mutex);
	}
}

int mt6877_mcupm_register_rx(unsigned int id, mt6877_mcupm_rx_fn fn, void *priv)
{
	struct mt6877_mcupm *p = smp_load_acquire(&mcu);
	struct mcupm_box *box;

	if (!p)
		return -EPROBE_DEFER;
	if (id != MCUPM_DVFS || !fn)
		return -EINVAL;
	box = &p->box[id];
	mutex_lock(&box->rx_mutex);
	if (box->callback) {
		mutex_unlock(&box->rx_mutex);
		return -EBUSY;
	}
	box->callback = fn;
	box->priv = priv;
	mutex_unlock(&box->rx_mutex);
	schedule_work(&box->work);
	return 0;
}

void mt6877_mcupm_unregister_rx(unsigned int id, void *priv)
{
	struct mt6877_mcupm *p = smp_load_acquire(&mcu);
	struct mcupm_box *box;
	unsigned long flags;

	if (!p || id != MCUPM_DVFS)
		return;
	box = &p->box[id];
	mutex_lock(&box->rx_mutex);
	if (box->priv == priv) {
		box->callback = NULL;
		box->priv = NULL;
		spin_lock_irqsave(&box->lock, flags);
		box->tail = box->head;
		spin_unlock_irqrestore(&box->lock, flags);
	}
	mutex_unlock(&box->rx_mutex);
}

static void mcupm_rx_cancel(void *data)
{
	struct mcupm_box *box = data;

	cancel_work_sync(&box->work);
}

/* Both the poll loop and the IRQ take the same per-box lock. No write to
 * the shared clear register ever acknowledges a neighbouring channel.
 */
static bool mcupm_receive(struct mcupm_box *box, bool poll)
{
	struct mt6877_mcupm *p = box->parent;
	unsigned int id = box->index;
	unsigned int i;
	u32 word[MCUPM_MAX_REPLY];

	if (!(readl(p->recv) & BIT(id)))
		return false;
	if (poll)
		writel(BIT(id), p->clr);
	for (i = 0; i < mcupm_rx_len[id]; i++)
		word[i] = readl(box->base + (MCUPM_RX + i) * sizeof(u32));
	if (!poll)
		writel(BIT(id), p->clr);

	if (id == MCUPM_DVFS && mcupm_dvfs_log(word)) {
		unsigned int next = (box->head + 1) % MCUPM_QUEUE;

		if (next == box->tail) {
			box->tail = (box->tail + 1) % MCUPM_QUEUE;
			dev_warn_ratelimited(p->dev, "CPU journal queue full\n");
		}
		memcpy(box->log[box->head], word, sizeof(word));
		box->head = next;
		schedule_work(&box->work);
	} else if (box->state == MCU_WAIT_ACK) {
		memcpy(box->reply, word, mcupm_rx_len[id] * sizeof(u32));
		box->state = MCU_ACK;
		complete(&box->ready);
	} else if (box->state == MCU_LATE) {
		box->state = MCU_IDLE;
	} else {
		dev_dbg(p->dev, "unsolicited MCUPM event on channel %u\n", id);
	}
	return true;
}

static irqreturn_t mcupm_irq(int irq, void *priv)
{
	struct mcupm_box *box = priv;
	unsigned long flags;

	spin_lock_irqsave(&box->lock, flags);
	mcupm_receive(box, false);
	spin_unlock_irqrestore(&box->lock, flags);
	return IRQ_HANDLED;
}

static int mcupm_transaction(unsigned int id, const u32 *data, size_t nwords,
			     u32 *reply, size_t nrx, unsigned int timeout_ms,
			     bool poll)
{
	struct mt6877_mcupm *p = smp_load_acquire(&mcu);
	struct mcupm_box *box;
	unsigned long flags, end;
	unsigned int i;
	int ret = 0;

	if (!p)
		return -EPROBE_DEFER;
	if (id >= MCUPM_NBOX || !data || !reply || !nwords || !nrx ||
	    nwords > mcupm_tx_len[id] || nrx > mcupm_rx_len[id] ||
	    !timeout_ms || id == 5)
		return -EINVAL;
	box = &p->box[id];
	mutex_lock(&box->mutex);
	end = jiffies + msecs_to_jiffies(timeout_ms);
	for (;;) {
		spin_lock_irqsave(&box->lock, flags);
		mcupm_receive(box, true);
		if (box->state == MCU_IDLE && !(readl(p->send) & BIT(id)))
			break;
		spin_unlock_irqrestore(&box->lock, flags);
		if (time_after_eq(jiffies, end)) {
			ret = -EBUSY;
			goto out;
		}
		usleep_range(10, 30);
	}
	reinit_completion(&box->ready);
	for (i = 0; i < nwords; i++)
		writel(data[i], box->base + i * sizeof(u32));
	box->state = MCU_WAIT_ACK;
	wmb();
	writel(BIT(id), p->set);
	spin_unlock_irqrestore(&box->lock, flags);

	if (!poll) {
		unsigned long now = jiffies;

		if (time_before(now, end))
			wait_for_completion_timeout(&box->ready, end - now);
	}
	for (;;) {
		spin_lock_irqsave(&box->lock, flags);
		if (box->state == MCU_WAIT_ACK)
			mcupm_receive(box, true);
		if (box->state == MCU_ACK) {
			memcpy(reply, box->reply, nrx * sizeof(u32));
			box->state = MCU_IDLE;
			break;
		}
		if (time_after_eq(jiffies, end)) {
			/* No wire sequence ID. A late reply cannot be reused. */
			box->state = MCU_LATE;
			ret = -ETIMEDOUT;
			break;
		}
		spin_unlock_irqrestore(&box->lock, flags);
		usleep_range(10, 30);
	}
	spin_unlock_irqrestore(&box->lock, flags);
out:
	mutex_unlock(&box->mutex);
	return ret;
}

int mt6877_mcupm_send_compl(u32 channel, const u32 *data, size_t nwords,
			    u32 *ack, unsigned int timeout_ms)
{
	return mcupm_transaction(channel, data, nwords, ack, 1, timeout_ms,
				  channel == MCUPM_DVFS);
}

static void __iomem *mcupm_map(struct platform_device *pdev, const char *name,
			       size_t bytes)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res || resource_size(res) < bytes)
		return ERR_PTR(-EINVAL);
	return devm_ioremap_resource(&pdev->dev, res);
}

static int mcupm_device_probe(struct platform_device *pdev)
{
	struct mt6877_mcupm *p;
	unsigned int i;
	char name[16];
	int irq, ret;
	bool start;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	if (smp_load_acquire(&mcu))
		return -EBUSY;
	p = devm_kzalloc(&pdev->dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = &pdev->dev;

	/* mtk_mbox_probe for box 0, mtk_smem_init for the other seven. */
	p->set = mcupm_map(pdev, "mbox0_set", 4);
	if (IS_ERR(p->set))
		return PTR_ERR(p->set);
	p->clr = mcupm_map(pdev, "mbox0_clr", 4);
	if (IS_ERR(p->clr))
		return PTR_ERR(p->clr);
	p->send = mcupm_map(pdev, "mbox0_send", 4);
	if (IS_ERR(p->send))
		return PTR_ERR(p->send);
	p->recv = mcupm_map(pdev, "mbox0_recv", 4);
	if (IS_ERR(p->recv))
		return PTR_ERR(p->recv);
	for (i = 0; i < MCUPM_NBOX; i++) {
		struct mcupm_box *box = &p->box[i];

		box->index = i;
		box->parent = p;
		mutex_init(&box->mutex);
		spin_lock_init(&box->lock);
		init_completion(&box->ready);
		mutex_init(&box->rx_mutex);
		INIT_WORK(&box->work, mcupm_rx_work);
		ret = devm_add_action_or_reset(p->dev, mcupm_rx_cancel, box);
		if (ret)
			return ret;
		snprintf(name, sizeof(name), "mbox%u_base", i);
		box->base = mcupm_map(pdev, name, MCUPM_NWORDS * sizeof(u32));
		if (IS_ERR(box->base))
			return PTR_ERR(box->base);
		snprintf(name, sizeof(name), "mbox%u", i);
		irq = platform_get_irq_byname(pdev, name);
		if (irq < 0)
			return irq;
		ret = devm_request_irq(p->dev, irq, mcupm_irq, 0, "mcupm", box);
		if (ret)
			return ret;
	}

	if (share_phys && share_size)
		p->share = devm_ioremap_wc(p->dev, share_phys, share_size);
	if (!p->share)
		dev_warn(p->dev, "MCUPM shared memory is unavailable\n");
	mutex_lock(&service_lock);
	if (mcu) {
		mutex_unlock(&service_lock);
		return -EBUSY;
	}
	platform_set_drvdata(pdev, p);
	smp_store_release(&mcu, p);
	start = service_due;
	mutex_unlock(&service_lock);

	/* A deferred probe may run after the device initcall. The service
	 * may fail independently of the already published CPU transport.
	 */
	if (start) {
		ret = mcupm_start_service(p);
		if (ret)
			dev_err(p->dev, "delayed MCUPM service failed: %d\n", ret);
	}
	return 0;
}

static int __maybe_unused mcupm_suspend(struct device *dev)
{
	struct mt6877_mcupm *p = dev_get_drvdata(dev);

	mtk_fw_time_suspend(&p->time);
	return 0;
}

static int __maybe_unused mcupm_resume(struct device *dev)
{
	struct mt6877_mcupm *p = dev_get_drvdata(dev);

	mtk_fw_time_resume(&p->time);
	return 0;
}

static SIMPLE_DEV_PM_OPS(mcupm_pm, mcupm_suspend, mcupm_resume);

static const struct of_device_id mcupm_of_match[] = {
	{ .compatible = "mediatek,mcupm" },
	{ }
};

static struct platform_driver mtk_mcupm_driver = {
	.probe = mcupm_device_probe,
	.driver = {
		.name = "mt6877-mcupm",
		.of_match_table = mcupm_of_match,
		.pm = &mcupm_pm,
		.suppress_bind_attrs = true,
	},
};

static int __init mcupm_init(void)
{
	return platform_driver_register(&mtk_mcupm_driver);
}
arch_initcall(mcupm_init);

static int mcupm_start_service(struct mt6877_mcupm *p)
{
	void __iomem *va;
	phys_addr_t pa;
	size_t size;
	u32 msg[3], ack = 0;
	int ret;

	ret = mt6877_mcupm_mem(0, &pa, &va, &size);
	if (ret)
		return ret;

	/* +0x1be10c4, +0x1be0ec8. All offsets are relative to block 0. */
	writel(MCUPM_PLT_MAGIC, va);
	writel(0x10, va + 4);
	writel(size, va + 8);
	writel(0x10, va + 12);
	writel(MCUPM_PLT_MAGIC, va + size - 4);
	writel(MCUPM_LOG_MAGIC, va + 0x10);
	writel(0x18, va + 0x14);
	writel(0, va + 0x18);
	writel(0x18, va + 0x1c);
	writel(0x20, va + 0x20);
	writel(0x100000, va + 0x24);
	writel(0, va + 0x28);
	writel(0, va + 0x2c);
	wmb();

	msg[0] = MCUPM_PLT_MAGIC;
	msg[1] = lower_32_bits(pa);
	msg[2] = size;
	ret = mcupm_transaction(MCUPM_PLT, msg, 3, &ack, 1,
				 MCUPM_TIMEOUT, true);
	if (ret || !ack) {
		dev_err(p->dev, "MCUPM platform service: ret=%d ack=%#x\n",
			ret, ack);
		return ret ?: -EIO;
	}
	smp_store_release(&p->service, true);
	mt6877_emi_mcupm_ready();
	return mtk_fw_time_init(&p->time, p->box[4].base + 12 * sizeof(u32),
				p->send, BIT(4), false);
}

static int __init mcupm_module_init(void)
{
	struct mt6877_mcupm *p;

	mutex_lock(&service_lock);
	service_due = true;
	p = mcu;
	mutex_unlock(&service_lock);
	return p ? mcupm_start_service(p) : 0;
}
device_initcall(mcupm_module_init);
