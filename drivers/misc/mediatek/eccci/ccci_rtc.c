// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019 MediaTek Inc.
 */

#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/nvmem-consumer.h>
#include <linux/types.h>
#include <linux/err.h>

#include "ccci_rtc.h"
#include "ccci_core.h"
#include "ccci_debug.h"

#define TAG "ccci_rtc"

static int g_ccci_rtc_val;


int mtk_crystal_exist_status(void)
{
	return READ_ONCE(g_ccci_rtc_val);
}
EXPORT_SYMBOL(mtk_crystal_exist_status);

static int ccci_get_rtc_info(struct platform_device *pdev)
{
	struct nvmem_cell *cell = NULL;
	u8 *buf = NULL;
	size_t len = 0;

	cell = nvmem_cell_get(&pdev->dev, "external-32k");
	if (IS_ERR(cell))
		return PTR_ERR(cell);
	buf = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (!len) {
		kfree(buf);
		return -EMSGSIZE;
	}
	WRITE_ONCE(g_ccci_rtc_val, !!buf[0]);
	kfree(buf);
	return 0;
}

static int ccci_rtc_probe(struct platform_device *pdev)
{
	return ccci_get_rtc_info(pdev);
}

static const struct of_device_id ccci_rtc_of_ids[] = {
	{.compatible = "mediatek,md_ccci_rtc"},
	{}
};

static struct platform_driver ccci_rtc_driver = {
	.driver = {
		.name = "md_ccci_rtc",
		.of_match_table = ccci_rtc_of_ids,
	},

	.probe = ccci_rtc_probe,
};

module_platform_driver(ccci_rtc_driver);
MODULE_AUTHOR("ccci");
MODULE_DESCRIPTION("ccci rtc driver");
MODULE_LICENSE("GPL");
