/* SPDX-License-Identifier: GPL-2.0 */
/* Common MT6359P / MT6315 register semantics in the MT6877 Image. */
#ifndef __MT6877_REGULATOR_H
#define __MT6877_REGULATOR_H

#include <linux/delay.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>

struct mt6877_regulator {
	struct regulator_desc desc;
	u16 status;
	u16 da_vsel;
	u8 da_shift;
	u16 pwm;
	u16 pwm_mask;
	u16 lp;
	u16 lp_mask;
	u8 valid_modes;
	u8 valid_ops;
};

static inline const struct mt6877_regulator *
mt6877_reg_info(struct regulator_dev *rdev)
{
	return container_of(rdev->desc, struct mt6877_regulator, desc);
}

static inline void mt6877_apply_ops(struct regulator_dev *rdev)
{
	const struct mt6877_regulator *info = mt6877_reg_info(rdev);

	rdev->constraints->valid_modes_mask |= info->valid_modes;
	rdev->constraints->valid_ops_mask |= info->valid_ops;
}

static inline int mt6877_reg_disable(struct regulator_dev *rdev)
{
	/* Keep the bootloader's enables intact during regulator_late_cleanup. */
	if (!rdev->use_count)
		return -EPERM;
	return regulator_disable_regmap(rdev);
}

static inline int mt6877_reg_status(struct regulator_dev *rdev)
{
	const struct mt6877_regulator *info = mt6877_reg_info(rdev);
	unsigned int val;
	int ret;

	ret = regmap_read(rdev->regmap, info->status, &val);
	if (ret)
		return ret;
	return val & BIT(0) ? REGULATOR_STATUS_ON : REGULATOR_STATUS_OFF;
}

static inline int mt6877_get_voltage_sel(struct regulator_dev *rdev)
{
	const struct mt6877_regulator *info = mt6877_reg_info(rdev);
	unsigned int val;
	int ret;

	ret = regmap_read(rdev->regmap, info->da_vsel, &val);
	if (ret)
		return ret;
	return (val >> info->da_shift) & rdev->desc->vsel_mask;
}

static inline int mt6877_read_mode(struct regulator_dev *rdev)
{
	const struct mt6877_regulator *info = mt6877_reg_info(rdev);
	unsigned int val;
	int ret;

	if (!info->pwm_mask || !info->lp_mask)
		return -EOPNOTSUPP;
	ret = regmap_read(rdev->regmap, info->pwm, &val);
	if (ret)
		return ret;
	if ((val & info->pwm_mask) == info->pwm_mask)
		return REGULATOR_MODE_FAST;

	ret = regmap_read(rdev->regmap, info->lp, &val);
	if (ret)
		return ret;
	return (val & info->lp_mask) ? REGULATOR_MODE_IDLE :
				       REGULATOR_MODE_NORMAL;
}

static inline unsigned int mt6877_reg_get_mode(struct regulator_dev *rdev)
{
	int mode = mt6877_read_mode(rdev);

	return mode < 0 ? REGULATOR_MODE_INVALID : mode;
}

static inline int mt6877_reg_set_mode(struct regulator_dev *rdev,
				       unsigned int mode)
{
	const struct mt6877_regulator *info = mt6877_reg_info(rdev);
	int old = mt6877_read_mode(rdev);
	int ret;

	if (old < 0)
		return old;
	switch (mode) {
	case REGULATOR_MODE_FAST:
		if (old == REGULATOR_MODE_IDLE)
			return -EIO;
		return regmap_update_bits(rdev->regmap, info->pwm,
					  info->pwm_mask, info->pwm_mask);
	case REGULATOR_MODE_IDLE:
		if (old == REGULATOR_MODE_FAST)
			return -EIO;
		return regmap_update_bits(rdev->regmap, info->lp,
					  info->lp_mask, info->lp_mask);
	case REGULATOR_MODE_NORMAL:
		if (old == REGULATOR_MODE_FAST)
			return regmap_update_bits(rdev->regmap, info->pwm,
						  info->pwm_mask, 0);
		if (old != REGULATOR_MODE_IDLE)
			return 0;
		ret = regmap_update_bits(rdev->regmap, info->lp, info->lp_mask, 0);
		udelay(100);
		return ret;
	default:
		return -EINVAL;
	}
}

#endif
