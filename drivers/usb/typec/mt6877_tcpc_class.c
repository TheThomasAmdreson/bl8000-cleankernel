// SPDX-License-Identifier: GPL-2.0
/* Type-C state publication for the single MT6877 type_c_port0. */
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/slab.h>
#include <linux/usb/typec.h>

#include "mt6877_tcpc_internal.h"

struct mt6877_tcpc_port {
	struct device dev;
	struct pinctrl *pins;
	struct pinctrl_state *pos, *neg, *enable, *disable;
	struct typec_switch *sw;
	struct typec_capability caps;
	struct typec_port *port;
	struct typec_partner *partner;
	u32 default_role;
	u32 rp_level;
	bool u3_disabled;
};

static struct class *tcpc_class;
static BLOCKING_NOTIFIER_HEAD(tcpc_chain);
static DEFINE_MUTEX(report_lock);
static struct mt6877_tcpc_port *provider;
static struct mt6877_tcpc_state current_state;

int mt6877_tcpc_suspend_ready(void)
{
	int ret = -ENODEV;

	/* The provider and its I2C parent stay alive until unregister,
	 * which takes report_lock before dropping their references.
	 */
	if (!mutex_trylock(&report_lock))
		return -EBUSY;
	if (provider) {
		if (current_state.attach != MT6877_TCPC_NONE ||
		    current_state.sink || current_state.vbus ||
		    !READ_ONCE(provider->u3_disabled))
			ret = -EBUSY;
		else
			ret = mt6360_tcpc_suspend_ready(provider->dev.parent);
	}
	mutex_unlock(&report_lock);
	return ret;
}

int mt6877_tcpc_register_notifier(struct notifier_block *nb)
{
	struct mt6877_tcpc_state snapshot;
	int ret = -EPROBE_DEFER;

	if (!nb || !nb->notifier_call)
		return -EINVAL;

	/* Registration and replay form a single ordered operation. */
	mutex_lock(&report_lock);
	if (provider) {
		ret = blocking_notifier_chain_register(&tcpc_chain, nb);
		if (!ret) {
			snapshot = current_state;
			nb->notifier_call(nb, MT6877_TCPC_STATE, &snapshot);
		}
	}
	mutex_unlock(&report_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6877_tcpc_register_notifier);

int mt6877_tcpc_unregister_notifier(struct notifier_block *nb)
{
	int ret;

	mutex_lock(&report_lock);
	ret = blocking_notifier_chain_unregister(&tcpc_chain, nb);
	mutex_unlock(&report_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6877_tcpc_unregister_notifier);

static void mt6877_notify(struct mt6877_tcpc_port *port,
			   const struct mt6877_tcpc_state *state)
{
	struct mt6877_tcpc_state snapshot = *state;

	mutex_lock(&report_lock);
	if (!provider || current_state.attach != state->attach ||
	    current_state.sink_ma != state->sink_ma ||
	    current_state.vbus != state->vbus ||
	    current_state.polarity != state->polarity) {
		provider = port;
		current_state = *state;
		blocking_notifier_call_chain(&tcpc_chain, MT6877_TCPC_STATE,
					     &snapshot);
	}
	mutex_unlock(&report_lock);
}

static enum typec_pwr_opmode mt6877_opmode(u16 sink_ma)
{
	switch (sink_ma) {
	case 1500:
		return TYPEC_PWR_MODE_1_5A;
	case 3000:
		return TYPEC_PWR_MODE_3_0A;
	default:
		return TYPEC_PWR_MODE_USB;
	}
}

int mt6877_port_report(struct mt6877_tcpc_port *port,
			const struct mt6877_tcpc_state *state)
{
	struct typec_partner_desc desc = {};
	struct typec_partner *partner;
	enum typec_orientation orientation = TYPEC_ORIENTATION_NONE;
	int ret;

	if (state->sink) {
		/* A change of Rp on the active pin only updates the current. */
		if (port->partner) {
			typec_set_pwr_opmode(port->port, mt6877_opmode(state->sink_ma));
			mt6877_notify(port, state);
			return 0;
		}
		if (state->attach == MT6877_TCPC_SINK)
			orientation = state->polarity ? TYPEC_ORIENTATION_REVERSE :
							TYPEC_ORIENTATION_NORMAL;
		/* Factory accessory table +0x1973c68, index 6 - 3. */
		if (state->attach == MT6877_TCPC_CUSTOM_SRC)
			desc.accessory = TYPEC_ACCESSORY_DEBUG;
		ret = mt6877_usb3_switch_set(port->sw, true, state->polarity);
		if (ret)
			return ret;
		ret = typec_set_orientation(port->port, orientation);
		if (ret)
			goto clear_switch;
		typec_set_pwr_opmode(port->port, mt6877_opmode(state->sink_ma));
		partner = typec_register_partner(port->port, &desc);
		if (IS_ERR(partner)) {
			ret = PTR_ERR(partner);
			typec_set_pwr_opmode(port->port, TYPEC_PWR_MODE_USB);
			typec_set_orientation(port->port, TYPEC_ORIENTATION_NONE);
			goto clear_switch;
		}
		port->partner = partner;
	} else if (port->partner) {
		typec_unregister_partner(port->partner);
		port->partner = NULL;
		typec_set_pwr_opmode(port->port, TYPEC_PWR_MODE_USB);
		typec_set_orientation(port->port, TYPEC_ORIENTATION_NONE);
		mt6877_usb3_switch_set(port->sw, false, false);
	}

	mt6877_notify(port, state);
	return 0;

clear_switch:
	mt6877_usb3_switch_set(port->sw, false, false);
	return ret;
}

int mt6877_port_u3(struct mt6877_tcpc_port *port, bool cc1, bool cc2)
{
	int ret;

	if (!cc1 && !cc2) {
		ret = pinctrl_select_state(port->pins, port->disable);
		WRITE_ONCE(port->u3_disabled, !ret);
		return ret;
	}

	/* Image +0xb346c8: enable first. Both Rp leave GPIO29 unchanged. */
	WRITE_ONCE(port->u3_disabled, false);
	ret = pinctrl_select_state(port->pins, port->enable);
	if (ret || (cc1 && cc2))
		return ret;
	ret = pinctrl_select_state(port->pins, cc2 ? port->pos : port->neg);
	if (ret)
		pinctrl_select_state(port->pins, port->disable);
	return ret;
}

#ifdef CONFIG_BL8000_PORT_LAB
/* The ordinary charger notifier remains detached throughout an explicit
 * trial. Never feed locally generated VBUS back into the BC1.2 path.
 */
int mt6877_port_trial_end(struct mt6877_tcpc_port *port)
{
	int ret, err;

	if (port->partner) {
		typec_unregister_partner(port->partner);
		port->partner = NULL;
	}
	typec_set_pwr_opmode(port->port, TYPEC_PWR_MODE_USB);
	typec_set_data_role(port->port, TYPEC_DEVICE);
	typec_set_pwr_role(port->port, TYPEC_SINK);
	ret = typec_set_orientation(port->port, TYPEC_ORIENTATION_NONE);
	err = mt6877_usb3_switch_set(port->sw, false, false);
	return ret ?: err;
}

int mt6877_port_trial(struct mt6877_tcpc_port *port, bool source,
		      bool data, bool cc2)
{
	struct typec_partner_desc desc = { .usb_pd = !source };
	struct typec_partner *partner;
	int ret;

	if (port->partner)
		return -EBUSY;
	if (data) {
		ret = mt6877_usb3_switch_set(port->sw, true, cc2);
		if (ret)
			return ret;
	}
	ret = typec_set_orientation(port->port, cc2 ?
			TYPEC_ORIENTATION_REVERSE : TYPEC_ORIENTATION_NORMAL);
	if (ret)
		goto rollback;
	typec_set_pwr_role(port->port, source ? TYPEC_SOURCE : TYPEC_SINK);
	typec_set_data_role(port->port, source ? TYPEC_HOST : TYPEC_DEVICE);
	typec_set_pwr_opmode(port->port, source ? TYPEC_PWR_MODE_USB :
			     TYPEC_PWR_MODE_PD);
	partner = typec_register_partner(port->port, &desc);
	if (!IS_ERR(partner)) {
		port->partner = partner;
		return 0;
	}
	ret = PTR_ERR(partner);
rollback:
	mt6877_port_trial_end(port);
	return ret;
}
#endif

/* The read-only attributes describe DT defaults, not negotiated power. */
static ssize_t role_def_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct mt6877_tcpc_port *port = container_of(dev, struct mt6877_tcpc_port,
						    dev);
	static const char * const roles[] = {
		"Unknown", "SNK Only", "SRC Only", "DRP", "Try.SRC", "Try.SNK",
	};

	return sprintf(buf, "%s\n", roles[port->default_role]);
}
static DEVICE_ATTR_RO(role_def);

static ssize_t rp_lvl_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct mt6877_tcpc_port *port = container_of(dev, struct mt6877_tcpc_port,
						    dev);
	static const char * const levels[] = { "Default", "1.5", "3.0" };

	return sprintf(buf, "%s\n", levels[port->rp_level]);
}
static DEVICE_ATTR_RO(rp_lvl);

static struct attribute *tcpc_attrs[] = {
	&dev_attr_role_def.attr,
	&dev_attr_rp_lvl.attr,
	NULL,
};
ATTRIBUTE_GROUPS(tcpc);

static void mt6877_port_release(struct device *dev)
{
	struct mt6877_tcpc_port *port = container_of(dev, struct mt6877_tcpc_port,
						    dev);

	of_node_put(dev->of_node);
	kfree(port);
}

static int mt6877_u3_pins_get(struct mt6877_tcpc_port *port)
{
	port->pins = pinctrl_get(&port->dev);
	if (IS_ERR(port->pins))
		return PTR_ERR(port->pins);
	port->pos = pinctrl_lookup_state(port->pins, "state_u3_pos");
	if (IS_ERR(port->pos))
		return PTR_ERR(port->pos);
	port->neg = pinctrl_lookup_state(port->pins, "state_u3_neg");
	if (IS_ERR(port->neg))
		return PTR_ERR(port->neg);
	port->enable = pinctrl_lookup_state(port->pins, "state_u3_en");
	if (IS_ERR(port->enable))
		return PTR_ERR(port->enable);
	port->disable = pinctrl_lookup_state(port->pins, "state_u3_dis");
	if (IS_ERR(port->disable))
		return PTR_ERR(port->disable);
	return 0;
}

struct mt6877_tcpc_port *mt6877_port_register(struct device *dev,
					       struct device_node *np,
					       u32 rp_level)
{
	struct mt6877_tcpc_port *port;
	struct device_node *mux_np;
	const char *name;
	u32 role;
	int ret;

	if (IS_ERR_OR_NULL(tcpc_class))
		return ERR_PTR(-ENODEV);
	if (of_property_read_string(np, "mt-tcpc,name", &name) ||
	    of_property_read_u32(np, "mt-tcpc,role_def", &role) ||
	    role < 1 || role > 5 || rp_level > 2)
		return ERR_PTR(-EINVAL);

	port = kzalloc(sizeof(*port), GFP_KERNEL);
	if (!port)
		return ERR_PTR(-ENOMEM);
	mux_np = of_find_compatible_node(NULL, NULL, "mediatek,typec_switch");
	port->sw = mt6877_switch_get(dev, mux_np);
	of_node_put(mux_np);
	if (IS_ERR(port->sw)) {
		ret = PTR_ERR(port->sw);
		kfree(port);
		return ERR_PTR(ret);
	}

	/* Put the pin states on the port node, not on usb_type_c@4e. */
	port->rp_level = rp_level;
	port->default_role = role;
	device_initialize(&port->dev);
	port->dev.parent = dev;
	port->dev.class = tcpc_class;
	port->dev.of_node = of_node_get(np);
	port->dev.fwnode = of_fwnode_handle(np);
	port->dev.release = mt6877_port_release;
	port->dev.groups = tcpc_groups;
	ret = dev_set_name(&port->dev, "%s", name);
	if (ret)
		goto put_port;
	ret = device_add(&port->dev);
	if (ret)
		goto put_port;

	ret = mt6877_u3_pins_get(port);
	if (ret)
		goto del_port;

	port->caps.type = TYPEC_PORT_SNK;
	port->caps.data = TYPEC_PORT_UFP;
#ifdef CONFIG_BL8000_PORT_LAB
	/* No class callbacks for raw role writes or swaps. */
	port->caps.type = TYPEC_PORT_DRP;
	port->caps.data = TYPEC_PORT_DRD;
	port->caps.pd_revision = 0x0300;
#endif
	port->caps.prefer_role = TYPEC_SINK;
	port->caps.revision = USB_TYPEC_REV_1_2;
	port->caps.fwnode = of_fwnode_handle(np);
	port->port = typec_register_port(&port->dev, &port->caps);
	if (IS_ERR(port->port)) {
		ret = PTR_ERR(port->port);
		goto del_port;
	}
	return port;

del_port:
	if (!IS_ERR_OR_NULL(port->pins))
		pinctrl_put(port->pins);
	device_del(&port->dev);
put_port:
	typec_switch_put(port->sw);
	put_device(&port->dev);
	return ERR_PTR(ret);
}

void mt6877_port_unregister(struct mt6877_tcpc_port *port)
{
	struct mt6877_tcpc_state empty = {};

	mutex_lock(&report_lock);
	if (provider == port) {
		provider = NULL;
		if (current_state.sink || current_state.vbus)
			blocking_notifier_call_chain(&tcpc_chain,
						     MT6877_TCPC_STATE, &empty);
		current_state = empty;
	}
	mutex_unlock(&report_lock);

	typec_unregister_partner(port->partner);
	typec_unregister_port(port->port);
	mt6877_usb3_switch_set(port->sw, false, false);
	mt6877_port_u3(port, false, false);
	typec_switch_put(port->sw);
	pinctrl_put(port->pins);
	device_unregister(&port->dev);
}

static int __init tcpc_class_init(void)
{
	tcpc_class = class_create(THIS_MODULE, "tcpc");
	return PTR_ERR_OR_ZERO(tcpc_class);
}
subsys_initcall(tcpc_class_init);

MODULE_DESCRIPTION("MT6877 TCPC and USB Type-C sink class");
MODULE_LICENSE("GPL v2");
