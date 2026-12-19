/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_SOC_MEDIATEK_MT6877_SSPM_H
#define __LINUX_SOC_MEDIATEK_MT6877_SSPM_H

#include <linux/io.h>
#include <linux/types.h>

/* All message lengths are in u32 words. Timeouts are in milliseconds. */
bool mt6877_sspm_ready(void);
bool mt6877_sspm_service_ready(void);
int mt6877_sspm_send_compl(unsigned int channel, const u32 *data,
			  size_t nwords, u32 *ack, unsigned int timeout_ms);
int mt6877_sspm_send(unsigned int channel, const u32 *data,
		    size_t nwords, unsigned int timeout_ms);

/* The receiver runs in a threaded IRQ. Do not unregister it in a callback. */
typedef int (*mt6877_sspm_rx_fn)(const u32 *data, size_t nwords, void *priv);
int mt6877_sspm_register_rx(unsigned int channel, mt6877_sspm_rx_fn fn,
			    void *priv);
void mt6877_sspm_unregister_rx(unsigned int channel, void *priv);

int mt6877_sspm_mem(unsigned int id, phys_addr_t *pa, void __iomem **va,
		     size_t *size);
void __iomem *mt6877_sspm_sbuf(unsigned int offset, size_t size);

#endif
