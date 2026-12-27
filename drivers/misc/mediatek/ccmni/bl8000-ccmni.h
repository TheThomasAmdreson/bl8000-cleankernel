/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_CCMNI_H
#define BL8000_CCMNI_H

#include <linux/skbuff.h>
#include <mt-plat/mtk_ccci_common.h>

/* Built-in MD1 driver. Init and state changes are in process context. */
int bl8000_ccmni_init(void);
void bl8000_ccmni_state(enum MD_STATE state);

/* Consumes the skb on success and on -CCCI_ERR_DROP_PACKET. */
int bl8000_ccmni_rx(struct sk_buff *skb);

/* Called under the DPMAIF TX spinlock. Never calls back into HIF. */
void bl8000_ccmni_queue(int qno, int dir, unsigned int status);

/* MD RPC 0x400d in process context, under the modem owner mutex. */
int bl8000_ccmni_remap(unsigned int net_if, unsigned int lhif_q);

#endif
