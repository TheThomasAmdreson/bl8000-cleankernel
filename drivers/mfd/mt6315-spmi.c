// SPDX-License-Identifier: GPL-2.0
/* SPMI PMIC core for the two BL8000 MT6315s, Image +0x8069c. */
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/regmap.h>
#include <linux/spmi.h>

static const struct regmap_config mt6315_spmi_regmap = {
	.reg_bits = 16,
	.val_bits = 8,
	.fast_io = true,
	.max_register = 0x16d0,
};

static int mt6315_spmi_probe(struct spmi_device *sdev)
{
	struct regmap *map;

	if (sdev->usid != 3 && sdev->usid != 6)
		return -ENODEV;

	map = devm_regmap_init_spmi_ext(sdev, &mt6315_spmi_regmap);
	if (IS_ERR(map))
		return PTR_ERR(map);

	return devm_of_platform_populate(&sdev->dev);
}

/* Linux 4.19 spmi_drv_remove() calls this hook unconditionally. */
static void mt6315_spmi_remove(struct spmi_device *sdev)
{
	devm_of_platform_depopulate(&sdev->dev);
}

static const struct of_device_id mt6315_spmi_match[] = {
	{ .compatible = "mediatek,mt6315" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6315_spmi_match);

static struct spmi_driver mt6315_spmi_driver = {
	.driver = {
		.name = "mt6315-spmi",
		.of_match_table = mt6315_spmi_match,
		.suppress_bind_attrs = true,
	},
	.probe = mt6315_spmi_probe,
	.remove = mt6315_spmi_remove,
};
module_spmi_driver(mt6315_spmi_driver);

MODULE_DESCRIPTION("MediaTek MT6315 SPMI register map");
MODULE_LICENSE("GPL v2");
