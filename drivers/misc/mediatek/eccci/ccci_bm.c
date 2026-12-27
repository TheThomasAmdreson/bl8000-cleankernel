// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * BL8000 control-channel allocator. Keep the two confirmed ECCCI pools
 * and 3584-byte maximum. Never wait indefinitely on an empty RX pool.
 */
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include "ccci_bm.h"

static struct sk_buff_head tiny;
static struct sk_buff_head large;
static bool initialized;

/* Only the CCIF data path uses these private pools. No recycled object
 * crosses a netdev, skb destructor, clone or fragment boundary. */
int ccci_subsys_bm_init(void)
{
	unsigned int i;
	struct sk_buff *skb;

	if (initialized)
		return 0;
	skb_queue_head_init(&tiny);
	skb_queue_head_init(&large);
	for (i = 0; i < SKB_POOL_SIZE_16 + SKB_POOL_SIZE_4K; i++) {
		bool small = i < SKB_POOL_SIZE_16;

		skb = __dev_alloc_skb(small ? SKB_16 : SKB_4K, GFP_KERNEL);
		if (!skb) {
			skb_queue_purge(&tiny);
			skb_queue_purge(&large);
			return -ENOMEM;
		}
		skb_queue_tail(small ? &tiny : &large, skb);
	}
	smp_store_release(&initialized, true);
	return 0;
}

struct sk_buff *ccci_alloc_skb(int size, unsigned char pool,
			       unsigned char blocking)
{
	struct sk_buff *skb = NULL;
	struct ccci_buffer_ctrl *ctrl;
	bool small = size <= SKB_16;

	if (size < 1 || size > SKB_4K)
		return NULL;
	if (pool && smp_load_acquire(&initialized))
		skb = skb_dequeue(small ? &tiny : &large);
	if (!skb)
		skb = __dev_alloc_skb(small ? SKB_16 : SKB_4K,
				      blocking ? GFP_KERNEL : GFP_ATOMIC);
	if (!skb)
		return NULL;
	if (skb_tailroom(skb) < size) {
		dev_kfree_skb_any(skb);
		return NULL;
	}
	BUILD_BUG_ON(sizeof(*ctrl) > sizeof(skb->cb));
	memset(skb->cb, 0, sizeof(skb->cb));
	ctrl = (struct ccci_buffer_ctrl *)skb->cb;
	ctrl->head_magic = CCCI_BUF_MAGIC;
	ctrl->policy = pool ? RECYCLE : FREE;
	return skb;
}

void ccci_free_skb(struct sk_buff *skb)
{
	struct ccci_buffer_ctrl *ctrl;
	struct sk_buff_head *q;
	unsigned int limit;
	unsigned long flags;

	if (!skb)
		return;
	ctrl = (struct ccci_buffer_ctrl *)skb->cb;
	if (!smp_load_acquire(&initialized) ||
	    ctrl->head_magic != CCCI_BUF_MAGIC || ctrl->policy != RECYCLE ||
	    skb_shared(skb) || skb_cloned(skb) || skb_is_nonlinear(skb) ||
	    skb->dev || skb->destructor || skb->sk || skb_dst(skb) ||
	    skb_end_pointer(skb) - skb->head < NET_SKB_PAD + SKB_16)
		goto release;
	skb->data = skb->head;
	skb->len = 0;
	skb_reset_tail_pointer(skb);
	skb_reserve(skb, NET_SKB_PAD);
	memset(skb->cb, 0, sizeof(skb->cb));
	q = skb_tailroom(skb) >= SKB_4K ? &large : &tiny;
	limit = q == &large ? SKB_POOL_SIZE_4K : SKB_POOL_SIZE_16;
	spin_lock_irqsave(&q->lock, flags);
	if (q->qlen < limit) {
		__skb_queue_tail(q, skb);
		skb = NULL;
	}
	spin_unlock_irqrestore(&q->lock, flags);
release:
	if (skb)
		dev_kfree_skb_any(skb);
}
