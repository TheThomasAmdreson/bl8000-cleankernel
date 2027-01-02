/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_GPU_PRIME_H
#define BL8000_GPU_PRIME_H

#include <stddef.h>
#include <stdint.h>

/* Called only for a freshly allocated, non-scanning BL8000 native GEM.
 * Caller owns prime_fd and its read-capable DRM mapping for the full
 * call. Success returns exactly one signalled sync_file via *out_fence;
 * pass it to the matching plane's IN_FENCE_FD and close it afterwards.
 * On any failure the caller must never present or recycle this frame.
 */
int bl8000_gpu_render_prime(int prime_fd, void *drm_map, size_t bytes,
			    uint32_t pitch, int *out_fence);

#endif
