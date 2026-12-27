// SPDX-License-Identifier: GPL-2.0
/*
 *  mt6877-afe-gpio.c  --  MediaTek MT6877 afe gpio ctrl
 *
 *  Copyright (c) 2020 MediaTek Inc.
 *  Author: Eason Yen <eason.yen@mediatek.com>
 */

#include <linux/gpio.h>
#include <linux/pinctrl/consumer.h>

#include "mt6877-afe-common.h"
#include "mt6877-afe-gpio.h"

static const char * const states[] = {
	[MT6877_AFE_GPIO_DAT_MISO0_OFF] = "aud_dat_miso0_off",
	[MT6877_AFE_GPIO_DAT_MISO0_ON] = "aud_dat_miso0_on",
	[MT6877_AFE_GPIO_DAT_MISO1_OFF] = "aud_dat_miso1_off",
	[MT6877_AFE_GPIO_DAT_MISO1_ON] = "aud_dat_miso1_on",
	[MT6877_AFE_GPIO_DAT_MISO2_OFF] = "aud_dat_miso2_off",
	[MT6877_AFE_GPIO_DAT_MISO2_ON] = "aud_dat_miso2_on",
	[MT6877_AFE_GPIO_DAT_MOSI_OFF] = "aud_dat_mosi_off",
	[MT6877_AFE_GPIO_DAT_MOSI_ON] = "aud_dat_mosi_on",
	[MT6877_AFE_GPIO_DAT_MOSI_CH34_OFF] = "aud_dat_mosi_ch34_off",
	[MT6877_AFE_GPIO_DAT_MOSI_CH34_ON] = "aud_dat_mosi_ch34_on",
	[MT6877_AFE_GPIO_I2S0_OFF] = "aud_gpio_i2s0_off",
	[MT6877_AFE_GPIO_I2S0_ON] = "aud_gpio_i2s0_on",
	[MT6877_AFE_GPIO_I2S3_OFF] = "aud_gpio_i2s3_off",
	[MT6877_AFE_GPIO_I2S3_ON] = "aud_gpio_i2s3_on",
};

/* BL8000 uses exactly these seven pairs. No fallback to other I2S pins. */
int mt6877_afe_gpio_init(struct mtk_base_afe *afe)
{
	struct mt6877_afe_private *priv = afe->platform_priv;
	unsigned int i;
	int ret;

	BUILD_BUG_ON(ARRAY_SIZE(states) != MT6877_AFE_GPIO_GPIO_NUM);
	mutex_init(&priv->pins_lock);
	priv->pinctrl = devm_pinctrl_get(afe->dev);
	if (IS_ERR(priv->pinctrl))
		return PTR_ERR(priv->pinctrl);
	for (i = 0; i < ARRAY_SIZE(states); i++) {
		priv->pins[i] = pinctrl_lookup_state(priv->pinctrl, states[i]);
		if (IS_ERR(priv->pins[i]))
			return PTR_ERR(priv->pins[i]);
	}

	/* Image +0xef4068, select inactive ADDA lines before calibration. */
	for (i = 0; i <= MT6877_AFE_GPIO_DAT_MOSI_OFF; i += 2) {
		ret = pinctrl_select_state(priv->pinctrl, priv->pins[i]);
		if (ret)
			return ret;
	}
	return 0;
}

bool mt6877_afe_gpio_is_prepared(struct mtk_base_afe *afe,
				  enum mt6877_afe_gpio id)
{
	return afe && (unsigned int)id < MT6877_AFE_GPIO_GPIO_NUM &&
	       !IS_ERR_OR_NULL(afe->platform_priv->pins[id]);
}

static int line_set(struct mt6877_afe_private *priv, unsigned int off,
		    bool enable)
{
	unsigned int *refs = &priv->pin_users[off / 2];
	int ret;

	if (enable && *refs == UINT_MAX)
		return -EOVERFLOW;
	if (!enable && !*refs)
		return 0;
	if ((enable && !*refs) || (!enable && *refs == 1)) {
		ret = pinctrl_select_state(priv->pinctrl, priv->pins[off + enable]);
		if (ret)
			return ret;
	}
	if (enable)
		(*refs)++;
	else
		(*refs)--;
	return 0;
}

int mt6877_afe_gpio_request(struct mtk_base_afe *afe, bool enable,
			    int dai, int uplink)
{
	struct mt6877_afe_private *priv = afe->platform_priv;
	int ret, second;

	mutex_lock(&priv->pins_lock);
	if (enable && (READ_ONCE(afe->sleeping) || !READ_ONCE(afe->powered))) {
		ret = -EBUSY;
		goto out;
	}
	switch (dai) {
	case MT6877_DAI_ADDA:
		if (!uplink) {
			ret = line_set(priv, MT6877_AFE_GPIO_DAT_MOSI_OFF, enable);
			break;
		}
		ret = line_set(priv, MT6877_AFE_GPIO_DAT_MISO0_OFF, enable);
		if (ret && enable)
			break;
		second = line_set(priv, MT6877_AFE_GPIO_DAT_MISO1_OFF, enable);
		if (second && enable)
			line_set(priv, MT6877_AFE_GPIO_DAT_MISO0_OFF, false);
		ret = ret ?: second;
		break;
	case MT6877_DAI_ADDA_CH34:
		ret = line_set(priv, uplink ? MT6877_AFE_GPIO_DAT_MISO2_OFF :
			       MT6877_AFE_GPIO_DAT_MOSI_CH34_OFF, enable);
		break;
	case MT6877_DAI_I2S_0:
		ret = line_set(priv, MT6877_AFE_GPIO_I2S0_OFF, enable);
		break;
	case MT6877_DAI_I2S_3:
		ret = line_set(priv, MT6877_AFE_GPIO_I2S3_OFF, enable);
		break;
	default:
		ret = -EINVAL;
		break;
	}
out:
	mutex_unlock(&priv->pins_lock);
	return mt6877_route_result(afe, ret);
}
