// SPDX-License-Identifier: GPL-2.0-only
/* MT6877 I2C v2, reconstructed from the BL8000 Image and factory DT. */
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/slab.h>

/* Byte-wide data port, 16-bit I2C registers, 32-bit APDMA registers. */
#define MT_I2C_DATA		0x00
#define MT_I2C_IRQ_MASK		0x08
#define MT_I2C_IRQ_STAT		0x0c
#define MT_I2C_CONTROL		0x10
#define MT_I2C_LENGTH		0x14
#define MT_I2C_TRANSAC_LEN	0x18
#define MT_I2C_DELAY_LEN	0x1c
#define MT_I2C_TIMING		0x20
#define MT_I2C_START		0x24
#define MT_I2C_EXT_CONF		0x28
#define MT_I2C_LTIMING		0x2c
#define MT_I2C_HS		0x30
#define MT_I2C_IO_CONFIG	0x34
#define MT_I2C_FIFO_CLEAR	0x38
#define MT_I2C_MCU_INTR		0x40
#define MT_I2C_AUX_LEN		0x44
#define MT_I2C_CLK_DIV		0x48
#define MT_I2C_TIMEOUT		0x4c
#define MT_I2C_RESET		0x50
#define MT_I2C_HS_EXT		0x70
#define MT_I2C_CH_ERR		0x84
#define MT_I2C_SLAVE_ADDR	0x94
#define MT_I2C_DEBUG_STAT	0xe4
#define MT_I2C_FEATURE		0xec

#define MT_DMA_INT_FLAG		0x00
#define MT_DMA_EN		0x08
#define MT_DMA_RST		0x0c
#define MT_DMA_CON		0x18
#define MT_DMA_TX_ADDR		0x1c
#define MT_DMA_RX_ADDR		0x20
#define MT_DMA_TX_LEN		0x24
#define MT_DMA_RX_LEN		0x28
#define MT_DMA_TX_ADDR_HI	0x54
#define MT_DMA_RX_ADDR_HI	0x58

#define MT_IRQ_DONE		BIT(0)
#define MT_IRQ_ACK_ERR		(BIT(1) | BIT(2))
#define MT_IRQ_SCL_TIMEOUT	BIT(5)
#define MT_IRQ_IBI_ERR		BIT(7)
#define MT_IRQ_BUS_ERR		BIT(8)
#define MT_IRQ_ERRORS		(MT_IRQ_ACK_ERR | MT_IRQ_SCL_TIMEOUT | \
				 MT_IRQ_IBI_ERR | MT_IRQ_BUS_ERR)
#define MT_IRQ_ALL		0x01ff
#define MT_IRQ_NORMAL		(MT_IRQ_DONE | MT_IRQ_ACK_ERR | BIT(3) | \
				 MT_IRQ_SCL_TIMEOUT | MT_IRQ_BUS_ERR)
#define MT_IRQ_MASKED		0xfe00

#define MT_CTL_RS		BIT(1)
#define MT_CTL_DMA		0x0304
#define MT_CTL_CLK_EXT		BIT(3)
#define MT_CTL_DIR_CHANGE	BIT(4)
#define MT_CTL_ACK_ERR		BIT(5)
#define MT_CTL_IRQ_SEL		BIT(7)

#define MT_I2C_FIFO_SIZE	8
#define MT_I2C_FAST		400000U
#define MT_I2C_FAST_PLUS	1000000U
#define MT_I2C_HS_MAX		3400000U

struct mt_i2c_compat {
	u8 dma_support;
	u8 fifo_support;
	u8 handshake;
	u8 set_dt_div;
	u8 check_max_freq;
	u8 set_ltiming;
	u8 set_aed;
	u8 ver;
	u8 dma_ver;
	u8 cnt_constraint;
	u8 control_irq_sel;
	u16 ext_time_config;
};

struct mt_i2c {
	struct i2c_adapter adap;
	struct device *dev;
	const struct mt_i2c_compat *compat;
	void __iomem *base;
	void __iomem *dma;
	void __iomem *gpio;
	u32 scl_id;
	u32 sda_id;
	u32 eh_cfg;
	u32 pu_cfg;
	u32 rsel_cfg;
	u32 aed;
	u32 speed;
	u32 clk_div;
	bool push_pull;
	struct clk *main_clk;
	struct clk *dma_clk;
	u16 timing;
	u16 ltiming;
	u16 hs;
	u8 *buf;
	dma_addr_t buf_dma;
	struct completion done;
	struct mutex mutex;
	spinlock_t lock;
	bool active;
	bool suspended;
	bool waiting;
	bool dma_stuck;
	int irq;
	u16 irq_stat;
};

enum mt_i2c_operation {
	MT_WRITE = 1,
	MT_READ = 2,
	MT_WRITE_READ = 3,
	MT_MULTI_WRITE = 4,
};

struct mt_i2c_transfer {
	enum mt_i2c_operation op;
	u16 addr;
	u16 len;
	u16 aux;
	u16 total;
	u16 transactions;
};

static inline void mt_write(struct mt_i2c *i2c, u16 reg, u16 value)
{
	writew(value, i2c->base + reg);
}

static inline u16 mt_read(struct mt_i2c *i2c, u16 reg)
{
	return readw(i2c->base + reg);
}

/* Image +cd733c. Compare products in ascending sample order. */
static int mt_i2c_calculate_speed(struct mt_i2c *i2c, u32 source, u32 rate,
				  u32 *step_reg, u32 *sample_reg)
{
	u32 max_step = rate > MT_I2C_FAST ? 8 : 64;
	u32 sample = 8, step = max_step;
	u32 need, s, n;
	u32 khz = rate / 1000;

	if (!khz || source < 2000 ||
	    (i2c->compat->check_max_freq && rate > MT_I2C_HS_MAX))
		return -EINVAL;

	need = DIV_ROUND_UP(source / 2000, khz);
	for (s = 1; s <= 8; s++) {
		n = DIV_ROUND_UP(need, s);
		if (n > max_step || n * s >= step * sample)
			continue;

		sample = s;
		step = n;
		if (n * s == need)
			break;
	}
	if ((source / 1000) / (2 * step * sample) > khz)
		return -ENOTSUPP;

	*sample_reg = sample - 1;
	*step_reg = sample == 1 && i2c->compat->cnt_constraint ?
		    step : step - 1;
	return 0;
}

/* Image +cd7144. HS starts with the 400 kHz master code phase. */
static int mt_i2c_set_speed(struct mt_i2c *i2c)
{
	u32 source = clk_get_rate(i2c->main_clk) / i2c->clk_div;
	u32 rate = i2c->speed;
	u32 step, sample, hs_step, hs_sample;
	u32 duty = 50;
	int ret;

	if (rate > MT_I2C_FAST_PLUS) {
		ret = mt_i2c_calculate_speed(i2c, source, MT_I2C_FAST,
					     &step, &sample);
		if (ret)
			return ret;
		ret = mt_i2c_calculate_speed(i2c, source, rate,
					     &hs_step, &hs_sample);
		if (ret)
			return ret;
		i2c->timing = (step & 0x3f) | (sample << 8);
		i2c->hs = 0x85 | (((hs_step - 1) & 7) << 8) | (hs_sample << 12);
		i2c->ltiming = BIT(15) | step | (sample << 6) |
			       (((hs_step + 1) & 7) << 9) | (hs_sample << 12);
		return 0;
	}

	if (rate > 100000 && rate <= MT_I2C_FAST && i2c->compat->set_ltiming)
		duty = 45;
	ret = mt_i2c_calculate_speed(i2c, source, rate * 50 / duty,
				     &step, &sample);
	if (ret)
		return ret;
	i2c->timing = (step & 0x3f) | (sample << 8);

	ret = mt_i2c_calculate_speed(i2c, source, rate * 50 / (100 - duty),
				     &step, &sample);
	if (ret)
		return ret;
	i2c->ltiming = (step & 0x3f) | (sample << 6);
	i2c->hs = 0;
	return 0;
}

static void mt_i2c_write_timing(struct mt_i2c *i2c)
{
	mt_write(i2c, MT_I2C_TIMING, i2c->timing | BIT(0));
	if (i2c->compat->set_ltiming)
		mt_write(i2c, MT_I2C_LTIMING, i2c->ltiming);
	mt_write(i2c, MT_I2C_HS, i2c->hs);
}

static int mt_i2c_clock_enable(struct mt_i2c *i2c)
{
	unsigned long flags;
	int ret;

	ret = clk_prepare_enable(i2c->dma_clk);
	if (ret)
		return ret;
	ret = clk_prepare_enable(i2c->main_clk);
	if (ret)
		goto disable_dma;

	spin_lock_irqsave(&i2c->lock, flags);
	if (i2c->suspended || i2c->dma_stuck)
		ret = -EIO;
	else
		i2c->active = true;
	spin_unlock_irqrestore(&i2c->lock, flags);
	if (!ret)
		return 0;

	clk_disable_unprepare(i2c->main_clk);
disable_dma:
	clk_disable_unprepare(i2c->dma_clk);
	return ret;
}

static void mt_i2c_clock_disable(struct mt_i2c *i2c)
{
	unsigned long flags;

	clk_disable_unprepare(i2c->main_clk);
	clk_disable_unprepare(i2c->dma_clk);
	spin_lock_irqsave(&i2c->lock, flags);
	i2c->active = false;
	spin_unlock_irqrestore(&i2c->lock, flags);
}

static int mt_i2c_dma_reset(struct mt_i2c *i2c)
{
	writel(1, i2c->dma + MT_DMA_RST);
	udelay(5);
	if (!readl(i2c->dma + MT_DMA_EN))
		return 0;

	/* +cd847c traps here. Keep this buffer out of further transfers. */
	i2c->dma_stuck = true;
	dev_err(i2c->dev, "APDMA remained active after reset\n");
	return -EIO;
}

static int mt_i2c_init_hw(struct mt_i2c *i2c)
{
	mt_write(i2c, MT_I2C_IRQ_MASK, 0);
	mt_write(i2c, MT_I2C_IRQ_STAT, mt_read(i2c, MT_I2C_IRQ_STAT));
	mt_write(i2c, MT_I2C_RESET, 1);
	mt_write(i2c, MT_I2C_IO_CONFIG, i2c->push_pull ? 0 : 3);
	mt_i2c_write_timing(i2c);
	return mt_i2c_dma_reset(i2c);
}

static void mt_i2c_configure(struct mt_i2c *i2c,
			     const struct mt_i2c_transfer *xfer, bool dma)
{
	const struct mt_i2c_compat *c = i2c->compat;
	u16 control = MT_CTL_ACK_ERR;
	u16 io = i2c->push_pull ? 0 : 3;
	u16 ext = c->ext_time_config;
	u32 khz, count;

	if (i2c->ltiming) {
		khz = clk_get_rate(i2c->main_clk) / i2c->clk_div / 1000;
		count = ((i2c->ltiming & 0x3f) + 1) *
			(((i2c->ltiming >> 6) & 7) + 1);
		mt_write(i2c, MT_I2C_TIMEOUT, DIV_ROUND_UP(2 * khz, count));
	}

	if (c->set_dt_div)
		mt_write(i2c, MT_I2C_CLK_DIV, 0x101 * (i2c->clk_div - 1));
	if (i2c->speed > MT_I2C_FAST)
		control |= MT_CTL_RS;
	else
		control |= MT_CTL_CLK_EXT;
	if (dma)
		control |= MT_CTL_DMA;
	if (xfer->op == MT_WRITE_READ)
		control |= MT_CTL_DIR_CHANGE | MT_CTL_RS;
	if (c->control_irq_sel == 1)
		control |= MT_CTL_IRQ_SEL;
	mt_write(i2c, MT_I2C_CONTROL, control);

	if (i2c->speed <= 100000)
		ext = 0x8001;
	else if (i2c->speed > MT_I2C_FAST_PLUS)
		ext = 0x0a0f;
	else if (!ext)
		ext = 0x1800;
	mt_write(i2c, MT_I2C_EXT_CONF, ext);
	mt_write(i2c, MT_I2C_DELAY_LEN, 10);
	if (!i2c->push_pull && c->set_aed)
		io |= i2c->aed << 4;
	mt_write(i2c, MT_I2C_IO_CONFIG, io);

	/* +cd4220, +cd55f4. This branch is gated by hardware bit 15. */
	if ((mt_read(i2c, MT_I2C_FEATURE) & BIT(15)) &&
	    i2c->speed > MT_I2C_FAST_PLUS) {
		mt_write(i2c, MT_I2C_FIFO_CLEAR, 2);
		mt_write(i2c, MT_I2C_HS_EXT, 0x8208);
	}

	mt_i2c_write_timing(i2c);
	mt_write(i2c, MT_I2C_SLAVE_ADDR,
		 (xfer->addr << 1) | (xfer->op == MT_READ));
}

static int mt_i2c_start_dma(struct mt_i2c *i2c,
			    const struct mt_i2c_transfer *xfer)
{
	void __iomem *dma = i2c->dma;
	u32 low = lower_32_bits(i2c->buf_dma);
	u32 high = upper_32_bits(i2c->buf_dma);
	int ret;

	/* Controller v2 and APDMA v1 side-band handshake (+cd49d4). */
	if (i2c->compat->handshake == 2) {
		mt_write(i2c, MT_I2C_RESET, 0x20);
		writel(4, dma + MT_DMA_RST);
		mt_write(i2c, MT_I2C_RESET, 0);
		writel(0, dma + MT_DMA_RST);
		mt_write(i2c, MT_I2C_FIFO_CLEAR, 1);
		udelay(1);
	}

	if (readl(dma + MT_DMA_EN)) {
		ret = mt_i2c_dma_reset(i2c);
		if (ret)
			return ret;
	}

	writel(0, dma + MT_DMA_INT_FLAG);
	switch (xfer->op) {
	case MT_WRITE:
	case MT_MULTI_WRITE:
		writel(0x14, dma + MT_DMA_CON);
		writel(low, dma + MT_DMA_TX_ADDR);
		writel(high, dma + MT_DMA_TX_ADDR_HI);
		writel(xfer->total, dma + MT_DMA_TX_LEN);
		break;
	case MT_READ:
		writel(0x15, dma + MT_DMA_CON);
		writel(low, dma + MT_DMA_RX_ADDR);
		writel(high, dma + MT_DMA_RX_ADDR_HI);
		writel(xfer->len, dma + MT_DMA_RX_LEN);
		break;
	case MT_WRITE_READ:
		/* The RX phase reuses the buffer after the TX phase. */
		writel(0x214, dma + MT_DMA_CON);
		writel(low, dma + MT_DMA_TX_ADDR);
		writel(low, dma + MT_DMA_RX_ADDR);
		writel(high, dma + MT_DMA_TX_ADDR_HI);
		writel(high, dma + MT_DMA_RX_ADDR_HI);
		writel(xfer->len, dma + MT_DMA_TX_LEN);
		writel(xfer->aux, dma + MT_DMA_RX_LEN);
		break;
	}
	mb();
	writel(1, dma + MT_DMA_EN);
	return 0;
}

static irqreturn_t mt_i2c_irq(int irq, void *arg)
{
	struct mt_i2c *i2c = arg;
	unsigned long flags;

	spin_lock_irqsave(&i2c->lock, flags);
	if (!i2c->active || !i2c->waiting) {
		spin_unlock_irqrestore(&i2c->lock, flags);
		return IRQ_NONE;
	}

	mt_write(i2c, MT_I2C_IRQ_MASK, MT_IRQ_MASKED);
	i2c->irq_stat = mt_read(i2c, MT_I2C_IRQ_STAT);
	mt_write(i2c, MT_I2C_IRQ_STAT, MT_IRQ_ALL);
	i2c->waiting = false;
	complete(&i2c->done);
	spin_unlock_irqrestore(&i2c->lock, flags);
	return IRQ_HANDLED;
}

static int mt_i2c_recover(struct mt_i2c *i2c, u16 addr, bool timeout,
			  u16 irq_mask)
{
	u16 start = mt_read(i2c, MT_I2C_START);
	u16 status = i2c->irq_stat;
	int ret;

	dev_err(i2c->dev, "addr %#x irq %#x start %#x ch_err %#x debug %#x\n",
		addr, status, start, mt_read(i2c, MT_I2C_CH_ERR),
		mt_read(i2c, MT_I2C_DEBUG_STAT));
	if (i2c->gpio)
		dev_dbg(i2c->dev, "SCL%u SDA%u EH %#x PU %#x RSEL %#x\n",
			i2c->scl_id, i2c->sda_id,
			readl(i2c->gpio + i2c->eh_cfg),
			readl(i2c->gpio + i2c->pu_cfg),
			readl(i2c->gpio + i2c->rsel_cfg));

	mt_write(i2c, MT_I2C_FIFO_CLEAR, timeout ? 1 : 5);
	if (timeout || (status & irq_mask) >= 2 || !status) {
		ret = mt_i2c_init_hw(i2c);
		if (ret)
			return ret;
	}
	if (timeout)
		return (start & BIT(0)) ? -EIO : -ETIMEDOUT;
	return status ? -EREMOTEIO : -EIO;
}

static int mt_i2c_do_transfer(struct mt_i2c *i2c,
			      const struct mt_i2c_transfer *xfer)
{
	u16 mask = MT_IRQ_NORMAL;
	bool dma = xfer->total > MT_I2C_FIFO_SIZE ||
		   xfer->aux > MT_I2C_FIFO_SIZE;
	unsigned long flags, remaining;
	unsigned int i, len;
	bool timeout;
	int ret;

	ret = mt_i2c_set_speed(i2c);
	if (ret)
		return -EINVAL;
	mt_i2c_configure(i2c, xfer, dma);
	if (i2c->compat->control_irq_sel == 1)
		mask &= 0x129;

	spin_lock_irqsave(&i2c->lock, flags);
	reinit_completion(&i2c->done);
	i2c->irq_stat = 0;
	mt_write(i2c, MT_I2C_IRQ_STAT, MT_IRQ_ALL);
	mt_write(i2c, MT_I2C_FIFO_CLEAR, 1);
	mt_write(i2c, MT_I2C_IRQ_MASK, mask);
	mt_write(i2c, MT_I2C_LENGTH, xfer->len);
	if (xfer->op == MT_WRITE_READ)
		mt_write(i2c, MT_I2C_AUX_LEN, xfer->aux);
	mt_write(i2c, MT_I2C_TRANSAC_LEN, xfer->transactions);

	if (dma) {
		ret = mt_i2c_start_dma(i2c, xfer);
		if (ret) {
			mt_write(i2c, MT_I2C_IRQ_MASK, MT_IRQ_MASKED);
			spin_unlock_irqrestore(&i2c->lock, flags);
			return ret;
		}
	} else if (xfer->op != MT_READ) {
		for (i = 0; i < xfer->total; i++)
			writeb(i2c->buf[i], i2c->base + MT_I2C_DATA);
	}
	mt_write(i2c, MT_I2C_MCU_INTR, 1);
	mb();
	i2c->waiting = true;
	mt_write(i2c, MT_I2C_START, 1);
	spin_unlock_irqrestore(&i2c->lock, flags);

	remaining = wait_for_completion_timeout(&i2c->done, i2c->adap.timeout);
	spin_lock_irqsave(&i2c->lock, flags);
	timeout = !remaining && i2c->waiting;
	if (timeout) {
		i2c->waiting = false;
		mt_write(i2c, MT_I2C_IRQ_MASK, MT_IRQ_MASKED);
	}
	spin_unlock_irqrestore(&i2c->lock, flags);

	if (timeout)
		synchronize_irq(i2c->irq);
	if (timeout || !i2c->irq_stat || (i2c->irq_stat & MT_IRQ_ERRORS))
		return mt_i2c_recover(i2c, xfer->addr, timeout, mask);

	if (dma) {
		dma_rmb();
	} else if (xfer->op != MT_WRITE) {
		/* +cd551c also drains the FIFO after a short multi-write. */
		len = xfer->op == MT_WRITE_READ ? xfer->aux : xfer->len;
		for (i = 0; i < len; i++)
			i2c->buf[i] = readb(i2c->base + MT_I2C_DATA);
	}
	return 0;
}

static bool mt_i2c_pair(const struct i2c_msg *msg, int count)
{
	return count >= 2 && !(msg[0].flags & (I2C_M_RD | I2C_M_STOP)) &&
	       (msg[1].flags & I2C_M_RD) && msg[0].addr == msg[1].addr &&
	       !((msg[0].flags ^ msg[1].flags) & I2C_M_TEN) &&
	       msg[1].len < SZ_4K;
}

/* Return the number of I2C messages represented by one START. */
static int mt_i2c_plan(const struct i2c_msg *msgs, int count,
		       struct mt_i2c_transfer *xfer)
{
	int n;

	xfer->addr = msgs->addr;
	xfer->len = msgs->len;
	xfer->total = msgs->len;
	xfer->aux = 0;
	xfer->transactions = 1;
	if (msgs->flags & I2C_M_RD) {
		xfer->op = MT_READ;
		return 1;
	}
	if (mt_i2c_pair(msgs, count)) {
		xfer->op = MT_WRITE_READ;
		xfer->aux = msgs[1].len;
		xfer->transactions = 2;
		return 2;
	}

	/*
	 * The multi-write engine takes one length and a transaction count.
	 * Keep the final write of a subsequent write/read pair with its read.
	 */
	for (n = 1; n < count && xfer->len; n++) {
		if ((msgs[n - 1].flags & I2C_M_STOP) ||
		    (msgs[n].flags & I2C_M_RD) || msgs[n].addr != xfer->addr ||
		    ((msgs[n].flags ^ msgs[0].flags) & I2C_M_TEN) ||
		    msgs[n].len != xfer->len ||
		    xfer->total + xfer->len > SZ_4K ||
		    mt_i2c_pair(&msgs[n], count - n))
			break;
		xfer->total += xfer->len;
	}
	xfer->op = n == 1 ? MT_WRITE : MT_MULTI_WRITE;
	xfer->transactions = n;
	return n;
}

static int mt_i2c_transfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
			   int count)
{
	struct mt_i2c *i2c = i2c_get_adapdata(adap);
	struct mt_i2c_transfer xfer;
	struct i2c_msg *msg;
	int pos, i, n, ret;

	if (!count)
		return 0;
	if (!msgs || count < 0)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		msg = &msgs[i];
		if (!msg->addr || !msg->buf || msg->len > SZ_4K ||
		    msg->addr > ((msg->flags & I2C_M_TEN) ? 0x3ff : 0x7f))
			return -EINVAL;
		/* i2c-core-smbus.c computes PEC and leaves the flag set. */
		if (msg->flags & ~(I2C_M_RD | I2C_M_TEN | I2C_M_DMA_SAFE |
				   I2C_M_STOP | I2C_CLIENT_PEC))
			return -EOPNOTSUPP;
	}

	mutex_lock(&i2c->mutex);
	ret = mt_i2c_clock_enable(i2c);
	if (ret) {
		ret = -EBUSY;
		goto unlock;
	}
	for (pos = 0; pos < count; pos += n) {
		msg = &msgs[pos];
		n = mt_i2c_plan(msg, count - pos, &xfer);
		if (xfer.op != MT_READ) {
			for (i = 0; i < n && !(msg[i].flags & I2C_M_RD); i++)
				memcpy(i2c->buf + i * xfer.len,
				       msg[i].buf, xfer.len);
		}
		ret = mt_i2c_do_transfer(i2c, &xfer);
		if (ret)
			goto disable;
		if (xfer.op == MT_READ)
			memcpy(msg->buf, i2c->buf, xfer.len);
		else if (xfer.op == MT_WRITE_READ)
			memcpy(msg[1].buf, i2c->buf, xfer.aux);
	}
	ret = count;

disable:
	mt_i2c_clock_disable(i2c);
unlock:
	mutex_unlock(&i2c->mutex);
	return ret;
}

static u32 mt_i2c_functionality(struct i2c_adapter *adap)
{
	/* +cd8c7c returns 0x0eff000b. SMBus is emulated in i2c-core. */
	return I2C_FUNC_I2C | I2C_FUNC_10BIT_ADDR | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm mt_i2c_algorithm = {
	.master_xfer = mt_i2c_transfer,
	.functionality = mt_i2c_functionality,
};

/* No pin writes in the factory adapter. EH, PU and RSEL are diagnostics. */
static void mt_i2c_gpio_info(struct mt_i2c *i2c)
{
	struct device_node *np = i2c->dev->of_node;
	u32 base, size;

	of_property_read_u32(np, "scl-gpio-id", &i2c->scl_id);
	of_property_read_u32(np, "sda-gpio-id", &i2c->sda_id);
	if (of_property_read_u32(np, "gpio_start", &base) ||
	    of_property_read_u32(np, "mem_len", &size) ||
	    of_property_read_u32(np, "eh_cfg", &i2c->eh_cfg) ||
	    of_property_read_u32(np, "pu_cfg", &i2c->pu_cfg) ||
	    of_property_read_u32(np, "rsel_cfg", &i2c->rsel_cfg))
		return;

	if (size < sizeof(u32) || i2c->eh_cfg > size - sizeof(u32) ||
	    i2c->pu_cfg > size - sizeof(u32) ||
	    i2c->rsel_cfg > size - sizeof(u32) ||
	    ((base | i2c->eh_cfg | i2c->pu_cfg | i2c->rsel_cfg) & 3))
		return;
	i2c->gpio = devm_ioremap(i2c->dev, base, size);
}

static int mt_i2c_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct mt_i2c *i2c;
	struct resource *res;
	u32 id;
	int ret;

	i2c = devm_kzalloc(dev, sizeof(*i2c), GFP_KERNEL);
	if (!i2c)
		return -ENOMEM;
	i2c->dev = dev;
	i2c->compat = of_device_get_match_data(dev);
	if (!i2c->compat)
		return -ENODEV;

	i2c->speed = 100000;
	of_property_read_u32(np, "clock-frequency", &i2c->speed);
	if (of_property_read_u32(np, "id", &id) || id > 11 ||
	    of_property_read_u32(np, "clock-div", &i2c->clk_div) ||
	    !i2c->clk_div || i2c->clk_div > 8)
		return -EINVAL;
	i2c->push_pull = of_property_read_bool(np, "mediatek,use-push-pull");
	of_property_read_u32(np, "aed", &i2c->aed);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < MT_I2C_FEATURE + sizeof(u16))
		return -EINVAL;
	i2c->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(i2c->base))
		return PTR_ERR(i2c->base);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (!res || resource_size(res) < MT_DMA_RX_ADDR_HI + sizeof(u32))
		return -EINVAL;
	i2c->dma = devm_ioremap_resource(dev, res);
	if (IS_ERR(i2c->dma))
		return PTR_ERR(i2c->dma);

	mt_i2c_gpio_info(i2c);
	i2c->irq = platform_get_irq(pdev, 0);
	if (i2c->irq <= 0)
		return i2c->irq ? i2c->irq : -EINVAL;

	spin_lock_init(&i2c->lock);
	mutex_init(&i2c->mutex);
	init_completion(&i2c->done);

	ret = dma_set_mask(dev, DMA_BIT_MASK(36));
	if (ret)
		return ret;
	i2c->main_clk = devm_clk_get(dev, "main");
	if (IS_ERR(i2c->main_clk))
		return PTR_ERR(i2c->main_clk);
	i2c->dma_clk = devm_clk_get(dev, "dma");
	if (IS_ERR(i2c->dma_clk))
		return PTR_ERR(i2c->dma_clk);

	ret = mt_i2c_set_speed(i2c);
	if (ret)
		return ret;
	ret = mt_i2c_clock_enable(i2c);
	if (ret)
		return ret;
	ret = mt_i2c_init_hw(i2c);
	mt_i2c_clock_disable(i2c);
	if (ret)
		return ret;

	ret = devm_request_irq(dev, i2c->irq, mt_i2c_irq, IRQF_NO_SUSPEND,
			       "mt-i2c", i2c);
	if (ret)
		return ret;
	i2c->buf = dmam_alloc_coherent(dev, SZ_4K, &i2c->buf_dma, GFP_KERNEL);
	if (!i2c->buf)
		return -ENOMEM;

	i2c->adap.owner = THIS_MODULE;
	i2c->adap.algo = &mt_i2c_algorithm;
	i2c->adap.dev.parent = dev;
	i2c->adap.dev.of_node = np;
	i2c->adap.timeout = 2 * HZ;
	i2c->adap.retries = 1;
	i2c->adap.nr = id;
	strlcpy(i2c->adap.name, "mt-i2c", sizeof(i2c->adap.name));
	i2c_set_adapdata(&i2c->adap, i2c);
	platform_set_drvdata(pdev, i2c);

	/* Let i2c-core enumerate the available children of this exact node. */
	return i2c_add_numbered_adapter(&i2c->adap);
}

static int mt_i2c_remove(struct platform_device *pdev)
{
	struct mt_i2c *i2c = platform_get_drvdata(pdev);

	i2c_del_adapter(&i2c->adap);
	return 0;
}

static int __maybe_unused mt_i2c_suspend_noirq(struct device *dev)
{
	struct mt_i2c *i2c = dev_get_drvdata(dev);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&i2c->lock, flags);
	if (i2c->active)
		ret = -EBUSY;
	else
		i2c->suspended = true;
	spin_unlock_irqrestore(&i2c->lock, flags);
	return ret;
}

static int __maybe_unused mt_i2c_resume_noirq(struct device *dev)
{
	struct mt_i2c *i2c = dev_get_drvdata(dev);
	unsigned long flags;

	spin_lock_irqsave(&i2c->lock, flags);
	i2c->suspended = false;
	spin_unlock_irqrestore(&i2c->lock, flags);
	return 0;
}

static const struct dev_pm_ops mt_i2c_pm_ops = {
	SET_NOIRQ_SYSTEM_SLEEP_PM_OPS(mt_i2c_suspend_noirq, mt_i2c_resume_noirq)
};

static struct mt_i2c_compat i2c_common;

static const struct of_device_id mt_i2c_match[] = {
	{ .compatible = "mediatek,i2c", .data = &i2c_common },
	{ }
};

static struct platform_driver mt_i2c_driver = {
	.probe = mt_i2c_probe,
	.remove = mt_i2c_remove,
	.driver = {
		.name = "mt-i2c",
		.of_match_table = mt_i2c_match,
		.pm = &mt_i2c_pm_ops,
		.suppress_bind_attrs = true,
	},
};

/* +cd6d40. These are byte properties, except the big-endian u16 timing. */
static int __init mt_i2c_init(void)
{
	struct device_node *np;
	struct mt_i2c_compat *c = &i2c_common;

	np = of_find_compatible_node(NULL, NULL, "mediatek,i2c_common");
	if (!np)
		return -ENODEV;
	of_property_read_u8(np, "dma_support", &c->dma_support);
	of_property_read_u8(np, "fifo_support", &c->fifo_support);
	of_property_read_u8(np, "i2c_dma_handshake_rst", &c->handshake);
	of_property_read_u8(np, "set_dt_div", &c->set_dt_div);
	of_property_read_u8(np, "check_max_freq", &c->check_max_freq);
	of_property_read_u8(np, "set_ltiming", &c->set_ltiming);
	of_property_read_u8(np, "set_aed", &c->set_aed);
	of_property_read_u16(np, "ext_time_config", &c->ext_time_config);
	of_property_read_u8(np, "ver", &c->ver);
	of_property_read_u8(np, "dma_ver", &c->dma_ver);
	of_property_read_u8(np, "cnt_constraint", &c->cnt_constraint);
	of_property_read_u8(np, "control_irq_sel", &c->control_irq_sel);
	of_node_put(np);

	if (c->ver != 2 || c->dma_ver != 1 || c->dma_support != 3 ||
	    c->fifo_support != 1)
		return -ENODEV;

	return platform_driver_register(&mt_i2c_driver);
}
device_initcall(mt_i2c_init);
