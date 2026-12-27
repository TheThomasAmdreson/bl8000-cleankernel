// SPDX-License-Identifier: GPL-2.0
/* The factory fusb304 driver matches mediatek,fusb340 on the BL8000. */
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/usb/typec_mux.h>

struct fusb340 {
	struct typec_switch *sw;
	struct pinctrl *pins;
	struct pinctrl_state *up;
	struct pinctrl_state *down;
	struct mutex lock;
	enum typec_orientation orientation;
	bool sleeping;
};

static int fusb304_switch_set(struct typec_switch *sw,
			       enum typec_orientation orientation)
{
	struct fusb340 *mux = typec_switch_get_drvdata(sw);
	int ret = 0;

	mutex_lock(&mux->lock);
	if (mux->sleeping && orientation != TYPEC_ORIENTATION_NONE) {
		ret = -EBUSY;
		goto out;
	}
	switch (orientation) {
	case TYPEC_ORIENTATION_NORMAL:
		ret = pinctrl_select_state(mux->pins, mux->up);
		break;
	case TYPEC_ORIENTATION_REVERSE:
		ret = pinctrl_select_state(mux->pins, mux->down);
		break;
	case TYPEC_ORIENTATION_NONE:
		/* No enable/disable pins on this selector. U3_EN is separate. */
		break;
	default:
		ret = -EINVAL;
	}
	if (!ret)
		mux->orientation = orientation;
out:
	mutex_unlock(&mux->lock);
	return ret;
}

static int fusb304_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct typec_switch_desc desc = {};
	struct fusb340 *mux;

	mux = devm_kzalloc(dev, sizeof(*mux), GFP_KERNEL);
	if (!mux)
		return -ENOMEM;
	mutex_init(&mux->lock);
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

/* Image +0x7cfc8 and the board overlay provide only GPIO6 direction.
 * Keep the selector passive until the TCPC qualifies a new attachment.
 */
static int __maybe_unused fusb304_suspend(struct device *dev)
{
	struct fusb340 *mux = dev_get_drvdata(dev);
	int ret = 0;

	if (!IS_ENABLED(CONFIG_BL8000_SYSTEM_SLEEP))
		return 0;
	if (!mutex_trylock(&mux->lock))
		return -EBUSY;
	if (mux->orientation == TYPEC_ORIENTATION_NONE)
		mux->sleeping = true;
	else
		ret = -EBUSY;
	mutex_unlock(&mux->lock);
	return ret;
}

static int __maybe_unused fusb304_resume(struct device *dev)
{
	struct fusb340 *mux = dev_get_drvdata(dev);

	mutex_lock(&mux->lock);
	mux->sleeping = false;
	mutex_unlock(&mux->lock);
	return 0;
}

static SIMPLE_DEV_PM_OPS(fusb304_pm, fusb304_suspend, fusb304_resume);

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
		.pm = &fusb304_pm,
	},
};
module_platform_driver(fusb304_driver);

MODULE_DESCRIPTION("BL8000 USB3 FUSB340 orientation selector");
MODULE_LICENSE("GPL v2");
