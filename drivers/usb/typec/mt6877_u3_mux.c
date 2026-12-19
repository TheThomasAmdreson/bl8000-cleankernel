// SPDX-License-Identifier: GPL-2.0
/* MediaTek's switch-names binding predates the USB connector graph. */
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/slab.h>
#include <linux/usb/typec_mux.h>

#include "bus.h"
#include "mt6877_tcpc_internal.h"

struct mt6877_u3_mux {
	struct typec_switch *sw;
	struct typec_switch *selector;
	struct mutex lock;
	enum typec_orientation orientation;
};

/* Find an actual registered orientation switch using the 4.19 name API.
 * The connection is needed only during lookup. A managed supplier link
 * keeps the switch driver bound until its consumer has been removed.
 */
struct typec_switch *mt6877_switch_get(struct device *dev,
				       struct device_node *np)
{
	struct device_connection con = { .id = "orientation-switch" };
	struct typec_switch *sw = ERR_PTR(-EPROBE_DEFER);
	struct platform_device *supplier;
	char *name;

	if (!of_device_is_available(np))
		return ERR_PTR(-ENODEV);
	supplier = of_find_device_by_node(np);
	if (!supplier)
		return ERR_PTR(-EPROBE_DEFER);
	device_lock(&supplier->dev);
	if (!device_is_bound(&supplier->dev))
		goto put_supplier;

	name = kasprintf(GFP_KERNEL, "%s-switch", dev_name(&supplier->dev));
	if (!name) {
		sw = ERR_PTR(-ENOMEM);
		goto put_supplier;
	}
	con.endpoint[0] = dev_name(dev);
	con.endpoint[1] = name;
	device_connection_add(&con);
	sw = typec_switch_get(dev);
	device_connection_remove(&con);
	kfree(name);
	if (!sw)
		sw = ERR_PTR(-EPROBE_DEFER);
	if (!IS_ERR(sw) &&
	    !device_link_add(dev, &supplier->dev, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		typec_switch_put(sw);
		sw = ERR_PTR(-EINVAL);
	}
put_supplier:
	device_unlock(&supplier->dev);
	put_device(&supplier->dev);
	return sw;
}

static int mtk_typec_switch_set(struct typec_switch *sw,
				enum typec_orientation orientation)
{
	struct mt6877_u3_mux *mux = typec_switch_get_drvdata(sw);
	int ret = 0;

	mutex_lock(&mux->lock);
	if (mux->orientation != orientation) {
		ret = mux->selector->set(mux->selector, orientation);
		if (!ret)
			mux->orientation = orientation;
	}
	mutex_unlock(&mux->lock);
	return ret;
}

int mt6877_usb3_switch_set(struct typec_switch *sw, bool attached, bool cc2)
{
	enum typec_orientation orientation = TYPEC_ORIENTATION_NONE;

	/* mtk_extcon_tcpc_notifier passes 2 for CC1 and 1 for CC2. */
	if (attached)
		orientation = cc2 ? TYPEC_ORIENTATION_NORMAL :
				    TYPEC_ORIENTATION_REVERSE;
	return sw->set(sw, orientation);
}

static int typec_mux_switch_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct typec_switch_desc desc = {};
	struct device_node *parent, *np;
	struct mt6877_u3_mux *mux;
	const char *name;
	int ret;

	ret = of_property_read_string_index(dev->of_node, "switch-names", 0,
					    &name);
	if (ret)
		return ret;
	mux = devm_kzalloc(dev, sizeof(*mux), GFP_KERNEL);
	if (!mux)
		return -ENOMEM;
	mutex_init(&mux->lock);
	parent = of_get_parent(dev->of_node);
	if (!parent)
		return -ENODEV;
	np = of_get_child_by_name(parent, name);
	of_node_put(parent);
	if (!np || np == dev->of_node || !of_device_is_compatible(np,
							 "mediatek,fusb340")) {
		of_node_put(np);
		return -ENODEV;
	}
	mux->selector = mt6877_switch_get(dev, np);
	of_node_put(np);
	if (IS_ERR(mux->selector))
		return PTR_ERR(mux->selector);

	desc.fwnode = of_fwnode_handle(dev->of_node);
	desc.set = mtk_typec_switch_set;
	desc.drvdata = mux;
	mux->sw = typec_switch_register(dev, &desc);
	if (IS_ERR(mux->sw)) {
		typec_switch_put(mux->selector);
		return PTR_ERR(mux->sw);
	}
	platform_set_drvdata(pdev, mux);
	return 0;
}

static int typec_mux_switch_remove(struct platform_device *pdev)
{
	struct mt6877_u3_mux *mux = platform_get_drvdata(pdev);

	typec_switch_unregister(mux->sw);
	typec_switch_put(mux->selector);
	return 0;
}

static const struct of_device_id typec_mux_switch_ids[] = {
	{ .compatible = "mediatek,typec_switch" },
	{}
};
MODULE_DEVICE_TABLE(of, typec_mux_switch_ids);

static struct platform_driver typec_mux_switch_driver = {
	.probe = typec_mux_switch_probe,
	.remove = typec_mux_switch_remove,
	.driver = {
		.name = "mt6877-typec-switch",
		.of_match_table = typec_mux_switch_ids,
	},
};
module_platform_driver(typec_mux_switch_driver);

MODULE_DESCRIPTION("MT6877 Type-C USB3 switch routing");
MODULE_LICENSE("GPL v2");
