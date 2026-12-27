#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the SPI1 transport against a host-only IRQ and register model."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[5]
source = (root / "drivers/input/touchscreen/bl8000-spi1.c").read_text()
header = (root / "include/linux/bl8000-spi1.h").read_text()
assert not re.search(r"\b(?:clk_set_\w+|dma_\w+|gpio_\w+|gpiod_\w+|"
                     r"regmap_write|regmap_update_bits|pinctrl_select_state|"
                     r"spi_register_\w+|EXPORT_SYMBOL\w*)\s*\(", source)
impl = re.sub(r"^#include .*?$", "", header + source, flags=re.MULTILINE)

before = r'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef NDEBUG
#error Tests require assertions
#endif
#ifndef ENOLINK
#define ENOLINK 67
#endif
typedef uint8_t u8;
typedef uint32_t u32;
typedef int irqreturn_t;
#define __iomem
#define BIT(n) (1U << (n))
#define GENMASK(h,l) ((UINT32_MAX >> (31 - (h))) & (UINT32_MAX << (l)))
#define DIV_ROUND_UP(n,d) (((n) + (d) - 1) / (d))
#define min(a,b) ((a) < (b) ? (a) : (b))
#define ERR_PTR(n) ((void *)(intptr_t)(n))
#define PTR_ERR(p) ((int)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define PTR_ERR_OR_ZERO(p) (IS_ERR(p) ? PTR_ERR(p) : 0)
#define kfree free
#define kzalloc(n,gfp) calloc(1, n)
#define memzero_explicit(p,n) memset(p, 0, n)
#define resource_size(r) ((r)->size)
#define CLK_IFRAO_SPI1 40
#define IRQ_TYPE_LEVEL_HIGH 4
#define IRQF_NO_THREAD 65536
#define IRQ_HANDLED 1
#define IRQ_NONE 0
#define PM_QOS_DEFAULT_VALUE (-1)
#define PM_QOS_CPU_DMA_LATENCY 1
#define msecs_to_jiffies(ms) (ms)

enum fault {
	GOOD, BOARD, GPIO_OWNER, MUX_A, MUX_B, GPIO_READ, OTHER_CS, DT_BASE,
	DT_IRQ, DT_GATE, DT_MODE, DRIVER, IRQ_ID, RESERVATION, CLK_LOOKUP,
	CLK_FAIL, CLK_OFF, CLK_RATE, ACTIVE, DMA, INVERTED_CS, PAD, IRQ_BUSY, RATE_LOCK,
	EMPTY_IRQ, NO_IRQ, NO_RESUME_IRQ, FINISH_EARLY, LATE_IRQ, BAD_RESET,
	FINISH_LAST, SPURIOUS, BOTH_AT, FINISH_AT, DROP_AT, DEADLINE_AT, FAULT_COUNT
};
static enum fault fault;
static struct device_node { struct device_node *parent; } spi, tp, pio, gic, infra;
struct of_phandle_args { struct device_node *np; unsigned int args_count, args[3]; };
struct resource { unsigned start, size; };
static struct regmap { int dummy; } map;
static struct gpio_chip { struct device_node *of_node; int ngpio; } chip;
struct device { int driver; };
static struct platform_device { struct device dev; } platform;
static struct irq_data { int dummy; } irqdata;
static struct clk { int dummy; } gate;
struct completion { int done; };
struct pm_qos_request { int active; };
static unsigned long rate;
static int refs, mapped, clkref, powered, exclusive, requested, unmasked;
static int vote, added, locked, pdevref;
static u32 regs[64], saved[64];
static u8 expected[81925], sent[32], received[32];
static unsigned int len, submitted, chunk, read_bytes, written, pulses, commands;
static unsigned int mux_reads, rx_words, tx_words, votes;
static unsigned int fault_at, budget_ms = 20;
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
static unsigned long jiffies;
#define time_after_eq(a,b) ((long)((a) - (b)) >= 0)
#endif
static int irq_status, paused, irq_callback;
static irqreturn_t (*handler)(int, void *);
static void *cookie;

static struct regmap *bl_map(void) { return fault == BOARD ? NULL : &map; }
struct regmap *bl8000_touch_gpio_map(void) { return bl_map(); }

static struct device_node *of_find_node_by_path(const char *s)
{
	refs++;
	if (!strcmp(s, "/pinctrl")) return &pio;
	if (!strcmp(s, "/spi1@11010000")) return &spi;
	assert(!strcmp(s, "/spi1@11010000/ilitek@0"));
	tp.parent = &spi;
	return &tp;
}
static void of_node_put(struct device_node *np) { assert(np && refs > 0); refs--; }
static int of_get_available_child_count(struct device_node *np)
{
	assert(np == &spi);
	return 1 + (fault == OTHER_CS);
}
static int of_property_count_u32_elems(struct device_node *np, const char *s)
{
	assert(np == &spi);
	if (!strcmp(s, "reg")) return 4;
	if (!strcmp(s, "interrupts")) return 3;
	assert(!strcmp(s, "clocks"));
	return 6;
}
static int of_address_to_resource(struct device_node *np, int n, struct resource *r)
{
	assert(!n && (np == &spi || np == &infra));
	r->start = np == &spi ? 0x11010000 + (fault == DT_BASE) : 0x10001000;
	r->size = np == &spi ? 0x100 : 0x1000;
	return 0;
}
static int of_find_property(struct device_node *np, const char *s, void *p) { return 0; }
static int of_irq_parse_one(struct device_node *np, int n, struct of_phandle_args *a)
{
	assert(np == &spi && !n);
	refs++;
	a->np = &gic; a->args_count = 3; a->args[0] = 0;
	a->args[1] = fault == DT_IRQ ? 203 : 204; a->args[2] = 4;
	return 0;
}
static bool of_device_is_compatible(struct device_node *np, const char *s)
{
	return (np == &gic && !strcmp(s, "arm,gic-v3")) ||
	       (np == &infra && !strcmp(s, "mediatek,mt6877-infracfg_ao"));
}
static int of_property_match_string(struct device_node *n, const char *key, const char *s)
{
	assert(n == &spi && !strcmp(key, "clock-names") && !strcmp(s, "spi-clk"));
	return 2;
}
static int of_parse_phandle_with_args(struct device_node *n, const char *key,
		const char *cells, int i, struct of_phandle_args *a)
{
	assert(n == &spi && !strcmp(key, "clocks") && !strcmp(cells, "#clock-cells") && i == 2);
	refs++;
	a->np = &infra; a->args_count = 1; a->args[0] = fault == DT_GATE ? 41 : 40;
	return 0;
}
static bool of_device_is_available(struct device_node *n) { return n == &tp; }
static bool of_property_read_bool(struct device_node *n, const char *s)
{
	assert(n == &tp);
	return fault == DT_MODE && !strcmp(s, "spi-cpol");
}
static struct gpio_chip *gpiochip_find(void *p, int (*match)(struct gpio_chip *, void *))
{
	chip.of_node = &pio; chip.ngpio = 209;
	assert(match(&chip, p));
	return &chip;
}
static const char *gpiochip_is_requested(struct gpio_chip *gc, unsigned int i)
{
	assert(gc == &chip && i >= 182 && i <= 185);
	return fault == GPIO_OWNER && i == 185 ? "other" : NULL;
}
static int regmap_read(struct regmap *m, u32 addr, unsigned int *v)
{
	mux_reads++;
	assert(m == &map && (addr == 0x460 || addr == 0x470));
	*v = addr == 0x460 ? 0x110abc12 : 0xabcc0111;
	if (fault == MUX_A && addr == 0x460) *v ^= 1U << 28;
	if (fault == MUX_B && addr == 0x470) *v ^= 1U;
	return fault == GPIO_READ ? -EIO : 0;
}
static struct platform_device *of_find_device_by_node(struct device_node *n)
{
	assert(n == &spi && !pdevref);
	pdevref = 1;
	platform.dev.driver = fault == DRIVER;
	return &platform;
}
static void device_lock(struct device *d) { assert(!locked && pdevref); locked = 1; }
static void device_unlock(struct device *d) { assert(locked); locked = 0; }
static void put_device(struct device *d) { assert(!locked && pdevref); pdevref = 0; }
static int platform_get_irq(struct platform_device *p, int index)
{
	assert(p == &platform && !index && locked);
	return 77;
}
static struct irq_data *irq_get_irq_data(int irq) { assert(irq == 77); return &irqdata; }
static int irqd_to_hwirq(struct irq_data *d) { return fault == IRQ_ID ? 237 : 236; }
static int irqd_get_trigger_type(struct irq_data *d) { return 4; }
static void *of_io_request_and_map(struct device_node *n, int idx, const char *tag)
{
	assert(n == &spi && !idx && locked);
	if (fault == RESERVATION || mapped) return ERR_PTR(-EBUSY);
	mapped = 1;
	return regs;
}
static void iounmap(void *p) { assert(mapped && !powered && !requested && p == regs); }
static void release_mem_region(u32 base, u32 size)
{
	assert(mapped && base == 0x11010000 && size == 256);
	mapped = 0;
}
static struct clk *of_clk_get(struct device_node *n, int idx)
{
	assert(n == &spi && idx == 2 && mapped && !clkref);
	if (fault == CLK_LOOKUP) return ERR_PTR(-ENOENT);
	clkref = 1;
	return &gate;
}
static void clk_put(struct clk *c) { assert(c == &gate && clkref && !powered); clkref = 0; }
static int clk_prepare_enable(struct clk *c)
{
	assert(c == &gate && clkref && !powered);
	if (fault == CLK_FAIL) return -EIO;
	powered = 1;
	return 0;
}
static void clk_disable_unprepare(struct clk *c)
{
	assert(c == &gate && powered && !unmasked && !vote);
	powered = 0;
}
static int __clk_is_enabled(struct clk *c) { return powered && fault != CLK_OFF; }
static unsigned long clk_get_rate(struct clk *c) { return fault == CLK_RATE ? 0 : rate; }
static int clk_rate_exclusive_get(struct clk *c)
{
	assert(!exclusive && clkref);
	if (fault == RATE_LOCK) return -EBUSY;
	exclusive = 1;
	return 0;
}
static void clk_rate_exclusive_put(struct clk *c) { assert(exclusive); exclusive = 0; }
static void pm_qos_add_request(struct pm_qos_request *q, int cls, int val)
{
	assert(!added && !q->active && cls == 1 && val == -1);
	q->active = added = 1;
}
static void pm_qos_update_request_timeout(struct pm_qos_request *q, int val, unsigned long us)
{
	assert(added && q->active && !vote && val == 500);
	assert(us == (len <= 64 ? 20000 + len * 8 / 10 : budget_ms * 1000UL));
	votes++;
	vote = 1;
}
static void pm_qos_update_request(struct pm_qos_request *q, int val)
{
	assert(added && q->active && vote && val == -1);
	vote = 0;
}
static void pm_qos_remove_request(struct pm_qos_request *q)
{
	assert(q->active && added && !vote);
	q->active = added = 0;
}

static void init_completion(struct completion *c) { c->done = 0; }
static void reinit_completion(struct completion *c) { c->done = 0; }
static void complete(struct completion *c) { assert(irq_callback && !c->done); c->done = 1; }
static int request_irq(int id, irqreturn_t (*fn)(int, void *), int flags,
		       const char *name, void *data)
{
	assert(id == 77 && powered && !requested && flags == IRQF_NO_THREAD);
	if (fault == IRQ_BUSY) return -EBUSY;
	requested = unmasked = 1;
	handler = fn; cookie = data;
	return 0;
}
static void free_irq(int id, void *data)
{
	assert(id == 77 && data == cookie && requested && !unmasked);
	requested = 0;
}
static void enable_irq(int id)
{
	assert(id == 77 && powered && requested && !unmasked);
	unmasked = 1;
}
static void disable_irq(int id)
{
	assert(id == 77 && powered && requested && unmasked);
	if (fault == LATE_IRQ && irq_status) {
		irq_callback = 1;
		assert(handler(77, cookie) == IRQ_HANDLED);
		irq_callback = 0;
	}
	unmasked = 0;
}
static unsigned long wait_for_completion_timeout(struct completion *c, unsigned long ms)
{
	unsigned int i, limit = (len + 31) / 32;
	int temp;
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	unsigned long start = jiffies;
#endif

	assert(ms == budget_ms && powered && unmasked && exclusive && vote);
	if (fault == NO_IRQ || (len <= 64 && fault == LATE_IRQ)) return 0;
	if (fault == SPURIOUS || fault == EMPTY_IRQ) {
		temp = irq_status; irq_status = 0;
		assert(handler(77, cookie) == IRQ_NONE);
		if (fault == EMPTY_IRQ) return 0;
		irq_status = temp;
	}
	for (i = 0; i < limit && !c->done; i++) {
		if (i && fault == NO_RESUME_IRQ) return 0;
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
		if (len > 64) {
			/* Exercise deadline and wraparound without sleeping. */
			jiffies = start + (ms - 1) * (i + 1) / limit;
			if (commands == fault_at) {
				if (fault == DROP_AT || fault == LATE_IRQ) {
					jiffies = start + ms;
					return 0;
				}
				if (fault == DEADLINE_AT) jiffies = start + ms;
				if (fault == FINISH_AT) irq_status = 1;
				if (fault == BOTH_AT) irq_status = 3;
			}
		}
#endif
		irq_callback = 1;
		assert(handler(77, cookie) == IRQ_HANDLED);
		irq_callback = 0;
	}
	assert(c->done);
	return 1;
}

/* Model a 32-byte FIFO and a clear-on-read interrupt latch. The hardware
 * clocks exactly the programmed byte count. Upper bits of the final word
 * must be zero on TX and discarded on RX.
 */
static unsigned offset(void *address)
{
	unsigned char *p = address;

	assert(powered && fault != CLK_OFF && mapped);
	assert(p >= (u8 *)regs && p <= (u8 *)regs + 0x28);
	return p - (u8 *)regs;
}
static u32 readl(void *address)
{
	unsigned off = offset(address);
	u32 v;

	if (off == 0x1c) {
		v = irq_status; irq_status = 0;
		return v;
	}
	if (off == 0x14) {
		assert(irq_callback && read_bytes < chunk && read_bytes <= 28);
		rx_words++;
		memcpy(&v, received + read_bytes, 4);
		read_bytes += 4;
		return v;
	}
	assert(off == 0 || off == 4 || off == 0x18 || off == 0x24 || off == 0x28);
	if (fault == BAD_RESET && pulses == 2 && off == 0x18) return UINT32_MAX;
	return regs[off / 4];
}
static void writel(u32 value, void *address)
{
	unsigned off = offset(address), i, div, t;
	u32 cfg1 = regs[1];

	assert(vote && exclusive);
	if (off == 0x10) {
		assert(written <= 28);
		tx_words++;
		memcpy(sent + written, &value, 4);
		written += 4;
		return;
	}
	assert(off == 0 || off == 4 || off == 0x18 || off == 0x28);
	regs[off / 4] = value;
	if (off != 0x18) return;
	assert(!(value & 0x0c00)); /* TX/RX DMA */
	if (value & 4) {
		assert(value == 0x3004 && !unmasked);
		pulses++; written = irq_status = paused = 0;
		return;
	}
	if (!(value & 3)) {
		assert(!unmasked);
		assert(value == 0x3000 || value == 0x33010 || value == saved[6]);
		return;
	}
	assert((value & ~3U) == 0x33010);
	assert((value & 3) == (commands ? 2 : 1));
	assert(pulses == 1 && commands < (len + 31) / 32);
	assert((commands != 0) == (irq_callback != 0));
	assert(!commands || (paused && read_bytes == ((chunk + 3) & ~3U)));
	commands++;
	div = rate / 2 <= 10000000 ? 1 : (rate + 9999999) / 10000000;
	t = (div + 1) / 2;
	assert(regs[0] == (2*t - 1) * 0x10001U && regs[10] == (t - 1) * 0x10001U);
	assert((cfg1 & 0xfc00ff00U) == (saved[1] & 0x1c000000U));
	assert((cfg1 & 0xff) == 2*t - 1);
	chunk = ((cfg1 >> 16) & 1023) + 1;
	assert(chunk == min(len - submitted, 32U) && written == ((chunk + 3) & ~3U));
	assert(!memcmp(sent, expected + submitted, chunk));
	for (i = chunk; i < written; i++) assert(!sent[i]);
	memset(received, 0xa5, sizeof(received));
	for (i = 0; i < chunk; i++) received[i] = sent[i] ^ 0x7d;
	submitted += chunk;
	written = read_bytes = 0;
	paused = !(fault == FINISH_EARLY || (fault == FINISH_LAST && submitted == len));
	irq_status = paused ? 2 : 1;
}
'''

after = r'''
static void fixture(enum fault f)
{
	fault = f;
	mux_reads = rx_words = tx_words = votes = fault_at = 0;
	budget_ms = 20;
	submitted = written = read_bytes = commands = pulses = irq_status = paused = 0;
	memset(regs, 0, sizeof(regs));
	regs[0] = 0xa0123456; regs[1] = 0xda123fff; regs[6] = 0x2000;
	regs[10] = 0x00050007;
	if (f == ACTIVE) regs[6] |= 1;
	if (f == DMA) regs[6] |= 0x800;
	if (f == INVERTED_CS) regs[6] |= 0x80;
	if (f == PAD) regs[9] = 1;
	memcpy(saved, regs, sizeof(saved));
}

static void clean(bool open)
{
	assert(!refs && !pdevref && !locked && !powered && !unmasked && !vote && !exclusive);
	assert(added == open && mapped == open && requested == open && clkref == open);
}

static void one(struct bl8000_spi1 *bus, enum fault f, unsigned n, bool shared, int err)
{
	u8 tx[66], rx[66], keep[66];
	unsigned i;
	int ret;

	fixture(f);
	len = n;
	memset(tx, 0x34, sizeof(tx)); memset(rx, 0x56, sizeof(rx));
	for (i = 0; i < n; i++) expected[i] = tx[1+i] = (u8)(i * 17 + 3);
	memcpy(keep, tx, sizeof(tx));
	ret = bl8000_spi1_xfer(bus, tx + 1, shared ? tx + 1 : rx + 1, n);
	assert(ret == err);
	clean(true);
	assert(!bus->packet.len && !bus->packet.pos && !bus->packet.count);
	for (i = 0; i < 66; i++) {
		u8 out = (i && i <= n && !err) ? keep[i] ^ 0x7d : keep[i];

		assert(tx[i] == (shared ? out : keep[i]));
		assert(rx[i] == (!shared && i && i <= n && !err ? out : 0x56));
	}
	if (f != BAD_RESET) assert(!memcmp(saved, regs, sizeof(saved)));
	if (!err) assert(pulses == 2 && submitted == n && commands == (n > 32 ? 2U : 1U));
	if (f == FINISH_EARLY) assert(commands == 1 && submitted == 32);
	if (f == NO_RESUME_IRQ) assert(commands == 2 && pulses == 2);
	if (f <= RATE_LOCK && err) assert(!pulses && !commands);
}

#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
struct iram_case {
	unsigned int bytes, chunks, timeout_ms;
	u8 prefix[5];
};
static const struct iram_case blocks[] = {
	{ 81925, 2561, 408, { 0x82, 0x25, 0x00, 0x00, 0x00 } },
	{  8197,  257,  59, { 0x82, 0x25, 0x00, 0x02, 0x02 } },
	{   517,   17,  23, { 0x82, 0x25, 0x00, 0x00, 0x02 } },
};

static void invalid_iram(struct bl8000_spi1 *bus)
{
	unsigned i, j, k;
	u8 buf[5] = { 0 };

	fixture(GOOD);
	assert(bl8000_spi1_iram_tx(NULL, buf, 517) == -EINVAL);
	assert(bl8000_spi1_iram_tx(bus, NULL, 517) == -EINVAL);
	assert(bl8000_spi1_iram_tx(bus, buf, SIZE_MAX) == -EMSGSIZE);
	for (i = 0; i <= 81927; i++) {
		if (i != 81925 && i != 8197 && i != 517)
			assert(bl8000_spi1_iram_tx(bus, buf, i) == -EMSGSIZE);
	}
	for (i = 0; i < 3; i++) {
		const struct iram_case *b = &blocks[i];

		memcpy(buf, b->prefix, 5);
		assert(bl8000_spi1_xfer(bus, buf, buf, b->bytes) == -EMSGSIZE);
		for (j = 0; j < 5; j++) {
			for (k = 1; k < 256; k++) {
				buf[j] = b->prefix[j] ^ k;
				assert(bl8000_spi1_iram_tx(bus, buf, b->bytes) == -EPROTO);
			}
			buf[j] = b->prefix[j];
		}
	}
	clean(true);
	assert(!mux_reads && !commands && !pulses && !votes && !rx_words && !tx_words);
}

static void stream(struct bl8000_spi1 *bus, const struct iram_case *b,
		   enum fault f, unsigned at, int err)
{
	unsigned i;
	u8 *p = malloc(b->bytes + 1);
	int ret;

	assert(p);
	fixture(f);
	len = b->bytes;
	fault_at = at;
	budget_ms = b->timeout_ms;
	jiffies = ULONG_MAX - budget_ms / 2;
	memcpy(expected, b->prefix, 5);
	for (i = 5; i < len; i++) expected[i] = (u8)(i * 13 + (i >> 7) + (i >> 12));
	p[0] = 0x72;
	memcpy(p + 1, expected, len); /* A deliberately unaligned kernel-buffer model. */
	ret = bl8000_spi1_iram_tx(bus, p + 1, len);
	assert(ret == err);
	assert(p[0] == 0x72 && !memcmp(p + 1, expected, len));
	free(p);
	clean(true);
	assert(!bus->packet.iram_tx && !bus->packet.expires && !bus->packet.len);
	if (f != BAD_RESET) assert(!memcmp(saved, regs, sizeof(saved)));
	if (f <= RATE_LOCK && err) {
		assert(!commands && !pulses && !rx_words && !tx_words);
		return;
	}
	assert(votes == 1 && pulses == 2);
	assert(commands == (at ? at : b->chunks));
	assert(submitted == min(commands * 32, len));
	assert(tx_words == (submitted + 3) / 4);
	if (!err || f == BAD_RESET || f == DEADLINE_AT || f == LATE_IRQ)
		assert(rx_words == tx_words);
	if (!err) assert(submitted == len && chunk == 5 && read_bytes == 8);
}

static void long_commands(struct bl8000_spi1 *bus)
{
	unsigned int i, j;

	invalid_iram(bus);
	for (i = 0; i < 3; i++) {
		const struct iram_case *b = &blocks[i];
		unsigned at[] = { 1, 2, b->chunks / 2, b->chunks - 1, b->chunks };

		rate = 10000000;
		stream(bus, b, GOOD, 0, 0);
		rate = 26000000;
		stream(bus, b, FINISH_LAST, 0, 0);
		rate = 109200000;
		stream(bus, b, SPURIOUS, 0, 0);
		stream(bus, b, MUX_B, 0, -ENOLINK);
		stream(bus, b, DMA, 0, -EBUSY);
		stream(bus, b, ACTIVE, 0, -EBUSY);
		stream(bus, b, CLK_OFF, 0, -EIO);
		stream(bus, b, RATE_LOCK, 0, -EBUSY);
		stream(bus, b, BAD_RESET, 0, -EIO);
		for (j = 0; j < sizeof(at) / sizeof(at[0]); j++) {
			int protocol = at[j] == b->chunks ? 0 : -EPROTO;

			stream(bus, b, DROP_AT, at[j], -ETIMEDOUT);
			stream(bus, b, DEADLINE_AT, at[j], -ETIMEDOUT);
			stream(bus, b, LATE_IRQ, at[j], -ETIMEDOUT);
			stream(bus, b, FINISH_AT, at[j], protocol);
			stream(bus, b, BOTH_AT, at[j], protocol);
		}
		one(bus, GOOD, 46, false, 0);
	}
}
#endif

int main(void)
{
	struct bl8000_spi1 *bus;
	unsigned int f, n, k;
	u32 half;
	u8 scratch[66] = { 0 };

	rate = 26000000;
	assert(BL8000_SPI1_MAX_LEN == 64);
	assert(spi1_timing(0, &half) == -ERANGE && spi1_timing(ULONG_MAX, &half) == -ERANGE);
	assert(spi1_timing(2560000001UL, &half) == -ERANGE);
	for (k = 1; k <= 128; k++) {
		assert(!spi1_timing(k * 20000000UL, &half) && half == k);
		assert(!spi1_timing(k * 20000000UL - 1, &half) && half == k);
		if (k < 128) assert(!spi1_timing(k * 20000000UL + 1, &half) && half == k + 1);
	}
	for (f = BOARD; f <= IRQ_BUSY; f++) {
		fixture((enum fault)f);
		assert(IS_ERR(bl8000_spi1_open()));
		clean(false);
		assert(!commands && !pulses && !memcmp(saved, regs, sizeof(saved)));
	}
	fixture(GOOD);
	bus = bl8000_spi1_open(); assert(!IS_ERR(bus)); clean(true);
	assert(PTR_ERR(bl8000_spi1_open()) == -EBUSY); clean(true);
	assert(bl8000_spi1_xfer(NULL, scratch, scratch, 1) == -EINVAL);
	assert(bl8000_spi1_xfer(bus, NULL, scratch, 1) == -EINVAL);
	assert(bl8000_spi1_xfer(bus, scratch, NULL, 1) == -EINVAL);
	assert(bl8000_spi1_xfer(bus, scratch, scratch, 0) == -EINVAL);
	assert(bl8000_spi1_xfer(bus, scratch, scratch, 65) == -EMSGSIZE);
	assert(bl8000_spi1_xfer(bus, scratch, scratch, SIZE_MAX) == -EMSGSIZE);
	for (n = 1; n <= 64; n++) {
		rate = 26000000; one(bus, GOOD, n, false, 0);
		rate = 109200000; one(bus, SPURIOUS, n, false, 0);
		rate = 124800000; one(bus, FINISH_LAST, n, true, 0);
		rate = 192000000; one(bus, NO_IRQ, n, false, -ETIMEDOUT);
		one(bus, LATE_IRQ, n, false, -ETIMEDOUT);
		one(bus, EMPTY_IRQ, n, false, -ETIMEDOUT);
		if (n > 32) {
			one(bus, FINISH_EARLY, n, false, -EPROTO);
			one(bus, NO_RESUME_IRQ, n, true, -ETIMEDOUT);
		}
	}
	one(bus, MUX_A, 46, false, -ENOLINK);
	one(bus, MUX_B, 46, false, -ENOLINK);
	one(bus, GPIO_READ, 46, false, -EIO);
	one(bus, CLK_FAIL, 46, false, -EIO);
	one(bus, CLK_OFF, 46, false, -EIO);
	one(bus, CLK_RATE, 46, false, -ERANGE);
	one(bus, ACTIVE, 46, false, -EBUSY);
	one(bus, DMA, 46, false, -EBUSY);
	one(bus, INVERTED_CS, 46, false, -EBUSY);
	one(bus, PAD, 46, false, -ENODEV);
	one(bus, RATE_LOCK, 46, false, -EBUSY);
	one(bus, BAD_RESET, 46, false, -EIO);
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	long_commands(bus);
#else
	assert(sizeof(bus->packet) == 128 + 3*sizeof(unsigned int) + sizeof(u32) + sizeof(int));
#endif
	bl8000_spi1_close(bus);
	bl8000_spi1_close(NULL);
	clean(false);
	return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="bl8000-spi1-") as tmp:
    path = Path(tmp) / "spi1.c"
    exe = Path(tmp) / "spi1"
    path.write_text(before + impl + after)
    cc = shlex.split(os.environ.get("HOSTCC", "cc"))
    for mode in ["-UCONFIG_TOUCHSCREEN_BL8000_ILI_IRAM",
                 "-DCONFIG_TOUCHSCREEN_BL8000_ILI_IRAM=1"]:
        subprocess.run(cc + ["-std=gnu89", "-O2", "-Wall", "-Wextra", "-Werror",
                             "-Wno-unused-parameter", "-Wdeclaration-after-statement",
                             mode, str(path), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
print("BL8000 SPI1 host model passed (FIFO 1..64, IRAM off/on, CS, RX, IRQ timeout and unwind)")
