/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2016 MediaTek Inc.
 * BL8000 AP-owned bounds for the original CCIF ring format.
 */
#ifndef __CCCI_RINGBUF_H__
#define __CCCI_RINGBUF_H__

#include <linux/io.h>

struct ccci_ringbuf {
	struct {
		unsigned int read;
		unsigned int write;
		unsigned int length;
	} rx_control, tx_control;
	unsigned char buffer[];
};

#define CCCI_RINGBUF_CTL_LEN	(8 + sizeof(struct ccci_ringbuf) + 8)

struct bl_ring {
	void __iomem *ctrl;
	u32 rx, tx;
};

struct bl_packet {
	u32 start, next, len;
};

int bl_ring_setup(struct bl_ring *ring, void __iomem *window, size_t available,
		  u32 rx, u32 tx);
int bl_ring_peek(const struct bl_ring *ring, struct bl_packet *pkt);
void bl_ring_copy(const struct bl_ring *ring, const struct bl_packet *pkt,
		  void *dst);
void bl_ring_consume(const struct bl_ring *ring, const struct bl_packet *pkt);
int bl_ring_room(const struct bl_ring *ring, unsigned int size);
int bl_ring_send(const struct bl_ring *ring, const void *data, unsigned int len);

#endif
