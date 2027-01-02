// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 MediaTek Inc.
 * BL8000 CONNSYS power-on sequence, MT6877 and MT6635. Derived from
 * platform/mt6877/{mt6877_pos,mt6877_consys_reg}.c and the CODA fields,
 * verified against BL8000 conninfra.ko. First/last Wi-Fi user only.
 */
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/gpio/driver.h>
#include <linux/mfd/syscon.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/mt6877-emi.h>
#include <linux/soc/mediatek/mt6877-md-power.h>

#include "mt6877.h"

#define CN_IP_VERSION		0x02060002
#define CN_SPM_PWR		0xe04
#define CN_SPM_STA		0xef0
#define CN_SPM_STA2		0xef4
#define CN_PROTECT		0x228
#define CN_PROTECT_RX		BIT(19)
#define CN_PROTECT_TX		BIT(13)
#define CN_PINS_FIRST		196
#define CN_PINS_COUNT		11
#define CN_SEMA_RF		12
#define CN_SEMA_STATUS		23
#define CN_WF_CTRL2		BIT(12)
#define CN_PD_PU		(BIT(14) | BIT(9))
#define CN_DRV			GENMASK(29, 27)

static const struct {
	u32 start, len;
} banks[CN_BANKS] = {
	[CN_RGU]	= { 0x18000000, 0x0470 },
	[CN_CFG]	= { 0x18001000, 0x0658 },
	[CN_CK]		= { 0x18009000, 0x0a08 },
	[CN_BUS]	= { 0x1800e000, 0x03d8 },
	[CN_HOST]	= { 0x18060000, 0x0460 },
	[CN_INFRA]	= { 0x10001000, 0x0fb8 },
	[CN_GPIO]	= { 0x10005000, 0x0718 },
	[CN_SPM]	= { 0x10006000, 0x0fb0 },
	[CN_TOPRGU]	= { 0x10007000, 0x051c },
	[CN_SLEEP]	= { 0x18005000, 0x0204 },
	[CN_SW]		= { 0x18052800, 0x1000 },
	[CN_AFE]	= { 0x18003000, 0x0128 },
	[CN_SEMA]	= { 0x18070000, 0x8004 },
	[CN_SPI]	= { 0x18004000, 0x022c },
	[CN_IO]		= { 0x11ea0000, 0x0a14 },
	[CN_THERM]	= { 0x18002000, 0x002c },
	[CN_BCRM]	= { 0x1802e000, 0x004c },
};

static inline void cn_write(void __iomem *addr, u32 value)
{
	writel(value, addr);
	mb();
}

static inline void cn_field(void __iomem *addr, u32 mask, u32 bits)
{
	cn_write(addr, (readl(addr) & ~mask) | (bits & mask));
}

static inline void cn_set(void __iomem *addr, u32 bits)
{
	cn_field(addr, bits, bits);
}

static inline void cn_clear(void __iomem *addr, u32 bits)
{
	cn_field(addr, bits, 0);
}

static bool cn_matches(struct device_node *np, const char *compat, u32 addr)
{
	struct resource res;

	return np && of_device_is_available(np) &&
	       of_device_is_compatible(np, compat) &&
	       !of_address_to_resource(np, 0, &res) && res.start == addr &&
	       resource_size(&res) == SZ_4K;
}

static int cn_gpio_match(struct gpio_chip *gc, void *data)
{
	return gc->of_node == data && gc->parent && gc->parent->of_node == data;
}

static int cn_gpio_provider(struct mt6877_conn *c)
{
	struct device_node *np, *gpio, *io;
	struct gpio_chip *gc;
	int ret = -ENODEV;

	np = of_find_node_by_path("/pinctrl");
	if (!np || !of_device_is_available(np) ||
	    !of_device_is_compatible(np, "mediatek,mt6877-pinctrl"))
		goto out;
	gpio = of_parse_phandle(np, "reg_bases", 0);
	io = of_parse_phandle(np, "reg_bases", 7);
	if (cn_matches(gpio, "mediatek,gpio", banks[CN_GPIO].start) &&
	    cn_matches(io, "mediatek,iocfg_rt", banks[CN_IO].start)) {
		ret = -EPROBE_DEFER;
		gc = gpiochip_find(np, cn_gpio_match);
		/* The provider also has 17 EINT-only descriptors. GPIO
		 * ranges cover 0..208. All eleven lines here are real.
		 */
		if (gc && gc->base >= 0 && gc->ngpio == 226 &&
		    device_link_add(c->dev, gc->parent, DL_FLAG_AUTOREMOVE_CONSUMER)) {
			c->gpio = gc->base + CN_PINS_FIRST;
			ret = 0;
		}
	}
	of_node_put(gpio);
	of_node_put(io);
out:
	of_node_put(np);
	return ret;
}

static int cn_clock_provider(struct mt6877_conn *c)
{
	struct device_node *node = c->dev->of_node;
	struct of_phandle_args clk;
	int ret;

	if (of_property_count_u32_elems(node, "clocks") != 2 ||
	    of_property_match_string(node, "clock-names", "conn") != 0 ||
	    of_parse_phandle_with_args(node, "clocks", "#clock-cells", 0, &clk))
		return -ENODEV;
	ret = -EXDEV;
	if (clk.args_count == 1 && clk.args[0] == 7 &&
	    cn_matches(clk.np, "mediatek,mt6877-scpsys", banks[CN_SPM].start))
		ret = 0;
	of_node_put(clk.np);
	if (ret)
		return ret;
	c->pg = devm_clk_get(c->dev, "conn");
	if (IS_ERR(c->pg))
		return PTR_ERR(c->pg);
	if (!c->pg || strcmp(__clk_get_name(c->pg), "PG_CONN"))
		return -EXDEV;
	return 0;
}

int mt6877_conn_map(struct mt6877_conn *c)
{
	struct device_node *node = c->dev->of_node, *np;
	struct reserved_mem *mem;
	struct resource r;
	unsigned int i;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877") ||
	    !of_device_is_available(node) || node->phandle != 0x181 ||
	    of_property_count_u32_elems(node, "reg") != 4 * CN_BANKS ||
	    of_property_count_u32_elems(node, "memory-region") != 1 ||
	    of_find_property(node, "pinctrl-names", NULL) ||
	    of_find_property(node, "tcxo_support", NULL))
		return -ENODEV;
	ret = cn_clock_provider(c);
	if (ret)
		return ret;
	ret = cn_gpio_provider(c);
	if (ret)
		return ret;
	np = of_find_node_by_path("/srclken@1000f800");
	if (cn_matches(np, "mediatek,srclken", 0x1000f800))
		c->src = devm_ioremap(c->dev, 0x1000f804, 4);
	of_node_put(np);
	if (!c->src)
		return -ENODEV;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-wdt");
	if (cn_matches(np, "mediatek,toprgu", banks[CN_TOPRGU].start))
		c->toprgu = syscon_node_to_regmap(np);
	of_node_put(np);
	if (IS_ERR_OR_NULL(c->toprgu))
		return c->toprgu ? PTR_ERR(c->toprgu) : -ENODEV;

	/* The factory maps the full 16 KiB at +0x13094. CN_SW is its
	 * software-control subrange. Map it only once. TOPRGU is shared.
	 */
	c->sysram = devm_ioremap(c->dev, 0x18050000, SZ_16K);
	c->timeout = devm_ioremap(c->dev, 0x1800f000, 0x10);
	if (!c->sysram || !c->timeout)
		return -ENOMEM;
	for (i = 0; i < CN_BANKS; i++) {
		if (of_address_to_resource(node, i, &r) ||
		    r.start != banks[i].start || resource_size(&r) != banks[i].len)
			return -EXDEV;
		if (i == CN_TOPRGU)
			continue;
		if (i == CN_SW)
			c->base[i] = c->sysram + 0x2800;
		else
			c->base[i] = devm_ioremap(c->dev, r.start, resource_size(&r));
		if (!c->base[i])
			return -ENOMEM;
	}
	np = of_parse_phandle(node, "memory-region", 0);
	if (!np || np->phandle != 0x99 ||
	    !of_device_is_compatible(np, "mediatek,consys-reserve-memory") ||
	    !of_property_read_bool(np, "no-map") ||
	    of_property_read_bool(np, "reusable")) {
		of_node_put(np);
		return -EINVAL;
	}
	mem = of_reserved_mem_lookup(np);
	of_node_put(np);
	if (!mem || !mem->base || mem->size != 0x780000)
		return -ENODEV;
	c->emi = mem->base;
	c->size = mem->size;
	ret = mt6877_conn_emi_claim(c);
	if (ret)
		return ret;
	return mt6877_emi_protect_conn(c->emi, c->size);
}

/* CCF has a void unprepare callback. A failed isolation handshake must
 * keep its rails, mux and XO vote. Use only AP registers while off.
 */
static int cn_pg_state(struct mt6877_conn *c)
{
	void __iomem *spm = c->base[CN_SPM];
	u32 a = readl(spm + CN_SPM_STA);
	u32 b = readl(spm + CN_SPM_STA2);
	u32 con = readl(spm + CN_SPM_PWR);

	if (a == U32_MAX || b == U32_MAX || con == U32_MAX)
		return -EIO;
	if ((a ^ b) & BIT(1))
		return -EAGAIN;
	if (a & BIT(1))
		return (con & GENMASK(4, 0)) == 0xd ? 1 : -EAGAIN;
	return (con & GENMASK(3, 2)) ? -EAGAIN : 0;
}

static int cn_protect(struct mt6877_conn *c)
{
	u32 r;

	if (cn_pg_state(c) != 1)
		return CONNINFRA_INFRA_BUS_HANG;
	r = readl(c->base[CN_INFRA] + CN_PROTECT);
	if (r & CN_PROTECT_TX)
		return CONNINFRA_AP2CONN_TX_SLP_PROT_ERR;
	if (r & CN_PROTECT_RX)
		return CONNINFRA_AP2CONN_RX_SLP_PROT_ERR;
	return 0;
}

/* .text+0x12a30. Caller serialises the clock-detect pulse against
 * domain shutdown. Do not spend milliseconds in an IRQ if a clock is
 * missing. Power-on uses the full bounded retry interval separately.
 */
int mt6877_conn_bus_status(struct mt6877_conn *c)
{
	void __iomem *host = c->base[CN_HOST];
	int ret = cn_protect(c);
	u32 clocks, irq;

	if (ret)
		return ret;
	cn_set(host, BIT(0));
	udelay(20);
	clocks = readl(host);
	irq = readl(host + 0x2d4);
	if (irq == U32_MAX || !(irq & BIT(0)))
		return CONNINFRA_INFRA_BUS_HANG_IRQ;
	if (clocks == U32_MAX || (clocks & 6) != 6 ||
	    readl(c->base[CN_CFG]) != CN_IP_VERSION)
		return CONNINFRA_AP2CONN_CLK_ERR;
	return 0;
}

static int cn_check_ip(struct mt6877_conn *c)
{
	int i;

	/* +0x12d08 checks the IP version before the timeout detector
	 * has been configured. A runtime bus-hang IRQ check belongs
	 * to the client phase only.
	 */
	for (i = 0; i < 10; i++) {
		if (!cn_protect(c) && readl(c->base[CN_CFG]) == CN_IP_VERSION)
			return 0;
		msleep(1);
	}
	return -ETIMEDOUT;
}

static void cn_free_pins(struct mt6877_conn *c)
{
	while (c->requested) {
		c->requested--;
		devm_gpio_free(c->dev, c->gpio + c->requested);
	}
}

/* +0x12e78. Use the MT6877 MODE write-enable aliases (Image
 * +0x60eb98) to avoid a read/modify/write race with unrelated pins.
 * No firmware/profile on this board selects the external TCXO.
 */
static int cn_interface(struct mt6877_conn *c, bool on)
{
	void __iomem *gpio = c->base[CN_GPIO], *io = c->base[CN_IO];
	u32 m24 = on ? 0x11110000 : 0, m25 = on ? 0x01111111 : 0;
	unsigned int i;
	int ret;

	if (on) {
		/* In particular GPIO203/204 have a second, UFS, mux. Do
		 * not steal any active non-CONNSYS function or GPIO owner.
		 */
		u32 a = readl(gpio + 0x480);
		u32 b = readl(gpio + 0x490);
		u32 restore_a = 0, restore_b = 0;

		if ((a & 0x66660000) || (b & 0x06666666))
			return -EBUSY;
		for (i = 0; i < CN_PINS_COUNT; i++) {
			ret = devm_gpio_request(c->dev, c->gpio + i, "mt6877-conn");
			if (ret) {
				/* GPIO request itself sets mux 0. Restore only
				 * the successfully claimed nibbles on failure.
				 */
				if (restore_a)
					cn_write(gpio + 0x48c,
						 restore_a | (a & (restore_a >> 3)));
				if (restore_b)
					cn_write(gpio + 0x49c,
						 restore_b | (b & (restore_b >> 3)));
				cn_free_pins(c);
				return ret;
			}
			if (i < 4)
				restore_a |= BIT(19 + i * 4);
			else
				restore_b |= BIT(3 + (i - 4) * 4);
			c->requested++;
		}
		c->drive = readl(io) & CN_DRV;
		c->pin_dir = readl(gpio + 0x60) & CN_WF_CTRL2;
		c->pin_out = readl(gpio + 0x160) & CN_WF_CTRL2;
		c->pins = true;
	} else {
		/* Restore the temporary 26 MHz strap before returning
		 * GPIO204 to the GPIO bank.
		 */
		cn_write(gpio + (c->pin_out ? 0x164 : 0x168), CN_WF_CTRL2);
		cn_write(gpio + (c->pin_dir ? 0x64 : 0x68), CN_WF_CTRL2);
	}
	cn_write(gpio + 0x48c, m24 | 0x88880000);
	cn_write(gpio + 0x49c, m25 | 0x08888888);
	if ((readl(gpio + 0x480) & 0x77770000) != m24 ||
	    (readl(gpio + 0x490) & 0x07777777) != m25)
		return -EIO;
	if (on) {
		cn_write(io + 8, CN_DRV);
		cn_write(io + 0x78, CN_PD_PU);
		cn_write(io + 0x94, CN_PD_PU);
	} else {
		cn_write(io + 0x98, CN_PD_PU);
		cn_write(io + 0x74, CN_PD_PU);
		cn_write(io + 8, CN_DRV);
		cn_write(io + 4, c->drive);
	}
	if ((readl(io) & CN_DRV) != (on ? 0 : c->drive) ||
	    (readl(io + 0x70) & CN_PD_PU) != (on ? 0 : CN_PD_PU) ||
	    (readl(io + 0x90) & CN_PD_PU) != (on ? CN_PD_PU : 0))
		return -EIO;
	if (!on) {
		c->pins = false;
		cn_free_pins(c);
	}
	return 0;
}

/* .text+0x12bc8, +0x13054. The modem remap is optional and has no
 * authorised, live MD share here. Never manufacture one from its base.
 */
static int cn_d_die(struct mt6877_conn *c)
{
	void __iomem *host = c->base[CN_HOST], *rgu = c->base[CN_RGU];
	void __iomem *bus = c->base[CN_BUS];
	u32 mask = GENMASK(19, 0), emi = c->emi >> 16;

	cn_field(host + 0x1c4, mask, emi);
	cn_field(host + 0x1d4, mask, 0x1000);
	cn_field(host + 0x1d8, mask, 0x1000);
	cn_field(host + 0x1dc, mask, 0x1000);
	if ((readl(host + 0x1c4) & mask) != emi ||
	    (readl(host + 0x1d4) & mask) != 0x1000 ||
	    (readl(host + 0x1d8) & mask) != 0x1000 ||
	    (readl(host + 0x1dc) & mask) != 0x1000)
		return -EIO;
	dev_info(c->dev, "BL8000 conn EMI remap: base=%#x windows=%#x,%#x,%#x\n",
		 readl(host + 0x1c4) & mask, readl(host + 0x1d4) & mask,
		 readl(host + 0x1d8) & mask, readl(host + 0x1dc) & mask);

	/* On a verified cold start only. The 16 KiB local SYSRAM is
	 * neither the reserved AP memory nor the Wi-Fi DMA pool.
	 */
	memset_io(c->sysram, 0, SZ_16K);
	mb();
	cn_write(bus + 0x360, 0x04000000);
	cn_write(bus + 0x364, 0x43ffffff);
	cn_write(c->base[CN_SW] + 0x20, readl(c->base[CN_CFG] + 0x20));
	cn_write(rgu + 0x50, 0);
	cn_write(rgu + 0x54, 1);
	cn_write(rgu + 0x70, 0);
	cn_write(rgu + 0x74, 1);
	cn_write(c->base[CN_SW] + 0x38, 3); /* BL8000 build mode, +0x1319c */
	return 0;
}

/* These are command addresses in the shared WT sleep engine. Loading
 * the common address table never requests power for any other radio.
 * Wi-Fi uses both bands and the non-BT-only background sequence.
 */
static void cn_sleep_engine(struct mt6877_conn *c)
{
	static const u16 bg_addr[] = {
		0xa03c, 0xa03c, 0xaa18, 0xaa18, 0xa0c8, 0xaa00, 0xa0b4, 0xa34c,
	};
	static const u32 bg_on[] = {
		0, 0, 0x74e0fff5, 0x76e8fff5, 0, 0xffffffff, 0x19, 0x00010400,
	};
	static const u32 bg_off[] = {
		0x57400000, 0x57400000, 0x44e0fff5, 0x44e0fff5,
		1, 0, 0x00040019, 0x00410440,
	};
	void __iomem *slp = c->base[CN_SLEEP];
	unsigned int i;

	cn_field(slp + 0x70, 0x00000fff, 0xa04);
	cn_field(slp + 0x70, 0x0fff0000, 0xaf40000);
	cn_field(slp + 0x74, 0x00000fff, 0x090);
	cn_field(slp + 0x74, 0x0fff0000, 0x0a00000);
	cn_field(slp + 0x78, 0x00000fff, 0x08c);
	cn_field(slp + 0x78, 0x0fff0000, 0x09c0000);
	cn_field(slp + 0x7c, 0xfff, 0xa08);
	cn_field(slp + 0x80, 0xfff, 0x094);
	cn_field(slp + 0x84, 0xfff, 0x02c);
	cn_field(slp + 0x88, 0x00000fff, 0xa0c);
	cn_field(slp + 0x88, 0x0fff0000, 0xafc0000);
	cn_field(slp + 0x8c, 0xfff, 0x0f0);
	cn_field(slp + 0x90, 0xfff, 0x0f4);
	cn_field(slp + 0x94, 0xfff, 0x0fc);
	cn_field(slp + 0x98, 0xfff, 0x0f8);
	cn_field(slp + 4, 0x1f, 8);
	for (i = 0; i < ARRAY_SIZE(bg_addr); i++)
		cn_field(slp + 0x10 + 4 * i, 0xffff, bg_addr[i]);
	for (i = 0; i < ARRAY_SIZE(bg_on); i++)
		cn_write(slp + 0x30 + 4 * i, bg_on[i]);
	for (i = 0; i < ARRAY_SIZE(bg_off); i++)
		cn_write(slp + 0x50 + 4 * i, bg_off[i]);
}

/* Only this process-context power sequence is an AP RF-SPI client.
 * M2 ownership is a read-to-acquire operation. Never release someone
 * else's semaphore on timeout. IRQ code only reads the bus detector.
 */
static int cn_take(struct mt6877_conn *c, u32 sema)
{
	unsigned int i;
	u32 v;

	for (i = 0; i < 1000; i++) {
		v = readl(c->base[CN_SEMA] + 0x2000 + 4 * sema);
		if (v == U32_MAX)
			return -EIO;
		if (v & BIT(0))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static void cn_give(struct mt6877_conn *c, u32 sema)
{
	cn_write(c->base[CN_SEMA] + 0x2200 + 4 * sema, 1);
}

static int cn_idle(void __iomem *reg, u32 busy, unsigned int delay_us)
{
	unsigned int i;

	for (i = 0; i <= 100; i++) {
		if (!(readl(reg) & busy))
			return 0;
		udelay(delay_us);
	}
	return -ETIMEDOUT;
}

static int cn_top_clock(struct mt6877_conn *c, bool on)
{
	void __iomem *clk = c->base[CN_SLEEP] + 0x120;

	cn_field(clk, BIT(0), on);
	return cn_idle(clk, BIT(1), 5);
}

/* SYS_SPI_TOP only, no public RF-SPI API. */
static int cn_rf(struct mt6877_conn *c, u16 reg, u32 tx, u32 *rx)
{
	void __iomem *spi = c->base[CN_SPI];
	int ret;

	ret = cn_idle(spi, BIT(5), 50);
	if (ret)
		return ret;
	cn_write(spi + 0x50, (rx ? 0xb000 : 0xa000) | reg);
	cn_write(spi + 0x54, tx);
	udelay(1);
	ret = cn_idle(spi, BIT(5), 50);
	if (!ret && rx)
		*rx = readl(spi + 0x58);
	return ret;
}

static int cn_rf_field(struct mt6877_conn *c, u16 reg, u32 mask, u32 bits)
{
	u32 v;
	int ret = cn_rf(c, reg, 0, &v);

	if (ret)
		return ret;
	return cn_rf(c, reg, (v & ~mask) | (bits & mask), NULL);
}

/* Factory A-die thermal trim, row 0 only. The controller's read strobe
 * and valid bit are at 30 and 29. Mirror only into the specified
 * on-chip SW block. No raw data leaves this path.
 */
static int cn_trim(struct mt6877_conn *c)
{
	unsigned int i;
	u32 v, cal = 0;
	int ret;

	ret = cn_rf_field(c, 0x108, BIT(30), 0);
	if (ret)
		return ret;
	ret = cn_rf_field(c, 0x108, 0x43ff00c0, BIT(30));
	if (ret)
		return ret;
	for (i = 0; ; i++) {
		ret = cn_rf(c, 0x108, 0, &v);
		if (ret)
			return ret;
		if (!(v & BIT(30)))
			break;
		if (i == 70)
			return -ETIMEDOUT;
		udelay(30);
	}
	ret = cn_rf(c, 0x108, 0, &v);
	if (ret)
		return ret;
	if (v & BIT(30))
		return -EBUSY;
	if (!(v & BIT(29)))
		return 0; /* Factory leaves analog defaults in this case. */
	for (i = 0; i < 4; i++) {
		ret = cn_rf(c, 0x130 + 4 * i, 0, &v);
		if (ret)
			return ret;
		cn_write(c->base[CN_SW] + 0x04 + 4 * i, v);
		if (i == 1)
			cal = v;
	}
	if (cal & BIT(7)) {
		ret = cn_rf_field(c, 0x034, GENMASK(15, 12), (cal >> 3) << 12);
		if (!ret)
			ret = cn_rf_field(c, 0x038, GENMASK(25, 23), cal << 23);
		if (ret)
			return ret;
	}
	if (cal & BIT(15))
		return cn_rf_field(c, 0x038, GENMASK(27, 26), (cal >> 13) << 26);
	return 0;
}

static int cn_analog(struct mt6877_conn *c, u32 *chip)
{
	u32 id;
	int ret;

	ret = cn_rf(c, 0x02c, 0, &id);
	if (ret)
		return ret;
	/* Only IDs with an explicit XTAL configuration at +0x14aa4. */
	if (id != 0x66358a00 && id != 0x66358a10 && id != 0x66358a11)
		return -ENODEV;
	*chip = id;
	cn_write(c->base[CN_SW], id);
	ret = cn_rf(c, 0x064, 0x7700, NULL);
	if (!ret)
		ret = cn_rf(c, 0x0bc, 0x21, NULL);
	if (ret)
		return ret;
	cn_clear(c->base[CN_SPI] + 0x0c, BIT(15));
	cn_clear(c->base[CN_SPI] + 0x0c, 0xff);
	cn_write(c->base[CN_THERM] + 0x18, 0x50305a00);
	ret = cn_trim(c);
	if (!ret)
		ret = cn_rf(c, 0x070, 0x80000000, NULL);
	if (!ret)
		ret = cn_rf(c, 0x380, 0x000e8002, NULL);
	if (!ret)
		ret = cn_rf(c, 0x390, 0x000e8002, NULL);
	if (!ret)
		ret = cn_rf(c, 0xa18, 0xf6e8fff5, NULL);
	if (!ret)
		ret = cn_rf(c, 0xa1c, id == 0x66358a00 ?
			    0xd5555fff : 0x55555fff, NULL);
	if (!ret)
		ret = cn_rf(c, 0x384, 0x2008, NULL);
	if (!ret)
		ret = cn_rf(c, 0x394, 0x2008, NULL);
	return ret;
}

static int cn_a_die(struct mt6877_conn *c, u32 *chip)
{
	void __iomem *gpio = c->base[CN_GPIO];
	int ret;

	/* MT6635 26 MHz strap, temporarily GPIO204 while sampling. */
	cn_write(gpio + 0x064, CN_WF_CTRL2);
	cn_write(gpio + 0x164, CN_WF_CTRL2);
	cn_write(gpio + 0x49c, 0x80000);
	if (!(readl(gpio + 0x60) & CN_WF_CTRL2) ||
	    !(readl(gpio + 0x160) & CN_WF_CTRL2) ||
	    (readl(gpio + 0x490) & 0x70000))
		return -EIO;
	ret = cn_top_clock(c, true);
	if (!ret) {
		cn_set(c->base[CN_CFG] + 0x30, BIT(0));
		ret = cn_take(c, CN_SEMA_RF);
		if (!ret) {
			ret = cn_analog(c, chip);
			cn_give(c, CN_SEMA_RF);
		}
	}
	cn_write(gpio + 0x49c, 0x90000);
	if (!ret && (readl(gpio + 0x490) & 0x70000) != 0x10000)
		ret = -EIO;
	if (ret)
		cn_top_clock(c, false);
	/* +0x137c4 leaves TOP enabled through DACK and PLL setup. */
	return ret;
}

static int cn_wbg_and_pll(struct mt6877_conn *c)
{
	static const u8 tx[] = { 0x58, 0x78, 0x94 };
	void __iomem *afe = c->base[CN_AFE];
	unsigned int i;
	int ret;

	/* Shared on-chip DACK calibration, +0x146ac. This must run
	 * on the three WBG paths as a unit before the PLL defaults.
	 */
	cn_set(afe, BIT(0));
	udelay(60);
	cn_clear(afe, BIT(0));
	for (i = 0; i < ARRAY_SIZE(tx); i++)
		cn_clear(afe + tx[i], GENMASK(25, 22));
	cn_set(afe + 8, BIT(21));
	udelay(30);
	cn_set(afe + 8, BIT(20));
	udelay(60);
	cn_set(afe, BIT(21));
	cn_set(afe, BIT(20));
	cn_set(afe, BIT(19));
	udelay(800);
	cn_clear(afe, BIT(21));
	cn_clear(afe, BIT(20));
	cn_clear(afe, BIT(19));
	cn_clear(afe + 8, BIT(21));
	cn_clear(afe + 8, BIT(20));
	for (i = 0; i < ARRAY_SIZE(tx); i++)
		cn_field(afe + tx[i], GENMASK(25, 22), 4 << 22);

	ret = cn_take(c, CN_SEMA_RF);
	if (ret)
		return ret;
	ret = cn_rf(c, 0x070, 5, NULL);
	cn_give(c, CN_SEMA_RF);
	if (ret)
		return ret;

	/* +0x149c0 programs what a later PLL request means. It does
	 * not power any radio. SYSRAM radio_status below is Wi-Fi only.
	 */
	cn_field(afe + 0xf4, 0x7fff7fff, 0x03140521);
	cn_field(afe + 4, 0xc0, 0x40);
	cn_field(afe + 4, 0x03, 0x03);
	cn_field(afe + 4, 0x0c, 0x04);
	cn_field(afe + 4, 0x30000, 0x30000);
	cn_field(afe + 0xc, 0x78000, 0xd << 15);
	return 0;
}

static int cn_status(struct mt6877_conn *c)
{
	void __iomem *reg = c->base[CN_SW] + 0x34;
	int ret;

	ret = cn_take(c, CN_SEMA_STATUS);
	if (ret)
		return ret;
	if (readl(reg) & GENMASK(3, 0))
		ret = -EBUSY;
	else {
		cn_set(reg, BIT(CONNDRV_TYPE_WIFI));
		if ((readl(reg) & GENMASK(3, 0)) != BIT(CONNDRV_TYPE_WIFI))
			ret = -EIO;
	}
	cn_give(c, CN_SEMA_STATUS);
	return ret;
}

static int cn_xtal(struct mt6877_conn *c, u32 chip)
{
	int ret, off;

	if (readl(c->base[CN_SW]) != chip)
		return -EIO;
	ret = cn_top_clock(c, true);
	if (!ret)
		ret = cn_take(c, CN_SEMA_RF);
	if (!ret) {
		/* Non-BT-only tables at .rodata+0xad78 and +0xada8. */
		ret = cn_rf_field(c, 0xa18, 0xc180, 0xc180);
		if (!ret)
			ret = cn_rf_field(c, 0xa1c, 0xf0ff0080,
					  chip == 0x66358a00 ? 0xd0550080 : 0x50550080);
		cn_give(c, CN_SEMA_RF);
	}
	off = cn_top_clock(c, false);
	return ret ? ret : off;
}

static void cn_oscillator(struct mt6877_conn *c)
{
	void __iomem *cfg = c->base[CN_CFG];
	unsigned int i;

	cn_field(cfg + 0x200, 0xf000, 0x1000);
	if (c->rc) {
		/* Timings for the four hardware request lines, +0x14e80.
		 * Leave requests to the HW sequencer.
		 */
		for (i = 0x390; i <= 0x3c0; i += 0x10) {
			cn_write(cfg + i + 4, 0x02080706);
			cn_clear(cfg + i, BIT(15));
		}
		cn_set(cfg + 0x388, BIT(3));
		udelay(30);
		for (i = 0; i <= 2; i++)
			cn_set(cfg + 0x388, BIT(i));
		for (i = 4; i <= 6; i++)
			cn_set(cfg + 0x380, BIT(i));
		cn_set(cfg + 0x400, BIT(0));
		cn_clear(cfg + 0x380, BIT(31));
		cn_clear(cfg + 0x380, BIT(0));
	} else {
		cn_clear(cfg + 0x380, BIT(7));
	}
	cn_field(cfg + 0x300, 0x00ffffff, 0x00080706);
	cn_clear(cfg + 0x304, BIT(16));
	if (c->rc) {
		cn_set(cfg + 0x380, BIT(30));
		cn_field(cfg + 0x388, 0xf0, 0xd0);
		cn_set(cfg + 0x400, BIT(16));
		cn_set(cfg + 0x404, BIT(1));
	}
}

static int cn_low_power(struct mt6877_conn *c)
{
	void __iomem *cfg = c->base[CN_CFG], *ck = c->base[CN_CK];
	void __iomem *bus = c->base[CN_BUS], *bcrm = c->base[CN_BCRM];
	unsigned int i, v;
	int ret;

	v = readl(c->src);
	if (v == U32_MAX || !!(v & BIT(0)) != c->rc)
		return -ESTALE;

	cn_oscillator(c);
	/* Subsystem transition interval and DDR request timeout. The
	 * Wi-Fi and BGF top power-on bits are deliberately unchanged.
	 */
	cn_field(c->base[CN_RGU] + 0x20, 0xffff0040, 0x42540000);
	cn_field(c->base[CN_RGU] + 0x10, 0xffff0040, 0x57460000);
	cn_set(cfg + 0x400, BIT(18));
	cn_field(cfg + 0x400, 0x7ff0, 0x3ff0);
	cn_set(cfg + 0x400, BIT(15));
	cn_clear(cfg + 0x400, BIT(15));
	cn_field(bcrm + 0x3c, 0xf80000, 0x80000);
	cn_field(bcrm + 0x40, 0x3e0, 0x20);
	cn_set(bcrm + 0x3c, 3);
	cn_set(bcrm + 0x3c, 0x18);
	/* Light bus access protection and both hardware timeouts. */
	cn_set(bus + 0x238, BIT(0));
	cn_set(bus + 0x238, BIT(1));
	cn_set(bus + 0x238, BIT(3));
	cn_set(bus + 0x238, BIT(4));
	v = readl(bus + 0x238);
	if (v == U32_MAX || (v & 0x1b) != 0x1b)
		return -EIO;
	cn_field(bus + 0x300, 0x7f80, 0x12 << 7);
	cn_set(bus + 0x300, 7);
	cn_field(bus + 0x31c, 0x7f80, 2 << 7);
	cn_set(bus + 0x31c, 7);
	cn_set(c->timeout, BIT(9));
	cn_field(c->timeout, 0xffff0000, 0x07f40000);
	cn_set(c->timeout, BIT(2));
	cn_set(c->timeout, BIT(3));
	cn_set(c->timeout, BIT(4));
	cn_clear(c->timeout, BIT(9));

	/* +0x15330..0x15350 releases CONNSYS reset only. Use the
	 * shared syscon lock, never touch watchdog enable/timing.
	 */
	ret = regmap_read(c->toprgu, 0x200, &v);
	if (ret || v == U32_MAX)
		return ret ? ret : -EIO;
	if (v & BIT(12)) {
		ret = regmap_update_bits(c->toprgu, 0x200, 0xff001000, 0x88000000);
		if (!ret)
			ret = regmap_read(c->toprgu, 0x200, &v);
	}
	if (ret || (v & BIT(12)))
		return ret ? ret : -EIO;
	for (i = 0; i < 4; i++)
		cn_set(ck + i * 4, 1);
	cn_clear(ck + 0x48, BIT(7));
	cn_set(ck + 0x48, BIT(6));
	cn_set(ck + 0x48, BIT(4));
	cn_set(c->base[CN_HOST] + 0x380, BIT(31));
	cn_set(c->base[CN_HOST] + 0x380, BIT(0));
	for (i = 0; i <= 5; i++)
		cn_set(ck + 0xa00, BIT(i));
	for (i = 25; i <= 27; i++)
		cn_set(ck + 0xa00, BIT(i));
	/* BL8000 +0x15490..0x154b0 omits the GPL tree's additional
	 * CFG_PWRCTRL0 bit 9. No access to the OFF domain after HW handoff.
	 */
	cn_clear(ck + 0xa00, BIT(23));
	cn_set(cfg + 0x200, BIT(0));
	return 0;
}

/* Only after the WLAN client has stopped DMA and synchronised IRQs,
 * or on a cold start failure before handing the device to that client.
 */
int mt6877_conn_stop(struct mt6877_conn *c)
{
	int state, ret;

	ret = mt6877_conn_wifi_off(c);
	if (ret)
		return ret;
	if (c->gate || c->gate_failed) {
		if (c->gate) {
			clk_disable_unprepare(c->pg);
			c->gate = false;
		}
		state = cn_pg_state(c);
		if (state != 0) {
			c->gate_failed = true;
			return state < 0 ? state : -EBUSY;
		}
		c->gate_failed = false;
	}
	if (c->pins) {
		ret = cn_interface(c, false);
		if (ret)
			return ret;
	}
	if (c->voted) {
		ret = mt6877_conn_clkbuf_ctrl(false);
		if (ret)
			return ret;
		c->voted = false;
	}
	return mt6877_conn_common_off(c);
}

int mt6877_conn_start(struct mt6877_conn *c)
{
	u32 src, chip = 0;
	int state, ret, off;

	state = cn_pg_state(c);
	if (state != 0)
		return state < 0 ? state : -EBUSY;

	src = readl(c->src);
	if (src == U32_MAX)
		return -EIO;
	c->rc = !!(src & BIT(0));
	ret = mt6877_conn_common_on(c);
	if (ret)
		goto unwind;
	ret = mt6877_conn_clkbuf_ctrl(true);
	if (ret)
		goto unwind;
	c->voted = true;
	ret = cn_interface(c, true);
	if (ret)
		goto unwind;
	state = cn_pg_state(c);
	if (state != 0 || READ_ONCE(c->oc)) {
		c->gate_failed = state != 0;
		ret = state > 0 ? -EBUSY : state ? state : -EIO;
		goto unwind;
	}
	ret = clk_prepare_enable(c->pg);
	if (ret) {
		c->gate_failed = cn_pg_state(c) != 0;
		goto unwind;
	}
	c->gate = true;
	ret = cn_check_ip(c);
	if (ret)
		goto unwind;

	ret = cn_d_die(c);
	if (ret)
		goto unwind;
	cn_sleep_engine(c);
	ret = cn_a_die(c, &chip);
	if (ret)
		goto unwind;
	if (READ_ONCE(c->oc)) {
		cn_top_clock(c, false);
		ret = -EIO;
		goto unwind;
	}
	ret = cn_wbg_and_pll(c);
	if (!ret)
		ret = cn_status(c);
	if (ret) {
		cn_top_clock(c, false);
		goto unwind;
	}
	ret = cn_xtal(c, chip);
	if (!ret && READ_ONCE(c->oc))
		ret = -EIO;
	if (!ret)
		ret = cn_low_power(c);
	if (!ret)
		ret = mt6877_conn_common_lp(c);
	if (!ret)
		ret = mt6877_conn_wifi_on(c);
	if (!ret && (READ_ONCE(c->oc) || cn_protect(c)))
		ret = -EIO;
	if (!ret)
		return 0;
unwind:
	off = mt6877_conn_stop(c);
	if (off) {
		c->fault = true;
		dev_err(c->dev, "power-up rollback failed (%d)\n", off);
	}
	return ret;
}
