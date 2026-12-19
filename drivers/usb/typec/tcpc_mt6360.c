// SPDX-License-Identifier: GPL-2.0
/*
 * MT6360 TCPCI device on I2C5. Only the USB sink path is enabled.
 * See Documentation/bl8000/typec.rst for register and table provenance.
 */
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of_gpio.h>
#include <linux/semaphore.h>
#include <linux/usb/tcpm.h>
#include <asm/unaligned.h>

#include "tcpci.h"
#include "mt6877_tcpc_internal.h"

#define MT6360_VENDOR_ID		0x29cf
#define MT6360_PRODUCT_ID		0x6360
#define MT6360_EXT_STATUS_MASK		0x16
#define MT6360_PHY_CTRL1		0x80
#define MT6360_PHY_CTRL2		0x81
#define MT6360_PHY_CTRL3		0x82
#define MT6360_PHY_CTRL7		0x86
#define MT6360_CLK_CTRL1		0x87
#define MT6360_CLK_CTRL2		0x88
#define MT6360_VCONN_CTRL1		0x8c
#define MT6360_MODE_CTRL2		0x8f
#define MT6360_MODE_CTRL3		0x90
#define MT6360_MT_MASK1			0x91
#define MT6360_MT_INT1			0x96
#define MT6360_MT_ST1			0x9b
#define MT6360_MT_ST2			0x9c
#define MT6360_SWRESET			0xa0
#define MT6360_DEBOUNCE_CTRL1		0xa1
#define MT6360_DRP_CTRL1		0xa2
#define MT6360_DRP_CTRL2		0xa3
#define MT6360_WATCHDOG_CTRL		0xbe
#define MT6360_I2CRST_CTRL		0xbf
#define MT6360_PHY_CTRL11		0xca
#define MT6360_PHY_CTRL12		0xcb
#define MT6360_RX_CTRL1			0xce
#define MT6360_RX_CTRL2			0xcf
#define MT6360_VBUS_CTRL2		0xda
#define MT6360_VCONN_CTRL2		0xe2
#define MT6360_VCONN_CTRL3		0xe3
#define MT6360_CTD_CTRL2		0xec

#define MT6360_VSAFE0V			BIT(1)
#define MT6360_VCONN_SHTGND		BIT(3)
#define MT6360_VCONN_FAULTS		0x17
#define MT6360_TCPC_WATCHDOG		BIT(5)
#define MT6360_ALERT_VENDOR		BIT(15)
/* Keep the factory alert sources for CC, VBUS and faults. There is no
 * PD protocol engine in this path, so do not enable RX/TX interrupts.
 */
#define MT6360_SINK_ALERT_MASK		(MT6360_ALERT_VENDOR | TCPC_ALERT_FAULT | \
					 TCPC_ALERT_CC_STATUS | TCPC_ALERT_POWER_STATUS)
#define MT6360_RD_BOTH			(TCPC_ROLE_CTRL_CC_RD | \
					(TCPC_ROLE_CTRL_CC_RD << TCPC_ROLE_CTRL_CC2_SHIFT))
#define MT6360_I2C_ATTEMPTS		5
#define MT6360_IRQ_DRAIN_LIMIT		16

static const u8 mt6360_vend_alert_maskall[5];
static const u8 mt6360_vend_alert_clearall[] = { 0x3f, 0xdf, 0xff, 0xff, 0xff };
static const u8 mt6360_vend_alert_mask[] = { 0x0b, 0x17, 0, 0, 0 };

struct mt6360_tcpc {
	struct i2c_client *client;
	struct mt6877_typec tc;
	struct delayed_work irq_work;
	struct semaphore suspend_lock;
	struct wakeup_source *irq_ws;
	struct wakeup_source *io_ws;
	u32 rp_level;
	int gpio;
	int irq;
	bool ready;
	bool irq_wake;
};

static void mt6360_wakeup_unregister(void *data)
{
	wakeup_source_unregister(data);
}

static int mt6360_wakeup_init(struct mt6360_tcpc *chip)
{
	struct device *dev = &chip->client->dev;
	int ret;

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		return 0;
	chip->irq_ws = wakeup_source_register(dev, "mt6360_irq_wake_lock");
	if (!chip->irq_ws)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, mt6360_wakeup_unregister, chip->irq_ws);
	if (ret)
		return ret;
	chip->io_ws = wakeup_source_register(dev, "mt6360_i2c_wake_lock");
	if (!chip->io_ws)
		return -ENOMEM;
	return devm_add_action_or_reset(dev, mt6360_wakeup_unregister, chip->io_ws);
}

/* The ordered Type-C queue serializes read-modify-write operations.
 * The suspend semaphore keeps transfers off a suspended I2C adapter.
 */
static int mt6360_read_device(struct mt6360_tcpc *chip, u8 reg, u8 *buf,
			       u8 len)
{
	struct i2c_client *client = chip->client;
	int i, ret = -EIO;

	__pm_stay_awake(chip->io_ws);
	down(&chip->suspend_lock);
	for (i = 0; i < MT6360_I2C_ATTEMPTS; i++) {
		if (i)
			udelay(100);
		if (len == 1) {
			ret = i2c_smbus_read_byte_data(client, reg);
			if (ret >= 0) {
				*buf = ret;
				ret = 0;
			}
		} else {
			ret = i2c_smbus_read_i2c_block_data(client, reg, len, buf);
			if (ret >= 0)
				ret = ret == len ? 0 : -EIO;
		}
		if (!ret)
			break;
	}
	up(&chip->suspend_lock);
	__pm_relax(chip->io_ws);
	return ret;
}

static int mt6360_write_device(struct mt6360_tcpc *chip, u8 reg, const u8 *buf,
				u8 len)
{
	struct i2c_client *client = chip->client;
	int i, ret = -EIO;

	__pm_stay_awake(chip->io_ws);
	down(&chip->suspend_lock);
	for (i = 0; i < MT6360_I2C_ATTEMPTS; i++) {
		if (i)
			udelay(100);
		if (len == 1)
			ret = i2c_smbus_write_byte_data(client, reg, *buf);
		else
			ret = i2c_smbus_write_i2c_block_data(client, reg, len, buf);
		if (!ret)
			break;
	}
	up(&chip->suspend_lock);
	__pm_relax(chip->io_ws);
	return ret;
}

static int mt6360_read8(struct mt6360_tcpc *chip, u8 reg)
{
	u8 val;
	int ret = mt6360_read_device(chip, reg, &val, 1);

	return ret ?: val;
}

static int mt6360_write8(struct mt6360_tcpc *chip, u8 reg, u8 value)
{
	return mt6360_write_device(chip, reg, &value, 1);
}

static int mt6360_read16(struct mt6360_tcpc *chip, u8 reg)
{
	u8 data[2];
	int ret = mt6360_read_device(chip, reg, data, sizeof(data));

	return ret ?: get_unaligned_le16(data);
}

static int mt6360_write16(struct mt6360_tcpc *chip, u8 reg, u16 value)
{
	u8 data[2];

	put_unaligned_le16(value, data);
	return mt6360_write_device(chip, reg, data, sizeof(data));
}

static int mt6360_update(struct mt6360_tcpc *chip, u8 reg, u8 mask, u8 value)
{
	int old = mt6360_read8(chip, reg);

	if (old < 0)
		return old;
	return mt6360_write8(chip, reg, (old & ~mask) | (value & mask));
}

static int mt6360_check_revision(struct mt6360_tcpc *chip)
{
	int ret;

	ret = mt6360_read16(chip, TCPC_VENDOR_ID);
	if (ret < 0 || ret != MT6360_VENDOR_ID)
		return ret < 0 ? ret : -ENODEV;
	ret = mt6360_read16(chip, TCPC_PRODUCT_ID);
	if (ret < 0 || ret != MT6360_PRODUCT_ID)
		return ret < 0 ? ret : -ENODEV;
	return mt6360_read16(chip, TCPC_BCD_DEV);
}

static int mt6360_reset(struct mt6360_tcpc *chip)
{
	int ret;

	ret = mt6360_write8(chip, MT6360_SWRESET, 1);
	if (ret)
		return ret;
	usleep_range(1000, 2000);
	ret = mt6360_write_device(chip, MT6360_MT_MASK1,
				   mt6360_vend_alert_maskall,
				   sizeof(mt6360_vend_alert_maskall));
	if (ret)
		return ret;
	ret = mt6360_write_device(chip, MT6360_MT_INT1,
				   mt6360_vend_alert_clearall,
				   sizeof(mt6360_vend_alert_clearall));
	if (ret)
		return ret;
	ret = mt6360_write16(chip, TCPC_ALERT_MASK, 0);
	if (ret)
		return ret;
	return mt6360_write16(chip, TCPC_ALERT, 0xffff);
}

static int mt6360_init_alert_mask(struct mt6360_tcpc *chip)
{
	int ret;

	ret = mt6360_write16(chip, TCPC_ALERT_MASK, MT6360_SINK_ALERT_MASK);
	if (ret)
		return ret;
	ret = mt6360_write8(chip, TCPC_POWER_STATUS_MASK,
			     TCPC_POWER_STATUS_VBUS_PRES);
	if (ret)
		return ret;
	ret = mt6360_write8(chip, TCPC_FAULT_STATUS_MASK, BIT(1));
	if (ret)
		return ret;
	ret = mt6360_write8(chip, MT6360_EXT_STATUS_MASK, 0);
	if (ret)
		return ret;
	return mt6360_write_device(chip, MT6360_MT_MASK1, mt6360_vend_alert_mask,
				    sizeof(mt6360_vend_alert_mask));
}

static int mt6360_tcpc_init(struct mt6360_tcpc *chip)
{
	/* Probe already issued SWRESET. The factory calls tcpci_init(false)
	 * and takes the clock-gating branch at Image+0xb2f2bc.
	 */
	static const struct {
		u8 reg;
		u16 value;
	} init[] = {
		{ MT6360_I2CRST_CTRL, 0x8f },
		{ TCPC_ROLE_CTRL, MT6360_RD_BOTH },
		{ MT6360_DEBOUNCE_CTRL1, 0x0a },
		{ MT6360_DRP_CTRL1, 0x04 },
		{ MT6360_DRP_CTRL2, 0x014a },
		{ TCPC_POWER_CTRL, 0x70 },
		/* Both clears precede the clock writes in mt6360_set_clock_gating. */
		{ TCPC_ALERT, 0x040c },
		{ TCPC_ALERT, 0x040c },
		{ MT6360_CLK_CTRL1, 0x88 },
		{ MT6360_CLK_CTRL2, 0x10 },
		{ MT6360_PHY_CTRL1, 0x70 },
		{ MT6360_PHY_CTRL2, 0x3a },
		{ MT6360_PHY_CTRL3, 0x82 },
		{ MT6360_PHY_CTRL7, 0x36 },
		{ MT6360_PHY_CTRL11, 0x60 },
		{ MT6360_PHY_CTRL12, 0x3c },
		{ MT6360_RX_CTRL1, 0xe8 },
		{ MT6360_VCONN_CTRL1, 0x41 },
		{ MT6360_VBUS_CTRL2, 0x0a },
	};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(init); i++) {
		u8 reg = init[i].reg;

		if (reg == MT6360_DRP_CTRL2 || reg == TCPC_ALERT)
			ret = mt6360_write16(chip, reg, init[i].value);
		else
			ret = mt6360_write8(chip, reg, init[i].value);
		if (ret)
			return ret;
	}

	ret = mt6360_update(chip, MT6360_RX_CTRL2, BIT(7), BIT(7));
	if (ret)
		return ret;
	ret = mt6360_update(chip, TCPC_TCPC_CTRL, BIT(6), BIT(6));
	if (ret)
		return ret;
	ret = mt6360_update(chip, MT6360_CTD_CTRL2, BIT(6), BIT(6));
	if (ret)
		return ret;
	ret = mt6360_init_alert_mask(chip);
	if (ret)
		return ret;
	ret = mt6360_write8(chip, MT6360_WATCHDOG_CTRL, 7);
	if (ret)
		return ret;
	ret = mt6360_update(chip, TCPC_TCPC_CTRL, MT6360_TCPC_WATCHDOG,
			     MT6360_TCPC_WATCHDOG);
	if (ret)
		return ret;
	ret = mt6360_write8(chip, MT6360_MODE_CTRL2, 0x78);
	if (ret)
		return ret;
	udelay(1000);
	return 0;
}

static int mt6360_clear_vconn_protection(struct mt6360_tcpc *chip)
{
	int ret;

	ret = mt6360_update(chip, MT6360_VCONN_CTRL2, 0x18, 0);
	if (ret)
		return ret;
	return mt6360_update(chip, MT6360_VCONN_CTRL3, BIT(7), 0);
}

static int mt6360_vconn_off(struct mt6360_tcpc *chip)
{
	int ret;

	ret = mt6360_update(chip, TCPC_POWER_CTRL, TCPC_POWER_CTRL_VCONN_ENABLE, 0);
	if (ret)
		return ret;
	return mt6360_clear_vconn_protection(chip);
}

int mt6360_set_rd(struct mt6360_tcpc *chip)
{
	u8 role = MT6360_RD_BOTH |
		  (chip->rp_level << TCPC_ROLE_CTRL_RP_VAL_SHIFT);
	int ret;

	/* The factory sink branch encodes both CC pins as Rd with DRP off. */
	ret = mt6360_write8(chip, TCPC_ROLE_CTRL, role);
	if (ret)
		return ret;
	ret = mt6360_update(chip, MT6360_CTD_CTRL2, BIT(7), BIT(7));
	if (ret)
		return ret;
	return mt6360_update(chip, MT6360_CTD_CTRL2, BIT(6), BIT(6));
}

int mt6360_set_polarity(struct mt6360_tcpc *chip, bool cc2)
{
	return mt6360_update(chip, TCPC_TCPC_CTRL, TCPC_TCPC_CTRL_ORIENTATION,
			      cc2 ? TCPC_TCPC_CTRL_ORIENTATION : 0);
}

int mt6360_set_low_power_mode(struct mt6360_tcpc *chip, bool enable)
{
	int ret;

	ret = mt6360_update(chip, MT6360_MODE_CTRL2, BIT(3), enable ? 0 : BIT(3));
	if (ret)
		return ret;
	ret = mt6360_update(chip, MT6360_MT_MASK1, MT6360_VSAFE0V,
			     enable ? 0 : MT6360_VSAFE0V);
	if (ret)
		return ret;
	return mt6360_write8(chip, MT6360_MODE_CTRL3, enable ? 0x9e : 0x87);
}

int mt6360_is_low_power_mode(struct mt6360_tcpc *chip)
{
	int ret = mt6360_read8(chip, MT6360_MODE_CTRL3);

	return ret < 0 ? ret : !!(ret & BIT(3));
}

int mt6360_read_cc(struct mt6360_tcpc *chip, struct mt6877_cc_sample *cc)
{
	int status, role, power, st;

	status = mt6360_read8(chip, TCPC_CC_STATUS);
	if (status < 0)
		return status;
	role = mt6360_read8(chip, TCPC_ROLE_CTRL);
	if (role < 0)
		return role;
	power = mt6360_read8(chip, TCPC_POWER_STATUS);
	if (power < 0)
		return power;
	st = mt6360_read8(chip, MT6360_MT_ST1);
	if (st < 0)
		return st;

	cc->vbus = !!(power & TCPC_POWER_STATUS_VBUS_PRES);
	cc->vsafe0v = !!(st & MT6360_VSAFE0V);
	if (cc->vbus && cc->vsafe0v)
		dev_dbg(&chip->client->dev, "VBUS present and vSafe0V asserted\n");

	cc->toggling = !!(status & TCPC_CC_STATUS_TOGGLING);
	/* A non-sink reading must not look like two open pins with VBUS.
	 * In the factory DRP search both CC codes are the sentinel 0xf.
	 * This driver programs Rd only.
	 */
	if (role & TCPC_ROLE_CTRL_DRP)
		cc->sink = cc->toggling || !!(status & TCPC_CC_STATUS_TERM);
	else
		cc->sink = (role & 0x0f) == MT6360_RD_BOTH;

	cc->cc1 = 0;
	cc->cc2 = 0;
	if (!cc->toggling && cc->sink) {
		cc->cc1 = (status >> TCPC_CC_STATUS_CC1_SHIFT) &
			  TCPC_CC_STATUS_CC1_MASK;
		cc->cc2 = (status >> TCPC_CC_STATUS_CC2_SHIFT) &
			  TCPC_CC_STATUS_CC2_MASK;
	}
	return 0;
}

static int mt6360_vendor_alert(struct mt6360_tcpc *chip)
{
	u8 events[5], masks[5];
	unsigned int i;
	int st, ret;

	ret = mt6360_read_device(chip, MT6360_MT_INT1, events, sizeof(events));
	if (ret)
		return ret;
	ret = mt6360_read_device(chip, MT6360_MT_MASK1, masks, sizeof(masks));
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(events); i++)
		events[i] &= masks[i];
	ret = mt6360_write_device(chip, MT6360_MT_INT1, events, sizeof(events));
	if (ret)
		return ret;
	ret = mt6360_write16(chip, TCPC_ALERT, MT6360_ALERT_VENDOR);
	if (ret)
		return ret;

	/* The common sample path reads the vSafe0V bit. Fault channels
	 * 3, 8, 9, 10 and 12 share mt6360_vconn_fault_evt_process.
	 */
	if (!(events[0] & MT6360_VCONN_SHTGND) &&
	    !(events[1] & MT6360_VCONN_FAULTS))
		return 0;
	st = mt6360_read8(chip, MT6360_MT_ST1);
	if (st < 0)
		return st;
	if (!(st & MT6360_VCONN_SHTGND)) {
		st = mt6360_read8(chip, MT6360_MT_ST2);
		if (st < 0)
			return st;
		if (!(st & MT6360_VCONN_FAULTS))
			return 0;
	}
	return mt6360_clear_vconn_protection(chip);
}

static int mt6360_fault_alert(struct mt6360_tcpc *chip)
{
	int fault, ret;

	fault = mt6360_read8(chip, TCPC_FAULT_STATUS);
	if (fault < 0)
		return fault;
	if (fault & BIT(4)) {
		ret = mt6360_update(chip, TCPC_POWER_CTRL, BIT(2), 0);
		if (ret)
			return ret;
	}
	if (fault & BIT(1)) {
		ret = mt6360_read8(chip, MT6360_VCONN_CTRL1);
		if (ret < 0)
			return ret;
		if (!(ret & BIT(0))) {
			ret = mt6360_vconn_off(chip);
			if (ret)
				return ret;
		}
	}
	return mt6360_write8(chip, TCPC_FAULT_STATUS, fault);
}

static int mt6360_handle_alert(struct mt6360_tcpc *chip)
{
	int alert, mask, ret, restore;

	alert = mt6360_read16(chip, TCPC_ALERT);
	if (alert < 0)
		return alert;
	mask = mt6360_read16(chip, TCPC_ALERT_MASK);
	if (mask < 0)
		return mask;

	ret = mt6360_write16(chip, TCPC_ALERT_MASK, 0);
	if (ret)
		return ret;
	alert &= mask & MT6360_SINK_ALERT_MASK;
	if (alert)
		ret = mt6360_write16(chip, TCPC_ALERT, alert);
	if (!ret && (alert & MT6360_ALERT_VENDOR))
		ret = mt6360_vendor_alert(chip);
	if (!ret && (alert & TCPC_ALERT_FAULT))
		ret = mt6360_fault_alert(chip);
	/* Restore the owned mask even after a transfer fault in a previous
	 * interrupt left the chip masked. CC and power are sampled together.
	 */
	restore = mt6360_write16(chip, TCPC_ALERT_MASK, MT6360_SINK_ALERT_MASK);
	if (ret || restore)
		return ret ?: restore;
	return mt6877_typec_rescan(&chip->tc);
}

static void mt6360_irq_work_handler(struct work_struct *work)
{
	struct mt6360_tcpc *chip =
		container_of(to_delayed_work(work), struct mt6360_tcpc, irq_work);
	struct device *dev = &chip->client->dev;
	unsigned int i;
	int ret = 0;

	if (!READ_ONCE(chip->ready))
		return;

	for (i = 0; i < MT6360_IRQ_DRAIN_LIMIT; i++) {
		ret = mt6360_handle_alert(chip);
		if (ret || gpio_get_value_cansleep(chip->gpio))
			break;
	}
	if (ret)
		dev_err_ratelimited(dev, "TCPC alert I/O failed: %d\n", ret);
	/* Do not spin indefinitely if the active-low alert remains asserted. */
	if ((ret || i == MT6360_IRQ_DRAIN_LIMIT) && READ_ONCE(chip->ready))
		queue_delayed_work(chip->tc.wq, &chip->irq_work,
				   msecs_to_jiffies(10));
}

static irqreturn_t mt6360_intr_handler(int irq, void *data)
{
	struct mt6360_tcpc *chip = data;

	__pm_wakeup_event(chip->irq_ws, 500);
	if (READ_ONCE(chip->ready))
		mod_delayed_work(chip->tc.wq, &chip->irq_work, 0);
	return IRQ_HANDLED;
}

static int mt6360_init_alert(struct mt6360_tcpc *chip)
{
	struct device *dev = &chip->client->dev;
	int ret;

	ret = devm_gpio_request_one(dev, chip->gpio, GPIOF_IN, dev_name(dev));
	if (ret)
		return ret;
	chip->irq = gpio_to_irq(chip->gpio);
	if (chip->irq < 0)
		return chip->irq;

	ret = devm_request_irq(dev, chip->irq, mt6360_intr_handler,
			       IRQF_TRIGGER_FALLING | IRQF_NO_THREAD,
			       dev_name(dev), chip);
	if (ret)
		return ret;

	ret = enable_irq_wake(chip->irq);
	if (!ret)
		chip->irq_wake = true;
	else
		dev_warn(dev, "could not enable TCPC IRQ wake: %d\n", ret);
	return 0;
}

static void mt6360_stop_alert(struct mt6360_tcpc *chip)
{
	struct device *dev = &chip->client->dev;

	WRITE_ONCE(chip->ready, false);
	if (chip->irq_wake) {
		disable_irq_wake(chip->irq);
		chip->irq_wake = false;
	}
	devm_free_irq(dev, chip->irq, chip);
	cancel_delayed_work_sync(&chip->irq_work);
	mt6877_typec_stop(&chip->tc);
	mt6360_write16(chip, TCPC_ALERT_MASK, 0);
}

static int mt6360_i2c_probe(struct i2c_client *client,
			     const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct mt6360_tcpc *chip;
	struct device_node *np;
	int revision, ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->client = client;
	chip->tc.dev = dev;
	chip->tc.chip = chip;
	sema_init(&chip->suspend_lock, 1);
	i2c_set_clientdata(client, chip);

	revision = mt6360_check_revision(chip);
	if (revision < 0)
		return revision;

	/* usb_type_c@4e carries the I2C address. /type_c_port0 owns the
	 * GPIO5 ALERT input and the U3 pin states. Its usbid_evt is a
	 * separate PMU interrupt and is not the TCPCI ALERT line.
	 */
	np = of_find_node_by_path("/type_c_port0");
	if (!of_device_is_available(np)) {
		ret = -ENODEV;
		goto put_node;
	}
	chip->gpio = of_get_named_gpio(np, "mt6360pd,intr_gpio", 0);
	if (chip->gpio < 0) {
		ret = chip->gpio;
		goto put_node;
	}
	ret = of_property_read_u32(np, "mt-tcpc,rp_level", &chip->rp_level);
	if (ret)
		goto put_node;
	ret = mt6360_wakeup_init(chip);
	if (ret)
		goto put_node;

	chip->tc.port = mt6877_port_register(dev, np, chip->rp_level);
	if (IS_ERR(chip->tc.port)) {
		ret = PTR_ERR(chip->tc.port);
		goto put_node;
	}

	chip->tc.wq = alloc_ordered_workqueue("type_c_port0",
					      WQ_HIGHPRI | WQ_FREEZABLE | WQ_MEM_RECLAIM);
	if (!chip->tc.wq) {
		ret = -ENOMEM;
		goto unregister_port;
	}
	mt6877_typec_init(&chip->tc);
	INIT_DELAYED_WORK(&chip->irq_work, mt6360_irq_work_handler);
	ret = mt6360_reset(chip);
	if (ret)
		goto destroy_queue;
	ret = mt6360_init_alert(chip);
	if (ret)
		goto destroy_queue;
	ret = mt6360_tcpc_init(chip);
	if (ret)
		goto stop_alert;
	ret = mt6360_vconn_off(chip);
	if (ret)
		goto stop_alert;
	ret = mt6360_set_rd(chip);
	if (ret)
		goto stop_alert;

	/* The cable may have been attached before Linux claimed GPIO5.
	 * Read the levels even when no falling edge is pending.
	 */
	ret = mt6877_typec_rescan(&chip->tc);
	if (ret)
		goto stop_alert;
	WRITE_ONCE(chip->ready, true);
	mod_delayed_work(chip->tc.wq, &chip->irq_work, 0);
	dev_info(dev, "MT6360 Type-C sink, DID %#x, IRQ %d\n",
		 revision, chip->irq);
	of_node_put(np);
	return 0;

stop_alert:
	mt6360_stop_alert(chip);
destroy_queue:
	destroy_workqueue(chip->tc.wq);
unregister_port:
	mt6877_port_unregister(chip->tc.port);
put_node:
	of_node_put(np);
	return ret;
}

static int mt6360_i2c_remove(struct i2c_client *client)
{
	struct mt6360_tcpc *chip = i2c_get_clientdata(client);

	mt6360_stop_alert(chip);
	destroy_workqueue(chip->tc.wq);
	mt6877_port_unregister(chip->tc.port);
	return 0;
}

static void mt6360_shutdown(struct i2c_client *client)
{
	struct mt6360_tcpc *chip = i2c_get_clientdata(client);

	WRITE_ONCE(chip->ready, false);
	disable_irq(chip->irq);
	cancel_delayed_work_sync(&chip->irq_work);
	mt6877_typec_stop(&chip->tc);
	mt6360_write16(chip, TCPC_ALERT_MASK, 0);
	/* Skip the factory's transient DRP toggle during shutdown. */
	mt6360_write8(chip, TCPC_ROLE_CTRL, TCPC_ROLE_CTRL_CC_OPEN |
		       (TCPC_ROLE_CTRL_CC_OPEN << TCPC_ROLE_CTRL_CC2_SHIFT));
	mt6360_write8(chip, MT6360_I2CRST_CTRL, 0x84);
}

static int __maybe_unused mt6360_i2c_suspend(struct device *dev)
{
	struct mt6360_tcpc *chip = dev_get_drvdata(dev);

	down(&chip->suspend_lock);
	return 0;
}

static int __maybe_unused mt6360_i2c_resume(struct device *dev)
{
	struct mt6360_tcpc *chip = dev_get_drvdata(dev);

	up(&chip->suspend_lock);
	mod_delayed_work(chip->tc.wq, &chip->irq_work, 0);
	return 0;
}

static SIMPLE_DEV_PM_OPS(mt6360_pm_ops, mt6360_i2c_suspend, mt6360_i2c_resume);

static const struct of_device_id mt_match_table[] = {
	{ .compatible = "mediatek,usb_type_c" },
	{}
};
MODULE_DEVICE_TABLE(of, mt_match_table);

static const struct i2c_device_id mt6360_id_table[] = {
	{ "mt6360", 0 },
	{}
};
MODULE_DEVICE_TABLE(i2c, mt6360_id_table);

static struct i2c_driver mt6360_driver = {
	.driver = {
		.name = "usb_type_c",
		.of_match_table = mt_match_table,
		.pm = &mt6360_pm_ops,
	},
	.probe = mt6360_i2c_probe,
	.remove = mt6360_i2c_remove,
	.shutdown = mt6360_shutdown,
	.id_table = mt6360_id_table,
};

static int __init mt6360_init(void)
{
	return i2c_add_driver(&mt6360_driver);
}
device_initcall_sync(mt6360_init);

MODULE_DESCRIPTION("MT6360 sink-only TCPCI controller for MT6877");
MODULE_LICENSE("GPL v2");
