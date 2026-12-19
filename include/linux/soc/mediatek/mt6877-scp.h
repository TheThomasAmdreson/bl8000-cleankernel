/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_MEDIATEK_MT6877_SCP_H
#define __LINUX_SOC_MEDIATEK_MT6877_SCP_H

#include <linux/io.h>
#include <linux/notifier.h>
#include <linux/types.h>

/* Internal clients only. Event payloads live for the duration of the call. */
enum mt6877_scp_event {
	MT6877_SCP_READY,
	MT6877_SCP_STOP,
	MT6877_SCP_LEGACY,
};

struct mt6877_scp_message {
	unsigned int channel;
	unsigned int id;
	const void *payload;
	size_t size;
};

bool mt6877_scp_ready(void);
int mt6877_scp_mem(unsigned int id, phys_addr_t *pa, void __iomem **va,
		    size_t *size);
/* Atomic callbacks can run in a mailbox IRQ. They must not sleep. */
int mt6877_scp_register_notifier(struct notifier_block *nb);
int mt6877_scp_unregister_notifier(struct notifier_block *nb);

/* May sleep. Channel 0/1 selects a legacy mailbox, id is in 1..4. */
int mt6877_scp_send_legacy(unsigned int channel, unsigned int id,
			   const void *payload, size_t size);

#endif
