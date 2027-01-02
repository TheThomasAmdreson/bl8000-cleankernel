/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_GBM_H
#define _BL8000_GBM_H

#include <linux/types.h>

struct dma_buf;
#if IS_ENABLED(CONFIG_DRM_BL8000_NATIVE)
bool bl8000_stream_buffer(struct dma_buf *buf);
int bl8000_stream_job(struct dma_buf *buf, u64 timeline, u32 seq, bool fragment);
void bl8000_stream_done(struct dma_buf *buf, bool ok);
void bl8000_stream_fault(struct dma_buf *buf);
#else
static inline bool bl8000_stream_buffer(struct dma_buf *buf) { return false; }
static inline int bl8000_stream_job(struct dma_buf *buf, u64 timeline, u32 seq,
				     bool fragment) { return 0; }
static inline void bl8000_stream_done(struct dma_buf *buf, bool ok) { }
static inline void bl8000_stream_fault(struct dma_buf *buf) { }
#endif
#endif
