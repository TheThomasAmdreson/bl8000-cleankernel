// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 SSUSB role, PHY and clock sequencing.
 * Register sequences and firmware interface: Documentation/bl8000/usb.rst.
 */

#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/phy/phy-mtk-tphy.h>
#include <linux/sysfs.h>
#include <linux/usb/bl8000-host.h>
#ifdef CONFIG_BL8000_PORT_LAB
#include <linux/power/bl8000-power.h>
#endif

#include "mtu3.h"
#include "mtu3_dr.h"

#define MT6877_SMC_SSUSB	0xc2000527

#ifdef CONFIG_BL8000_PORT_LAB
/* Only the MAC child from this board. The MTU3 parent already holds
 * IPPC, both PHYs and the four named clocks. xHCI refers to its host_ck
 * as sys_ck and uses a separate interrupt. No second VBUS regulator.
 */
static bool bl8000_host_layout(struct ssusb_mtk *s, struct device_node *np)
{
	struct of_phandle_args parent, child;
	struct resource res;
	u32 irq[3];
	bool match;

	if (!s->bl8000 || !s->mt6877 || !s->clk_mgr ||
	    s->dr_mode != USB_DR_MODE_OTG || !s->host_clk ||
	    s->otg_switch.vbus || s->u2_ports != 1 || s->u3_ports != 1 ||
	    !np || np->parent != s->dev->of_node ||
	    of_get_available_child_count(np->parent) != 1 ||
	    !of_device_is_available(np) ||
	    strcmp(kbasename(np->full_name), "xhci0@11200000") ||
	    !of_device_is_compatible(np, "mediatek,mtk-xhci") ||
	    of_property_count_u32_elems(np, "reg") != 4 ||
	    of_address_to_resource(np, 0, &res) ||
	    res.start != 0x11200000 || resource_size(&res) != 0x1000 ||
	    of_property_match_string(np, "reg-names", "mac") != 0 ||
	    of_property_count_u32_elems(np, "interrupts") != 3 ||
	    of_property_read_u32_array(np, "interrupts", irq, 3) ||
	    irq[0] || irq[1] != 129 || irq[2] != 4 ||
	    of_find_property(np, "vbus-supply", NULL) ||
	    of_find_property(np, "vusb33-supply", NULL) ||
	    of_property_match_string(np, "clock-names", "sys_ck") != 0 ||
	    of_count_phandle_with_args(np, "clocks", "#clock-cells") != 1 ||
	    of_property_match_string(np->parent, "clock-names",
				     "host_ck") != 3)
		return false;
	if (of_parse_phandle_with_args(np->parent, "clocks", "#clock-cells",
				       3, &parent))
		return false;
	if (of_parse_phandle_with_args(np, "clocks", "#clock-cells", 0,
				       &child)) {
		of_node_put(parent.np);
		return false;
	}
	match = parent.np == child.np && parent.args_count == 1 &&
		child.args_count == 1 && parent.args[0] == 51 &&
		child.args[0] == 51;
	of_node_put(child.np);
	of_node_put(parent.np);
	return match;
}

bool bl8000_xhci_owned(struct device *child)
{
	struct device *parent = child->parent;
	struct ssusb_mtk *s;

	if (!parent || !parent->driver ||
	    strcmp(parent->driver->name, MTU3_DRIVER_NAME))
		return false;
	s = dev_to_ssusb(parent);
	return s && READ_ONCE(s->host_caller) == current &&
		s->phys_on && s->clks_on &&
		bl8000_host_layout(s, child->of_node) && bl8000_vbus_ready();
}

/* of_platform_populate() can succeed even when the driver's probe
 * deferred or failed. A successful routing request requires both root
 * hubs to have registered synchronously in xhci_mtk_probe().
 */
static int bl8000_host_bound(struct ssusb_mtk *s)
{
	struct device_node *np;
	struct platform_device *pdev;
	int ret = -ENODEV;

	np = of_get_child_by_name(s->dev->of_node, "xhci0");
	pdev = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!pdev)
		return ret;
	if (device_trylock(&pdev->dev)) {
		if (device_is_registered(&pdev->dev) &&
		    device_is_bound(&pdev->dev) && pdev->dev.driver &&
		    !strcmp(pdev->dev.driver->name, "xhci-mtk") &&
		    bl8000_xhci_owned(&pdev->dev))
			ret = 0;
		device_unlock(&pdev->dev);
	}
	put_device(&pdev->dev);
	return ret;
}
#endif

/* The extcon consumer holds its routing lock and has a managed device
 * link to this supplier. No MMIO when role=NONE and clocks are gated.
 */
int bl8000_ssusb_state(struct device *dev, bool configured)
{
	struct ssusb_mtk *s = dev_to_ssusb(dev);
	struct ssusb_link_snapshot snap;
	struct mtu3 *mtu;
	unsigned long flags;
	bool ok;

	if (!s || !s->bl8000 || !s->clk_mgr || !s->u3d)
		return -ENODEV;
	spin_lock(&s->snapshot_lock);
#ifdef CONFIG_PM_SLEEP
	if (s->role_changing) {
		spin_unlock(&s->snapshot_lock);
		return -EBUSY;
	}
#endif
	snap = s->snapshot;
	spin_unlock(&s->snapshot_lock);
	if (snap.error || !snap.transitions)
		return -EIO;
	mtu = s->u3d;
	spin_lock_irqsave(&mtu->lock, flags);
	if (configured)
		ok = snap.role == USB_ROLE_DEVICE && snap.phys_on &&
			snap.clks_on && mtu->is_active && mtu->softconnect &&
			mtu->g.speed != USB_SPEED_UNKNOWN &&
			mtu->g.state == USB_STATE_CONFIGURED;
	else
		ok = snap.role == USB_ROLE_NONE && !snap.phys_on &&
			!snap.clks_on && !mtu->is_active &&
			mtu->g.speed == USB_SPEED_UNKNOWN;
	spin_unlock_irqrestore(&mtu->lock, flags);
	return ok ? 0 : -EBUSY;
}

#ifdef CONFIG_BL8000_PORT_LAB
int bl8000_ssusb_start(struct device *dev, struct usb_role_switch *sw,
		       bool cc2)
{
	struct ssusb_mtk *s = dev_to_ssusb(dev);
	struct device_node *np;
	int ret;

	if (!s || IS_ERR_OR_NULL(sw) || s->role_sw != sw)
		return -ENODEV;
	ret = bl8000_ssusb_state(dev, false);
	if (ret)
		return ret;
	np = of_get_child_by_name(dev->of_node, "xhci0");
	ret = bl8000_host_layout(s, np) ? 0 : -ENODEV;
	of_node_put(np);
	if (ret || !bl8000_vbus_ready())
		return ret ?: -ENOLINK;
	/* The role switch is synchronous. A different client cannot reuse
	 * this short-lived authorization, even while the child is probing.
	 */
	WRITE_ONCE(s->host_cc2, cc2);
	WRITE_ONCE(s->host_caller, current);
	ret = usb_role_switch_set_role(sw, USB_ROLE_HOST);
	WRITE_ONCE(s->host_caller, NULL);
	WRITE_ONCE(s->host_error, ret);
	return ret;
}
#endif

/* Firmware handles only host suspend (0) and host resume (1). */
void ssusb_smc_request(struct ssusb_mtk *ssusb, bool resume)
{
	struct arm_smccc_res res;

	if (ssusb->mt6877 && ssusb->spm_mgr)
		arm_smccc_smc(MT6877_SMC_SSUSB, resume, 0, 0, 0, 0, 0, 0, &res);
}

/* PORT_OTG_SEL and VBUS_FRC_EN must never both drive the device session. */
void ssusb_set_force_vbus(struct ssusb_mtk *ssusb, bool enable)
{
	u32 u2, misc;

	if (!ssusb->force_vbus || !ssusb->mac_base)
		return;

	u2 = mtu3_readl(ssusb->ippc_base, SSUSB_U2_CTRL(0));
	misc = mtu3_readl(ssusb->mac_base, U3D_MISC_CTRL);
	if (enable) {
		u2 &= ~SSUSB_U2_PORT_OTG_SEL;
		misc |= VBUS_FRC_EN | VBUS_ON;
	} else {
		u2 |= SSUSB_U2_PORT_OTG_SEL;
		misc &= ~(VBUS_FRC_EN | VBUS_ON);
	}
	mtu3_writel(ssusb->ippc_base, SSUSB_U2_CTRL(0), u2);
	mtu3_writel(ssusb->mac_base, U3D_MISC_CTRL, misc);
}

static void ssusb_dp_pullup_work(struct work_struct *work)
{
	struct ssusb_mtk *ssusb =
		container_of(work, struct ssusb_mtk, dp_pullup_work);
	struct phy *u2 = ssusb->phys[0];

	/* The SuperSpeed link interrupt requests a 50 ms pulse on USB2. */
	if (phy_set_mode_ext(u2, PHY_MODE_USB_DEVICE, MTK_PHY_DP_PULLUP_SET))
		return;
	mdelay(50);
	phy_set_mode_ext(u2, PHY_MODE_USB_DEVICE, MTK_PHY_DP_PULLUP_CLR);
}

void ssusb_mt6877_init(struct ssusb_mtk *ssusb)
{
	struct device *dev = ssusb->dev;
	struct device_node *np = dev->of_node;

	if (!of_machine_is_compatible("mediatek,MT6877") ||
	    !of_property_read_bool(np, "usb-role-switch"))
		return;

	ssusb->mt6877 = true;
	ssusb->force_vbus = of_property_read_bool(np, "mediatek,force-vbus");
	ssusb->clk_mgr = of_property_read_bool(np, "mediatek,clk-mgr");
	ssusb->spm_mgr = of_property_read_bool(np, "mediatek,spm-mgr");
	ssusb->noise_still_tr = of_property_read_bool(np, "mediatek,noise-still-tr");
	INIT_WORK(&ssusb->dp_pullup_work, ssusb_dp_pullup_work);

	/* The DT node name is also the UDC name and role switch prefix. */
	if (strcmp(dev_name(dev), np->name) && !device_rename(dev, np->name))
		to_platform_device(dev)->name = dev_name(dev);
}

static void ssusb_ip_sleep(struct ssusb_mtk *ssusb)
{
	void __iomem *base = ssusb->ippc_base;
	u32 value;
	int i;

	for (i = 0; i < ssusb->u3_ports; i++) {
		mtu3_setbits(base, SSUSB_U3_CTRL(i),
			     SSUSB_U3_PORT_PDN | SSUSB_U3_PORT_DIS);
		mtu3_clrbits(base, SSUSB_U3_CTRL(i), SSUSB_U3_PORT_DUAL_MODE);
	}
	for (i = 0; i < ssusb->u2_ports; i++) {
		mtu3_setbits(base, SSUSB_U2_CTRL(i),
			     SSUSB_U2_PORT_PDN | SSUSB_U2_PORT_DIS);
		mtu3_clrbits(base, SSUSB_U2_CTRL(i), SSUSB_U2_PORT_OTG_SEL);
	}
	mtu3_setbits(base, U3D_SSUSB_IP_PW_CTRL2, SSUSB_IP_DEV_PDN);
	mtu3_setbits(base, U3D_SSUSB_IP_PW_CTRL1, SSUSB_IP_HOST_PDN);
	if (readl_poll_timeout(base + U3D_SSUSB_IP_PW_STS1, value,
			       value & SSUSB_IP_SLEEP_STS, 100, 100000))
		dev_warn(ssusb->dev, "IP sleep timed out\n");
}

static void ssusb_role_leave(struct ssusb_mtk *ssusb)
{
	struct mtu3 *mtu = ssusb->u3d;

	if (ssusb->role == USB_ROLE_DEVICE) {
		/* Stop new completions before giveback and before gating MMIO. */
		disable_irq(mtu->irq);
		ssusb_set_mailbox(&ssusb->otg_switch, MTU3_VBUS_OFF);
		cancel_work_sync(&ssusb->dp_pullup_work);
		if (ssusb->clk_mgr)
			mtu3_device_disable(mtu);
		enable_irq(mtu->irq);
	} else if (ssusb->role == USB_ROLE_HOST) {
		/* The initial host setup is unwound immediately after probe. */
		if (!ssusb->initial_host)
			msleep(200);
		ssusb->initial_host = false;
		ssusb_set_force_mode(ssusb, MTU3_DR_FORCE_DEVICE);
		if (ssusb->clk_mgr)
			of_platform_depopulate(ssusb->dev);
		ssusb_set_mailbox(&ssusb->otg_switch, MTU3_ID_FLOAT);
	} else {
		return;
	}

	if (ssusb->clk_mgr) {
		ssusb_ip_sleep(ssusb);
		ssusb_phy_power_off(ssusb);
		ssusb_clks_disable(ssusb);
	}
	ssusb->role = USB_ROLE_NONE;
}

static int ssusb_role_enter(struct ssusb_mtk *ssusb, enum usb_role role)
{
	struct device *dev = ssusb->dev;
	bool host = role == USB_ROLE_HOST;
	bool populated = false;
	enum phy_mode mode = host ? PHY_MODE_USB_HOST : PHY_MODE_USB_DEVICE;
	int i, ret;

	if (ssusb->clk_mgr) {
		ret = ssusb_clks_enable(ssusb);
		if (ret)
			return ret;
		for (i = 0; i < ssusb->num_phys; i++) {
			ret = phy_set_mode_ext(ssusb->phys[i], mode, MTK_PHY_NORMAL);
			if (ret)
				goto disable_clks;
		}
		ret = ssusb_phy_power_on(ssusb);
		if (ret)
			goto disable_clks;
		ssusb_ip_sw_reset(ssusb);

		if (host) {
			ret = ssusb_host_enable(ssusb);
			if (ret)
				goto abort_host;
			populated = true;
			ret = of_platform_populate(dev->of_node, NULL, NULL, dev);
#ifdef CONFIG_BL8000_PORT_LAB
			if (!ret)
				ret = bl8000_host_bound(ssusb);
#endif
			if (ret)
				goto abort_host;
		} else {
			ret = mtu3_device_enable(ssusb->u3d);
			if (ret)
				goto power_off;
		}
	}

	ssusb->role = role;
	if (host) {
		ssusb_set_force_mode(ssusb, MTU3_DR_FORCE_HOST);
		ret = ssusb_set_mailbox(&ssusb->otg_switch, MTU3_ID_GROUND);
#ifdef CONFIG_BL8000_PORT_LAB
		if (!ret && !bl8000_vbus_ready())
			ret = -ENOLINK;
#endif
		if (ret)
			goto abort_host;
	} else {
		ssusb_set_mailbox(&ssusb->otg_switch, MTU3_VBUS_VALID);
	}
	return 0;

abort_host:
#ifdef CONFIG_BL8000_PORT_LAB
	/*
	 * Withdraw the source before a potentially slow HCD removal.
	 * The TCPC still owns the session and verifies vSafe0V and PMU
	 * release. Keep the original probe/clock error in host_state.
	 */
	if (ssusb->bl8000 && bl8000_vbus_disable())
		dev_err(dev, "host abort: VBUS shutdown unconfirmed\n");
#endif
	if (ssusb->role == USB_ROLE_HOST)
		ssusb_set_force_mode(ssusb, MTU3_DR_FORCE_DEVICE);
	if (populated)
		of_platform_depopulate(dev);
	if (ssusb->role == USB_ROLE_HOST) {
		ssusb_set_mailbox(&ssusb->otg_switch, MTU3_ID_FLOAT);
		ssusb->role = USB_ROLE_NONE;
	}
power_off:
	ssusb_ip_sleep(ssusb);
	ssusb_phy_power_off(ssusb);
disable_clks:
	ssusb_clks_disable(ssusb);
	return ret;
}

/*
 * Keep the role class getter unchanged. It reports the selected port and
 * cannot distinguish NONE from DEVICE. The diagnostic records the actual
 * completed transition, including errors, without reading powered-off IP.
 */
static void ssusb_publish_link(struct ssusb_mtk *ssusb, int error)
{
	struct ssusb_link_snapshot *s = &ssusb->snapshot;

	spin_lock(&ssusb->snapshot_lock);
	s->role = ssusb->role;
	s->phys_on = ssusb->phys_on;
	s->clks_on = ssusb->clks_on;
	s->transitions++;
	s->error = error;
#ifdef CONFIG_PM_SLEEP
	ssusb->role_changing = false;
#endif
	spin_unlock(&ssusb->snapshot_lock);

	/* Process context. An absent sysfs node is a harmless no-op. */
	sysfs_notify(&ssusb->dev->kobj, NULL, "link_state");
}

static ssize_t link_state_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	static const char * const roles[] = {
		[USB_ROLE_NONE] = "none",
		[USB_ROLE_DEVICE] = "device",
		[USB_ROLE_HOST] = "host",
	};
	struct ssusb_mtk *ssusb = dev_to_ssusb(dev);
	struct ssusb_link_snapshot s;

	if (!ssusb)
		return -ENODEV;
	spin_lock(&ssusb->snapshot_lock);
	s = ssusb->snapshot;
	spin_unlock(&ssusb->snapshot_lock);

	return scnprintf(buf, PAGE_SIZE,
			 "role=%s phys=%u clocks=%u transitions=%u error=%d\n",
			 roles[s.role], (unsigned int)s.phys_on,
			 (unsigned int)s.clks_on, s.transitions, s.error);
}
static struct device_attribute dev_attr_link_state =
	__ATTR_RO_MODE(link_state, 0400);

/* Static resource policy only. The negotiated speed is a UDC attribute. */
static ssize_t port_profile_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct ssusb_mtk *s = dev_to_ssusb(dev);

	if (!s)
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE,
			 "profile=%s layout=%s phys=%d u3_drd=%u u3_mask=%x vusb33_handle=%u vbus_handle=%u\n",
			 s->usb2_only ? "usb2" : "dt",
			 s->bl8000 ? "bl8000" : "other", s->num_phys,
			 s->otg_switch.is_u3_drd, s->u3p_dis_msk,
			 !!s->vusb33, !!s->otg_switch.vbus);
}

static struct device_attribute dev_attr_port_profile =
	__ATTR_RO_MODE(port_profile, 0400);

#ifdef CONFIG_BL8000_PORT_LAB
static ssize_t host_state_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct ssusb_mtk *s = dev_to_ssusb(dev);
	struct ssusb_link_snapshot link;

	if (!s || !s->bl8000)
		return -ENODEV;
	spin_lock(&s->snapshot_lock);
	link = s->snapshot;
	spin_unlock(&s->snapshot_lock);
	return scnprintf(buf, PAGE_SIZE,
			 "host=%u busy=%u cc2=%u error=%d clocks=%u phys=%u transitions=%u\n",
			 link.role == USB_ROLE_HOST && !link.error,
			 !!READ_ONCE(s->host_caller), READ_ONCE(s->host_cc2),
			 READ_ONCE(s->host_error), link.clks_on, link.phys_on,
			 link.transitions);
}

static struct device_attribute dev_attr_host_state =
	__ATTR_RO_MODE(host_state, 0400);
#endif

static struct attribute *ssusb_diag_attrs[] = {
	&dev_attr_link_state.attr,
	&dev_attr_port_profile.attr,
#ifdef CONFIG_BL8000_PORT_LAB
	&dev_attr_host_state.attr,
#endif
	NULL,
};

static const struct attribute_group ssusb_diag_group = {
	.attrs = ssusb_diag_attrs,
};

/* Called with the role class mutex held. */
static int ssusb_role_sw_set(struct device *dev, enum usb_role role)
{
	struct ssusb_mtk *ssusb = dev_to_ssusb(dev);
	int ret = 0;

	if (role != USB_ROLE_NONE && role != USB_ROLE_DEVICE &&
	    role != USB_ROLE_HOST)
		return -EINVAL;
	if (role == ssusb->role)
		return 0;

#ifdef CONFIG_BL8000_PORT_LAB
	if (role == USB_ROLE_HOST &&
	    (ssusb->role != USB_ROLE_NONE ||
	     READ_ONCE(ssusb->host_caller) != current || !bl8000_vbus_ready()))
		return -EPERM;
	if (role == USB_ROLE_DEVICE && (ssusb->role == USB_ROLE_HOST ||
					bl8000_vbus_active()))
		return -EBUSY;
#endif

#ifdef CONFIG_PM_SLEEP
	/* A role change can sleep. Publish its start under the same short
	 * lock as the final snapshot, never hold it across PHY or HCD work.
	 */
	if (ssusb->bl8000) {
		spin_lock(&ssusb->snapshot_lock);
		if (ssusb->sleep_held)
			ret = -EBUSY;
		else
			ssusb->role_changing = true;
		spin_unlock(&ssusb->snapshot_lock);
		if (ret)
			return ret;
	}
#endif
	ssusb_role_leave(ssusb);
	if (role != USB_ROLE_NONE)
		ret = ssusb_role_enter(ssusb, role);
	ssusb_publish_link(ssusb, ret);
	return ret;
}

static enum usb_role ssusb_role_sw_get(struct device *dev)
{
	struct ssusb_mtk *ssusb = dev_to_ssusb(dev);

	/* The factory getter reports the selected port, even when idle. */
	return ssusb->is_host ? USB_ROLE_HOST : USB_ROLE_DEVICE;
}

int ssusb_role_sw_register(struct ssusb_mtk *ssusb)
{
	struct usb_role_switch_desc desc = {
		.set = ssusb_role_sw_set,
		.get = ssusb_role_sw_get,
#ifdef CONFIG_BL8000_PORT_LAB
		.allow_userspace_control = false,
#else
		.allow_userspace_control = true,
#endif
	};
	int ret;

	spin_lock_init(&ssusb->snapshot_lock);
	ssusb->role = ssusb->is_host ? USB_ROLE_HOST : USB_ROLE_DEVICE;
	ssusb->initial_host = ssusb->is_host;
	ssusb->role_sw = usb_role_switch_register(ssusb->dev, &desc);
	if (IS_ERR(ssusb->role_sw))
		return PTR_ERR(ssusb->role_sw);
	ret = usb_role_switch_set_role(ssusb->role_sw, USB_ROLE_NONE);
	if (ret)
		return ret;
	ret = devm_device_add_group(ssusb->dev, &ssusb_diag_group);
	if (ret)
		dev_warn(ssusb->dev, "link status unavailable (%d)\n", ret);
	return 0;
}

void ssusb_role_sw_unregister(struct ssusb_mtk *ssusb)
{
	usb_role_switch_set_role(ssusb->role_sw, USB_ROLE_NONE);
	usb_role_switch_unregister(ssusb->role_sw);
	cancel_work_sync(&ssusb->dp_pullup_work);
}
