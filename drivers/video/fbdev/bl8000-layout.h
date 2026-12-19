/* SPDX-License-Identifier: GPL-2.0-only */
/* Binary contract between the BL8000 boot loader and early fbdev. */
#ifndef BL8000_LAYOUT_H
#define BL8000_LAYOUT_H
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/sizes.h>
#include <asm/unaligned.h>

#define BL_WIDTH	1080U
#define BL_HEIGHT	2460U
#define BL_PITCH	(ALIGN(BL_WIDTH, 32) * 4U)
#define BL_FRAME	(BL_PITCH * ALIGN(BL_HEIGHT, 32))
#define BL_BYTES	(BL_PITCH * BL_HEIGHT)
#define BL_VRAM		ALIGN(3U * BL_FRAME, SZ_64K)

enum bl8000_panel_id {
	BL8000_PANEL_LS = 1,
	BL8000_PANEL_DJ = 2,
};

struct bl8000_layout {
	u64 base;
	u32 size;
	u32 fps100;
	enum bl8000_panel_id panel;
};

/*
 * LK +0x4ee4..+0x4fc8. The packed property is little-endian even
 * though the containing DT uses big-endian cells. No text fallback.
 */
static int bl8000_read_layout(const u8 *tag, int len, struct bl8000_layout *out)
{
	static const char ls[] = "ili7807s_fhdp_dsi_vdo_auo_rt4831_ls";
	static const char dj[] = "ili7807s_fhdp_dsi_vdo_auo_rt4831_dj";
	struct bl8000_layout value = { };
	unsigned int n, off;
	u32 w, h;

	if (!tag || len < 21 || len > 128)
		return -EINVAL;
	if (get_unaligned_le32(tag + 8) != 1)
		return -ENODEV;

	n = strnlen((const char *)tag + 20, len - 20);
	if (n >= (unsigned int)len - 20)
		return -EINVAL;
	if (n == sizeof(ls) - 1 && !memcmp(tag + 20, ls, sizeof(ls)))
		value.panel = BL8000_PANEL_LS;
	else if (n == sizeof(dj) - 1 && !memcmp(tag + 20, dj, sizeof(dj)))
		value.panel = BL8000_PANEL_DJ;
	else
		return -ENODEV;

	/* +0x4f30: LK rounds (strlen + 5) DOWN to a multiple of 4. */
	off = 20 + ((n + 5) & ~3U);
	if (off + 8 != (unsigned int)len)
		return -EINVAL;
	w = get_unaligned_le32(tag + off);
	h = get_unaligned_le32(tag + off + 4);
	if (w != ((n << 16) | BL_WIDTH) || h != ((n << 16) | BL_HEIGHT))
		return -EINVAL;

	value.base = get_unaligned_le64(tag);
	value.fps100 = get_unaligned_le32(tag + 12);
	value.size = get_unaligned_le32(tag + 16);
	if (value.size != BL_VRAM || !IS_ALIGNED(value.base, SZ_64K) ||
	    value.base < 0x40000000ULL || value.base > 0x80000000ULL - BL_VRAM)
		return -ERANGE;

	*out = value;
	return 0;
}
#endif
