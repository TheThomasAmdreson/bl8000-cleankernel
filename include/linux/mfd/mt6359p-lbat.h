/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_MFD_MT6359P_LBAT_H
#define __LINUX_MFD_MT6359P_LBAT_H

#include <linux/bitops.h>
#include <linux/mutex.h>
#include <linux/notifier.h>

struct device;
struct regmap;

#define MT6359P_AUXADC_CTRL	0x1262
#define MT6359P_AUXADC_SLEEP	BIT(2)
#define MT6359P_ADC_REF_MV	1800
#define MT6359P_ADC_BATADC	0
#define MT6359P_ADC_BAT_TEMP	3
#define MT6359P_ADC_CHIP_TEMP	5
#define MT6359P_ADC_VBIF	14

/* The IIO child and the comparators in mt-pmic share the same converter. */
struct mt6359p_auxadc_bus {
	struct regmap *map;
	struct mutex lock;
	bool suspended;
	int bat_temp_mv;
};

struct mt6359p_auxadc_bus *mt6359p_auxadc_get_bus(struct device *pmic);

#ifdef CONFIG_MT6359P_BL8000_BATTERY
struct mt6359p_auxadc;

int mt6359p_battery_register(struct device *dev, struct mt6359p_auxadc *adc,
			     struct mt6359p_auxadc_bus *bus);
int mt6359p_battery_adc_mv(struct mt6359p_auxadc *adc, unsigned int id,
			  int *mv);
#endif

enum mt6359p_lbat_level {
	MT6359P_LBAT_NORMAL,
	MT6359P_LBAT_LOW,
	MT6359P_LBAT_LOW2,
};

/*
 * Blocking notifier on the mt-pmic nested IRQ thread.
 * Event is enum mt6359p_lbat_level, data is NULL. Use a separate block
 * per profile. No initial notification is generated at registration.
 * The primary profile reports 3250/3100 mV, recovering at 3400 mV.
 * The extended profile reports 3400/1000 mV, recovering at 3550 mV.
 * Callbacks run after the rearm attempt, without the converter lock.
 */
int mt6359p_lbat_register_notifier(struct notifier_block *nb, bool extended);
int mt6359p_lbat_unregister_notifier(struct notifier_block *nb, bool extended);

#endif
