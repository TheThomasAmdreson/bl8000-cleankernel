// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 Image +0x8721c4..+0x87245c, +0x872598 and +0xd66f8..+0xd68d0.
 * Little Kernel +0x4cb8 builds a native little-endian array containing
 * the number of words followed by the words themselves. Unlike a cell
 * in /dramc, the count is NOT an OF big-endian scalar.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-provider.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-devinfo.h>
#include <asm/unaligned.h>

#define MTK_DEVINFO_MAX_WORDS	300
#define MTK_HRID_LEN_WORD	10
#define MTK_SEGMENT_WORD	30

static DEFINE_MUTEX(devinfo_lock);
static u32 nr_words;
static u32 *calibration;

/* One immutable kernel snapshot is shared by the early users and NVMEM.
 * USB2 = word 108, USB3 = word 107. A later probe must not replace the
 * backing store of an already registered consumer.
 */
static int init_devinfo_exclusive(void)
{
	struct device_node *np;
	const u8 *tag;
	u32 *values, count, hrid_len = 2;
	int len, ret = 0;
	unsigned int i;

	mutex_lock(&devinfo_lock);
	if (nr_words)
		goto out;

	np = of_find_node_by_path("/chosen");
	if (!np)
		np = of_find_node_by_path("/chosen@0");
	if (!np) {
		ret = -ENXIO;
		goto out;
	}
	tag = of_get_property(np, "atag,devinfo", &len);
	if (!tag || len < (int)sizeof(u32)) {
		ret = -ENXIO;
		goto put;
	}
	count = get_unaligned_le32(tag);
	/* +0xd67bc and +0x872388 compare with 301. Check the actual
	 * property length before allocation, including the leading count.
	 */
	if (!count || count > MTK_DEVINFO_MAX_WORDS ||
	    count > (len - sizeof(u32)) / sizeof(u32)) {
		ret = -EINVAL;
		goto put;
	}
	values = kmalloc_array(count, sizeof(*values), GFP_KERNEL);
	if (!values) {
		ret = -ENOMEM;
		goto put;
	}
	for (i = 0; i < count; i++)
		values[i] = get_unaligned_le32(tag + (i + 1) * sizeof(u32));

	if (count > MTK_HRID_LEN_WORD && (values[MTK_HRID_LEN_WORD] >> 16) == 0x56ab)
		hrid_len = clamp_t(u32, values[MTK_HRID_LEN_WORD] & 0xffff, 2, 8);
	pr_info("mtk-devinfo: %u words, HRID length %u\n", count, hrid_len);
	if (count > MTK_SEGMENT_WORD)
		pr_debug("mtk-devinfo: segment %#x\n", values[MTK_SEGMENT_WORD]);
	calibration = values;
	smp_store_release(&nr_words, count);
put:
	of_node_put(np);
out:
	mutex_unlock(&devinfo_lock);
	return ret;
}

u32 devinfo_get_size(void)
{
	return smp_load_acquire(&nr_words);
}
EXPORT_SYMBOL(devinfo_get_size);

u32 devinfo_ready(void)
{
	return !!devinfo_get_size();
}
EXPORT_SYMBOL(devinfo_ready);

u32 get_devinfo_with_index(unsigned int index)
{
	if (!devinfo_ready() && !in_atomic() && !irqs_disabled())
		init_devinfo_exclusive();
	if (index >= devinfo_get_size())
		return ~0U;
	return calibration[index];
}
EXPORT_SYMBOL(get_devinfo_with_index);

static int __init devinfo_of_init(void)
{
	int ret = init_devinfo_exclusive();

	if (ret)
		pr_warn("mtk-devinfo: missing or invalid LK calibration (%d)\n", ret);
	return 0;
}
early_initcall(devinfo_of_init);

static int mtk_reg_read(void *context, unsigned int offset, void *val, size_t bytes)
{
	const u32 *data = context;
	size_t available = devinfo_get_size() * sizeof(u32);
	size_t i;

	if (!IS_ALIGNED(offset, 4) || !IS_ALIGNED(bytes, 4) ||
	    offset > available || bytes > available - offset)
		return -EINVAL;
	for (i = 0; i < bytes; i += sizeof(u32))
		put_unaligned_le32(data[(offset + i) >> 2], (u8 *)val + i);
	return 0;
}

static int mtk_devinfo_probe(struct platform_device *pdev)
{
	struct nvmem_config cfg = {
		.dev = &pdev->dev,
		.name = "mtk-devinfo",
		.owner = THIS_MODULE,
		.word_size = sizeof(u32),
		.stride = sizeof(u32),
		.reg_read = mtk_reg_read,
		.read_only = true,
		.root_only = true,
	};
	int ret = init_devinfo_exclusive();

	if (ret)
		return ret;
	cfg.priv = calibration;
	cfg.size = devinfo_get_size() * sizeof(u32);
	return PTR_ERR_OR_ZERO(devm_nvmem_register(&pdev->dev, &cfg));
}

static const struct of_device_id mtk_devinfo_of_match[] = {
	{ .compatible = "mediatek,devinfo" },
	{}
};
MODULE_DEVICE_TABLE(of, mtk_devinfo_of_match);

static struct platform_driver mtk_devinfo_driver = {
	.probe = mtk_devinfo_probe,
	.driver = {
		.name = "mediatek,devinfo",
		.of_match_table = mtk_devinfo_of_match,
	},
};

static int __init mtk_devinfo_init(void)
{
	return platform_driver_register(&mtk_devinfo_driver);
}
subsys_initcall(mtk_devinfo_init);
MODULE_LICENSE("GPL v2");
