// SPDX-License-Identifier: GPL-2.0-only
/* Read two SC8541 fields on explicit request. Leave the charge pump,
 * interrupt latch, watchdog, ADC mux and shutdown protections untouched.
 */
#include <linux/capability.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/of_address.h>
#include <linux/sysfs.h>

#ifdef CONFIG_BL8000_POWER
#include "bl8000-power-internal.h"
#endif

#define SC8541_NODE	"/i2c6@11f00000/sc8541@6A"
#define SC8541_DEVICE	0x22
#define SC8541_STATUS	0x17
#define SC8541_RUNNING	BIT(6)
#define SC8541_VBUS_LOW	BIT(3)

/* sc8541_reg_fields +1aa4990. The probe reads field 44, then tests
 * byte 0x41. Only read the status that fields 41 and 43 share.
 */
static int sc8541_snapshot(struct i2c_client *client, char *buf)
{
	int id, status;

	id = i2c_smbus_read_byte_data(client, SC8541_DEVICE);
	if (id < 0)
		return id;
	if (id != 0x41)
		return -ENODEV;
	status = i2c_smbus_read_byte_data(client, SC8541_STATUS);
	if (status < 0)
		return status;
	if (status == 0xff)
		return -EIO;
	return scnprintf(buf, PAGE_SIZE,
			 "device=sc8541 id=%02x enabled=%u vbus_low=%u status=%02x\n",
			 id, !!(status & SC8541_RUNNING),
			 !!(status & SC8541_VBUS_LOW), status);
}

static bool sc8541_board(struct device_node *np)
{
	const char *name;
	struct resource r;
	u32 value;

	return np && np->parent &&
	       of_machine_is_compatible("mediatek,MT6877") &&
	       of_device_is_compatible(np, "sc,sc8541-standalone") &&
	       of_device_is_available(np) &&
	       of_property_count_u32_elems(np, "reg") == 1 &&
	       !of_property_read_u32(np, "reg", &value) && value == 0x6a &&
	       !of_property_read_string(np, "charger_name", &name) &&
	       !strcmp(name, "primary_divider_chg") &&
	       of_device_is_compatible(np->parent, "mediatek,i2c") &&
	       of_device_is_available(np->parent) &&
	       !of_property_read_u32(np->parent, "id", &value) && value == 6 &&
	       !of_address_to_resource(np->parent, 0, &r) &&
	       r.start == 0x11f00000 && resource_size(&r) == 0x1000;
}

/* Do not bind a driver just to observe an unclaimed client. Binding would
 * also map its device-tree interrupt. Never probe an arbitrary bus address.
 */
static ssize_t divider_show(struct kobject *k, struct kobj_attribute *a,
			    char *buf)
{
	struct device_node *np;
	struct i2c_client *client;
	int ret = -ENODEV;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	np = of_find_node_by_path(SC8541_NODE);
	if (!sc8541_board(np))
		goto out;
	client = of_find_i2c_device_by_node(np);
	if (!client)
		goto out;
	ret = -EBUSY;
	if (!device_trylock(&client->dev))
		goto put;
	if (!client->dev.driver && device_is_registered(&client->dev) &&
	    client->dev.of_node == np && client->addr == 0x6a &&
	    !client->flags && client->adapter->nr == 6 &&
	    client->adapter->dev.of_node == np->parent &&
	    i2c_check_functionality(client->adapter,
				    I2C_FUNC_SMBUS_READ_BYTE_DATA))
		ret = sc8541_snapshot(client, buf);
	device_unlock(&client->dev);
put:
	put_device(&client->dev);
out:
	of_node_put(np);
	return ret;
}

static struct kobj_attribute divider_attr =
	__ATTR(bl8000_divider, 0400, divider_show, NULL);

static int __init bl8000_divider_init(void)
{
	return sysfs_create_file(kernel_kobj, &divider_attr.attr);
}
late_initcall(bl8000_divider_init);

#ifdef CONFIG_BL8000_POWER
/* A short exclusive transaction on the *existing*, unbound I2C6 client.
 * Every caller must release it from the same task. No forced claim of
 * an address, arbitrary transfer or hardware action on registration.
 */
struct i2c_client *bl8000_divider_lock(void)
{
	struct device_node *np = of_find_node_by_path(SC8541_NODE);
	struct i2c_client *client;
	int id, ret = -ENODEV;

	if (!sc8541_board(np))
		goto out;
	client = of_find_i2c_device_by_node(np);
	if (!client)
		goto out;
	ret = -EBUSY;
	if (!device_trylock(&client->dev))
		goto put;
	if (client->dev.driver || !device_is_registered(&client->dev) ||
	    client->dev.of_node != np || client->addr != 0x6a ||
	    client->flags || client->adapter->nr != 6 ||
	    client->adapter->dev.of_node != np->parent ||
	    !i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_READ_BYTE_DATA))
		goto unlock;
	id = i2c_smbus_read_byte_data(client, SC8541_DEVICE);
	if (id != 0x41) {
		ret = id < 0 ? id : -ENODEV;
		goto unlock;
	}
	of_node_put(np);
	return client;
unlock:
	device_unlock(&client->dev);
put:
	put_device(&client->dev);
out:
	of_node_put(np);
	return ERR_PTR(ret);
}

void bl8000_divider_unlock(struct i2c_client *client)
{
	device_unlock(&client->dev);
	put_device(&client->dev);
}
#endif
