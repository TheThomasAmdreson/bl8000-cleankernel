// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019 MediaTek Inc.
 * Image +8d1ce0..+8d1f28 reads md-channel once, then serves the cached
 * channel and calibrated raw value to the board identification requests.
 */
#include <linux/iio/consumer.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include "ccci_auxadc.h"

static int adc_sample = -ENODATA;

int ccci_get_adc_num(void)
{
	return smp_load_acquire(&adc_sample) < 0 ? -ENODATA : 2;
}

int ccci_get_adc_val(void)
{
	return smp_load_acquire(&adc_sample);
}

static int get_auxadc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct of_phandle_args args;
	struct iio_channel *ch;
	int ret, value;

	if (!of_machine_is_compatible("mediatek,MT6877") ||
	    !of_node_name_eq(dev->of_node, "md_auxadc"))
		return -ENODEV;
	ret = of_parse_phandle_with_args(dev->of_node, "io-channels",
					 "#io-channel-cells", 0, &args);
	if (ret)
		return ret;
	ret = args.args_count == 1 && args.args[0] == 2 &&
	      of_device_is_compatible(args.np, "mediatek,mt6768-auxadc") ?
	      0 : -EINVAL;
	of_node_put(args.np);
	if (ret)
		return ret;
	ch = iio_channel_get(dev, "md-channel");
	if (IS_ERR(ch))
		return PTR_ERR(ch);
	ret = ch->channel && ch->channel->channel == 2 ?
	      iio_read_channel_raw(ch, &value) : -ENODEV;
	iio_channel_release(ch);
	if (ret < 0)
		return ret;
	if (ret != IIO_VAL_INT || value < 0)
		return -ERANGE;
	smp_store_release(&adc_sample, value);
	return 0;
}

static const struct of_device_id md_adc_matches[] = {
	{ .compatible = "mediatek,md_auxadc" },
	{}
};

static struct platform_driver md_auxadc_driver = {
	.probe = get_auxadc_probe,
	.driver = {
		.name = "bl8000-md-auxadc",
		.of_match_table = md_adc_matches,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(md_auxadc_driver);
