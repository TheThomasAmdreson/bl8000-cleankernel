/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MT6877_BL8000_MD_H
#define __MT6877_BL8000_MD_H

#include <linux/types.h>

/* One MD1 using a verified LK handoff, never a raw image loader.
 * Only prepare publishes the memory grants. Start additionally requires
 * the separate power request and an attached filesystem endpoint.
 */
int bl8000_md_hif_permit(unsigned int md_id);
int bl8000_md_start_permit(unsigned int md_id);
bool bl8000_md_is_running(void);
bool bl8000_md_prepared(void);
int bl8000_md_smem_permit(unsigned int region, phys_addr_t ap_base, u32 size);
int bl8000_md_bank_permit(phys_addr_t ap_base, u32 size);
/* IRQ-safe. Only the owner worker may actually drop clocks and grants. */
void bl8000_md_request_stop(int error);
int bl8000_md_shutdown_sync(void);

int bl8000_hif_prepare(unsigned int md_id);
int bl8000_hif_quiesce(unsigned int md_id);
int bl8000_hif_suspend_ready(void);

#endif
