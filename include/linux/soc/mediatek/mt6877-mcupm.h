/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_MCUPM_H
#define __MT6877_MCUPM_H

#include <linux/io.h>
#include <linux/types.h>

bool mtk_mcupm_is_ready(void);
bool mt6877_mcupm_transport_ready(void);
int mt6877_mcupm_lpm_ready(void);
bool mt6877_mcupm_service_ready(void);
typedef void (*mt6877_mcupm_rx_fn)(const u32 *words, size_t nwords,
				    void *priv);
/* A sleeping callback may send requests but may not unregister itself. */
int mt6877_mcupm_register_rx(unsigned int id, mt6877_mcupm_rx_fn fn, void *priv);
void mt6877_mcupm_unregister_rx(unsigned int id, void *priv);
int mt6877_mcupm_mem(unsigned int id, phys_addr_t *pa, void __iomem **va,
		     size_t *size);
int mt6877_mcupm_read(unsigned int id, unsigned int offset, u32 *words,
		      size_t nwords);
int mt6877_mcupm_send_compl(u32 channel, const u32 *data, size_t nwords,
			    u32 *ack, unsigned int timeout_ms);

#endif
