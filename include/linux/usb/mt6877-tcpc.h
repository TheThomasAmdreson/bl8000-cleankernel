/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_USB_MT6877_TCPC_H
#define _LINUX_USB_MT6877_TCPC_H

#include <linux/notifier.h>
#include <linux/types.h>

#define MT6877_TCPC_STATE	1

/* Values of typec_attach_name in the factory image. All three sources
 * are remote. The local port remains a sink.
 */
enum mt6877_tcpc_attach {
	MT6877_TCPC_NONE = 0,
	MT6877_TCPC_SINK = 1,
	MT6877_TCPC_CUSTOM_SRC = 6,
	MT6877_TCPC_NORP_SRC = 7,
};

/* Polarity is the last selected TCPC bit (0 = CC1, 1 = CC2). Only an
 * ordinary SINK attachment establishes a new orientation. sink_ma is
 * the Type-C indication before BC1.2, never a request to set a limit.
 */
struct mt6877_tcpc_state {
	enum mt6877_tcpc_attach attach;
	u16 sink_ma;
	bool sink;
	bool vbus;
	bool polarity;
};

/*
 * Blocking notifications for type_c_port0. Registration returns
 * -EPROBE_DEFER until the port is ready and replays its current state
 * synchronously on success. The snapshot is valid only in the callback.
 * Do not change the subscription from the callback itself.
 */
int mt6877_tcpc_register_notifier(struct notifier_block *nb);
int mt6877_tcpc_unregister_notifier(struct notifier_block *nb);
int mt6877_tcpc_suspend_ready(void);

#endif
