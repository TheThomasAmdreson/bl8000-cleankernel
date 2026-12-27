// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * MT6297 CCIF. Image +8fca5c, +8fcd98, +8fce88 and +8fd7f8.
 * Geometry is fixed on the AP. Never use a shared control value as an
 * unchecked pointer, or re-read a peer length between allocation and copy.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include "ccci_config.h"
#include "ccci_ringbuf.h"

#define CCCI_RBF_HEADER	0xee0000ee
#define CCCI_RBF_FOOTER	0xff0000ff
#define CCIF_PKG_HEADER	0xaabbaabb
#define CCIF_PKG_FOOTER	0xccddeeff
#define BL_HDR		16
#define BL_OVERHEAD	16
/* FS appends a 32-bit operation ID as well as the CCCI header. */
#define BL_FRAME_MAX	(CCCI_MTU + BL_HDR + sizeof(u32))

int bl_ring_setup(struct bl_ring *ring, void __iomem *window, size_t available,
		  u32 rx, u32 tx)
{
	size_t bytes = CCCI_RINGBUF_CTL_LEN + (size_t)rx + tx;

	BUILD_BUG_ON(CCCI_RINGBUF_CTL_LEN != 40);
	if (!window || bytes > available || !IS_ALIGNED(rx | tx, 8))
		return -EINVAL;
	memset_io(window, 0, bytes);
	writel(CCCI_RBF_HEADER, window);
	writel(CCCI_RBF_HEADER, window + 4);
	writel(CCCI_RBF_FOOTER, window + bytes - 8);
	writel(CCCI_RBF_FOOTER, window + bytes - 4);
	ring->rx = rx;
	ring->tx = tx;
	ring->ctrl = window + 8;
	writel(rx, ring->ctrl + 8);
	writel(tx, ring->ctrl + 20);
	return 0;
}

static u32 bl_wrap(u32 pos, u32 cap)
{
	return pos >= cap ? pos - cap : pos;
}

/* Return the next frame without moving the shared consumer index. */
int bl_ring_peek(const struct bl_ring *ring, struct bl_packet *pkt)
{
	void __iomem *data;
	u32 r, w, occupied, end, bytes, len;

	if (!ring->ctrl || !ring->rx)
		return -ENXIO;
	r = readl(ring->ctrl);
	w = readl(ring->ctrl + 4);
	if (r >= ring->rx || w >= ring->rx || !IS_ALIGNED(r | w, 8) ||
	    readl(ring->ctrl + 8) != ring->rx)
		return -EIO;
	if (r == w)
		return -ENODATA;
	occupied = w > r ? w - r : ring->rx - r + w;
	if (occupied < BL_HDR + BL_OVERHEAD)
		return -EBADMSG;
	data = ring->ctrl + sizeof(struct ccci_ringbuf);
	rmb();
	if (readl(data + r) != CCIF_PKG_HEADER)
		return -EBADMSG;
	len = readl(data + r + 4);
	if (len < BL_HDR || len > BL_FRAME_MAX)
		return -EMSGSIZE;
	bytes = ALIGN(len, 8) + BL_OVERHEAD;
	if (bytes > occupied)
		return -EBADMSG;
	end = bl_wrap(r + bytes - 8, ring->rx);
	if (readl(data + end) != CCIF_PKG_FOOTER ||
	    readl(data + end + 4) != CCIF_PKG_FOOTER)
		return -EBADMSG;
	pkt->start = bl_wrap(r + 8, ring->rx);
	pkt->next = bl_wrap(end + 8, ring->rx);
	pkt->len = len;
	return 0;
}

void bl_ring_copy(const struct bl_ring *ring, const struct bl_packet *pkt,
		  void *dst)
{
	void __iomem *data = ring->ctrl + sizeof(struct ccci_ringbuf);
	u32 first = min(pkt->len, ring->rx - pkt->start);

	memcpy_fromio(dst, data + pkt->start, first);
	if (first < pkt->len)
		memcpy_fromio(dst + first, data, pkt->len - first);
}

void bl_ring_consume(const struct bl_ring *ring, const struct bl_packet *pkt)
{
	mb();
	writel(pkt->next, ring->ctrl);
}

/* One reserved byte, matching the vendor strict comparison. */
static int tx_position(const struct bl_ring *ring, unsigned int len, u32 *pos)
{
	u32 r, w, free;

	if (!ring->ctrl || !ring->tx)
		return -ENXIO;
	if (len > BL_FRAME_MAX)
		return -EMSGSIZE;
	r = readl(ring->ctrl + 12);
	w = readl(ring->ctrl + 16);
	if (r >= ring->tx || w >= ring->tx || !IS_ALIGNED(r | w, 8) ||
	    readl(ring->ctrl + 20) != ring->tx)
		return -EIO;
	free = (r > w ? r - w : ring->tx - w + r) - 1;
	if (ALIGN(len, 8) + BL_OVERHEAD >= free)
		return -EBUSY;
	*pos = w;
	return free - BL_OVERHEAD;
}

int bl_ring_room(const struct bl_ring *ring, unsigned int size)
{
	u32 pos;
	int ret = tx_position(ring, size, &pos);

	return ret == -EBUSY ? 0 : ret;
}

int bl_ring_send(const struct bl_ring *ring, const void *data, unsigned int len)
{
	void __iomem *base;
	u32 w, first;
	int ret;

	if (!data || len < BL_HDR)
		return -EINVAL;
	ret = tx_position(ring, len, &w);
	if (ret < 0)
		return ret;
	base = ring->ctrl + sizeof(struct ccci_ringbuf) + ring->rx;
	writel(CCIF_PKG_HEADER, base + w);
	writel(len, base + w + 4);
	w = bl_wrap(w + 8, ring->tx);
	first = min(len, ring->tx - w);
	memcpy_toio(base + w, data, first);
	if (first < len)
		memcpy_toio(base, data + first, len - first);
	w = bl_wrap(w + ALIGN(len, 8), ring->tx);
	writel(CCIF_PKG_FOOTER, base + w);
	writel(CCIF_PKG_FOOTER, base + w + 4);
	mb();
	writel(bl_wrap(w + 8, ring->tx), ring->ctrl + 16);
	return 0;
}
