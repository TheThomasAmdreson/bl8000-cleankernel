// SPDX-License-Identifier: GPL-2.0-only
/* SCP RV55 mailboxes. The BL8000 tables give sizes in 32-bit words. */
#include <linux/delay.h>
#include <linux/of.h>
#ifdef CONFIG_BL8000_MD_SCP
#include <linux/soc/mediatek/mt6877-md.h>
#endif
#include <asm/unaligned.h>

#include "scp.h"

#define INFRA_IRQ_SET	0xb14
#define INFRA_IRQ_CLR	0xb18
#define SCP_AWAKE_KEY	0xa0
#define SCP_LOG_INIT	0x4c4f4701

static bool scp_can_send(struct mt6877_scp *scp)
{
	enum scp_state state = READ_ONCE(scp->state);

	return state == SCP_SYNCING || state == SCP_ONLINE;
}

/* Serialized by tx_lock. +8af97c/+8afbd4 clear the same request after polling. */
static int scp_awake_request_locked(struct mt6877_scp *scp, bool lock,
				    bool critical)
{
	u32 bit = lock ? BIT(0) : BIT(1);
	u32 req = SCP_AWAKE_KEY | bit;
	unsigned int i;
	u32 status;
	int ret = -ETIMEDOUT;

	lockdep_assert_held(&scp->tx_lock);
	if (lock && !scp_can_send(scp))
		return -ESHUTDOWN;
	writel(req, scp->infra + INFRA_IRQ_SET);
	for (i = 0; i < (critical ? 99999U : 1000U); i++) {
		if (!scp_can_send(scp)) {
			ret = -ESHUTDOWN;
			break;
		}
		status = readl(scp->infra + INFRA_IRQ_SET);
		if ((status & SCP_AWAKE_KEY) != SCP_AWAKE_KEY) {
			ret = -EIO;
			break;
		}
		if (!(status & bit)) {
			ret = 0;
			break;
		}
		udelay(10);
	}
	writel(req, scp->infra + INFRA_IRQ_CLR);
	if (critical && ret && ret != -ESHUTDOWN) {
		writel(BIT(16), scp->cfg + SCP_CFG_IRQ_SET);
		scp_request_reset(scp, SCP_RESET_AWAKE);
	}
	return ret;
}

int scp_awake_locked(struct mt6877_scp *scp, bool lock)
{
	return scp_awake_request_locked(scp, lock, true);
}

static int scp_mailbox_write_locked(struct mt6877_scp *scp,
				     const struct scp_pin *pin,
				     const u32 *data, unsigned int words,
				     unsigned int timeout_ms)
{
	struct scp_mailbox *box = &scp->mbox[pin->box];
	unsigned long flags;
	unsigned int i, budget = timeout_ms * 1000;
	int ret = 0;

	lockdep_assert_held(&scp->tx_lock);
	while (readl(box->set) & BIT(pin->bit)) {
		if (!scp_can_send(scp))
			return -ESHUTDOWN;
		if (budget < 10)
			return -EBUSY;
		udelay(10);
		budget -= 10;
	}

	spin_lock_irqsave(&scp->state_lock, flags);
#ifdef CONFIG_BL8000_MD_SCP
	if (pin == &scp->tx[SCP_MD_OUT] &&
	    (scp->state != SCP_ONLINE || bl8000_md_start_permit(0))) {
		spin_unlock_irqrestore(&scp->state_lock, flags);
		return -ESHUTDOWN;
	}
	if (pin == &scp->tx[SCP_MD_OUT] && data[0] == (2U << 16) &&
	    (readl(box->clear) & BIT(scp->rx[SCP_MD_IN].bit))) {
		/* Dispatch a pending state with its previous submission. */
		spin_unlock_irqrestore(&scp->state_lock, flags);
		return -EBUSY;
	}
#endif
	if (!scp_can_send(scp)) {
		spin_unlock_irqrestore(&scp->state_lock, flags);
		return -ESHUTDOWN;
	}
	if (timeout_ms) {
		reinit_completion(&scp->ack);
		scp->ack_id = pin->id;
	}
	for (i = 0; i < words; i++)
		writel_relaxed(data[i], box->base + pin->bit * 8 + i * 4);
	mb();
	writel(BIT(pin->bit), box->set);
#ifdef CONFIG_BL8000_MD_SCP
	if (pin == &scp->tx[SCP_MD_OUT] && data[0] == (2U << 16))
		scp->md_submission = scp->md_submission + 1 ?: 1;
#endif
	spin_unlock_irqrestore(&scp->state_lock, flags);

	if (timeout_ms) {
		if (!wait_for_completion_timeout(&scp->ack,
				usecs_to_jiffies(max(budget, 10U))))
			ret = -ETIMEDOUT;
		spin_lock_irqsave(&scp->state_lock, flags);
		scp->ack_id = -1;
		if (!scp_can_send(scp))
			ret = -ESHUTDOWN;
		spin_unlock_irqrestore(&scp->state_lock, flags);
	}
	return ret;
}

#ifdef CONFIG_BL8000_MD_SCP
/* +8d9304..+8d9508: one initial submission and up to ten retries
 * only for an occupied pin. TX3 has no ACK pin. Never replay after
 * ringing its doorbell, even when releasing the wake request fails.
 * This optional client must never initiate an SCP reset.
 */
int scp_md_send_locked(struct mt6877_scp *scp, u32 epoch, const u32 message[2])
{
	unsigned int attempt;
	int ret, release;

	lockdep_assert_held(&scp->tx_lock);
	if (!epoch || mt6877_scp_md_epoch() != epoch ||
	    bl8000_md_start_permit(0))
		return -ESHUTDOWN;
	ret = scp_awake_request_locked(scp, true, false);
	if (ret)
		return ret;
	for (attempt = 0; attempt <= 10; attempt++) {
		if (mt6877_scp_md_epoch() != epoch ||
		    bl8000_md_start_permit(0)) {
			ret = -ESHUTDOWN;
			break;
		}
		ret = scp_mailbox_write_locked(scp, &scp->tx[SCP_MD_OUT],
					       message, 2, 0);
		if (ret != -EBUSY || attempt == 10)
			break;
		usleep_range(1000, 1200);
	}
	release = scp_awake_request_locked(scp, false, false);
	return ret ?: release;
}
#endif

#ifdef CONFIG_BL8000_NANOHUB
/*
 * +8ba480..a648. The NanoHub wire CRC consumes little-endian words
 * most-significant bit first and zero pads the last incomplete word.
 * It is not the kernel's usual reflected byte-oriented CRC.
 */
u32 scp_sensor_crc(const u8 *src, size_t len)
{
	u32 crc = ~0U;

	while (len) {
		u32 v = 0;
		unsigned int i;

		for (i = 0; len && i < 4; i++, len--)
			v |= (u32)*src++ << (8 * i);
		crc ^= v;
		for (i = 0; i < 32; i++)
			crc = (crc << 1) ^ ((crc >> 31) ? 0x04c11db7 : 0);
	}
	return crc;
}

/* Report a submitted doorbell even if the subsequent wake release fails.
 * No optional sensor command is allowed to reset the shared SCP.
 */
static int scp_sensor_submit_locked(struct mt6877_scp *scp, const u32 *msg,
				    bool *sent)
{
	int ret, release;

	lockdep_assert_held(&scp->tx_lock);
	*sent = false;
	if (READ_ONCE(scp->state) != SCP_ONLINE)
		return -ESHUTDOWN;
	ret = scp_awake_request_locked(scp, true, false);
	if (ret)
		return ret;
	ret = scp_mailbox_write_locked(scp, &scp->tx[11], msg,
				       SCP_LEGACY_TX_WORDS, 0);
	*sent = !ret;
	release = scp_awake_request_locked(scp, false, false);
	return release ? release : ret;
}

/* +8b574c..57fc, +8ba250..a27c, +8bae38..af1c, +8bb3c0..b3d4.
 * Whitelist the five sample handles. Only a zero-latency 100 ms
 * period is used (+8b59e4..59f0, 1024000000000 / 100000000).
 */
int scp_sensor_stream_locked(struct mt6877_scp *scp, u8 handle, bool enable,
			     u32 seq, u32 receipt, bool *sent)
{
	u32 msg[SCP_LEGACY_TX_WORDS] = { 0 };
	u8 *p = (u8 *)&msg[2];

	*sent = false;
	if (receipt) {
		/* +8bb4b4..b4d8: release each received packet by its size. */
		if (handle || seq || enable || receipt > SCP_SENSOR_PACKET)
			return -EINVAL;
		msg[0] = 2;
		msg[1] = sizeof(u32);
		msg[2] = receipt;
	} else {
		if (!seq || handle >= 8 || !(BIT(handle) & 0x9b))
			return -EINVAL;
		msg[0] = 1;
		msg[1] = 34;
		p[0] = 0x31;
		put_unaligned_le32(seq, p + 1);
		put_unaligned_le32(0x1091, p + 5);
		p[9] = 20;
		put_unaligned_le32(0x300, p + 10);
		put_unaligned_le32(10240, p + 22);
		p[26] = handle + 1;
		p[27] = enable;
		put_unaligned_le32(scp_sensor_crc(p, 30), p + 30);
	}
	return scp_sensor_submit_locked(scp, msg, sent);
}

int scp_sensor_send_locked(struct mt6877_scp *scp, u8 handle, u8 action)
{
	u32 msg[SCP_LEGACY_TX_WORDS] = { 0 };
	bool sent;

	lockdep_assert_held(&scp->tx_lock);
	if (READ_ONCE(scp->state) != SCP_ONLINE)
		return -ESHUTDOWN;
	if (action == SCP_SENSOR_INIT && !handle) {
		/* +8b9688..96a0, legacy channel 0, ID 4, u32 zero. */
		msg[0] = 4;
		msg[1] = sizeof(u32);
	} else if (action == SCP_SENSOR_CONFIG && !handle) {
		const struct scp_block *b = &scp->blocks[SCP_SENSOR_BLOCK];

		/* +8b6894..6900. Only the prevalidated BL8000 FIFO. */
		if (b->size != SZ_1M || !b->base ||
		    b->start != scp->shared.start + 0x4e300 ||
		    b->start < 0x50000000 || b->start > 0x90000000 - SZ_1M)
			return -EINVAL;
		msg[0] = 3;
		msg[1] = SCP_SENSOR_BYTES;
		msg[2] = action << 8;
		msg[3] = lower_32_bits(b->start);
	} else if ((action == SCP_SENSOR_INFO || action == SCP_SENSOR_DATA) &&
		   handle < 8 && (0xbb & BIT(handle))) {
		/* +8b9f9c..9fb0, +8b61a0..61c4, +8b6384..6388, +8b65b0. */
		msg[0] = 3;
		msg[1] = SCP_SENSOR_BYTES;
		msg[2] = handle | (action << 8);
		if (action == SCP_SENSOR_INFO)
			msg[3] = SCP_SENSOR_NAME_ID;
	} else {
		return -EINVAL;
	}

	return scp_sensor_submit_locked(scp, msg, &sent);
}
#endif

/* The VCORE transaction owns one wake request across all ID 4 attempts. */
int scp_ipi_freq_locked(struct mt6877_scp *scp)
{
	if (READ_ONCE(scp->state) != SCP_ONLINE)
		return -ESHUTDOWN;
	return scp_mailbox_write_locked(scp, &scp->tx[SCP_IPI_FREQ],
					&scp->opp.mhz, 1, 0);
}

int scp_ipi_send(struct mt6877_scp *scp, u32 id, const u32 *data,
		 unsigned int words, unsigned int timeout_ms)
{
	const struct scp_pin *pin;
	int ret, release;

	if (id >= SCP_IPIS || !data || !words || timeout_ms > 500)
		return -EINVAL;
#ifdef CONFIG_BL8000_MD_SCP
	/* TX3 is owned exclusively by the address-checked MD1 interface. */
	if (id == SCP_MD_OUT)
		return -EPERM;
#endif
	pin = &scp->tx[id];
	if (!pin->words || words > pin->words)
		return -EMSGSIZE;
	if (timeout_ms && !scp->rx[id].ack)
		return -EINVAL;

	mutex_lock(&scp->tx_lock);
	ret = scp_awake_locked(scp, true);
	if (ret)
		goto out;
	ret = scp_mailbox_write_locked(scp, pin, data, words, timeout_ms);
	release = scp_awake_locked(scp, false);
	if (!ret)
		ret = release;
out:
	mutex_unlock(&scp->tx_lock);
	return ret;
}

static void scp_log_work(struct work_struct *work)
{
	struct mt6877_scp *scp = container_of(to_delayed_work(work),
					      struct mt6877_scp, log_work);
	struct scp_block *log = &scp->blocks[SCP_LOG_BLOCK];
	u32 msg[6] = { SCP_LOG_INIT, lower_32_bits(log->start), log->size };
	int ret;

	if (READ_ONCE(scp->state) != SCP_ONLINE)
		return;
	ret = scp_ipi_send(scp, 17, msg, ARRAY_SIZE(msg), 0);
	if (!ret) {
		writel(1, log->base + 8);
		return;
	}

	if (ret == -EBUSY && ++scp->log_attempts < 5000)
		queue_delayed_work(scp->wq, &scp->log_work, msecs_to_jiffies(2));
	else
		dev_warn(scp->dev, "SCP logger handshake failed: %d\n", ret);
}

static void scp_logger_ipi(struct mt6877_scp *scp, const u32 *data)
{
	struct scp_block *log = &scp->blocks[SCP_LOG_BLOCK];
	unsigned long flags;
	u32 ptr = data[1];

	if (data[0] != SCP_LOG_INIT)
		return;
	/*
	 * +8aed94 publishes the physical address of block 3 to the SCP.
	 * Reject malformed offsets and any write into the loader itself.
	 */
	if (ptr < SZ_16K || !IS_ALIGNED(ptr, 4) || ptr > scp->tcm_size - 4 ||
	    data[2] > scp->tcm_size || data[5] > scp->tcm_size - data[2] ||
	    data[3] > scp->tcm_size - 4 || data[4] > scp->tcm_size - 4) {
		dev_warn_ratelimited(scp->dev, "invalid SCP logger offsets\n");
		return;
	}

	spin_lock_irqsave(&scp->state_lock, flags);
	if (scp->state == SCP_BOOTING || scp_can_send(scp)) {
		writel(lower_32_bits(log->start), scp->sram + ptr);
		scp->logger_requested = true;
		if (scp->state == SCP_ONLINE)
			queue_delayed_work(scp->wq, &scp->log_work, 0);
	}
	spin_unlock_irqrestore(&scp->state_lock, flags);
}

static void scp_dispatch(struct mt6877_scp *scp, const struct scp_pin *pin,
			 const u32 *data)
{
	struct mt6877_scp_message msg;

	switch (pin->id) {
#ifdef CONFIG_BL8000_MD_SCP
	case SCP_MD_IN:
		if (pin->words == 2 && !pin->ack)
			scp_md_rx(scp, data);
		break;
#endif
	case 9:
	case 22:
		if (pin->words == 1)
			scp_ready_ipi(scp, data[0]);
		break;
	case 8:
	case 20:
		if (pin->words == 10)
			dev_err_ratelimited(scp->dev,
					    "SCP error case %u sensor %u\n",
					    data[0], data[1]);
		break;
	case 21:
		if (pin->words == 6)
			scp_logger_ipi(scp, data);
		break;
	case 12:
	case 25:
		if (pin->words != SCP_LEGACY_RX_WORDS ||
		    data[0] < 1 || data[0] > 4 ||
		    data[1] > (SCP_LEGACY_RX_WORDS - 2) * sizeof(u32))
			break;
		msg.channel = pin->id == scp->legacy[2] ? 0 : 1;
		msg.id = data[0];
		msg.size = data[1];
		msg.payload = &data[2];
		scp_legacy_rx(scp, &msg);
		break;
	}
}

static irqreturn_t scp_mailbox_irq(int irq, void *arg)
{
	struct scp_mailbox *box = arg;
	struct mt6877_scp *scp = box->scp;
	u32 pending = readl(box->clear);
	u32 handled = pending & box->rx_mask;
	u32 slots = handled;
	u32 data[SCP_MBOX_WORDS];
	unsigned long flags;
	int ack = -1;

	if (!pending)
		return IRQ_NONE;
	while (slots) {
		unsigned int bit = __ffs(slots);
		const struct scp_pin *pin = box->rx[bit];
		unsigned int i;

		slots &= ~BIT(bit);
		for (i = 0; i < pin->words; i++)
			data[i] = readl_relaxed(box->base + bit * 8 + i * 4);
		if (pin->ack)
			ack = pin->id;
		else
			scp_dispatch(scp, pin, data);
	}

	/* mtk_mbox_isr invokes scp_clr_spm_reg before acknowledging the pins. */
	writel(1, scp->cfg + SCP_CFG_SPM_CLR);
	writel(handled, box->clear);
	if (ack >= 0) {
		spin_lock_irqsave(&scp->state_lock, flags);
		if (scp->ack_id == ack)
			complete(&scp->ack);
		spin_unlock_irqrestore(&scp->state_lock, flags);
	}
	if (pending & ~handled)
		dev_warn_ratelimited(scp->dev, "unexpected mailbox bits %#x\n",
				     pending & ~handled);
	return IRQ_HANDLED;
}

/*
 * +8adc40. Senders precede receivers in each mailbox. The data offset
 * counts u32 words, but the doorbell bit counts pairs of words.
 */
static int scp_parse_pins(struct mt6877_scp *scp, bool receive)
{
	struct device_node *np = scp->dev->of_node;
	const char *prop = receive ? "recv_table" : "send_table";
	unsigned int stride = receive ? 4 : 3;
	unsigned int i;
	int count;

	count = of_property_count_u32_elems(np, prop);
	if (count <= 0 || count % stride || count > SCP_IPIS * stride)
		return -EINVAL;
	for (i = 0; i < count; i += stride) {
		struct scp_mailbox *box;
		struct scp_pin *pin;
		u32 id, num, size, ack = 0;

		if (of_property_read_u32_index(np, prop, i, &id) ||
		    of_property_read_u32_index(np, prop, i + 1, &num) ||
		    of_property_read_u32_index(np, prop, i + 2, &size) ||
		    (receive && of_property_read_u32_index(np, prop, i + 3, &ack)))
			return -EINVAL;
		if (id >= SCP_IPIS || num >= SCP_MBOXES || !size ||
		    size > SCP_MBOX_WORDS || ack > 1)
			return -EINVAL;

		box = &scp->mbox[num];
		pin = receive ? &scp->rx[id] : &scp->tx[id];
		if (pin->words || box->used + ALIGN(size, 2) > SCP_MBOX_WORDS)
			return -ERANGE;

		pin->id = id;
		pin->box = num;
		pin->words = size;
		pin->bit = box->used / 2;
		pin->ack = ack;
		box->used += ALIGN(size, 2);
		if (receive) {
			box->rx[pin->bit] = pin;
			box->rx_mask |= BIT(pin->bit);
		}
	}
	return 0;
}

static void __iomem *scp_mbox_map(struct platform_device *pdev, unsigned int id,
				   const char *suffix, unsigned int size)
{
	char name[24];
	struct resource *res;

	snprintf(name, sizeof(name), "mbox%u_%s", id, suffix);
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res || resource_size(res) < size)
		return ERR_PTR(-EINVAL);
	return devm_ioremap_resource(&pdev->dev, res);
}

static int scp_mbox_init(struct platform_device *pdev, struct mt6877_scp *scp,
			 unsigned int id)
{
	struct scp_mailbox *box = &scp->mbox[id];
	char name[16];

	box->scp = scp;
	box->base = scp_mbox_map(pdev, id, "base", SCP_MBOX_WORDS * 4);
	if (IS_ERR(box->base))
		return PTR_ERR(box->base);
	box->init = scp_mbox_map(pdev, id, "init", 4);
	if (IS_ERR(box->init))
		return PTR_ERR(box->init);
	box->set = scp_mbox_map(pdev, id, "set", 4);
	if (IS_ERR(box->set))
		return PTR_ERR(box->set);
	box->clear = scp_mbox_map(pdev, id, "clr", 4);
	if (IS_ERR(box->clear))
		return PTR_ERR(box->clear);

	snprintf(name, sizeof(name), "mbox%u", id);
	box->irq = platform_get_irq_byname(pdev, name);
	if (box->irq < 0)
		return box->irq;

	return scp_request_irq(scp, box->irq, scp_mailbox_irq, NULL,
			       "MBOX_ISR", box);
}

int scp_ipi_init(struct platform_device *pdev, struct mt6877_scp *scp)
{
	static const u32 legacy[] = { 11, 24, 12, 25, 34, 30 };
	struct device_node *np = pdev->dev.of_node;
	unsigned int i;
	u32 count;
	int ret;

	mutex_init(&scp->tx_lock);
	init_completion(&scp->ack);
	scp->ack_id = -1;
	INIT_DELAYED_WORK(&scp->log_work, scp_log_work);
	if (of_property_read_u32(np, "mbox_count", &count) ||
	    count != SCP_MBOXES)
		return -EINVAL;

	ret = scp_parse_pins(scp, false);
	if (ret)
		return ret;
	ret = scp_parse_pins(scp, true);
	if (ret)
		return ret;
	ret = of_property_read_u32_array(np, "legacy_table", scp->legacy,
					 ARRAY_SIZE(scp->legacy));
	if (ret || memcmp(scp->legacy, legacy, sizeof(legacy)))
		return -EINVAL;

	if (scp->tx[11].words != SCP_LEGACY_TX_WORDS ||
	    scp->tx[24].words != SCP_LEGACY_TX_WORDS ||
	    scp->rx[12].words != SCP_LEGACY_RX_WORDS ||
	    scp->rx[25].words != SCP_LEGACY_RX_WORDS ||
	    scp->rx[9].words != 1 || scp->rx[22].words != 1 ||
	    scp->tx[SCP_IPI_FREQ].box != 1 || scp->tx[SCP_IPI_FREQ].bit != 1 ||
	    scp->tx[SCP_IPI_FREQ].words != 1 || scp->rx[SCP_IPI_FREQ].words ||
	    scp->tx[5].words != 2 || !scp->rx[5].ack ||
	    scp->rx[5].words != 1)
		return -EINVAL;

	for (i = 0; i < SCP_MBOXES; i++) {
		ret = scp_mbox_init(pdev, scp, i);
		if (ret)
			return ret;
	}
	return 0;
}
