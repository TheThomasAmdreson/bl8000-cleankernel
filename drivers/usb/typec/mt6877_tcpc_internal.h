/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MT6877_TCPC_INTERNAL_H
#define _MT6877_TCPC_INTERNAL_H

#include <linux/device.h>
#include <linux/usb/mt6877-tcpc.h>
#include <linux/usb/typec_mux.h>
#include <linux/workqueue.h>

struct mt6877_tcpc_port;
struct mt6360_tcpc;

struct typec_switch *mt6877_switch_get(struct device *dev,
				       struct device_node *np);
int mt6877_usb3_switch_set(struct typec_switch *sw, bool attached, bool cc2);

struct mt6877_tcpc_port *mt6877_port_register(struct device *dev,
					       struct device_node *np,
					       u32 rp_level);
void mt6877_port_unregister(struct mt6877_tcpc_port *port);
int mt6877_port_u3(struct mt6877_tcpc_port *port, bool cc1, bool cc2);
int mt6877_port_report(struct mt6877_tcpc_port *port,
			const struct mt6877_tcpc_state *state);
#ifdef CONFIG_BL8000_PORT_LAB
int mt6877_port_trial(struct mt6877_tcpc_port *port, bool source,
		      bool data, bool cc2);
int mt6877_port_trial_end(struct mt6877_tcpc_port *port);
#endif

/* CC codes are the raw two-bit Rp values in TCPCI CC_STATUS. */
struct mt6877_cc_sample {
	u8 cc1;
	u8 cc2;
	bool sink;
	bool toggling;
	bool vbus;
	bool vsafe0v;
};

enum mt6877_typec_state {
	MT6877_UNATTACHED_SNK = 2,
	MT6877_ATTACH_WAIT_SNK = 4,
	MT6877_ATTACHED_SNK = 6,
	MT6877_CUSTOM_SRC = 16,
	MT6877_NORP_SRC = 17,
};

struct mt6877_typec {
	struct device *dev;
	struct mt6360_tcpc *chip;
	struct mt6877_tcpc_port *port;
	struct workqueue_struct *wq;
	struct delayed_work debounce;
	struct delayed_work low_power;
	struct mt6877_cc_sample cc;
	enum mt6877_typec_state state;
	unsigned int lpm_tries;
	bool norp_pending;
	bool wait_vbus;
	bool lpm;
	bool polarity;
	bool stopping;
};

int mt6360_read_cc(struct mt6360_tcpc *chip, struct mt6877_cc_sample *cc);
int mt6360_tcpc_suspend_ready(struct device *dev);
int mt6360_set_rd(struct mt6360_tcpc *chip);
int mt6360_set_polarity(struct mt6360_tcpc *chip, bool cc2);
int mt6360_set_low_power_mode(struct mt6360_tcpc *chip, bool enable);
int mt6360_is_low_power_mode(struct mt6360_tcpc *chip);

void mt6877_typec_init(struct mt6877_typec *tc);
int mt6877_typec_rescan(struct mt6877_typec *tc);
void mt6877_typec_stop(struct mt6877_typec *tc);

#endif
