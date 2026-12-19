/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6359P_INTERNAL_H
#define __MT6359P_INTERNAL_H

struct device;
struct platform_device;
struct regmap;

#define MT6359P_HWCID		0x0008
#define MT6359P_SWCID		0x000a
#define MT6359P_PWRHOLD		0x0a08

int mt6359p_init_settings(struct device *dev, struct regmap *map);
int mt6359p_register_keys(void);

#ifdef CONFIG_MT635X_AUXADC
int mt6359p_lbat_init(struct platform_device *pdev);
extern const struct dev_pm_ops mt6359p_sensors_pm_ops;
#endif

#endif
