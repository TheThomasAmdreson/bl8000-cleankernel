// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 SSPM transport. Pin layout from the BL8000 Image at 0x1debc88
 * (TX) and 0x1dec260 (RX). Each pin occupies one bit and one word offset.
 */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/mt6877-emi.h>
#include <linux/soc/mediatek/mt6877-sspm.h>
#include "../mt6877-timesync.h"

#define SSPM_NBOX		5
#define SSPM_NCHAN		18
#define SSPM_MAX_EVENT_WORDS	6
#define SSPM_POLL_US		10
#define SSPM_SBUF_START		0x20000
#define SSPM_SBUF_END		0x28000
#define SSPM_PLT_MAGIC		0x504c5401
#define SSPM_LOG_MAGIC		0x504c5402

struct sspm_pin {
	u8 box;
	u8 word;
	u8 words;
};

struct sspm_channel {
	struct sspm_pin tx;
	struct sspm_pin rx;
	bool reply;
};

#define SSPM_RPC(txbox, txword, n, rxbox, rxword) \
	{ { txbox, txword, n }, { rxbox, rxword, 1 }, true }

static const struct sspm_channel sspm_channels[SSPM_NCHAN] = {
	[0]  = SSPM_RPC(0, 0, 7, 2, 19),
	[1]  = SSPM_RPC(0, 7, 6, 2, 20),
	[2]  = SSPM_RPC(0, 13, 5, 2, 21),
	[3]  = SSPM_RPC(0, 18, 4, 2, 22),
	[4]  = SSPM_RPC(0, 22, 4, 2, 23),
	[5]  = SSPM_RPC(0, 26, 4, 2, 24),
	[6]  = SSPM_RPC(0, 30, 2, 2, 25),
	[7]  = SSPM_RPC(1, 0, 3, 2, 26),
	[8]  = SSPM_RPC(1, 3, 3, 2, 27),
	[9]  = SSPM_RPC(1, 6, 2, 2, 28),
	[10] = SSPM_RPC(1, 8, 2, 2, 29),
	[11] = SSPM_RPC(1, 10, 8, 2, 30),
	[12] = { .rx = { 2, 0, 6 } },
	[13] = { .tx = { 1, 18, 1 }, .rx = { 2, 6, 4 } },
	[14] = { .tx = { 1, 19, 1 }, .rx = { 2, 10, 4 } },
	[15] = { .tx = { 1, 20, 1 }, .rx = { 2, 14, 3 } },
	[16] = { .tx = { 1, 21, 1 }, .rx = { 2, 17, 2 } },
	[17] = SSPM_RPC(4, 0, 9, 4, 9),
};

/* sspm_reserve_mblock, 0x1decbb0, 9 entries of 0x20 bytes. */
static const size_t sspm_block_sizes[] = {
	0x100100, 0x300, 0xc00, 0x1800, 0x1000, 0x1800,
	0x400000, 0x9000, 0x1000
};

struct mt6877_sspm;

struct sspm_mbox {
	struct mt6877_sspm *parent;
	unsigned int index;
	void __iomem *base;
	void __iomem *set;
	void __iomem *clr;
};

enum sspm_tx_state {
	SSPM_IDLE,
	SSPM_WAIT_REPLY,
	SSPM_HAVE_REPLY,
	SSPM_DRAIN_REPLY,
};

struct sspm_chan_state {
	enum sspm_tx_state state;
	u32 reply;
	struct mutex rx_lock;
	mt6877_sspm_rx_fn callback;
	void *priv;
};

struct mt6877_sspm {
	struct mtk_fw_time time;
	bool service;
	struct device *dev;
	struct sspm_mbox box[SSPM_NBOX];
	struct sspm_chan_state ch[SSPM_NCHAN];
	spinlock_t lock;
	void __iomem *sram;
	void __iomem *cfg;
	void __iomem *share;
};

/* The platform has one non-removable SSPM instance. */
static struct mt6877_sspm *sspm;
static phys_addr_t sspm_base;
static phys_addr_t sspm_size;
static DEFINE_MUTEX(sspm_service_lock);
static bool sspm_service_due;

static int sspm_start_service(struct mt6877_sspm *s);

static int __init sspm_reserve(struct reserved_mem *rmem)
{
	phys_addr_t required = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sspm_block_sizes); i++)
		required += sspm_block_sizes[i];

	if (!rmem->base || rmem->size < required)
		return -EINVAL;
	sspm_base = rmem->base;
	sspm_size = rmem->size;
	return 0;
}
RESERVEDMEM_OF_DECLARE(mt6877_sspm, "mediatek,reserve-memory-sspm_share",
		       sspm_reserve);

bool mt6877_sspm_ready(void)
{
	return smp_load_acquire(&sspm) != NULL;
}
EXPORT_SYMBOL_GPL(mt6877_sspm_ready);

int mt6877_sspm_mem(unsigned int id, phys_addr_t *pa, void __iomem **va,
		     size_t *size)
{
	struct mt6877_sspm *s = smp_load_acquire(&sspm);
	size_t offset = 0;
	unsigned int i;

	if (id >= ARRAY_SIZE(sspm_block_sizes))
		return -EINVAL;
	if (!s)
		return -EPROBE_DEFER;
	if (!s->share)
		return -ENODEV;

	for (i = 0; i < id; i++)
		offset += sspm_block_sizes[i];
	if (pa)
		*pa = sspm_base + offset;
	if (va)
		*va = s->share + offset;
	if (size)
		*size = sspm_block_sizes[id];
	return 0;
}
EXPORT_SYMBOL_GPL(mt6877_sspm_mem);

void __iomem *mt6877_sspm_sbuf(unsigned int offset, size_t size)
{
	struct mt6877_sspm *s = smp_load_acquire(&sspm);

	if (!s || offset < SSPM_SBUF_START || offset >= SSPM_SBUF_END ||
	    !size || size > SSPM_SBUF_END - offset)
		return NULL;
	return s->sram + offset;
}
EXPORT_SYMBOL_GPL(mt6877_sspm_sbuf);

/* Called under the same lock from the polling path and the IRQ thread. */
static bool sspm_receive(struct mt6877_sspm *s, unsigned int id, u32 *words,
			 bool polling)
{
	const struct sspm_channel *channel = &sspm_channels[id];
	const struct sspm_pin *pin = &channel->rx;
	struct sspm_chan_state *ch = &s->ch[id];
	struct sspm_mbox *box = &s->box[pin->box];
	unsigned int i;

	if (!(readl(box->clr) & BIT(pin->word)))
		return false;

	/* mtk_mbox_polling clears first, mtk_mbox_isr copies first. */
	if (polling)
		writel(BIT(pin->word), box->clr);
	for (i = 0; i < pin->words; i++)
		words[i] = readl(box->base + 4 * (pin->word + i));
	if (!polling)
		writel(BIT(pin->word), box->clr);

	if (channel->reply) {
		if (ch->state == SSPM_WAIT_REPLY) {
			ch->reply = words[0];
			ch->state = SSPM_HAVE_REPLY;
		} else if (ch->state == SSPM_DRAIN_REPLY) {
			ch->state = SSPM_IDLE;
		}
	}
	return true;
}

static irqreturn_t sspm_irq_thread(int irq, void *data)
{
	struct sspm_mbox *box = data;
	struct mt6877_sspm *s = box->parent;
	struct sspm_chan_state *ch;
	unsigned long flags;
	u32 words[SSPM_MAX_EVENT_WORDS];
	unsigned int id;
	bool got;
	int ret;

	for (id = 0; id < SSPM_NCHAN; id++) {
		const struct sspm_channel *channel = &sspm_channels[id];

		if (channel->rx.box != box->index)
			continue;

		spin_lock_irqsave(&s->lock, flags);
		got = sspm_receive(s, id, words, false);
		spin_unlock_irqrestore(&s->lock, flags);
		if (!got || channel->reply)
			continue;

		ch = &s->ch[id];
		mutex_lock(&ch->rx_lock);
		if (ch->callback) {
			ret = ch->callback(words, channel->rx.words, ch->priv);
			if (ret)
				dev_warn_ratelimited(s->dev,
						     "SSPM RX %u: %d\n", id, ret);
		}
		mutex_unlock(&ch->rx_lock);
	}
	/* A synchronous caller may have already consumed the reply. */
	return IRQ_HANDLED;
}

int mt6877_sspm_register_rx(unsigned int id, mt6877_sspm_rx_fn fn, void *priv)
{
	struct mt6877_sspm *s = smp_load_acquire(&sspm);
	struct sspm_chan_state *ch;
	int ret = 0;

	if (!s)
		return -EPROBE_DEFER;
	if (id >= SSPM_NCHAN || sspm_channels[id].reply || !fn)
		return -EINVAL;

	ch = &s->ch[id];
	mutex_lock(&ch->rx_lock);
	if (ch->callback) {
		ret = -EBUSY;
	} else {
		ch->callback = fn;
		ch->priv = priv;
	}
	mutex_unlock(&ch->rx_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6877_sspm_register_rx);

void mt6877_sspm_unregister_rx(unsigned int id, void *priv)
{
	struct mt6877_sspm *s = smp_load_acquire(&sspm);
	struct sspm_chan_state *ch;

	if (!s || id >= SSPM_NCHAN || sspm_channels[id].reply)
		return;
	ch = &s->ch[id];
	mutex_lock(&ch->rx_lock);
	if (ch->priv == priv) {
		ch->callback = NULL;
		ch->priv = NULL;
	}
	mutex_unlock(&ch->rx_lock);
}
EXPORT_SYMBOL_GPL(mt6877_sspm_unregister_rx);

/*
 * The PMIC uses polling even when called with local IRQs disabled.
 * Serialize MMIO, never wait on the firmware while holding the mailbox lock.
 */
static int sspm_transfer(unsigned int id, const u32 *data, size_t nwords,
			 u32 *ack, unsigned int timeout_ms)
{
	struct mt6877_sspm *s = smp_load_acquire(&sspm);
	struct sspm_chan_state *ch;
	const struct sspm_channel *channel;
	const struct sspm_pin *pin;
	struct sspm_mbox *box;
	unsigned long flags;
	u64 left = (u64)timeout_ms * 1000;
	unsigned int i;
	u32 reply;
	bool sent = false;
	int ret = -ETIMEDOUT;

	if (!s)
		return -EPROBE_DEFER;
	if (id >= SSPM_NCHAN || !data || !nwords || !timeout_ms)
		return -EINVAL;
	channel = &sspm_channels[id];
	pin = &channel->tx;
	if (nwords > pin->words || (ack && !channel->reply))
		return -EINVAL;
	ch = &s->ch[id];
	box = &s->box[pin->box];

	for (;;) {
		spin_lock_irqsave(&s->lock, flags);
		if (channel->reply)
			sspm_receive(s, id, &reply, true);

		if (!sent && ch->state == SSPM_IDLE &&
		    !(readl(box->set) & BIT(pin->word))) {
			for (i = 0; i < nwords; i++)
				writel_relaxed(data[i], box->base +
					       4 * (pin->word + i));
			mb();
			if (channel->reply)
				ch->state = ack ? SSPM_WAIT_REPLY :
						  SSPM_DRAIN_REPLY;
			writel(BIT(pin->word), box->set);
			sent = true;
			if (!ack) {
				ret = 0;
				break;
			}
			sspm_receive(s, id, &reply, true);
		}
		if (sent && ch->state == SSPM_HAVE_REPLY) {
			*ack = ch->reply;
			ch->state = SSPM_IDLE;
			ret = 0;
			break;
		}
		if (left < SSPM_POLL_US) {
			/* The protocol has no sequence number. A late reply must
			 * not be paired with the next command.
			 */
			if (sent)
				ch->state = SSPM_DRAIN_REPLY;
			break;
		}
		spin_unlock_irqrestore(&s->lock, flags);
		udelay(SSPM_POLL_US);
		left -= SSPM_POLL_US;
	}
	spin_unlock_irqrestore(&s->lock, flags);
	return ret;
}

int mt6877_sspm_send_compl(unsigned int channel, const u32 *data,
			  size_t nwords, u32 *ack, unsigned int timeout_ms)
{
	if (!ack)
		return -EINVAL;
	return sspm_transfer(channel, data, nwords, ack, timeout_ms);
}
EXPORT_SYMBOL_GPL(mt6877_sspm_send_compl);

int mt6877_sspm_send(unsigned int channel, const u32 *data, size_t nwords,
		    unsigned int timeout_ms)
{
	return sspm_transfer(channel, data, nwords, NULL, timeout_ms);
}
EXPORT_SYMBOL_GPL(mt6877_sspm_send);

static void __iomem *sspm_iomap(struct platform_device *pdev, const char *name,
				resource_size_t min_size)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res || resource_size(res) < min_size)
		return ERR_PTR(-EINVAL);

	return devm_ioremap_resource(&pdev->dev, res);
}

static int sspm_mbox_init(struct platform_device *pdev, struct mt6877_sspm *s,
			  unsigned int id)
{
	struct sspm_mbox *box = &s->box[id];
	char name[16];
	int irq;

	box->parent = s;
	box->index = id;
	snprintf(name, sizeof(name), "mbox%u_base", id);
	box->base = sspm_iomap(pdev, name, 32 * sizeof(u32));
	if (IS_ERR(box->base))
		return PTR_ERR(box->base);
	snprintf(name, sizeof(name), "mbox%u_set", id);
	box->set = sspm_iomap(pdev, name, sizeof(u32));
	if (IS_ERR(box->set))
		return PTR_ERR(box->set);
	snprintf(name, sizeof(name), "mbox%u_clr", id);
	box->clr = sspm_iomap(pdev, name, sizeof(u32));
	if (IS_ERR(box->clr))
		return PTR_ERR(box->clr);
	snprintf(name, sizeof(name), "mbox%u", id);
	irq = platform_get_irq_byname(pdev, name);
	if (irq < 0)
		return irq;

	return devm_request_threaded_irq(&pdev->dev, irq, NULL, sspm_irq_thread,
					 IRQF_ONESHOT, "mt6877-sspm", box);
}

static int mt6877_sspm_probe(struct platform_device *pdev)
{
	struct mt6877_sspm *s;
	bool start_service;
	unsigned int i;
	int ret;

	if (mt6877_sspm_ready())
		return -EBUSY;
	s = devm_kzalloc(&pdev->dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = &pdev->dev;
	spin_lock_init(&s->lock);
	for (i = 0; i < SSPM_NCHAN; i++)
		mutex_init(&s->ch[i].rx_lock);

	s->cfg = sspm_iomap(pdev, "cfgreg", sizeof(u32));
	if (IS_ERR(s->cfg))
		return PTR_ERR(s->cfg);
	ret = platform_get_irq_byname(pdev, "ipc");
	if (ret < 0)
		return ret;
	for (i = 0; i < SSPM_NBOX; i++) {
		ret = sspm_mbox_init(pdev, s, i);
		if (ret)
			return ret;
	}

	s->sram = sspm_iomap(pdev, "sspm_base", SSPM_SBUF_END);
	if (IS_ERR(s->sram))
		return PTR_ERR(s->sram);
	if (sspm_base && sspm_size)
		s->share = devm_ioremap_wc(s->dev, sspm_base, sspm_size);
	if (!s->share)
		dev_warn(s->dev, "SSPM shared-memory blocks unavailable\n");

	/*
	 * The transport and device_initcall can arrive in either order. The
	 * second arrival starts the service once, outside the rendezvous lock.
	 */
	mutex_lock(&sspm_service_lock);
	if (sspm) {
		mutex_unlock(&sspm_service_lock);
		return -EBUSY;
	}
	platform_set_drvdata(pdev, s);
	smp_store_release(&sspm, s);
	start_service = sspm_service_due;
	mutex_unlock(&sspm_service_lock);
	if (start_service) {
		/* Channel 2 remains usable even if the logger handshake fails. */
		ret = sspm_start_service(s);
		if (ret)
			dev_err(s->dev, "deferred SSPM service failed: %d\n", ret);
	}
	return 0;
}

static const struct of_device_id mt6877_sspm_match[] = {
	{ .compatible = "mediatek,sspm" },
	{ }
};

static int __maybe_unused mt6877_sspm_suspend(struct device *dev)
{
	struct mt6877_sspm *s = dev_get_drvdata(dev);

	mtk_fw_time_suspend(&s->time);
	return 0;
}

static int __maybe_unused mt6877_sspm_resume(struct device *dev)
{
	struct mt6877_sspm *s = dev_get_drvdata(dev);

	mtk_fw_time_resume(&s->time);
	return 0;
}

bool mt6877_sspm_service_ready(void)
{
	struct mt6877_sspm *s = smp_load_acquire(&sspm);

	return s && smp_load_acquire(&s->service);
}

static SIMPLE_DEV_PM_OPS(sspm_pm, mt6877_sspm_suspend, mt6877_sspm_resume);

static struct platform_driver mt6877_sspm_driver = {
	.driver = {
		.name = "mt6877-sspm",
		.of_match_table = mt6877_sspm_match,
		.pm = &sspm_pm,
		.suppress_bind_attrs = true,
	},
	.probe = mt6877_sspm_probe,
};

static int __init mt6877_sspm_init(void)
{
	return platform_driver_register(&mt6877_sspm_driver);
}
arch_initcall(mt6877_sspm_init);

/* sspm_plt_init and sspm_logger_init. No userspace debug interface. */
static int sspm_start_service(struct mt6877_sspm *s)
{
	void __iomem *va;
	phys_addr_t pa;
	size_t size;
	u32 msg[3], ack;
	int ret;

	ret = mt6877_sspm_mem(0, &pa, &va, &size);
	if (ret)
		return ret;
	if (upper_32_bits(pa))
		return -ERANGE;

	writel(SSPM_PLT_MAGIC, va);
	writel(0x10, va + 4);
	writel(size, va + 8);
	writel(0x10, va + 0xc);
	writel(SSPM_LOG_MAGIC, va + 0x10);
	writel(0x18, va + 0x14);
	writel(0, va + 0x18);
	writel(0x18, va + 0x1c);
	writel(0x20, va + 0x20);
	writel(0x100000, va + 0x24);
	writel(0, va + 0x28);
	writel(0, va + 0x2c);
	writel(SSPM_PLT_MAGIC, va + size - 4);

	msg[0] = SSPM_PLT_MAGIC;
	msg[1] = lower_32_bits(pa);
	msg[2] = size;
	ret = mt6877_sspm_send_compl(7, msg, ARRAY_SIZE(msg), &ack, 2000);
	if (ret)
		return ret;
	if (!ack)
		return -EIO;
	ret = mtk_fw_time_init(&s->time, s->box[3].base + 20 * sizeof(u32),
			       NULL, 0, true);
	if (ret)
		return ret;
	smp_store_release(&s->service, true);
	mt6877_emi_sspm_ready();
	return 0;
}

static int __init mt6877_sspm_platform_init(void)
{
	struct mt6877_sspm *s;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	mutex_lock(&sspm_service_lock);
	sspm_service_due = true;
	s = sspm;
	mutex_unlock(&sspm_service_lock);
	if (!s) {
		pr_warn("SSPM service waiting for transport probe\n");
		return -EPROBE_DEFER;
	}
	ret = sspm_start_service(s);
	if (ret)
		dev_err(s->dev, "SSPM service failed: %d\n", ret);
	return ret;
}
device_initcall(mt6877_sspm_platform_init);

MODULE_DESCRIPTION("MediaTek MT6877 SSPM mailbox transport");
MODULE_LICENSE("GPL v2");
