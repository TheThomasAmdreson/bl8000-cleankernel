// SPDX-License-Identifier: GPL-2.0
/* The factory fusb304 driver matches mediatek,fusb340 on the BL8000. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/usb/typec_mux.h>

struct fusb340 {
	struct typec_switch *sw;
	struct pinctrl *pins;
	struct pinctrl_state *up;
	struct pinctrl_state *down;
};

static int fusb304_switch_set(struct typec_switch *sw,
			       enum typec_orientation orientation)
{
	struct fusb340 *mux = typec_switch_get_drvdata(sw);

	switch (orientation) {
	case TYPEC_ORIENTATION_NORMAL:
		return pinctrl_select_state(mux->pins, mux->up);
	case TYPEC_ORIENTATION_REVERSE:
		return pinctrl_select_state(mux->pins, mux->down);
	case TYPEC_ORIENTATION_NONE:
		/* No enable/disable pins on this selector. U3_EN is separate. */
		return 0;
	default:
		return -EINVAL;
	}
}

static int fusb304_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct typec_switch_desc desc = {};
	struct fusb340 *mux;

	mux = devm_kzalloc(dev, sizeof(*mux), GFP_KERNEL);
	if (!mux)
		return -ENOMEM;
	mux->pins = devm_pinctrl_get(dev);
	if (IS_ERR(mux->pins))
		return PTR_ERR(mux->pins);
	mux->up = pinctrl_lookup_state(mux->pins, "sel_up");
	if (IS_ERR(mux->up))
		return PTR_ERR(mux->up);
	mux->down = pinctrl_lookup_state(mux->pins, "sel_down");
	if (IS_ERR(mux->down))
		return PTR_ERR(mux->down);

	desc.fwnode = of_fwnode_handle(dev->of_node);
	desc.set = fusb304_switch_set;
	desc.drvdata = mux;
	mux->sw = typec_switch_register(dev, &desc);
	if (IS_ERR(mux->sw))
		return PTR_ERR(mux->sw);
	platform_set_drvdata(pdev, mux);
	return 0;
}

static int fusb304_remove(struct platform_device *pdev)
{
	struct fusb340 *mux = platform_get_drvdata(pdev);

	typec_switch_unregister(mux->sw);
	return 0;
}

static const struct of_device_id fusb304_ids[] = {
	{ .compatible = "mediatek,fusb340" },
	{}
};
MODULE_DEVICE_TABLE(of, fusb304_ids);

static struct platform_driver fusb304_driver = {
	.probe = fusb304_probe,
	.remove = fusb304_remove,
	.driver = {
		.name = "fusb340",
		.of_match_table = fusb304_ids,
	},
};
module_platform_driver(fusb304_driver);

MODULE_DESCRIPTION("BL8000 USB3 FUSB340 orientation selector");
MODULE_LICENSE("GPL v2");
