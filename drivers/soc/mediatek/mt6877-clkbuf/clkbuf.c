// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 / MT6359P clock buffer handoff on the BL8000.
 * Image +0x897bc0, +0x899378, +0x8995f0 and +0x899800.
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/mt6877-md-power.h>

#define CLKBUF_COUNT		7
#define DCXO_CW00		0x0788
#define DCXO_CW09		0x079e
#define PWRAP_RC_SPI_EN		0x24
#define PWRAP_DCXO_EN		0x28

struct mt6877_clkbuf {
	u32 config[CLKBUF_COUNT];
	u32 impedance[CLKBUF_COUNT];
	u32 desense[CLKBUF_COUNT];
	u8 swctrl[CLKBUF_COUNT];
	u8 xo2_mode;
	u8 xo3_mode;
	u8 xo4_mode;
	u8 xo7_mode;
	u32 dcxo_en;
	u32 rc_spi_en;
	u8 interface;
};

static int clkbuf_parse(struct device_node *np, struct mt6877_clkbuf *buf)
{
	static const u32 config[CLKBUF_COUNT] = { 2, 1, 1, 2, 0, 0, 1 };
	/* pmic_clk_buf_swctrl at +0x1dcdd70. */
	static const u8 initial[CLKBUF_COUNT] = { 1, 0, 0, 1, 0, 0, 1 };
	const char *tcxo;
	u32 count;
	unsigned int i;
	int ret;

	if (of_property_read_u32(np, "mediatek,clkbuf-quantity", &count) ||
	    count != CLKBUF_COUNT ||
	    of_property_read_string(np, "tcxo_support", &tcxo) ||
	    strcmp(tcxo, "false"))
		return -EINVAL;
	ret = of_property_read_u32_array(np, "mediatek,clkbuf-config",
					 buf->config, CLKBUF_COUNT);
	if (ret)
		return ret;
	/* Only outputs 5 and 6 take the disabled path. Both are RAM only. */
	if (memcmp(buf->config, config, sizeof(config)))
		return -EOPNOTSUPP;
	for (i = 0; i < CLKBUF_COUNT; i++)
		buf->swctrl[i] = buf->config[i] ? initial[i] : 0;

	/* The other DT property uses output_impedance. +0x899424 uses '-'. */
	ret = of_property_read_u32_array(np, "mediatek,clkbuf-output-impedance",
					 buf->impedance, CLKBUF_COUNT);
	if (ret)
		return ret;
	return of_property_read_u32_array(np,
					  "mediatek,clkbuf-controls-for-desense",
					  buf->desense, CLKBUF_COUNT);
}

static int clkbuf_read_modes(struct mt6877_clkbuf *buf, struct regmap *map,
			     void __iomem *wrap)
{
	unsigned int cw00, cw09;
	bool rc, dcxo;
	int ret;

	ret = regmap_read(map, DCXO_CW00, &cw00);
	if (ret)
		return ret;
	ret = regmap_read(map, DCXO_CW09, &cw09);
	if (ret)
		return ret;
	buf->xo2_mode = (cw00 >> 3) & 3;
	buf->xo3_mode = (cw00 >> 6) & 3;
	buf->xo4_mode = (cw00 >> 9) & 3;
	buf->xo7_mode = (cw09 >> 12) & 3;

	buf->dcxo_en = readl(wrap + PWRAP_DCXO_EN);
	buf->rc_spi_en = readl(wrap + PWRAP_RC_SPI_EN);
	dcxo = buf->dcxo_en & GENMASK(1, 0);
	rc = buf->rc_spi_en & BIT(4);
	/* +0x8998a4..+0x8998cc returns zero when both flags agree. */
	buf->interface = dcxo == rc ? 0 : (dcxo ? 2 : 1);
	return 0;
}

static int clkbuf_snapshot(struct device_node *wrap, struct mt6877_clkbuf *buf)
{
	struct platform_device *pmic;
	struct device_node *child;
	void __iomem *base;
	struct resource res;
	struct regmap *map;
	int ret;

	ret = of_address_to_resource(wrap, 0, &res);
	if (ret)
		return ret;
	if (res.start != 0x10026000 ||
	    resource_size(&res) < PWRAP_DCXO_EN + sizeof(u32))
		return -EINVAL;
	child = of_get_compatible_child(wrap, "mediatek,mt6359-pmic");
	if (!of_device_is_available(child)) {
		of_node_put(child);
		return -ENODEV;
	}
	pmic = of_find_device_by_node(child);
	of_node_put(child);
	if (!pmic)
		return -EPROBE_DEFER;

	/* The wrapper owns this region. A temporary shared mapping suffices. */
	ret = -EPROBE_DEFER;
	device_lock(&pmic->dev);
	if (!device_is_bound(&pmic->dev))
		goto out;
	map = dev_get_regmap(&pmic->dev, "pmic_ipi");
	if (!map) {
		ret = -ENODEV;
		goto out;
	}
	base = of_iomap(wrap, 0);
	if (!base) {
		ret = -ENOMEM;
		goto out;
	}
	ret = clkbuf_read_modes(buf, map, base);
	iounmap(base);
out:
	device_unlock(&pmic->dev);
	put_device(&pmic->dev);
	return ret;
}

#ifdef CONFIG_MTK_ECCCI_DRIVER
/* The MT6877 MD path asks firmware to change flight mode. It never
 * replaces the clock buffer with a software vote. Revalidate the
 * board profile and make sure the read path still agrees with LK.
 */
int mt6877_md1_clkbuf_ready(void)
{
	struct mt6877_clkbuf *saved, live = {};
	struct device_node *node, *wrap;
	struct platform_device *pdev;
	int ret = -ENODEV;

	node = of_find_node_by_path("/pmic_clock_buffer_ctrl");
	if (!node || !of_device_is_available(node) ||
	    !of_device_is_compatible(node, "mediatek,pmic_clock_buffer"))
		goto out;
	pdev = of_find_device_by_node(node);
	if (!pdev)
		goto out;
	ret = -EBUSY;
	if (!device_trylock(&pdev->dev))
		goto put;
	saved = platform_get_drvdata(pdev);
	if (!device_is_bound(&pdev->dev) || !saved) {
		ret = -ENODEV;
		goto unlock;
	}
	ret = clkbuf_parse(node, &live);
	if (ret)
		goto unlock;
	wrap = of_find_node_by_path("/pwrap@10026000");
	if (!wrap || !of_device_is_available(wrap) ||
	    !of_device_is_compatible(wrap, "mediatek,mt6877-pwrap"))
		ret = -ENODEV;
	else
		ret = clkbuf_snapshot(wrap, &live);
	of_node_put(wrap);
	if (!ret && (live.interface != saved->interface ||
		     live.xo4_mode != saved->xo4_mode))
		ret = -ESTALE;
unlock:
	device_unlock(&pdev->dev);
put:
	put_device(&pdev->dev);
out:
	of_node_put(node);
	return ret;
}
#endif

#ifdef CONFIG_MTK_BL8000_CONNINFRA
/*
 * Image +0x9cf294 -> +0x898568. With clkbuf-config[1] == 1 the
 * XO2 request is a software vote only. Hardware owns the output.
 * Never substitute a PMIC write or a modem flight-mode transition.
 */
int mt6877_conn_clkbuf_ctrl(bool on)
{
	struct mt6877_clkbuf *saved, live = {};
	struct device_node *node, *wrap;
	struct platform_device *pdev;
	int ret = -ENODEV;

	node = of_find_node_by_path("/pmic_clock_buffer_ctrl");
	if (!node || !of_device_is_available(node) ||
	    !of_device_is_compatible(node, "mediatek,pmic_clock_buffer"))
		goto out;
	ret = -EPROBE_DEFER;
	pdev = of_find_device_by_node(node);
	if (!pdev)
		goto out;
	device_lock(&pdev->dev);
	saved = platform_get_drvdata(pdev);
	if (!device_is_bound(&pdev->dev) || !saved)
		goto unlock;
	ret = -EOPNOTSUPP;
	if (saved->config[1] != 1)
		goto unlock;
	if (on) {
		ret = clkbuf_parse(node, &live);
		if (ret)
			goto unlock;
		wrap = of_find_node_by_path("/pwrap@10026000");
		if (!wrap || !of_device_is_available(wrap) ||
		    !of_device_is_compatible(wrap, "mediatek,mt6877-pwrap"))
			ret = -ENODEV;
		else
			ret = clkbuf_snapshot(wrap, &live);
		of_node_put(wrap);
		if (ret)
			goto unlock;
		if (saved->interface != live.interface ||
		    saved->xo2_mode != live.xo2_mode) {
			ret = -ESTALE;
			goto unlock;
		}
	}
	saved->swctrl[1] = on;
	ret = 0;
unlock:
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
out:
	of_node_put(node);
	return ret;
}
#endif

static int mt6877_clkbuf_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_clkbuf *buf;
	struct device_node *wrap;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	buf = devm_kzalloc(dev, sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	ret = clkbuf_parse(dev->of_node, buf);
	if (ret)
		return ret;
	wrap = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-pwrap");
	if (!of_device_is_available(wrap)) {
		of_node_put(wrap);
		return -ENODEV;
	}
	ret = clkbuf_snapshot(wrap, buf);
	of_node_put(wrap);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, buf);
	dev_info(dev, "PWRAP interface %u, XO2/3/4/7 modes %u/%u/%u/%u\n",
		 buf->interface, buf->xo2_mode, buf->xo3_mode, buf->xo4_mode,
		 buf->xo7_mode);
	return 0;
}

static const struct of_device_id mt6877_clkbuf_match[] = {
	{ .compatible = "mediatek,pmic_clock_buffer" },
	{ }
};

static struct platform_driver mt6877_clkbuf_driver = {
	.driver = {
		.name = "mtk_clkbuf_driver",
		.of_match_table = mt6877_clkbuf_match,
		.suppress_bind_attrs = true,
	},
	.probe = mt6877_clkbuf_probe,
};
builtin_platform_driver(mt6877_clkbuf_driver);

MODULE_DESCRIPTION("MT6877 PMIC clock buffer boot state");
MODULE_LICENSE("GPL v2");
