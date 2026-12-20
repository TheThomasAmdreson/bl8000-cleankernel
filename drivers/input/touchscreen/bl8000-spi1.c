// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 MT6877 SPI1, CS0, mode 0, MSB first. Private, FIFO-only.
 * Factory Image +7f38f0..+7f5204. No probing by shared compatible,
 * bus registration, DMA, GPIO writes, pin changes or clock reparenting.
 */
#include <dt-bindings/clock/mt6877-clk.h>
#include <linux/bl8000-spi1.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/completion.h>
#include <linux/err.h>
#include <linux/gpio/driver.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/pm_qos.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/string.h>

#define SPI1_BASE	0x11010000
#define SPI1_SIZE	0x100
#define SPI1_GIC	204
#define SPI1_HZ		10000000U
#define SPI1_FIFO	32U

#define SPI_CFG0	0x00
#define SPI_CFG1	0x04
#define SPI_TX		0x10
#define SPI_RX		0x14
#define SPI_CMD		0x18
#define SPI_STATUS0	0x1c
#define SPI_PAD_SEL	0x24
#define SPI_CFG2	0x28

#define CMD_ACT		BIT(0)
#define CMD_RESUME	BIT(1)
#define CMD_RST		BIT(2)
#define CMD_PAUSE	BIT(4)
#define CMD_MSBF	(BIT(12) | BIT(13))
#define CMD_IE		(BIT(16) | BIT(17))
#define CMD_XFER	(CMD_MSBF | CMD_IE | CMD_PAUSE)
#define ST_FINISH	BIT(0)
#define ST_PAUSE	BIT(1)

struct spi1_packet {
	u8 tx[BL8000_SPI1_MAX_LEN];
	u8 rx[BL8000_SPI1_MAX_LEN];
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	const u8 *iram_tx;
	unsigned long expires;
#endif
	unsigned int len, pos, count;
	u32 cfg1;
	int result;
};

struct bl8000_spi1 {
	void __iomem *base;
	struct clk *clk;
	struct regmap *gpio;
	int irq;
	struct completion done;
	struct pm_qos_request latency;
	struct spi1_packet packet;
};

struct spi1_config {
	u32 cmd, cfg0, cfg1, cfg2;
};

/*
 * LK +2184..+235e uses gpio_init_default. Require the inherited mode 1
 * on GPIO182/183/184/185. Requesting the pins as GPIO would select mode 0.
 */
static int spi1_mux(struct regmap *gpio)
{
	unsigned int a, b;
	int ret;

	ret = regmap_read(gpio, 0x460, &a);
	if (!ret)
		ret = regmap_read(gpio, 0x470, &b);
	if (ret)
		return ret;
	return (a >> 24) == 0x11 && (b & 0xff) == 0x11 ? 0 : -ENOLINK;
}

/*
 * Image +7f50fc..+7f5188. The MT6765 match has enhanced timing.
 * The default chip config is zero, so setup, hold and idle are 2*t.
 * Keep the selected source. Reject truncation of the eight-bit idle time.
 */
static int spi1_timing(unsigned long rate, u32 *half)
{
	if (rate < SPI1_HZ || rate > 2UL * SPI1_HZ * 128)
		return -ERANGE;
	*half = DIV_ROUND_UP(rate, 2UL * SPI1_HZ);
	return 0;
}

/* Require an idle FIFO controller with no active commands, IE, DMA,
 * inverted chip select or incompatible SCK idle level.
 */
static int spi1_idle(void __iomem *base, struct spi1_config *save)
{
	save->cmd = readl(base + SPI_CMD);
	if (save->cmd & ~(GENMASK(15, 12) | GENMASK(6, 5)))
		return -EBUSY;
	if (readl(base + SPI_PAD_SEL))
		return -ENODEV;
	save->cfg0 = readl(base + SPI_CFG0);
	save->cfg1 = readl(base + SPI_CFG1);
	save->cfg2 = readl(base + SPI_CFG2);
	return 0;
}

/* Image +7f4a68..+7f4adc. Release CS and reset only this SPI engine. */
static int spi1_reset(void __iomem *base)
{
	writel(CMD_MSBF, base + SPI_CMD);
	writel(CMD_MSBF | CMD_RST, base + SPI_CMD);
	readl(base + SPI_CMD);
	writel(CMD_MSBF, base + SPI_CMD);
	if (readl(base + SPI_CMD) != CMD_MSBF || readl(base + SPI_PAD_SEL))
		return -EIO;
	readl(base + SPI_STATUS0);
	return 0;
}

/* Image +7f45e8..+7f4734, +7f4cbc..+7f4de0. A single packet per FIFO.
 * Unlike the initial vendor fill, never use total len beyond FIFO space.
 */
static void spi1_submit(struct bl8000_spi1 *bus)
{
	struct spi1_packet *p = &bus->packet;
	const u8 *tx = p->tx;
	unsigned int i;

#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	if (p->iram_tx)
		tx = p->iram_tx;
#endif
	p->count = min(p->len - p->pos, SPI1_FIFO);
	writel(p->cfg1 | ((p->count - 1) << 16), bus->base + SPI_CFG1);
	for (i = 0; i < p->count; i += 4) {
		u32 word = 0;

		memcpy(&word, tx + p->pos + i, min(p->count - i, 4U));
		writel(word, bus->base + SPI_TX);
	}
	writel(CMD_XFER | (p->pos ? CMD_RESUME : CMD_ACT),
	       bus->base + SPI_CMD);
}

/* Image +7f4b24..+7f4b4c and +7f4c1c..+7f4de0. STATUS0 acknowledges
 * the interrupt. Never continue a command if CS was released midway.
 */
static irqreturn_t spi1_irq(int irq, void *data)
{
	struct bl8000_spi1 *bus = data;
	struct spi1_packet *p = &bus->packet;
	u32 status = readl(bus->base + SPI_STATUS0);
	bool paused = status & ST_PAUSE;
	unsigned int i;

	if (!(status & (ST_PAUSE | ST_FINISH)))
		return IRQ_NONE;
	if (p->result != -EINPROGRESS)
		return IRQ_HANDLED;
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	/* A simultaneous FINISH and PAUSE cannot prove CS continuity. */
	if (p->iram_tx && (status & ST_FINISH))
		paused = false;
#endif
	if (!paused && p->pos + p->count != p->len) {
		p->result = -EPROTO;
		goto done;
	}

	for (i = 0; i < p->count; i += 4) {
		u32 word = readl(bus->base + SPI_RX);

#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
		/* Drain every word of RX, even during long TX-only blocks. */
		if (p->iram_tx)
			continue;
#endif
		memcpy(p->rx + p->pos + i, &word, min(p->count - i, 4U));
	}
	p->pos += p->count;
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	/* Do not let a stream of IRQs extend the whole-block deadline. */
	if (p->iram_tx && time_after_eq(jiffies, p->expires)) {
		p->result = -ETIMEDOUT;
		goto done;
	}
#endif
	if (p->pos < p->len) {
		spi1_submit(bus);
		return IRQ_HANDLED;
	}
	p->result = 0;
done:
	complete(&bus->done);
	return IRQ_HANDLED;
}

static int spi1_run(struct bl8000_spi1 *bus, const u8 *tx, u8 *rx,
		    unsigned int len, u32 half, unsigned long timeout)
{
	struct spi1_packet *p = &bus->packet;
	void __iomem *base = bus->base;
	struct spi1_config save;
	u32 cs = 2 * half - 1;
	unsigned long left;
	int ret;

	ret = spi1_idle(base, &save);
	if (ret)
		return ret;
	ret = spi1_reset(base);
	if (ret)
		return ret;

	/* +7f4118..+7f4238, +7f5160..+7f51f4. Tick delay is zero.
	 * Preserve the unmodified bits 28:26. PAD_SEL already equals CS0.
	 */
	p->cfg1 = (save.cfg1 & GENMASK(28, 26)) | cs;
	p->len = len;
	p->pos = 0;
	p->result = -EINPROGRESS;
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	p->iram_tx = rx ? NULL : tx;
	p->expires = jiffies + timeout;
#endif
	if (rx)
		memcpy(p->tx, tx, len);
	reinit_completion(&bus->done);

	writel((half - 1) * 0x10001, base + SPI_CFG2);
	writel(cs * 0x10001, base + SPI_CFG0);
	writel(CMD_XFER, base + SPI_CMD);
	spi1_submit(bus);
	/* A dedicated, level-high SPI1 IRQ. The descriptor stays masked
	 * while idle. Drain the handler before inspecting data, releasing
	 * CS, or gating the clock, including on timeout.
	 */
	enable_irq(bus->irq);
	left = wait_for_completion_timeout(&bus->done, timeout);
	disable_irq(bus->irq);
	ret = left ? p->result : -ETIMEDOUT;
	if (spi1_reset(base)) {
		ret = -EIO;
	} else {
		writel(save.cfg2, base + SPI_CFG2);
		writel(save.cfg0, base + SPI_CFG0);
		writel(save.cfg1, base + SPI_CFG1);
		writel(save.cmd, base + SPI_CMD);
		if (readl(base + SPI_CMD) != save.cmd)
			ret = -EIO;
	}
	if (!ret && rx)
		memcpy(rx, p->rx, len);
	memzero_explicit(p, sizeof(*p));
	return ret;
}

static int spi1_exchange(struct bl8000_spi1 *bus, const u8 *tx, u8 *rx,
			 unsigned int len, unsigned int timeout_ms)
{
	u32 half;
	int ret;

	ret = spi1_mux(bus->gpio);
	if (ret)
		return ret;
	ret = clk_rate_exclusive_get(bus->clk);
	if (ret)
		return ret;
	ret = clk_prepare_enable(bus->clk);
	if (ret)
		goto put_rate;
	ret = __clk_is_enabled(bus->clk) ?
		spi1_timing(clk_get_rate(bus->clk), &half) : -EIO;
	if (!ret) {
		unsigned long qos_us = rx ? 20000 + len * 8 / 10 :
					     timeout_ms * 1000UL;

		/* +7f4494..+7f44bc. Drop the vote early after completion. */
		pm_qos_update_request_timeout(&bus->latency, 500, qos_us);
		ret = spi1_run(bus, tx, rx, len, half,
			       msecs_to_jiffies(timeout_ms));
		pm_qos_update_request(&bus->latency, PM_QOS_DEFAULT_VALUE);
	}
	clk_disable_unprepare(bus->clk);
put_rate:
	clk_rate_exclusive_put(bus->clk);
	return ret;
}

int bl8000_spi1_xfer(struct bl8000_spi1 *bus, const u8 *tx, u8 *rx, size_t len)
{
	if (!bus || !tx || !rx || !len)
		return -EINVAL;
	if (len > BL8000_SPI1_MAX_LEN)
		return -EMSGSIZE;
	return spi1_exchange(bus, tx, rx, len, 20);
}

#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
/*
 * Image +caa944..+caaa74. One write per full, four-byte-aligned block,
 * including the stored CRC. No partial writes or per-FIFO CS releases.
 * The factory host has DMA. Our IRQ-driven FIFO substitution still needs
 * a hardware check of CS continuity and permissible inter-packet delays.
 */
int bl8000_spi1_iram_tx(struct bl8000_spi1 *bus, const u8 *data, size_t len)
{
	unsigned int us;
	u32 dest;

	if (!bus || !data)
		return -EINVAL;
	switch (len) {
	case 0x14000 + 5:	/* AP */
		dest = 0;
		break;
	case 0x2000 + 5:	/* DATA */
		dest = 0x20200;
		break;
	case 0x200 + 5:		/* TUNING */
		dest = 0x20000;
		break;
	default:
		return -EMSGSIZE;
	}
	if (data[0] != 0x82 || data[1] != 0x25 ||
	    ((u32)data[2] | (data[3] << 8) | (data[4] << 16)) != dest)
		return -EPROTO;

	/* Lab budget, not a sensor specification. spi1_timing() gives
	 * SCK >= 5 MHz. Allow 100 us per FIFO plus a single 20 ms margin.
	 * One deadline for the entire write: 408, 59 or 23 ms respectively.
	 */
	us = 20000U + DIV_ROUND_UP(len * 8U, 5U) +
	     DIV_ROUND_UP(len, SPI1_FIFO) * 100U;
	return spi1_exchange(bus, data, NULL, len, DIV_ROUND_UP(us, 1000U));
}
#endif

static int spi1_pio_match(struct gpio_chip *gc, void *data)
{
	return gc->of_node == data;
}

static int spi1_check_pads(void)
{
	struct device_node *pio = of_find_node_by_path("/pinctrl");
	struct gpio_chip *gc;
	unsigned int pin;

	if (!pio)
		return -ENODEV;
	gc = gpiochip_find(pio, spi1_pio_match);
	of_node_put(pio);
	if (!gc || gc->ngpio <= 185)
		return -ENODEV;
	for (pin = 182; pin <= 185; pin++)
		if (gpiochip_is_requested(gc, pin))
			return -EBUSY;
	return 0;
}

/* The display handoff already checks board, exact bus/CS addresses, pad,
 * child frequency, GPIO provider and pinctrl states. Check exclusive use,
 * the actual interrupt specifier and the sole clock we will touch.
 */
static bool spi1_wiring(struct device_node *np)
{
	struct of_phandle_args spec;
	struct device_node *tp;
	struct resource r;
	bool ok;

	if (!np || of_get_available_child_count(np) != 1 ||
	    of_property_count_u32_elems(np, "reg") != 4 ||
	    of_address_to_resource(np, 0, &r) ||
	    r.start != SPI1_BASE || resource_size(&r) != SPI1_SIZE ||
	    of_find_property(np, "cs-gpios", NULL) ||
	    of_find_property(np, "interrupts-extended", NULL) ||
	    of_property_count_u32_elems(np, "interrupts") != 3 ||
	    of_irq_parse_one(np, 0, &spec))
		return false;
	ok = of_device_is_compatible(spec.np, "arm,gic-v3") &&
	     spec.args_count == 3 && !spec.args[0] &&
	     spec.args[1] == SPI1_GIC && spec.args[2] == IRQ_TYPE_LEVEL_HIGH;
	of_node_put(spec.np);
	if (!ok || of_property_count_u32_elems(np, "clocks") != 6 ||
	    of_property_match_string(np, "clock-names", "spi-clk") != 2 ||
	    of_parse_phandle_with_args(np, "clocks", "#clock-cells", 2, &spec))
		return false;
	ok = spec.args_count == 1 && spec.args[0] == CLK_IFRAO_SPI1 &&
	     of_device_is_compatible(spec.np, "mediatek,mt6877-infracfg_ao") &&
	     !of_address_to_resource(spec.np, 0, &r) && r.start == 0x10001000 &&
	     resource_size(&r) == 0x1000;
	of_node_put(spec.np);
	if (!ok)
		return false;
	tp = of_find_node_by_path("/spi1@11010000/ilitek@0");
	ok = tp && tp->parent == np && of_device_is_available(tp) &&
	     !of_property_read_bool(tp, "spi-cpha") &&
	     !of_property_read_bool(tp, "spi-cpol") &&
	     !of_property_read_bool(tp, "spi-cs-high") &&
	     !of_property_read_bool(tp, "spi-lsb-first") &&
	     !of_property_read_bool(tp, "spi-no-cs") &&
	     !of_property_read_bool(tp, "spi-tx-bus-width") &&
	     !of_property_read_bool(tp, "spi-rx-bus-width") &&
	     !of_property_read_bool(tp, "spi-3wire");
	of_node_put(tp);
	return ok;
}

static int spi1_claim(struct bl8000_spi1 *bus, struct device_node *np)
{
	struct platform_device *pdev = of_find_device_by_node(np);
	struct irq_data *d;
	int ret = -EBUSY;

	if (!pdev)
		return -ENODEV;
	device_lock(&pdev->dev);
	if (pdev->dev.driver)
		goto out;
	bus->irq = platform_get_irq(pdev, 0);
	if (bus->irq <= 0) {
		ret = bus->irq ?: -ENXIO;
		goto out;
	}
	d = irq_get_irq_data(bus->irq);
	if (!d || irqd_to_hwirq(d) != SPI1_GIC + 32 ||
	    irqd_get_trigger_type(d) != IRQ_TYPE_LEVEL_HIGH) {
		ret = -ENXIO;
		goto out;
	}
	bus->base = of_io_request_and_map(np, 0, "bl8000-spi1");
	ret = PTR_ERR_OR_ZERO(bus->base);
out:
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

static void spi1_unmap(struct bl8000_spi1 *bus)
{
	iounmap(bus->base);
	release_mem_region(SPI1_BASE, SPI1_SIZE);
}

struct bl8000_spi1 *bl8000_spi1_open(void)
{
	struct regmap *gpio = bl8000_touch_gpio_map();
	struct device_node *np;
	struct bl8000_spi1 *bus;
	struct spi1_config save;
	u32 half;
	int ret;

	if (!gpio)
		return ERR_PTR(-ENODEV);
	ret = spi1_check_pads();
	if (!ret)
		ret = spi1_mux(gpio);
	if (ret)
		return ERR_PTR(ret);
	bus = kzalloc(sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return ERR_PTR(-ENOMEM);
	bus->gpio = gpio;
	init_completion(&bus->done);
	np = of_find_node_by_path("/spi1@11010000");
	ret = -ENODEV;
	if (!spi1_wiring(np))
		goto free_bus;
	ret = spi1_claim(bus, np);
	if (ret)
		goto free_bus;
	bus->clk = of_clk_get(np, 2);
	if (IS_ERR(bus->clk)) {
		ret = PTR_ERR(bus->clk);
		goto unmap;
	}
	ret = clk_prepare_enable(bus->clk);
	if (ret)
		goto put_clk;
	ret = __clk_is_enabled(bus->clk) ?
		spi1_timing(clk_get_rate(bus->clk), &half) : -EIO;
	if (!ret)
		ret = spi1_idle(bus->base, &save);
	if (!ret)
		ret = request_irq(bus->irq, spi1_irq, IRQF_NO_THREAD,
				  "bl8000-spi1", bus);
	if (!ret)
		disable_irq(bus->irq);
	clk_disable_unprepare(bus->clk);
	if (ret)
		goto put_clk;
	pm_qos_add_request(&bus->latency, PM_QOS_CPU_DMA_LATENCY,
			   PM_QOS_DEFAULT_VALUE);
	of_node_put(np);
	return bus;
put_clk:
	clk_put(bus->clk);
unmap:
	spi1_unmap(bus);
free_bus:
	of_node_put(np);
	kfree(bus);
	return ERR_PTR(ret);
}

void bl8000_spi1_close(struct bl8000_spi1 *bus)
{
	if (!bus)
		return;
	free_irq(bus->irq, bus);
	pm_qos_remove_request(&bus->latency);
	clk_put(bus->clk);
	spi1_unmap(bus);
	kfree(bus);
}
