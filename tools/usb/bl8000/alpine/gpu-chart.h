/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * A single linear render target. The CPU describes the test chart
 * in units of 16x16 tiles and later checks it. It never paints the pixels.
 */
#ifndef BL8000_GPU_CHART_H
#define BL8000_GPU_CHART_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "pixels.h"

#define CARD_TILE       16U
#define CARD_COLS       68U
#define CARD_ROWS       154U
#define CARD_WIDTH      (CARD_COLS * CARD_TILE)
#define CARD_HEIGHT     (CARD_ROWS * CARD_TILE)
#define CARD_FRAME      (CARD_HEIGHT * BL_STRIDE)
#define CARD_VISIBLE    (BL_H * BL_STRIDE)
#define CARD_MAX        160U
#define CARD_PAGE       4096U
#define CARD_JOB_BYTES  512U
#define CARD_COMMANDS   CARD_PAGE
#define CARD_BEFORE     (CARD_COMMANDS + CARD_MAX * CARD_JOB_BYTES)
#define CARD_PIXELS     (CARD_BEFORE + CARD_PAGE)
#define CARD_END        (CARD_PIXELS + CARD_FRAME)
#define CARD_BYTES      (CARD_END + CARD_PAGE)
#define CARD_CANARY     0x6d
#define CARD_POISON     0x3c

_Static_assert(BL_W == 1080 && BL_H == 2460 && CARD_WIDTH * 4 == BL_STRIDE,
	       "only the BL8000 primary BGRA layout");
_Static_assert(CARD_HEIGHT >= BL_H && CARD_BYTES % CARD_PAGE == 0 &&
	       CARD_BEFORE % CARD_PAGE == 0 && CARD_MAX < 256, "bounded JM storage");

struct card_rect {
	uint8_t x, y, w, h;
	uint32_t color;
};

struct card_plan {
	unsigned int count;
	struct card_rect rect[CARD_MAX];
	uint8_t ink[CARD_ROWS][CARD_COLS];
};

/* Literal framebuffer words. Identity lane order in the RT, little-endian
 * B,G,R,A in memory. No blending, texture sampling or color correction.
 */
static const uint32_t card_color[] = {
	0xff0b1424, 0xfff2f5f6, 0xffff6758, 0xffffb846,
	0xfff3ed73, 0xff30d59e, 0xff30d7e8, 0xff487afa,
	0xffab6aee, 0xfff35fac, 0xff1d3149, 0xff000000,
	0xff202020, 0xff404040, 0xff606060, 0xff808080,
	0xffa0a0a0, 0xffc0c0c0, 0xffe0e0e0, 0xffffffff,
};

static uint8_t card_ink(unsigned int x, unsigned int y)
{
	/* G 6 8. Each cell occupies three tile columns and four tile rows. */
	static const uint8_t glyph[3][7] = {
		{ 15, 16, 16, 23, 17, 17, 15 },
		{ 14, 16, 16, 30, 17, 17, 14 },
		{ 14, 17, 17, 14, 17, 17, 14 },
	};
	static const uint8_t text[] = { 1, 6, 6 };
	static const uint8_t bars[] = { 2, 3, 4, 5, 6, 7, 8, 9 };
	static const uint8_t heights[] = { 7, 14, 20, 9, 25, 16, 11, 20 };

	if (x >= 6 && x < 62) {
		unsigned int i = (x - 6) / 7;

		if (y >= 6 && y < 8)
			return i < 2 ? 6 : 10;
		if (y >= 14 && y < 39)
			return bars[i];
		if (y >= 90 && y < 115)
			return y >= 115U - heights[i] ? bars[7 - i] : 10;
		if (y >= 146 && y < 148)
			return i < 6 ? 10 : 3;
	}
	if (y >= 50 && y < 78 && x >= 8 && x < 59) {
		unsigned int col = (x - 8) / 3;
		unsigned int g = col / 6, bit = col % 6;

		if (bit < 5 && (glyph[g][(y - 50) / 4] & (16U >> bit)))
			return text[g];
	}
	if (y >= 124 && y < 138 && x >= 7 && x < 61)
		return 11 + (x - 7) / 6;
	return 0;
}

/* Coalesce the equal spans of consecutive rows. No overlaps, no dependence
 * on job execution order. There is no caller-selected color, address or job.
 */
static int card_plan_build(struct card_plan *p)
{
	unsigned int x, y, i, end;
	size_t tiles = 0;

	memset(p, 0, sizeof(*p));
	for (y = 0; y < CARD_ROWS; ++y) {
		for (x = 0; x < CARD_COLS; ++x)
			p->ink[y][x] = card_ink(x, y);
		for (x = 0; x < CARD_COLS; x = end) {
			unsigned int k = p->ink[y][x];
			struct card_rect *r;

			if (k >= sizeof(card_color) / sizeof(card_color[0]))
				return -ERANGE;
			for (end = x + 1; end < CARD_COLS && p->ink[y][end] == k; ++end)
				;
			for (i = 0; i < p->count; ++i) {
				r = &p->rect[i];
				if (r->x == x && r->w == end - x && r->color == card_color[k] &&
				    (unsigned int)r->y + r->h == y)
					break;
			}
			if (i == p->count) {
				if (p->count >= CARD_MAX)
					return -E2BIG;
				r = &p->rect[p->count++];
				*r = (struct card_rect){ x, y, end - x, 1, card_color[k] };
			} else {
				++p->rect[i].h;
			}
		}
	}
	for (i = 0; i < p->count; ++i)
		tiles += p->rect[i].w * p->rect[i].h;
	return tiles == CARD_COLS * CARD_ROWS && p->rect[0].w == CARD_COLS &&
	       p->rect[0].h == 6 ? 0 : -EPROTO;
}

static void card_address(uint32_t *words, uint64_t address)
{
	words[0] = (uint32_t)address;
	words[1] = (uint32_t)(address >> 32);
}

/* Valhall v9. One independent fragment-only clear per rectangle. See
 * Documentation/bl8000/gpu-frame.rst for the OEM and Mesa field evidence.
 * Command and sample addresses stay in the native arena. The render
 * target is either its trailing storage (preview) or a validated UMM
 * mapping (PRIME). No user-selected dimensions or GPU address.
 */
static int card_descriptors(uint8_t *arena, const struct card_plan *p,
			    uint64_t target, size_t bytes)
{
	const uint64_t base = (uintptr_t)arena;
	unsigned int i;
	uint32_t *samples = (uint32_t *)arena;

	if (!arena || !p || base % CARD_PAGE || base > UINT64_MAX - CARD_PIXELS ||
	    bytes != CARD_FRAME || !target || target % CARD_PAGE ||
	    target > UINT64_MAX - bytes ||
	    (target < base + CARD_PIXELS && base < target + bytes) ||
	    !p->count || p->count > CARD_MAX)
		return -EINVAL;
	memset(arena, 0, CARD_BEFORE);
	memset(arena + CARD_BEFORE, CARD_CANARY, CARD_PAGE);
	/* One sample at (128,128), with the same origin. */
	samples[0] = samples[32] = UINT32_C(0x00800080);
	for (i = 0; i < p->count; ++i) {
		const struct card_rect *r = &p->rect[i];
		const size_t offset = CARD_COMMANDS + i * CARD_JOB_BYTES;
		uint32_t *job = (uint32_t *)(arena + offset);
		uint32_t *fb = job + 32, *rt = fb + 32;
		unsigned int w = r->w * CARD_TILE, h = r->h * CARD_TILE;
		size_t start = r->y * CARD_TILE * BL_STRIDE +
			       r->x * CARD_TILE * 4U;

		if (!w || !h || (unsigned int)r->x + r->w > CARD_COLS ||
		    (unsigned int)r->y + r->h > CARD_ROWS ||
		    (start & 63) || start + (h - 1U) * BL_STRIDE + w * 4U > bytes ||
		    (r->color >> 24) != 0xffU)
			return -ERANGE;

		/* index 1, type FRAGMENT, no dependency or next job. */
		job[4] = (1U << 16) | (9U << 1);
		job[9] = (r->w - 1U) | ((r->h - 1U) << 16);
		card_address(job + 10, (base + offset + 128U) | 1U);

		/* One sample, 16x16 tiles, 1 KiB color buffer, no ZS
		 * attachment, geometry, shader, CRC or tiler allocation.
		 */
		card_address(fb + 4, base);
		fb[8] = fb[10] = (w - 1U) | ((h - 1U) << 16);
		fb[11] = (2U << 6) | (8U << 9) | (1U << 15) | (1U << 24);
		fb[12] = 1U << 16;

		/* RGBA8 UNORM, linear, single-sample, store clear tiles,
		 * R/G/B/A lane selectors 0,1,2,3 and replicated clear word.
		 */
		rt[0] = 1U << 26;
		rt[1] = 1U | (19U << 3) | (2U << 8) | (1U << 15) |
			(0x688U << 16) | (1U << 31);
		card_address(rt + 8, target + start);
		rt[10] = BL_STRIDE;
		rt[12] = rt[13] = rt[14] = rt[15] = r->color;
	}
	return 0;
}

static int card_encode(uint8_t *arena, const struct card_plan *p)
{
	int ret;

	if (!arena || (uintptr_t)arena > UINT64_MAX - CARD_BYTES)
		return -EINVAL;
	ret = card_descriptors(arena, p, (uintptr_t)arena + CARD_PIXELS, CARD_FRAME);
	if (ret)
		return ret;
	memset(arena + CARD_PIXELS, CARD_POISON, CARD_FRAME);
	memset(arena + CARD_END, CARD_CANARY, CARD_PAGE);
	return 0;
}

static int card_guards(const uint8_t *arena)
{
	for (size_t i = 0; i < CARD_PAGE; ++i)
		if (arena[CARD_BEFORE + i] != CARD_CANARY || arena[CARD_END + i] != CARD_CANARY)
			return -EIO;
	return 0;
}

static int card_compare(const uint32_t *q, const struct card_plan *p, unsigned int rows)
{
	if (!q || !p || !rows || rows > CARD_HEIGHT)
		return -EINVAL;
	for (unsigned int y = 0; y < rows; ++y)
		for (unsigned int x = 0; x < CARD_WIDTH; ++x)
			if (q[(size_t)y * CARD_WIDTH + x] != card_color[p->ink[y / CARD_TILE][x / CARD_TILE]])
				return -EILSEQ;
	return 0;
}

static int card_pixels(const uint8_t *arena, const struct card_plan *p, unsigned int rows)
{
	return card_compare((const uint32_t *)(arena + CARD_PIXELS), p, rows);
}
#endif
