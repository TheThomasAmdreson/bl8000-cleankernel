#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only synthetic AP43 reports. Needs no device, kernel build or firmware."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[5]
headers = root / 'drivers/input/touchscreen'
test = r'''
#include <assert.h>
#include <limits.h>
#include <string.h>
#include "bl8000-ili-report.h"

#ifdef NDEBUG
#error Tests require assertions
#endif

/* Independent example. Slots 0 and 9 are active, all others are empty. */
static const unsigned char pair[] = {
	0x5a,
	0x13, 0x24, 0x56, 0xfe,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0x77, 0xff, 0xff, 0x00,
	0x8c, 0x3a
};

static void seal(unsigned char *p)
{
	unsigned int i, check = 0;

	for (i = 0; i < 42; i++)
		check -= p[i];
	p[42] = (unsigned char)check;
}

static void empty(unsigned char *p)
{
	memset(p, 0xff, 43);
	p[0] = 0x5a;
	p[41] = 0;
	p[42] = 0xce;
}

static void point(unsigned char *p, unsigned int id, unsigned int x,
		  unsigned int y)
{
	unsigned char *s = p + 1 + 4 * id;

	s[0] = (unsigned char)((x / 256U) * 16U + y / 256U);
	s[1] = (unsigned char)x;
	s[2] = (unsigned char)y;
	s[3] = 0;
}

static void reject(const unsigned char *p, size_t len, unsigned int prev, int err)
{
	struct bl8000_ili_frame f;
	unsigned char before[sizeof(f)];

	memset(&f, 0xa5, sizeof(f));
	memcpy(before, &f, sizeof(f));
	assert(bl8000_ili_decode_ap43(p, len, prev, &f) == err);
	assert(!memcmp(before, &f, sizeof(f)));
}

static void transitions(void)
{
	struct bl8000_ili_frame f;
	unsigned char p[43];

	assert(sizeof(pair) == 43 && BL8000_ILI_SLOTS == 10);
	assert(!bl8000_ili_decode_ap43(pair, sizeof(pair), 0, &f));
	assert(f.active == 0x201 && f.started == 0x201 && !f.released);
	assert(f.slot[0].x == 153 && f.slot[0].y == 1025);
	assert(f.slot[9].x == 1079 && f.slot[9].y == 2458);

	/* Drop a damaged report without losing the previous state. */
	memcpy(p, pair, sizeof(p));
	p[42] ^= 1;
	assert(bl8000_ili_decode_ap43(p, sizeof(p), f.active, &f) == -EBADMSG);
	assert(f.active == 0x201 && f.slot[9].x == 1079);
	empty(p);
	point(p, 9, 0, 0);
	point(p, 5, 1024, 1024);
	seal(p);
	assert(!bl8000_ili_decode_ap43(p, sizeof(p), f.active, &f));
	assert(f.active == 0x220 && f.started == 0x20 && f.released == 1);
	assert(!f.slot[0].x && !f.slot[0].y);
	assert(f.slot[5].x == 540 && f.slot[5].y == 1230);
	assert(!f.slot[9].x && !f.slot[9].y);

	empty(p);
	assert(!bl8000_ili_decode_ap43(p, sizeof(p), f.active, &f));
	assert(!f.active && !f.started && f.released == 0x220);
	assert(!bl8000_ili_decode_ap43(p, sizeof(p), f.active, &f));
	assert(!f.active && !f.started && !f.released);
}

static void masks(void)
{
	unsigned int mask, prev, i;
	struct bl8000_ili_frame f;
	unsigned char p[43];

	for (mask = 0; mask < 1024; mask++) {
		empty(p);
		for (i = 0; i < 10; i++) {
			if (mask & (1U << i))
				point(p, i, 256 + i, 768 - i);
			/* The presence test ignores byte 3 on every slot. */
			p[4 + 4 * i] = (unsigned char)(mask + i);
		}
		p[41] = (unsigned char)(mask / 4U);
		seal(p);
		for (prev = 0; prev < 1024; prev++) {
			assert(!bl8000_ili_decode_ap43(p, sizeof(p), prev, &f));
			assert(f.active == mask);
			assert(!(f.started & f.released));
			assert((f.started | f.released) == (prev ^ mask));
			assert(!(f.started & prev) && !(f.released & mask));
		}
		for (i = 0; i < 10; i++) {
			if (mask & (1U << i)) {
				assert(f.slot[i].x == (256 + i) * 1080U / 2048U);
				assert(f.slot[i].y == (768 - i) * 2460U / 2048U);
			} else {
				assert(!f.slot[i].x && !f.slot[i].y);
			}
		}
	}
}

static void bounds(void)
{
	struct bl8000_ili_frame f;
	unsigned char p[43];
	unsigned int i;

	empty(p);
	point(p, 0, 1, 2);
	for (i = 0; i < 2048; i++) {
		point(p, 9, i, 2047 - i);
		seal(p);
		assert(!bl8000_ili_decode_ap43(p, sizeof(p), 0x201, &f));
		assert(f.active == 0x201 && !f.started && !f.released);
		assert(f.slot[9].x == i * 1080U / 2048U);
		assert(f.slot[9].y == (2047 - i) * 2460U / 2048U);
	}
	/* A bad last slot must not partially commit the first one. */
	for (i = 2048; i < 4096; i++) {
		point(p, 9, i, 0);
		seal(p);
		reject(p, sizeof(p), 1, -ERANGE);
		point(p, 9, 0, i);
		seal(p);
		reject(p, sizeof(p), 1, -ERANGE);
	}
	point(p, 9, 4095, 4094); /* ff ff fe is not an empty slot */
	seal(p);
	reject(p, sizeof(p), 1, -ERANGE);
}

static void malformed(void)
{
	unsigned char byte = 0, p[43];
	unsigned int i, bit;

	reject(NULL, sizeof(pair), 0, -EINVAL);
	assert(bl8000_ili_decode_ap43(pair, sizeof(pair), 0, NULL) == -EINVAL);
	reject(pair, sizeof(pair), 1024, -EINVAL);
	reject(pair, sizeof(pair), UINT_MAX, -EINVAL);
	for (i = 0; i < 128; i++)
		if (i != 43)
			reject(&byte, i, 1, -EMSGSIZE);
	reject(&byte, (size_t)-1, 1, -EMSGSIZE);
	memcpy(p, pair, sizeof(p));
	for (i = 0; i <= 255; i++) {
		if (i == 0x5a)
			continue;
		p[0] = (unsigned char)i;
		seal(p);
		reject(p, sizeof(p), 1, -EOPNOTSUPP);
	}
	for (i = 1; i < 43; i++) {
		for (bit = 0; bit < 8; bit++) {
			memcpy(p, pair, sizeof(p));
			p[i] ^= (unsigned char)(1U << bit);
			reject(p, sizeof(p), 1, -EBADMSG);
		}
	}
}

int main(void)
{
	transitions();
	masks();
	bounds();
	malformed();
	return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='bl8000-ili-') as tmp:
    source = Path(tmp) / 'touch.c'
    exe = Path(tmp) / 'touch'
    source.write_text(test)
    cmd = shlex.split(os.environ.get('HOSTCC', 'cc'))
    subprocess.run(cmd + ['-std=gnu89', '-O2', '-Wall', '-Wextra', '-Werror',
                          '-Wconversion', '-Wdeclaration-after-statement',
                          '-I', str(headers), str(source), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('BL8000 Ilitek AP43 synthetic reports, slot transitions and bounds passed')
