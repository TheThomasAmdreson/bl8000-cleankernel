/* SPDX-License-Identifier: GPL-2.0 */
#ifndef BL8000_PIXELS_H
#define BL8000_PIXELS_H

#include <errno.h>
#include <stdint.h>
#include <string.h>

#define BL_W 1080U
#define BL_H 2460U
#define BL_STRIDE 4352U
#define BL_INITIAL_LEVEL 50

/* Reject signs, overflow and driver error strings before touching sysfs. */
static inline int parse_level(const char *s)
{
	unsigned int value = 0, digits = 0;

	while (*s) {
		if (*s < '0' || *s > '9' || ++digits > 3)
			return -EINVAL;
		value = 10 * value + (unsigned int)(*s++ - '0');
	}
	return digits && value <= 255 ? (int)value : -EINVAL;
}

static inline int pattern_row(uint32_t *pixels, unsigned int y, const char *name)
{
	static const uint32_t bars[] = {
		0xffdddddd, 0xffdddd00, 0xff00dddd, 0xff00dd00,
		0xffdd00dd, 0xffdd0000, 0xff0000dd, 0xff000000
	};
	uint32_t color = 0xff000000;
	int test = !strcmp(name, "bars");
	unsigned int x;

	if (y >= BL_H)
		return -EINVAL;
	if (!strcmp(name, "red"))
		color |= 0xff0000;
	else if (!strcmp(name, "green"))
		color |= 0x00ff00;
	else if (!strcmp(name, "blue"))
		color |= 0x0000ff;
	else if (!strcmp(name, "white"))
		color = 0xffffffff;
	else if (!test && strcmp(name, "black"))
		return -EINVAL;

	for (x = 0; x < BL_W; x++) {
		if (test) {
			color = bars[x * 8 / BL_W];
			/* Lower third: black to white ramp. Upper left: locator. */
			if (y >= 2 * BL_H / 3)
				color = 0xff000000 | (x * 255 / (BL_W - 1)) * 0x10101;
			if (x < 6 || y < 6 || x >= BL_W - 6 || y >= BL_H - 6)
				color = 0xffffffff;
			if (x >= 24 && x < 97 && y >= 24 && y < 97)
				color = 0xff000000;
		}
		pixels[x] = color;
	}
	while (x < BL_STRIDE / 4)
		pixels[x++] = 0xff000000;
	return 0;
}
#endif
