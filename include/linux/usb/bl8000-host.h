/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_USB_BL8000_HOST_H
#define __LINUX_USB_BL8000_HOST_H

#include <linux/types.h>

struct device;
struct usb_role_switch;

/*
 * Check the disconnected BL8000 port before system sleep. Process
 * context, no role change, queued work, ADC or I2C transfer. The DPM
 * callbacks recheck each owner against the live hardware.
 */
int bl8000_usb_suspend_ready(void);

/*
 * Built-in MT6877 laboratory drivers. Call from process context.
 * The TCPC controls CC, polarity and the VBUS owner. The data path
 * cannot supply VBUS. A host registration may sleep and must not
 * delay over-current handling or physical removal at the TCPC.
 */
int bl8000_usb_idle(void);
bool bl8000_usb_configured(void);
int bl8000_usb_host(bool enable, bool cc2);

/* Private handoff between extcon, the parent IP and its xHCI child. */
int bl8000_ssusb_state(struct device *dev, bool configured);
int bl8000_ssusb_start(struct device *dev, struct usb_role_switch *sw,
		       bool cc2);
bool bl8000_xhci_owned(struct device *dev);

#endif
