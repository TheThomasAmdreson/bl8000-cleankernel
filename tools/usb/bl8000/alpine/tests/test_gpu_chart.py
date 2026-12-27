#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline descriptor and reference checks only. Never submit a real job."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

app = Path(__file__).resolve().parents[1]
code = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "gpu-chart.h"

static uint64_t word_pair(const uint32_t *p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 32);
}

int main(void)
{
    struct card_plan plan;
    unsigned char hit[CARD_ROWS][CARD_COLS] = {{0}};
    uint8_t *pool = aligned_alloc(CARD_PAGE, CARD_BYTES);
    unsigned int coverage = 0;
    assert(pool && CARD_WIDTH == 1088 && CARD_HEIGHT == 2464);
    assert(!card_plan_build(&plan) && plan.count > 20 && plan.count <= CARD_MAX);
    assert(card_encode(pool + 1, &plan) == -EINVAL);
    assert(!card_encode(pool, &plan) && !card_guards(pool));
    assert(card_pixels(pool, &plan, CARD_HEIGHT) == -EILSEQ);
    assert(((uint32_t *)pool)[0] == 0x00800080 && ((uint32_t *)pool)[32] == 0x00800080);
    for (unsigned int i = 0; i < plan.count; ++i) {
        const uint32_t *job = (const uint32_t *)(pool + 4096 + i * 512);
        const uint32_t *fb = job + 32, *rt = fb + 32;
        uint64_t dest = word_pair(rt + 8);
        unsigned int w = (fb[8] & 0xffff) + 1, h = (fb[8] >> 16) + 1;
        assert(job[4] == 0x10012 && !job[5] && !word_pair(job + 6));
        assert(!job[8] && (job[9] & 0xffff) + 1 == w / 16);
        assert((job[9] >> 16) + 1 == h / 16 && word_pair(job + 10) == ((uintptr_t)fb | 1));
        assert(!word_pair(job + 12) && !job[14]);
        assert(word_pair(fb + 4) == (uintptr_t)pool && !word_pair(fb + 6));
        assert(!fb[9] && fb[8] == fb[10] && fb[11] == 0x01009080 && fb[12] == 0x10000);
        assert(!word_pair(fb + 14));
        assert(rt[0] == 0x04000000 && rt[1] == 0x86888299 && rt[10] == 4352 && !rt[11]);
        assert(rt[12] == rt[13] && rt[12] == rt[14] && rt[12] == rt[15]);
        assert(w && h && !(w % 16) && !(h % 16) && !(dest % 64));
        assert(dest >= (uintptr_t)(pool + CARD_PIXELS) && dest < (uintptr_t)(pool + CARD_END));
        dest -= (uintptr_t)(pool + CARD_PIXELS);
        unsigned int x = (dest % 4352) / 4, y = dest / 4352;
        assert(!(x % 16) && !(y % 16) && x + w <= CARD_WIDTH && y + h <= CARD_HEIGHT);
        for (unsigned int j = y; j < y + h; j += 16)
            for (unsigned int k = x; k < x + w; k += 16) {
                assert(!hit[j/16][k/16]++);
                ++coverage;
            }
        /* This synthetic RAM belongs to the host fixture only. */
        for (unsigned int j = y; j < y + h; ++j) {
            uint32_t *row = (uint32_t *)(pool + CARD_PIXELS + j * 4352);
            for (unsigned int k = x; k < x + w; ++k)
                row[k] = rt[12];
        }
        if (!i) {
            assert(!card_pixels(pool, &plan, 96));
            assert(card_pixels(pool, &plan, 97) == -EILSEQ);
        }
    }
    assert(coverage == 68U * 154U && !card_pixels(pool, &plan, CARD_HEIGHT));
    assert(!card_guards(pool));
    pool[CARD_END-1] ^= 1;
    assert(card_pixels(pool, &plan, CARD_HEIGHT) == -EILSEQ);
    pool[CARD_END-1] ^= 1;
    pool[CARD_END] ^= 1;
    assert(card_guards(pool) == -EIO);
    pool[CARD_END] ^= 1;
    pool[CARD_PIXELS-1] ^= 1;
    assert(card_guards(pool) == -EIO);
    plan.rect[0].h = CARD_ROWS + 1;
    assert(card_encode(pool, &plan) == -ERANGE);
    assert(!card_plan_build(&plan));
    plan.rect[0].x = CARD_COLS;
    assert(card_encode(pool, &plan) == -ERANGE);
    assert(!card_plan_build(&plan));
    plan.count = CARD_MAX + 1;
    assert(card_encode(pool, &plan) == -EINVAL);
    free(pool);
    puts("Offline Mali chart layout checked. No GPU job submitted.");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "chart"
    subprocess.run(shlex.split(os.environ.get("HOSTCC", "cc")) +
                   ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "-I", str(app), "-x", "c", "-", "-o", str(exe)],
                   input=code, text=True, check=True)
    subprocess.run([exe], timeout=15, check=True)
