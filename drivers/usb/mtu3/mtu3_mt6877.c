// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 SSUSB role, PHY and clock sequencing.
 * Register sequences and firmware interface: Documentation/bl8000/usb.rst.
 */

#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/of_platform.h>
#include <linux/phy/phy-mtk-tphy.h>
#include <linux/sysfs.h>

#include "mtu3.h"
#include "mtu3_dr.h"

#define MT6877_SMC_SSUSB	0xc2000527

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
				goto power_off;
			ret = of_platform_populate(dev->of_node, NULL, NULL, dev);
			if (ret) {
				of_platform_depopulate(dev);
				goto power_off;
			}
		} else {
			ret = mtu3_device_enable(ssusb->u3d);
			if (ret)
				goto power_off;
		}
	}

	ssusb->role = role;
	if (host) {
		ssusb_set_force_mode(ssusb, MTU3_DR_FORCE_HOST);
		ssusb_set_mailbox(&ssusb->otg_switch, MTU3_ID_GROUND);
	} else {
		ssusb_set_mailbox(&ssusb->otg_switch, MTU3_VBUS_VALID);
	}
	return 0;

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

static struct attribute *ssusb_diag_attrs[] = {
	&dev_attr_link_state.attr,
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
		.allow_userspace_control = true,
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
