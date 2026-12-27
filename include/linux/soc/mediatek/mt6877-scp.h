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
	MT6877_SCP_CCCI,
};

#ifdef CONFIG_BL8000_MD_SCP
/* Native mailbox 1, pin 7. The callback receives a copied, decoded
 * state, never a pointer to the mailbox or to shared modem memory.
 */
struct mt6877_scp_md_event {
	u32 epoch;
	u32 state;
	u32 submission;
};

/* Zero means that the dedicated two-word transport is unavailable.
 * The two send operations may sleep and reject stale epochs.
 */
u32 mt6877_scp_md_epoch(void);
int mt6877_scp_md_state(u32 epoch, unsigned int state);
int mt6877_scp_md_init(u32 epoch, phys_addr_t address, u32 *submission);
#endif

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
