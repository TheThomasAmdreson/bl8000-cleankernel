// SPDX-License-Identifier: GPL-2.0
/*
 * MT6360 BC1.2 detection for the USB device path on MT6877.
 * The Type-C policy supplies attachment. The PMU classifies the port.
 * This driver does not configure charge limits, boost or fast charging.
 */
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/phy/phy-mtk-tphy.h>
#include <linux/platform_device.h>
#include <linux/power/mt6360-bc12.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <asm/unaligned.h>

#include "mt6360_pmu.h"

#define MT6360_CHG_CTRL1		0x11
#define MT6360_USB_CTRL1		0x22
#define MT6360_USBCHGEN			BIT(7)
#define MT6360_USB_STATUS		0x27
#define MT6360_USB_STATUS_SHIFT		4
#define MT6360_USB_STATUS_MASK		0x07
#define MT6360_CHG_STATUS		0x4a
#define MT6360_CHRDET_STATUS		0xe7
#define MT6360_CHRDET_EXT		BIT(4)
#define MT6360_CDP_CHECKS		200
#define MT6360_CDP_INTERVAL_MS		100

struct mt6360_bc12 {
	struct device *dev;
	struct mt6360_pmu *pmu;
	struct phy *usb2;
	struct power_supply *psy;
	struct power_supply_desc desc;
	struct mutex lock;
	struct delayed_work ready_work;
	unsigned int checks;
	bool attach;
	bool online;
	bool usbchgen;
	bool reset_failed;
	bool chrdet_ext;
	int detected;
	bool removing;
	enum mt6360_charger_type type;
};

/*
 * Explicit diagnostic only. Image +86fff8 and +87018c read 0x4a,
 * table +1a346e8 decodes bits 7:6. No ADC conversion, CHG_CTRL1 read,
 * event acknowledgment, power-supply uevent callback or periodic work.
 */
static ssize_t chg_state_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	static const char * const states[] = {
		"ready", "progress", "done", "fault",
	};
	struct mt6360_bc12 *bc = dev_get_drvdata(dev);
	unsigned int code;
	int raw;

	if (!bc)
		return -ENODEV;
	mutex_lock(&bc->lock);
	raw = bc->removing ? -ENODEV :
		mt6360_pmu_reg_read(bc->pmu, MT6360_CHG_STATUS);
	mutex_unlock(&bc->lock);
	if (raw < 0)
		return raw;

	code = (raw >> 6) & 3;
	return scnprintf(buf, PAGE_SIZE, "state=%s code=%u raw=%02x\n",
			 states[code], code, (unsigned int)raw);
}
static struct device_attribute dev_attr_chg_state =
	__ATTR_RO_MODE(chg_state, 0400);

/* Cached observations only. Do not query the charger IC when a reader
 * checks for a cable. A failed CHRDET read is distinct from DETACH.
 */
static ssize_t cable_state_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct mt6360_bc12 *bc = dev_get_drvdata(dev);
	ssize_t ret = -ENODEV;

	if (!bc)
		return ret;
	mutex_lock(&bc->lock);
	if (!bc->removing)
		ret = scnprintf(buf, PAGE_SIZE,
				"attach=%d online=%d detected=%d type=%d\n",
				bc->attach, bc->online, READ_ONCE(bc->detected),
				bc->type);
	mutex_unlock(&bc->lock);
	return ret;
}
static struct device_attribute dev_attr_cable_state =
	__ATTR_RO_MODE(cable_state, 0400);

static struct attribute *mt6360_diag_attrs[] = {
	&dev_attr_chg_state.attr,
	&dev_attr_cable_state.attr,
	NULL,
};

static const struct attribute_group mt6360_diag_group = {
	.attrs = mt6360_diag_attrs,
};

/*
 * Factory readback only. Keep the explicit register list independent of
 * the watchdog service register, event banks and PMU ADC programming.
 * See Documentation/bl8000/charger-state.rst for the Image offsets.
 */
enum mt6360_power_item {
	PWR_CHARGE, PWR_AICR, PWR_CV, PWR_MIVR, PWR_ICHG, PWR_IEOC,
	PWR_TIMER, PWR_STATUS, PWR_STAT1, PWR_STAT2, PWR_STAT4,
};

static const u8 mt6360_power_regs[] = {
	[PWR_CHARGE] = 0x12,
	[PWR_AICR]   = 0x13,
	[PWR_CV]     = 0x14,
	[PWR_MIVR]   = 0x16,
	[PWR_ICHG]   = 0x17,
	[PWR_IEOC]   = 0x19,
	[PWR_TIMER]  = 0x1c,
	[PWR_STATUS] = MT6360_CHG_STATUS,
	[PWR_STAT1]  = 0xe0,
	[PWR_STAT2]  = 0xe1,
	[PWR_STAT4]  = 0xe3,
};

/* Reject selectors outside the factory encoding instead of extrapolating. */
static const char *mt6360_setting(char *s, unsigned int code, unsigned int max,
				   unsigned int base, unsigned int step)
{
	if (code > max)
		return "na";
	scnprintf(s, 12, "%u", base + code * step);
	return s;
}

static ssize_t power_state_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	static const char * const states[] = {
		"ready", "progress", "done", "fault",
	};
	struct mt6360_bc12 *bc = dev_get_drvdata(dev);
	u8 v[ARRAY_SIZE(mt6360_power_regs)];
	unsigned int i, code;
	char ichg[12], mivr[12], cv[12];
	int before, ret;

	if (!bc)
		return -ENODEV;
	if (!mutex_trylock(&bc->lock))
		return -EBUSY;
	if (bc->removing) {
		ret = -ENODEV;
		goto out;
	}
	before = READ_ONCE(bc->detected);
	for (i = 0; i < ARRAY_SIZE(mt6360_power_regs); i++) {
		ret = mt6360_pmu_reg_read(bc->pmu, mt6360_power_regs[i]);
		if (ret < 0)
			goto out;
		v[i] = ret;
		if (READ_ONCE(bc->detected) != before) {
			ret = -EAGAIN;
			goto out;
		}
	}
	mutex_unlock(&bc->lock);

	code = v[PWR_STATUS] >> 6;
	ret = scnprintf(buf, PAGE_SIZE,
			"state=%s code=%u charge_enable=%d",
			states[code], code, v[PWR_CHARGE] & 1);
	ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			 " termination_enable=%d safety_timer_enable=%d",
			 !!(v[PWR_CHARGE] & BIT(4)), !!(v[PWR_TIMER] & BIT(1)));
	ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			 " thermal_regulation=%d mivr_active=%d",
			 !!(v[PWR_STAT1] & BIT(4)), !!(v[PWR_STAT1] & BIT(6)));
	ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			 " vbus_overvoltage=%d timer_flag=%d",
			 !!(v[PWR_STAT2] & BIT(7)), !!(v[PWR_STAT4] & BIT(3)));
	ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			 " ichg_set_ua=%s aicr_set_ua=%d",
			 mt6360_setting(ichg, v[PWR_ICHG] >> 2, 49,
					100000, 100000),
			 100000 + (v[PWR_AICR] >> 2) * 50000);
	ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			 " mivr_set_uv=%s cv_set_uv=%s ieoc_set_ua=%d\n",
			 mt6360_setting(mivr, v[PWR_MIVR] >> 1, 95,
					3900000, 100000),
			 mt6360_setting(cv, v[PWR_CV] >> 1, 81,
					3900000, 10000),
			 100000 + (v[PWR_IEOC] >> 4) * 50000);
	return ret;
out:
	mutex_unlock(&bc->lock);
	return ret;
}

static struct device_attribute dev_attr_power_state =
	__ATTR_RO_MODE(power_state, 0400);

static struct attribute *mt6360_power_attrs[] = {
	&dev_attr_power_state.attr,
	NULL,
};

static const struct attribute_group mt6360_power_group = {
	.attrs = mt6360_power_attrs,
};

static enum power_supply_property mt6360_bc12_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_TYPE,
};

static enum power_supply_usb_type mt6360_bc12_usb_types[] = {
	POWER_SUPPLY_USB_TYPE_UNKNOWN,
	POWER_SUPPLY_USB_TYPE_SDP,
	POWER_SUPPLY_USB_TYPE_CDP,
	POWER_SUPPLY_USB_TYPE_DCP,
};

static enum power_supply_usb_type
mt6360_usb_type(enum mt6360_charger_type type)
{
	switch (type) {
	case MT6360_STANDARD_HOST:
		return POWER_SUPPLY_USB_TYPE_SDP;
	case MT6360_CHARGING_HOST:
		return POWER_SUPPLY_USB_TYPE_CDP;
	case MT6360_NONSTANDARD_CHARGER:
	case MT6360_STANDARD_CHARGER:
		return POWER_SUPPLY_USB_TYPE_DCP;
	default:
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	}
}

static enum power_supply_type
mt6360_supply_type(enum mt6360_charger_type type)
{
	switch (type) {
	case MT6360_STANDARD_HOST:
		return POWER_SUPPLY_TYPE_USB;
	case MT6360_CHARGING_HOST:
		return POWER_SUPPLY_TYPE_USB_CDP;
	case MT6360_NONSTANDARD_CHARGER:
	case MT6360_STANDARD_CHARGER:
		return POWER_SUPPLY_TYPE_USB_DCP;
	default:
		return POWER_SUPPLY_TYPE_UNKNOWN;
	}
}

static int mt6360_bc12_get_property(struct power_supply *psy,
				    enum power_supply_property prop,
				    union power_supply_propval *val)
{
	struct mt6360_bc12 *bc = power_supply_get_drvdata(psy);
	enum mt6360_charger_type type = READ_ONCE(bc->type);

	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = type != MT6360_CHARGER_UNKNOWN;
		break;
	case POWER_SUPPLY_PROP_TYPE:
		val->intval = mt6360_supply_type(type);
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = mt6360_usb_type(type);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

/* The MediaTek charger consumes its own charger-type enumeration, not
 * POWER_SUPPLY_USB_TYPE_*. Always send ONLINE before CHARGE_TYPE.
 */
static int mt6360_report(struct mt6360_bc12 *bc, bool online,
			  enum mt6360_charger_type type)
{
	struct power_supply *charger;
	union power_supply_propval val;
	int ret = -ENODEV;

	bc->online = online;
	WRITE_ONCE(bc->type, type);
	WRITE_ONCE(bc->desc.type, mt6360_supply_type(type));
	charger = power_supply_get_by_name("charger");
	if (charger) {
		val.intval = online;
		ret = power_supply_set_property(charger, POWER_SUPPLY_PROP_ONLINE,
						&val);
		if (ret)
			dev_warn(bc->dev, "charger ONLINE failed: %d\n", ret);
		val.intval = type;
		ret = power_supply_set_property(charger,
						POWER_SUPPLY_PROP_CHARGE_TYPE, &val);
		power_supply_put(charger);
	}
	if (ret)
		dev_warn(bc->dev, "charger type report failed: %d\n", ret);
	power_supply_changed(bc->psy);
	sysfs_notify(&bc->dev->kobj, NULL, "cable_state");
	return ret;
}

static int mt6360_set_usbsw_state(struct mt6360_bc12 *bc, bool detect)
{
	return phy_set_mode_ext(bc->usb2, PHY_MODE_USB_DEVICE,
				detect ? MTK_PHY_BC11_SET : MTK_PHY_BC11_CLR);
}

static int __mt6360_enable_usbchgen(struct mt6360_bc12 *bc, bool enable)
{
	int ret, phy_ret;

	phy_ret = mt6360_set_usbsw_state(bc, enable);
	if (enable && phy_ret)
		return phy_ret;
	ret = mt6360_pmu_reg_update_bits(bc->pmu, MT6360_USB_CTRL1,
					  MT6360_USBCHGEN,
					  enable ? MT6360_USBCHGEN : 0);
	if (!ret)
		bc->usbchgen = enable;
	else if (enable)
		mt6360_set_usbsw_state(bc, false);
	return ret ?: phy_ret;
}

static bool is_usb_rdy(struct device *dev)
{
	struct device_node *usb;
	bool ready;

	usb = of_parse_phandle(dev->of_node, "usb", 0);
	ready = usb && of_property_read_bool(usb, "gadget-ready");
	of_node_put(usb);
	return ready;
}

static bool mt6360_meta_boot(struct device *dev)
{
	struct device_node *chosen;
	const u8 *tag;
	bool meta = false;
	int len;

	chosen = of_parse_phandle(dev->of_node, "bootmode", 0);
	if (!chosen)
		return false;
	tag = of_get_property(chosen, "atag,boot", &len);
	if (tag && len >= 12)
		meta = get_unaligned_le32(tag + 8) == 1;
	of_node_put(chosen);
	return meta;
}

/* Wait for the first gadget pullup without occupying the Type-C thread
 * or preventing the nested PMU interrupt thread from servicing WDTMRI.
 */
static int mt6360_wait_gadget(struct mt6360_bc12 *bc)
{
	if (bc->checks < MT6360_CDP_CHECKS) {
		if (!is_usb_rdy(bc->dev)) {
			bc->checks++;
			mod_delayed_work(system_wq, &bc->ready_work,
					 msecs_to_jiffies(MT6360_CDP_INTERVAL_MS));
			return 0;
		}
	} else {
		dev_warn(bc->dev, "CDP timeout waiting for the gadget\n");
	}
	return __mt6360_enable_usbchgen(bc, true);
}

static void mt6360_ready_work(struct work_struct *work)
{
	struct mt6360_bc12 *bc =
		container_of(to_delayed_work(work), struct mt6360_bc12, ready_work);
	int ret;

	mutex_lock(&bc->lock);
	if (bc->attach && !bc->usbchgen && !bc->removing) {
		ret = mt6360_wait_gadget(bc);
		if (ret) {
			bc->attach = false;
			bc->reset_failed = true;
			dev_err(bc->dev, "BC1.2 enable failed: %d\n", ret);
		}
	}
	mutex_unlock(&bc->lock);
}

static int mt6360_chgdet_pre_process(struct mt6360_bc12 *bc)
{
	if (mt6360_meta_boot(bc->dev))
		return mt6360_report(bc, true, MT6360_STANDARD_HOST);
	bc->checks = 0;
	return mt6360_wait_gadget(bc);
}

static int mt6360_chgdet_post_process(struct mt6360_bc12 *bc)
{
	enum mt6360_charger_type type;
	int ret, status, report;

	if (!bc->attach) {
		ret = __mt6360_enable_usbchgen(bc, false);
		if (ret)
			dev_err(bc->dev, "BC1.2 disable failed: %d\n", ret);
		report = mt6360_report(bc, false, MT6360_CHARGER_UNKNOWN);
		return ret ?: report;
	}

	if (bc->online) {
		if (bc->type != MT6360_STANDARD_CHARGER)
			return mt6360_set_usbsw_state(bc, false);
		return 0;
	}

	status = mt6360_pmu_reg_read(bc->pmu, MT6360_USB_STATUS);
	if (status < 0)
		return status;

	/* The table at Image+0x1a34180 dispatches values 1 through 5. */
	switch ((status >> MT6360_USB_STATUS_SHIFT) & MT6360_USB_STATUS_MASK) {
	case 1:
		/* The next attach interrupt may carry the final result. */
		return 0;
	case 2:
		type = MT6360_STANDARD_HOST;
		break;
	case 3:
		type = MT6360_NONSTANDARD_CHARGER;
		break;
	case 4:
		type = MT6360_STANDARD_CHARGER;
		break;
	case 5:
		type = MT6360_CHARGING_HOST;
		break;
	default:
		type = MT6360_CHARGER_UNKNOWN;
		break;
	}

	/* A data port needs the USB2 lines before the role notification.
	 * The PMU detector itself stays enabled until Type-C detaches.
	 */
	if (type != MT6360_STANDARD_CHARGER) {
		ret = mt6360_set_usbsw_state(bc, false);
		if (ret)
			return ret;
	}
	return mt6360_report(bc, true, type);
}

int mt6360_enable_chg_type_det(struct device *dev, bool enable)
{
	struct mt6360_bc12 *bc;
	bool drain = false;
	int ret = 0;

	if (!dev || !of_device_is_compatible(dev->of_node,
					      "mediatek,mt6360_pmu_chg"))
		return -ENODEV;
	device_lock(dev);
	bc = dev_get_drvdata(dev);
	if (!bc || IS_ERR_OR_NULL(bc->psy)) {
		ret = -ENODEV;
		goto out;
	}

	/* A worker from the old session must not run with the new attach
	 * flag. Neither the work nor the nested PMU IRQ takes device_lock.
	 */
	if (!enable)
		cancel_delayed_work_sync(&bc->ready_work);
	mutex_lock(&bc->lock);
	if (bc->removing) {
		ret = -ENODEV;
	} else if (enable && bc->reset_failed) {
		ret = -EIO;
	} else if (bc->attach != enable || bc->reset_failed) {
		bc->attach = enable;
		if (enable) {
			ret = mt6360_chgdet_pre_process(bc);
			if (ret && !bc->online) {
				bc->attach = false;
				bc->reset_failed = true;
			}
		} else {
			ret = mt6360_chgdet_post_process(bc);
			bc->reset_failed = !!ret;
			drain = !ret;
		}
	}
	mutex_unlock(&bc->lock);
	if (drain) {
		/* The parent can be waiting in mt6360_pmu_attachi_handler.
		 * Keep attach false and drop bc->lock before synchronizing.
		 */
		ret = mt6360_pmu_drain_attachi(bc->pmu);
		if (ret) {
			mutex_lock(&bc->lock);
			bc->reset_failed = true;
			mutex_unlock(&bc->lock);
		}
	}
out:
	device_unlock(dev);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6360_enable_chg_type_det);

static irqreturn_t mt6360_pmu_attachi_handler(int irq, void *data)
{
	struct mt6360_bc12 *bc = data;
	int ret = 0;

	mutex_lock(&bc->lock);
	if (bc->usbchgen && bc->attach && !bc->removing)
		ret = mt6360_chgdet_post_process(bc);
	mutex_unlock(&bc->lock);
	if (ret)
		dev_err_ratelimited(bc->dev, "BC1.2 result failed: %d\n", ret);
	return IRQ_HANDLED;
}

static irqreturn_t mt6360_pmu_chrdet_ext_evt_handler(int irq, void *data)
{
	struct mt6360_bc12 *bc = data;
	bool present;
	int status;

	status = mt6360_pmu_reg_read(bc->pmu, MT6360_CHRDET_STATUS);
	WRITE_ONCE(bc->detected, status < 0 ? status :
		   !!(status & MT6360_CHRDET_EXT));
	sysfs_notify(&bc->dev->kobj, NULL, "cable_state");
	if (status < 0) {
		dev_err_ratelimited(bc->dev, "CHRDET read failed: %d\n", status);
		return IRQ_HANDLED;
	}
	present = !!(status & MT6360_CHRDET_EXT);
	if (present != bc->chrdet_ext) {
		bc->chrdet_ext = present;
		dev_dbg(bc->dev, "CHRDET_EXT = %d\n", present);
	}
	/* This event does not replace a Type-C attachment notification. */
	return IRQ_HANDLED;
}

static irqreturn_t mt6360_pmu_wdtmri_handler(int irq, void *data)
{
	struct mt6360_bc12 *bc = data;
	int ret;

	/* Reading CHG_CTRL1 services the PMU watchdog. Do not change its mode. */
	ret = mt6360_pmu_reg_read(bc->pmu, MT6360_CHG_CTRL1);
	if (ret < 0)
		dev_err_ratelimited(bc->dev, "charger watchdog read failed: %d\n",
				    ret);
	return IRQ_HANDLED;
}

static const struct {
	const char *name;
	irq_handler_t handler;
} mt6360_pmu_chg_irq_desc[] = {
	{ "wdtmri", mt6360_pmu_wdtmri_handler },
	{ "attachi", mt6360_pmu_attachi_handler },
	{ "chrdet_ext_evt", mt6360_pmu_chrdet_ext_evt_handler },
};

static int mt6360_pmu_chg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct mt6360_bc12 *bc;
	const char *name;
	unsigned int i;
	int irq, ret;

	if (!dev->parent || !dev_get_drvdata(dev->parent))
		return -EPROBE_DEFER;
	bc = devm_kzalloc(dev, sizeof(*bc), GFP_KERNEL);
	if (!bc)
		return -ENOMEM;
	bc->dev = dev;
	bc->pmu = dev_get_drvdata(dev->parent);
	mutex_init(&bc->lock);
	INIT_DELAYED_WORK(&bc->ready_work, mt6360_ready_work);
	bc->usb2 = devm_phy_get(dev, "usb2-phy");
	if (IS_ERR(bc->usb2))
		return PTR_ERR(bc->usb2);

	ret = of_property_read_string(dev->of_node, "chg_name", &name);
	if (ret)
		return ret;
	bc->desc.name = name;
	bc->desc.type = POWER_SUPPLY_TYPE_UNKNOWN;
	bc->desc.properties = mt6360_bc12_props;
	bc->desc.num_properties = ARRAY_SIZE(mt6360_bc12_props);
	bc->desc.usb_types = mt6360_bc12_usb_types;
	bc->desc.num_usb_types = ARRAY_SIZE(mt6360_bc12_usb_types);
	bc->desc.get_property = mt6360_bc12_get_property;
	bc->desc.no_thermal = true;
	cfg.of_node = dev->of_node;
	cfg.drv_data = bc;

	platform_set_drvdata(pdev, bc);
	ret = mt6360_pmu_reg_read(bc->pmu, MT6360_CHRDET_STATUS);
	bc->detected = ret < 0 ? ret : !!(ret & MT6360_CHRDET_EXT);
	if (ret >= 0)
		bc->chrdet_ext = !!(ret & MT6360_CHRDET_EXT);
	ret = __mt6360_enable_usbchgen(bc, false);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(mt6360_pmu_chg_irq_desc); i++) {
		const char *irqname = mt6360_pmu_chg_irq_desc[i].name;

		irq = platform_get_irq_byname(pdev, irqname);
		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL,
					       mt6360_pmu_chg_irq_desc[i].handler,
					       IRQF_TRIGGER_FALLING, irqname, bc);
		if (ret)
			return ret;
	}

	bc->psy = devm_power_supply_register(dev, &bc->desc, &cfg);
	if (IS_ERR(bc->psy))
		return PTR_ERR(bc->psy);
	device_init_wakeup(dev, true);
	ret = devm_device_add_group(dev, &mt6360_diag_group);
	if (ret)
		dev_warn(dev, "charger diagnostics unavailable (%d)\n", ret);
	/* Failure of this optional file must not remove cable_state. */
	ret = devm_device_add_group(dev, &mt6360_power_group);
	if (ret)
		dev_warn(dev, "charger readback unavailable (%d)\n", ret);
	return 0;
}

static int mt6360_pmu_chg_remove(struct platform_device *pdev)
{
	struct mt6360_bc12 *bc = platform_get_drvdata(pdev);

	mutex_lock(&bc->lock);
	bc->removing = true;
	bc->attach = false;
	if (bc->usbchgen)
		__mt6360_enable_usbchgen(bc, false);
	mutex_unlock(&bc->lock);
	cancel_delayed_work_sync(&bc->ready_work);
	device_init_wakeup(&pdev->dev, false);
	return 0;
}

static const struct of_device_id mt6360_pmu_chg_of_id[] = {
	{ .compatible = "mediatek,mt6360_pmu_chg" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6360_pmu_chg_of_id);

static struct platform_driver mt6360_pmu_chg_driver = {
	.probe = mt6360_pmu_chg_probe,
	.remove = mt6360_pmu_chg_remove,
	.driver = {
		.name = "mt6360_pmu_chg",
		.of_match_table = mt6360_pmu_chg_of_id,
	},
};
module_platform_driver(mt6360_pmu_chg_driver);

MODULE_DESCRIPTION("MT6360 USB BC1.2 port detection for MT6877");
MODULE_LICENSE("GPL v2");
