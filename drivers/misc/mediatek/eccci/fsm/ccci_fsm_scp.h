/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_CCCI_FSM_SCP_H
#define BL8000_CCCI_FSM_SCP_H

#include <linux/errno.h>
#include <mt-plat/mtk_ccci_common.h>

/* prepare and stop run under the MD1 owner, before HIF start and before
 * HIF quiesce respectively. The availability check never sleeps.
 */
#ifdef CONFIG_BL8000_MD_SCP
int bl8000_md_scp_prepare(void);
bool bl8000_md_scp_available(void);
int bl8000_md_scp_clocked(void);
void bl8000_md_scp_state(enum MD_STATE state);
int bl8000_md_scp_ack(u32 reserved);
int bl8000_md_scp_stop(void);
#else
static inline int bl8000_md_scp_prepare(void) { return -EOPNOTSUPP; }
static inline bool bl8000_md_scp_available(void) { return false; }
static inline int bl8000_md_scp_clocked(void) { return -EOPNOTSUPP; }
static inline void bl8000_md_scp_state(enum MD_STATE state) {}
static inline int bl8000_md_scp_ack(u32 reserved) { return -EOPNOTSUPP; }
static inline int bl8000_md_scp_stop(void) { return 0; }
#endif

#endif
