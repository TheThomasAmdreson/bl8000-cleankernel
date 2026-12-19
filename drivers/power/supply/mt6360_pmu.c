// SPDX-License-Identifier: GPL-2.0
/*
 * MT6360 PMU on the MT6877 I2C bus.
 *
 * The I2C address and the interrupt-controller/charger descriptions are
 * siblings. Keep the I2C client's own of_node intact for the bus core.
 */
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_gpio.h>
#include <linux/of_platform.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>

#include "mt6360_pmu.h"

#define MT6360_PMU_DEV_INFO		0x00
#define MT6360_PMU_VENDOR_MASK		0xf0
#define MT6360_PMU_VENDOR_ID		0x50
#define MT6360_PMU_IND_MASK		0x0c
#define MT6360_PMU_IRQ_CTRL		0x0d
#define MT6360_PMU_INT_RET		GENMASK(1, 0)
#define MT6360_PMU_IRQ_RETRIGGER	BIT(2)
#define MT6360_PMU_IRQ_STATUS		0xd0
#define MT6360_PMU_IRQ_MASK		0xf0
#define MT6360_PMU_FAULTB_MASK		0xfb
#define MT6360_PMU_FAULTB_BANK		(MT6360_PMU_FAULTB_MASK - MT6360_PMU_IRQ_MASK)
#define MT6360_PMU_IRQ_BANKS		16
#define MT6360_PMU_IRQ_COUNT		(8 * MT6360_PMU_IRQ_BANKS)
#define MT6360_PMU_ATTACHI		48

struct mt6360_pmu {
	struct i2c_client *client;
	struct platform_device *chg;
	struct mutex io_lock;
	struct mutex mask_lock;
	struct irq_domain *domain;
	int irq;
	u8 masks[MT6360_PMU_IRQ_BANKS];
};

static int mt6360_read_locked(struct mt6360_pmu *pmu, u8 reg, u8 len, u8 *buf)
{
	int ret;

	ret = i2c_smbus_read_i2c_block_data(pmu->client, reg, len, buf);
	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

static int mt6360_block_read(struct mt6360_pmu *pmu, u8 reg, u8 len, u8 *buf)
{
	int ret;

	mutex_lock(&pmu->io_lock);
	ret = mt6360_read_locked(pmu, reg, len, buf);
	mutex_unlock(&pmu->io_lock);
	return ret;
}

static int mt6360_block_write(struct mt6360_pmu *pmu, u8 reg, u8 len,
			      const u8 *buf)
{
	int ret;

	mutex_lock(&pmu->io_lock);
	ret = i2c_smbus_write_i2c_block_data(pmu->client, reg, len, buf);
	mutex_unlock(&pmu->io_lock);
	return ret;
}

int mt6360_pmu_reg_read(struct mt6360_pmu *pmu, u8 reg)
{
	u8 val;
	int ret = mt6360_block_read(pmu, reg, 1, &val);

	return ret < 0 ? ret : val;
}

static int mt6360_pmu_reg_write(struct mt6360_pmu *pmu, u8 reg, u8 val)
{
	return mt6360_block_write(pmu, reg, 1, &val);
}

/* Process context, after USBCHGEN has stopped. Clear only the old attachi
 * latch. A parent IRQ thread may already have copied that bit into pending[]
 * without dispatching the child yet. Wait for it outside all PMU/BC locks.
 */
int mt6360_pmu_drain_attachi(struct mt6360_pmu *pmu)
{
	int ret;

	mutex_lock(&pmu->mask_lock);
	ret = mt6360_pmu_reg_write(pmu,
				   MT6360_PMU_IRQ_STATUS + MT6360_PMU_ATTACHI / 8,
				   BIT(MT6360_PMU_ATTACHI % 8));
	mutex_unlock(&pmu->mask_lock);
	if (!ret)
		synchronize_irq(pmu->irq);
	return ret;
}

int mt6360_pmu_reg_update_bits(struct mt6360_pmu *pmu, u8 reg, u8 mask,
			       u8 value)
{
	u8 val;
	int ret;

	mutex_lock(&pmu->io_lock);
	ret = mt6360_read_locked(pmu, reg, 1, &val);
	if (!ret) {
		val = (val & ~mask) | (value & mask);
		ret = i2c_smbus_write_i2c_block_data(pmu->client, reg, 1, &val);
	}
	mutex_unlock(&pmu->io_lock);
	return ret;
}

/* Gate the interrupt indicator while changing masks and clearing events.
 * FAULTB occupies all of bank 11 and bit 7 of bank 12.
 */
static int mt6360_pmu_irq_maskall(struct mt6360_pmu *pmu)
{
	u8 faultb[2], events[MT6360_PMU_IRQ_BANKS];
	int ret, ungate;

	memset(pmu->masks, 0xff, sizeof(pmu->masks));
	ret = mt6360_pmu_reg_write(pmu, MT6360_PMU_IND_MASK, 0xff);
	if (ret)
		return ret;
	ret = mt6360_block_read(pmu, MT6360_PMU_FAULTB_MASK, sizeof(faultb),
				faultb);
	if (ret)
		goto out;
	pmu->masks[MT6360_PMU_FAULTB_BANK] = faultb[0];
	pmu->masks[MT6360_PMU_FAULTB_BANK + 1] = faultb[1] | GENMASK(6, 0);
	ret = mt6360_block_write(pmu, MT6360_PMU_IRQ_MASK, sizeof(pmu->masks),
				 pmu->masks);
	if (ret)
		goto out;
	ret = mt6360_block_read(pmu, MT6360_PMU_IRQ_STATUS, sizeof(events),
				events);
	if (ret)
		goto out;
	ret = mt6360_block_write(pmu, MT6360_PMU_IRQ_STATUS, sizeof(events),
				 events);
out:
	ungate = mt6360_pmu_reg_write(pmu, MT6360_PMU_IND_MASK, 0);
	return ret ?: ungate;
}

static void mt6360_pmu_irq_bus_lock(struct irq_data *d)
{
	struct mt6360_pmu *pmu = irq_data_get_irq_chip_data(d);

	mutex_lock(&pmu->mask_lock);
	if (mt6360_pmu_reg_write(pmu, MT6360_PMU_IND_MASK, 0xff))
		dev_err(&pmu->client->dev, "failed to mask PMU indicator\n");
}

static void mt6360_pmu_irq_enable(struct irq_data *d)
{
	struct mt6360_pmu *pmu = irq_data_get_irq_chip_data(d);

	pmu->masks[d->hwirq >> 3] &= ~BIT(d->hwirq & 7);
}

static void mt6360_pmu_irq_disable(struct irq_data *d)
{
	struct mt6360_pmu *pmu = irq_data_get_irq_chip_data(d);

	pmu->masks[d->hwirq >> 3] |= BIT(d->hwirq & 7);
}

static void mt6360_pmu_irq_bus_sync_unlock(struct irq_data *d)
{
	struct mt6360_pmu *pmu = irq_data_get_irq_chip_data(d);
	struct device *dev = &pmu->client->dev;
	unsigned int bank = d->hwirq >> 3;

	if (mt6360_pmu_reg_write(pmu, MT6360_PMU_IRQ_STATUS + bank,
				 BIT(d->hwirq & 7)))
		dev_err(dev, "failed to clear PMU IRQ %lu\n", d->hwirq);
	if (mt6360_pmu_reg_write(pmu, MT6360_PMU_IRQ_MASK + bank,
				 pmu->masks[bank]))
		dev_err(dev, "failed to update PMU IRQ mask %u\n", bank);
	if (mt6360_pmu_reg_write(pmu, MT6360_PMU_IND_MASK, 0))
		dev_err(dev, "failed to unmask PMU indicator\n");
	mutex_unlock(&pmu->mask_lock);
}

static struct irq_chip mt6360_pmu_irq_chip = {
	.name = "mt6360_pmu_irqs",
	.irq_enable = mt6360_pmu_irq_enable,
	.irq_disable = mt6360_pmu_irq_disable,
	.irq_bus_lock = mt6360_pmu_irq_bus_lock,
	.irq_bus_sync_unlock = mt6360_pmu_irq_bus_sync_unlock,
};

static int mt6360_pmu_irq_domain_map(struct irq_domain *domain,
				     unsigned int virq, irq_hw_number_t hwirq)
{
	struct mt6360_pmu *pmu = domain->host_data;

	if (hwirq >= MT6360_PMU_IRQ_COUNT)
		return -EINVAL;
	irq_set_chip_data(virq, pmu);
	irq_set_chip_and_handler(virq, &mt6360_pmu_irq_chip, handle_simple_irq);
	irq_set_nested_thread(virq, true);
	irq_set_parent(virq, pmu->irq);
	irq_set_noprobe(virq);
	return 0;
}

static void mt6360_pmu_irq_domain_unmap(struct irq_domain *domain,
					unsigned int virq)
{
	irq_set_chip_and_handler(virq, NULL, NULL);
	irq_set_chip_data(virq, NULL);
}

static const struct irq_domain_ops mt6360_pmu_irq_domain_ops = {
	.map = mt6360_pmu_irq_domain_map,
	.unmap = mt6360_pmu_irq_domain_unmap,
	.xlate = irq_domain_xlate_onetwocell,
};

static irqreturn_t mt6360_pmu_irq_handler(int irq, void *data)
{
	struct mt6360_pmu *pmu = data;
	struct device *dev = &pmu->client->dev;
	u8 pending[MT6360_PMU_IRQ_BANKS], masks[MT6360_PMU_IRQ_BANKS];
	unsigned int bank, bit, virq;
	int ret;

	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		return IRQ_HANDLED;
	}

	mutex_lock(&pmu->mask_lock);
	ret = mt6360_block_read(pmu, MT6360_PMU_IRQ_STATUS, sizeof(pending),
				pending);
	memcpy(masks, pmu->masks, sizeof(masks));
	mutex_unlock(&pmu->mask_lock);
	if (ret)
		goto out;

	/* Leave FAULTB handling to its owner. Never acknowledge masked bits. */
	masks[MT6360_PMU_FAULTB_BANK] = 0xff;
	masks[MT6360_PMU_FAULTB_BANK + 1] |= BIT(7);
	for (bank = 0; bank < ARRAY_SIZE(pending); bank++) {
		pending[bank] &= ~masks[bank];
		for (bit = 0; bit < 8; bit++) {
			if (!(pending[bank] & BIT(bit)))
				continue;
			virq = irq_find_mapping(pmu->domain, bank * 8 + bit);
			if (virq)
				handle_nested_irq(virq);
			else
				dev_warn_ratelimited(dev, "unmapped PMU IRQ %u\n",
						     bank * 8 + bit);
		}
	}
	ret = mt6360_block_write(pmu, MT6360_PMU_IRQ_STATUS, sizeof(pending),
				 pending);
	if (!ret)
		ret = mt6360_pmu_reg_update_bits(pmu, MT6360_PMU_IRQ_CTRL,
						 MT6360_PMU_IRQ_RETRIGGER,
						 MT6360_PMU_IRQ_RETRIGGER);
out:
	if (ret)
		dev_err_ratelimited(dev, "PMU interrupt I/O failed: %d\n", ret);
	pm_runtime_put(dev);
	return IRQ_HANDLED;
}

static void mt6360_pmu_remove_domain(struct mt6360_pmu *pmu)
{
	unsigned int i, virq;

	for (i = 0; i < MT6360_PMU_IRQ_COUNT; i++) {
		virq = irq_find_mapping(pmu->domain, i);
		if (virq)
			irq_dispose_mapping(virq);
	}
	irq_domain_remove(pmu->domain);
}

static int mt6360_pmu_irq_register(struct mt6360_pmu *pmu,
				   struct device_node *np)
{
	struct device *dev = &pmu->client->dev;
	const char *label;
	int gpio, ret;

	gpio = of_get_named_gpio(np, "mt6360,intr_gpio", 0);
	if (gpio < 0)
		return gpio;
	ret = mt6360_pmu_irq_maskall(pmu);
	if (ret)
		return ret;

	label = devm_kasprintf(dev, GFP_KERNEL, "%s.irq", dev_name(dev));
	if (!label)
		return -ENOMEM;
	ret = devm_gpio_request_one(dev, gpio, GPIOF_IN, label);
	if (ret)
		return ret;
	pmu->irq = gpio_to_irq(gpio);
	if (pmu->irq < 0)
		return pmu->irq;

	pmu->domain = irq_domain_add_linear(np, MT6360_PMU_IRQ_COUNT,
					    &mt6360_pmu_irq_domain_ops, pmu);
	if (!pmu->domain)
		return -ENOMEM;
	ret = devm_request_threaded_irq(dev, pmu->irq, NULL,
					mt6360_pmu_irq_handler,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					dev_name(dev), pmu);
	if (ret) {
		mt6360_pmu_remove_domain(pmu);
		return ret;
	}
	device_init_wakeup(dev, true);
	return 0;
}

static void mt6360_pmu_irq_unregister(struct mt6360_pmu *pmu)
{
	struct device *dev = &pmu->client->dev;

	devm_free_irq(dev, pmu->irq, pmu);
	mt6360_pmu_remove_domain(pmu);
	device_init_wakeup(dev, false);
	mt6360_pmu_irq_maskall(pmu);
}

static struct device_node *mt6360_pmu_node(struct device_node *client_np)
{
	struct device_node *bus, *np;

	if (!client_np)
		return NULL;
	if (of_property_read_bool(client_np, "interrupt-controller"))
		return of_node_get(client_np);
	bus = of_get_parent(client_np);
	if (!bus)
		return NULL;
	np = of_get_child_by_name(bus, "mt6360_pmu_dts");
	of_node_put(bus);
	return np;
}

static int mt6360_pmu_subdev_register(struct mt6360_pmu *pmu,
				      struct device_node *np)
{
	struct device_node *child;

	if (!IS_ENABLED(CONFIG_MT6360_PMU_CHARGER_TYPE_DETECT))
		return 0;
	for_each_available_child_of_node(np, child) {
		if (!of_device_is_compatible(child, "mediatek,mt6360_pmu_chg"))
			continue;
		/* of_device_alloc maps the named IRQ resources in our domain. */
		pmu->chg = of_platform_device_create(child, "mt6360_pmu_chg",
						     &pmu->client->dev);
		of_node_put(child);
		return pmu->chg ? 0 : -ENODEV;
	}
	return -ENODEV;
}

static int mt6360_pmu_i2c_probe(struct i2c_client *client,
				const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct device_node *np;
	struct mt6360_pmu *pmu;
	u32 int_ret = 0;
	int rev, ret;

	rev = i2c_smbus_read_byte_data(client, MT6360_PMU_DEV_INFO);
	if (rev < 0)
		return rev;
	if ((rev & MT6360_PMU_VENDOR_MASK) != MT6360_PMU_VENDOR_ID)
		return -ENODEV;

	np = mt6360_pmu_node(dev->of_node);
	if (!of_device_is_available(np) ||
	    !of_property_read_bool(np, "interrupt-controller")) {
		of_node_put(np);
		return -ENODEV;
	}
	pmu = devm_kzalloc(dev, sizeof(*pmu), GFP_KERNEL);
	if (!pmu) {
		ret = -ENOMEM;
		goto put_node;
	}
	pmu->client = client;
	mutex_init(&pmu->io_lock);
	mutex_init(&pmu->mask_lock);
	i2c_set_clientdata(client, pmu);
	pm_runtime_set_active(dev);

	of_property_read_u32(np, "int_ret", &int_ret);
	ret = mt6360_pmu_reg_update_bits(pmu, MT6360_PMU_IRQ_CTRL,
					  MT6360_PMU_INT_RET, int_ret);
	if (ret)
		goto inactive;
	pm_runtime_enable(dev);
	ret = mt6360_pmu_irq_register(pmu, np);
	if (ret)
		goto disable_pm;
	ret = mt6360_pmu_subdev_register(pmu, np);
	if (ret)
		goto free_irq;
	dev_info(dev, "MT6360 PMU revision %x, IRQ %d\n", rev & 0xf, pmu->irq);
	of_node_put(np);
	return 0;

free_irq:
	mt6360_pmu_irq_unregister(pmu);
disable_pm:
	pm_runtime_disable(dev);
inactive:
	pm_runtime_set_suspended(dev);
put_node:
	of_node_put(np);
	return ret;
}

static int mt6360_pmu_i2c_remove(struct i2c_client *client)
{
	struct mt6360_pmu *pmu = i2c_get_clientdata(client);

	if (pmu->chg)
		of_platform_device_destroy(&pmu->chg->dev, NULL);
	mt6360_pmu_irq_unregister(pmu);
	pm_runtime_disable(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	return 0;
}

static int __maybe_unused mt6360_pmu_i2c_suspend(struct device *dev)
{
	struct mt6360_pmu *pmu = dev_get_drvdata(dev);

	if (device_may_wakeup(dev))
		enable_irq_wake(pmu->irq);
	disable_irq(pmu->irq);
	return 0;
}

static int __maybe_unused mt6360_pmu_i2c_resume(struct device *dev)
{
	struct mt6360_pmu *pmu = dev_get_drvdata(dev);

	enable_irq(pmu->irq);
	if (device_may_wakeup(dev))
		disable_irq_wake(pmu->irq);
	return 0;
}

static SIMPLE_DEV_PM_OPS(mt6360_pmu_pm_ops, mt6360_pmu_i2c_suspend,
			 mt6360_pmu_i2c_resume);

static const struct of_device_id mt6360_pmu_of_id[] = {
	{ .compatible = "mediatek,mt6360_pmu" },
	{ .compatible = "mediatek,subpmic" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6360_pmu_of_id);

static const struct i2c_device_id mt6360_pmu_i2c_id[] = {
	{ "mt6360_pmu", 0 },
	{}
};
MODULE_DEVICE_TABLE(i2c, mt6360_pmu_i2c_id);

static struct i2c_driver mt6360_pmu_i2c_driver = {
	.driver = {
		.name = "mt6360_pmu",
		.of_match_table = mt6360_pmu_of_id,
		.pm = &mt6360_pmu_pm_ops,
	},
	.probe = mt6360_pmu_i2c_probe,
	.remove = mt6360_pmu_i2c_remove,
	.id_table = mt6360_pmu_i2c_id,
};
module_i2c_driver(mt6360_pmu_i2c_driver);

MODULE_DESCRIPTION("MT6360 PMU interrupt controller for MT6877");
MODULE_LICENSE("GPL v2");
