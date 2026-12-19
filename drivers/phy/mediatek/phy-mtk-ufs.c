// SPDX-License-Identifier: GPL-2.0
/* M-PHY provider from the MT6877 UFS boot path. */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>

#define MTK_UFS_PHY_008C	0x008c
#define MTK_UFS_PHY_A09C	0xa09c
#define MTK_UFS_PHY_A0AC	0xa0ac
#define MTK_UFS_PHY_B044	0xb044

struct ufs_mtk_phy {
	void __iomem *base;
	struct clk *unipro;
	struct clk *mp;
};

/* The individual transitions, including those sharing a register, are ordered. */
static void ufs_mtk_phy_bit(struct ufs_mtk_phy *phy, u32 reg, u32 bit, bool set)
{
	u32 val = readl(phy->base + reg);

	writel(set ? val | BIT(bit) : val & ~BIT(bit), phy->base + reg);
}

static int ufs_mtk_phy_power_on(struct phy *phy)
{
	struct ufs_mtk_phy *mphy = phy_get_drvdata(phy);
	int ret;

	ret = clk_prepare_enable(mphy->unipro);
	if (ret)
		return ret;
	ret = clk_prepare_enable(mphy->mp);
	if (ret) {
		clk_disable_unprepare(mphy->unipro);
		return ret;
	}

	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_008C, 11, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_008C, 10, false);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_008C, 9, false);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_008C, 8, false);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_B044, 18, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_B044, 17, false);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_B044, 20, false);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_B044, 19, false);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_A0AC, 1, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_A0AC, 0, false);
	udelay(1);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_A09C, 18, false);
	return 0;
}

static int ufs_mtk_phy_power_off(struct phy *phy)
{
	struct ufs_mtk_phy *mphy = phy_get_drvdata(phy);

	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_A09C, 18, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_A0AC, 0, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_A0AC, 1, false);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_B044, 19, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_B044, 20, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_B044, 17, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_B044, 18, false);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_008C, 8, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_008C, 9, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_008C, 10, true);
	ufs_mtk_phy_bit(mphy, MTK_UFS_PHY_008C, 11, false);
	clk_disable_unprepare(mphy->unipro);
	clk_disable_unprepare(mphy->mp);
	return 0;
}

static const struct phy_ops ufs_mtk_phy_ops = {
	.power_on	= ufs_mtk_phy_power_on,
	.power_off	= ufs_mtk_phy_power_off,
	.owner		= THIS_MODULE,
};

static struct clk *ufs_mtk_phy_clk(struct device *dev, const char *name)
{
	struct clk *clk = devm_clk_get(dev, name);

	if (IS_ERR(clk) && PTR_ERR(clk) != -EPROBE_DEFER)
		return NULL;
	return clk;
}

static int ufs_mtk_phy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ufs_mtk_phy *mphy;
	struct resource *res;
	struct phy *phy;
	struct phy_provider *provider;

	mphy = devm_kzalloc(dev, sizeof(*mphy), GFP_KERNEL);
	if (!mphy)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < MTK_UFS_PHY_B044 + sizeof(u32))
		return -EINVAL;
	mphy->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(mphy->base))
		return PTR_ERR(mphy->base);

	mphy->unipro = ufs_mtk_phy_clk(dev, "unipro");
	if (IS_ERR(mphy->unipro))
		return PTR_ERR(mphy->unipro);
	mphy->mp = ufs_mtk_phy_clk(dev, "mp");
	if (IS_ERR(mphy->mp))
		return PTR_ERR(mphy->mp);

	phy = devm_phy_create(dev, NULL, &ufs_mtk_phy_ops);
	if (IS_ERR(phy))
		return PTR_ERR(phy);
	phy_set_drvdata(phy, mphy);
	provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	return PTR_ERR_OR_ZERO(provider);
}

/* No match for the raw mediatek,ufs_mphy window in the BL8000 tree. */
static const struct of_device_id ufs_mtk_phy_of_match[] = {
	{ .compatible = "mediatek,mt8183-ufsphy" },
	{ }
};
MODULE_DEVICE_TABLE(of, ufs_mtk_phy_of_match);

static struct platform_driver ufs_mtk_phy_driver = {
	.probe = ufs_mtk_phy_probe,
	.driver = {
		.name = "ufs_mtk_phy",
		.of_match_table = ufs_mtk_phy_of_match,
	},
};
module_platform_driver(ufs_mtk_phy_driver);

MODULE_DESCRIPTION("MediaTek UFS M-PHY");
MODULE_LICENSE("GPL v2");
