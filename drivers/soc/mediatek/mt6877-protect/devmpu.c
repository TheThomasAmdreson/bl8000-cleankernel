// SPDX-License-Identifier: GPL-2.0
/* MT6877 device MPU. The BL8000 has one low-priority device MPU node. */
#include <linux/arm-smccc.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define MT6877_DEVMPU_VIOLATION	0xc2000264

struct mt6877_devmpu {
	struct device *dev;
	void __iomem *base;
	u64 start;
	u64 size;
	u32 page_size;
};

static irqreturn_t mt6877_devmpu_irq(int irq, void *data)
{
	struct mt6877_devmpu *mpu = data;
	struct arm_smccc_res res;

	/* +0x666834 -> +0x666290: violation service with flag 1. This is
	 * the only call required by the IRQ path before fault reporting.
	 * The separate permission query and debug controls are omitted.
	 */
	arm_smccc_smc(MT6877_DEVMPU_VIOLATION, 1, 0, 0, 0, 0, 0, 0, &res);
	if (res.a0) {
		dev_err_ratelimited(mpu->dev, "DEVMPU violation service failed\n");
		return IRQ_HANDLED;
	}

	/* Do not publish the protected address, domain, master or task. */
	if (res.a1 >= mpu->size)
		dev_warn_ratelimited(mpu->dev, "DEVMPU fault outside configured range\n");
	else if ((res.a2 & BIT(0)) || (res.a2 & GENMASK(15, 8)))
		dev_err_ratelimited(mpu->dev, "DEVMPU access violation\n");
	return IRQ_HANDLED;
}

static int mt6877_devmpu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct mt6877_devmpu *mpu;
	struct resource *res;
	int ret, irq;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;

	mpu = devm_kzalloc(dev, sizeof(*mpu), GFP_KERNEL);
	if (!mpu)
		return -ENOMEM;
	mpu->dev = dev;
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	mpu->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(mpu->base))
		return PTR_ERR(mpu->base);

	ret = of_property_read_u64(np, "prot-base", &mpu->start);
	if (ret)
		return ret;
	ret = of_property_read_u64(np, "prot-size", &mpu->size);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "page-size", &mpu->page_size);
	if (ret)
		return ret;
	if (!mpu->size || mpu->size - 1 > U64_MAX - mpu->start ||
	    !is_power_of_2(mpu->page_size) ||
	    !IS_ALIGNED(mpu->start, mpu->page_size) ||
	    !IS_ALIGNED(mpu->size, mpu->page_size))
		return -EINVAL;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	platform_set_drvdata(pdev, mpu);
	return devm_request_irq(dev, irq, mt6877_devmpu_irq, 0, "devmpu", mpu);
}

static const struct of_device_id mt6877_devmpu_match[] = {
	{ .compatible = "mediatek,device_mpu_low" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_devmpu_match);

static struct platform_driver mt6877_devmpu_driver = {
	.probe = mt6877_devmpu_probe,
	.driver = {
		.name = "mt6877-devmpu",
		.of_match_table = mt6877_devmpu_match,
		.suppress_bind_attrs = true,
	},
};

static int __init mt6877_devmpu_init(void)
{
	return platform_driver_register(&mt6877_devmpu_driver);
}
postcore_initcall(mt6877_devmpu_init);

MODULE_DESCRIPTION("MediaTek MT6877 device MPU violation handler");
MODULE_LICENSE("GPL v2");
