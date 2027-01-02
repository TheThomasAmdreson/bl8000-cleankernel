/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_NATIVE_LAYOUT_H
#define BL8000_NATIVE_LAYOUT_H

#include <linux/soc/mediatek/bl8000-native.h>

/* LK reserves three full, padded frames, rounded once to 64 KiB.
 * The memory has already been checked page by page in bl8000_reservation().
 * Do not transfer the current console slot, even during a modeset.
 */
static inline int bl_native_layout(u64 base, u32 size, unsigned int slots,
				   struct bl8000_native_pool *pool)
{
	const u32 bytes = ALIGN(BL_NATIVE_SLOTS * BL_NATIVE_FRAME, SZ_64K);

	if (!pool || size != bytes || !IS_ALIGNED(base, SZ_64K) ||
	    base < 0x40000000ULL || base > 0x80000000ULL - bytes)
		return -ERANGE;
	if (slots != BIT(0) && slots != BIT(2))
		return -ENOLINK;
	pool->home = slots == BIT(0) ? 0 : 2;
	pool->base = base;
	return 0;
}

static inline bool bl_native_rate(unsigned int hz)
{
	return hz == 60 || hz == 90 || hz == 120;
}
#endif
