// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 handoff of the LK video composition. Offsets in lk-a-core.bin:
 * +1bde..+1c7c buffers, +94a4..+95c8 route, +9a32..+9af0 layers,
 * +b282..+b294 source mask, +17c06..+17c24 frame boundary.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/iopoll.h>
#include <linux/ioport.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/kobject.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/soc/mediatek/mt6877-dcm.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <dt-bindings/clock/mt6877-clk.h>

#include "bl8000-layout.h"
#include "bl8000-scanout.h"

#define MMSYS_BASE	0x14000000
#define OVL0_BASE	0x14005000
#define OVL0_2L_BASE	0x14006000
#define MMSYS_OVL	0xf04
#define OVL_IRQ		0x008
#define OVL_EN		0x00c
#define OVL_ROI		0x020
#define OVL_PATH	0x024
#define OVL_SRC		0x02c
#define OVL_CONFIG	0x030
#define OVL_SIZE	0x038
#define OVL_OFFSET	0x03c
#define OVL_PITCH_MSB	0x040
#define OVL_PITCH	0x044
#define OVL_CLIP	0x04c
#define OVL_DMA		0x0c0
#define OVL_WCG0	0x2d8
#define OVL_WCG1	0x2dc
#define OVL_EXT		0x324
#define OVL_ADDR	0xf40
#define OVL_FRAME_ERRORS	(BIT(2) | GENMASK(8, 5))
#define RDMA_IEN	0x000
#define RDMA_IRQ	0x004
#define RDMA_CTRL	0x010
#define RDMA_W		0x014
#define RDMA_H		0x018
#define RDMA_OUT_Y	0x12c
#define FRAME_START	BIT(1)
#define FRAME_DONE	BIT(2)
#define FRAME_MASK	(FRAME_START | FRAME_DONE)
#define LK_BGRA		0x21ff
#define LK_SIZE		((BL_HEIGHT << 16) | BL_WIDTH)
#define BOTH_SLOTS	(BIT(0) | BIT(2))

struct bl8000_plane {
	u32 en, roi, path, src, ext;
	u32 cfg, size, offset, pitch_hi, pitch, clip, dma, addr;
};

struct bl8000_route {
	struct bl8000_plane main, aux;
	u32 route, rdma, width, height, ien, wcg0, wcg1;
};

struct bl8000_compositor {
	struct clk **gates;
	struct regmap *mmsys;
	void __iomem *infra;
	int infra_error;
	bool idle_120;
	unsigned int active_hz;
	bool first_frame;
	void __iomem *main;
	void __iomem *aux;
	void __iomem *rdma;
	u32 base;
	struct bl8000_route boot;
	u32 main_irq, aux_irq;
	unsigned int layers;
	unsigned int slots;
	unsigned int paced;
	unsigned int missed;
	unsigned int verify_retries;
	const char *step;
	int error;
	bool sampled;
	bool pending;
	bool written;
	bool retired;
	bool moving;
};

static DEFINE_MUTEX(plane_lock);
static struct bl8000_compositor comp = {
	.slots = BOTH_SLOTS,
	.step = "pending",
	.error = -ENODEV,
};

/* Diagnostic boot option. Leave the firmware composition unchanged. */
static bool keep_overlay __ro_after_init;

static int __init parse_keep_overlay(char *s)
{
	if (!strcmp(s, "1"))
		keep_overlay = true;
	return 1;
}
__setup("bl8000.keep_overlay=", parse_keep_overlay);

static bool overlay_clocks(struct bl8000_compositor *c)
{
	static const u8 required[] = {
		CLK_MM_DISP_OVL0, CLK_MM_DISP_OVL0_2L, CLK_MM_APB_BUS,
		CLK_MM_DISP_MUTEX0, CLK_MM_SMI_IOMMU,
		CLK_MM_SMI_INFRA, CLK_MM_SMI_COMMON, CLK_MM_SMI_GALS,
	};
	unsigned int i;

	if (bl8000_display_clocked())
		return false;
	for (i = 0; i < ARRAY_SIZE(required); i++) {
		struct clk *clk = c->gates[required[i]];

		if (!clk || !__clk_is_enabled(clk))
			return false;
	}
	return true;
}

static void read_plane(void __iomem *regs, u32 layer, struct bl8000_plane *p)
{
	void __iomem *l = regs + 0x20 * layer;

	p->en = readl(regs + OVL_EN);
	p->roi = readl(regs + OVL_ROI);
	p->path = readl(regs + OVL_PATH);
	p->src = readl(regs + OVL_SRC);
	p->ext = readl(regs + OVL_EXT);
	p->cfg = readl(l + OVL_CONFIG);
	p->size = readl(l + OVL_SIZE);
	p->offset = readl(l + OVL_OFFSET);
	p->pitch_hi = readl(l + OVL_PITCH_MSB);
	p->pitch = readl(l + OVL_PITCH);
	p->clip = readl(l + OVL_CLIP);
	/* LK +ac44..+ac48: FIFO occupancy changes during every frame. */
	p->dma = readl(l + OVL_DMA) & ~GENMASK(27, 16);
	p->addr = readl(l + OVL_ADDR);
}

/* Only configuration words. Position and sticky IRQ flags are separate. */
static void read_layers(struct bl8000_compositor *c, struct bl8000_route *r)
{
	read_plane(c->main, 0, &r->main);
	read_plane(c->aux, 1, &r->aux);
	r->wcg0 = readl(c->aux + OVL_WCG0);
	r->wcg1 = readl(c->aux + OVL_WCG1);
	r->rdma = readl(c->rdma + RDMA_CTRL) & 0x13;
	r->ien = readl(c->rdma + RDMA_IEN);
	r->width = readl(c->rdma + RDMA_W) & 0x1fff;
	r->height = readl(c->rdma + RDMA_H) & 0xfffff;
}

static int read_route(struct bl8000_compositor *c, struct bl8000_route *r)
{
	int ret;

	if (!overlay_clocks(c))
		return -EHOSTDOWN;
	ret = regmap_read(c->mmsys, MMSYS_OVL, &r->route);
	if (ret)
		return ret;
	r->route &= 0xf;
	read_layers(c, r);
	return 0;
}

/* Return only a slot number in diagnostics. Never export a bus address. */
static int slot_of(u32 base, u32 addr)
{
	unsigned int i;

	for (i = 0; i < 3; i++)
		if (addr == base + i * BL_FRAME)
			return i;
	return -1;
}

/* A known main buffer is usable even if an extra OVL feature prevents
 * changing the composition. Conflicting addresses are never a reason
 * to mirror into both slots.
 */
static unsigned int main_slot(const struct bl8000_route *r, u32 base)
{
	const struct bl8000_plane *p = &r->main;
	const struct bl8000_plane *a = &r->aux;
	int slot = slot_of(base, p->addr);

	if ((slot != 0 && slot != 2) || !(p->en & 1) ||
	    (p->src & 0xf) != 1 || (p->ext & 7) ||
	    (p->path & BIT(4)) || !(p->dma & 1) ||
	    p->size != LK_SIZE || p->offset || p->pitch_hi != BIT(20) ||
	    (p->pitch & 0xffff) != BL_PITCH)
		return 0;
	if ((a->ext & 7) || ((a->src & 0xf) &&
	    ((a->src & 0xf) != 2 || slot_of(base, a->addr) != 1)))
		return 0;
	return BIT(slot);
}

static bool linear_plane(const struct bl8000_plane *p, bool aux)
{
	u32 layer = aux ? 1 : 0;

	return (p->en & 1) && p->roi == LK_SIZE &&
	       !(p->path & BIT(4 + layer)) &&
	       !!(p->path & BIT(2)) == aux &&
	       p->src == BIT(layer) && !(p->ext & 7) &&
	       p->cfg == LK_BGRA && p->size == LK_SIZE && !p->offset &&
	       p->pitch_hi == BIT(20) &&
	       p->pitch == (aux ? BL_WIDTH * 4 : BL_PITCH) &&
	       !p->clip && p->dma == 1;
}

/* No fallback address. The tag and all reserved pages have already
 * passed bl8000_reservation(). A different bus mapping is not identity.
 */
static unsigned int known_layers(const struct bl8000_route *r, u32 base)
{
	int slot = slot_of(base, r->main.addr);

	if (r->route != 9 || r->rdma != 1 || r->width != BL_WIDTH ||
	    r->height != BL_HEIGHT || (slot != 0 && slot != 2) ||
	    !linear_plane(&r->main, false) || !(r->aux.en & 1) ||
	    r->aux.roi != LK_SIZE || !(r->aux.path & BIT(2)) ||
	    (r->aux.ext & 7))
		return 0;
	if (!r->aux.src)
		return 1;
	if (slot_of(base, r->aux.addr) != 1 || !linear_plane(&r->aux, true))
		return 0;
	return 2;
}

static bool can_retire(const struct bl8000_route *r, u32 base)
{
	/* No colour transforms, extended layers or compression to release.
	 * Image +720504..+7205d8 uses CMDQ for the more general case.
	 */
	return known_layers(r, base) == 2 &&
	       (r->ien & FRAME_MASK) == FRAME_MASK &&
	       !(r->wcg0 & 0x70) && !(r->wcg1 & 0xf0);
}

/*
 * LK event 1 is 0x70004. Use fresh START followed by fresh DONE with
 * bounded waits, without consuming underflow or unrelated W0C status.
 * The controller window is exclusively claimed, no IRQ handler is shared.
 */
static int frame_end(struct bl8000_compositor *c)
{
	void __iomem *irq = c->rdma + RDMA_IRQ;
	u32 status;
	int ret;

	writel((u32)~FRAME_MASK, irq);
	status = readl(irq);
	if (status == U32_MAX)
		return -EIO;
	if (status & FRAME_MASK)
		return -EAGAIN;
	ret = readl_poll_timeout(irq, status, status & FRAME_START,
				 30, 35000);
	if (ret)
		return ret;
	/* Starting mid-scan normally latches the previous DONE before
	 * START. Discard both here. Only the next DONE is a candidate.
	 */
	if (status == U32_MAX)
		return -EIO;
	writel((u32)~FRAME_MASK, irq);
	status = readl(irq);
	if (status == U32_MAX)
		return -EIO;
	if (status & FRAME_MASK)
		return -EAGAIN;
	ret = readl_poll_timeout(irq, status, status & FRAME_MASK,
				 20, 35000);
	if (ret)
		return ret;
	if (status == U32_MAX)
		return -EIO;
	return (status & FRAME_MASK) == FRAME_DONE ? 0 : -EAGAIN;
}

static bool same_route(struct bl8000_compositor *c, struct bl8000_route *r)
{
	return !memcmp(&c->boot, r, sizeof(*r));
}

/* A completed OVL write cannot be replayed. A fresh RDMA observation
 * is allowed only while the live route differs from LK by precisely
 * the expected change to the auxiliary source mask.
 */
static int check_retired_route(struct bl8000_compositor *c)
{
	struct bl8000_route r;
	int ret = read_route(c, &r);

	if (ret)
		return ret;
	if (r.aux.src || known_layers(&r, c->base) != 1)
		return -EIO;
	r.aux.src = c->boot.aux.src;
	return same_route(c, &r) ? 0 : -ESTALE;
}

/*
 * LK +b282..+b294 updates SRC_CON with a CPU store. The main plane
 * is upstream on OVL0_2L. Change exactly the L1 bit on OVL0. Neither
 * video memory belonging to the auxiliary plane nor its DMA config
 * is written. The OVL write itself is never retried after submission.
 */
static int retire_aux(struct bl8000_compositor *c)
{
	struct bl8000_route r;
	unsigned long flags;
	int ret;
	u32 src;

	ret = read_route(c, &r);
	if (ret)
		return ret;
	if (!same_route(c, &r) || !can_retire(&r, c->base))
		return -ESTALE;
	c->step = "wait-done";
	ret = frame_end(c);
	if (ret)
		return ret;
	/* The wait can span more than one frame. Recheck clocks and the
	 * MMSYS route outside the interrupt-masked section.
	 */
	ret = read_route(c, &r);
	if (ret)
		return ret;
	if (!same_route(c, &r))
		return -ESTALE;

	/* No sleep, allocation or polling under the local interrupt mask. */
	local_irq_save(flags);
	read_layers(c, &r);
	ret = -EAGAIN;
	if (same_route(c, &r) &&
	    (readl(c->rdma + RDMA_IRQ) & FRAME_MASK) == FRAME_DONE) {
		src = r.aux.src & ~BIT(1);
		c->written = true;
		writel(src, c->aux + OVL_SRC);
		ret = readl(c->aux + OVL_SRC) == src ? 0 : -EIO;
	}
	local_irq_restore(flags);
	if (ret)
		return ret;
	c->step = "verify-done";
	for (;;) {
		ret = frame_end(c);
		if (ret != -EAGAIN || c->verify_retries >= 2)
			break;
		ret = check_retired_route(c);
		if (ret)
			return ret;
		c->verify_retries++;
	}
	if (!ret)
		ret = check_retired_route(c);
	if (ret)
		return ret;
	c->retired = true;
	c->step = "linux";
	return 0;
}

void bl8000_scanout_first_frame(void)
{
	struct bl8000_compositor *c = &comp;
	int i;

	mutex_lock(&plane_lock);
	c->first_frame = true;
	if (c->pending) {
		c->pending = false;
		for (i = 0; i < 2; i++) {
			c->error = retire_aux(c);
			if (c->written || c->error != -EAGAIN)
				break;
		}
		if (c->error)
			pr_warn("BL8000: layer handoff %s failed (%d), sent=%u\n",
				c->step, c->error, c->written);
	}
	mutex_unlock(&plane_lock);
}

/* No register programming for ordinary console, pattern or KMS copies. */
unsigned int bl8000_scanout_slots(void)
{
	return comp.slots;
}

/* Do not start a band directly under the scan cursor. This is a bounded
 * best effort, not a hardware page flip. Space includes the frame wrap.
 */
static bool near_cursor(u32 y, unsigned int first, unsigned int end)
{
	if (y >= BL_HEIGHT)
		return false;
	return (y + BL_HEIGHT + 48 - first) % BL_HEIGHT < end - first + 56;
}

void bl8000_scanout_pace(unsigned int first, unsigned int end)
{
	struct bl8000_compositor *c = &comp;
	u32 y;
	int ret;

	if (!c->moving || c->slots == BOTH_SLOTS || bl8000_display_clocked())
		return;
	y = readl(c->rdma + RDMA_OUT_Y);
	if (!near_cursor(y, first, end))
		return;

	ret = readl_poll_timeout(c->rdma + RDMA_OUT_Y, y,
				 !near_cursor(y, first, end), 15, 800);
	if (ret)
		WRITE_ONCE(c->missed, c->missed + 1);
	else
		WRITE_ONCE(c->paced, c->paced + 1);
}

struct scan_sample {
	u32 first, last, last_read, max_gap, wraps, min_period, max_period;
	bool high;
};

/* Count only high-to-low wraps. Keep the estimates distinct from LK's
 * pre-boot fps100. A late sampling thread can miss a whole scan.
 */
static void observe_row(struct scan_sample *s, u32 y, u32 us)
{
	u32 period;

	if (us - s->last_read > s->max_gap)
		s->max_gap = us - s->last_read;
	s->last_read = us;
	if (y > BL_HEIGHT)
		return;
	if (y >= BL_HEIGHT * 3 / 4)
		s->high = true;
	if (!s->high || y >= BL_HEIGHT / 4)
		return;
	s->high = false;
	if (!s->wraps) {
		s->first = us;
	} else {
		period = us - s->last;
		if (!s->min_period || period < s->min_period)
			s->min_period = period;
		if (period > s->max_period)
			s->max_period = period;
	}
	s->wraps++;
	s->last = us;
}

static u32 estimate_fps100(const struct scan_sample *s)
{
	if (s->wraps < 3 || s->max_gap > 1200 || s->min_period < 6000 ||
	    s->max_period > 21000 || s->last <= s->first)
		return 0;
	return 100000000U * (s->wraps - 1) / (s->last - s->first);
}

static ssize_t cadence_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	struct bl8000_compositor *c = &comp;
	struct scan_sample s = { };
	ktime_t start;
	s64 us;
	u32 y;

	mutex_lock(&plane_lock);
	if (!c->sampled || !overlay_clocks(c)) {
		mutex_unlock(&plane_lock);
		return scnprintf(buf, PAGE_SIZE, "sample=unavailable\n");
	}
	start = ktime_get();
	do {
		y = readl(c->rdma + RDMA_OUT_Y);
		us = ktime_us_delta(ktime_get(), start);
		if (us >= 80000 || y == U32_MAX)
			break;
		observe_row(&s, y, us);
		if (s.wraps == 4)
			break;
		usleep_range(80, 140);
	} while (1);
	mutex_unlock(&plane_lock);
	return scnprintf(buf, PAGE_SIZE,
			 "rdma_est100=%u wraps=%u min_us=%u max_us=%u gap_us=%u\n",
			 estimate_fps100(&s), s.wraps, s.min_period,
			 s.max_period, s.max_gap);
}
static struct kobj_attribute cadence_attr = __ATTR_RO(cadence);

static ssize_t planes_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	struct bl8000_compositor *c = &comp;
	struct bl8000_route r;
	const struct bl8000_plane *m = &r.main, *a = &r.aux;
	u32 mi, ai;
	bool live;
	ssize_t ret;

	mutex_lock(&plane_lock);
	if (!c->sampled) {
		ret = scnprintf(buf, PAGE_SIZE, "sample=none stage=%s err=%d\n",
				c->step, c->error);
		goto out;
	}
	live = !read_route(c, &r);
	if (!live)
		r = c->boot;
	mi = live ? readl(c->main + OVL_IRQ) : c->main_irq;
	ai = live ? readl(c->aux + OVL_IRQ) : c->aux_irq;
	ret = scnprintf(buf, PAGE_SIZE,
			"stage=%s err=%d status=%s start=%u slots=%x write=%u retired=%u motion=%u route=%x rdma=%x dim=%u,%u ien=%x paced=%u missed=%u ",
			c->step, c->error, live ? "live" : "saved",
			c->layers, c->slots, c->written, c->retired,
			c->moving, r.route, r.rdma, r.width, r.height, r.ien,
			READ_ONCE(c->paced), READ_ONCE(c->missed));
	ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			 "main=%d,%u,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x aux=%d,%u,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x ",
			 slot_of(c->base, m->addr), m->pitch, m->cfg, m->src,
			 m->dma, m->en, m->roi, m->size, m->path, m->ext,
			 m->offset, m->pitch_hi, m->clip,
			 slot_of(c->base, a->addr), a->pitch, a->cfg, a->src,
			 a->dma, a->en, a->roi, a->size, a->path, a->ext,
			 a->offset, a->pitch_hi, a->clip);
	ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			 "wcg=%x,%x irq0=%x,%x irq=%x,%x added=%x,%x verify_retries=%u\n",
			 r.wcg0, r.wcg1, c->main_irq, c->aux_irq, mi, ai,
			 mi & ~c->main_irq & (u32)OVL_FRAME_ERRORS,
			 ai & ~c->aux_irq & (u32)OVL_FRAME_ERRORS, c->verify_retries);
out:
	mutex_unlock(&plane_lock);
	return ret;
}
static struct kobj_attribute planes_attr = __ATTR_RO(planes);

/*
 * Read-only evidence for a verified 120 Hz handoff. The clock callback in
 * Image +753988 uses MMSYS and a separate INFRACFG_AO_MEM resource.
 * Reserve just the two words used there, not the shared 4 KiB bank.
 */
#define IDLE_INFRA_BASE		0x10002000
#define IDLE_INFRA_OFFSET	0x178
#define IDLE_INFRA_ADDR		(IDLE_INFRA_BASE + IDLE_INFRA_OFFSET)
#define IDLE_INFRA_BYTES	8
#define IDLE_GOLDEN_COUNT	12

static int __init idle_map_infra(struct bl8000_compositor *c)
{
	struct device_node *np;
	struct resource res;
	bool valid;

	np = of_find_compatible_node(NULL, NULL, "mediatek,infracfg_ao_mem");
	valid = np && of_device_is_available(np) &&
		!of_address_to_resource(np, 0, &res) &&
		res.start == IDLE_INFRA_BASE && resource_size(&res) == SZ_4K;
	of_node_put(np);
	if (!valid)
		return -ENODEV;
	if (!request_mem_region(IDLE_INFRA_ADDR, IDLE_INFRA_BYTES,
				"bl8000-idle-observer"))
		return -EBUSY;
	c->infra = ioremap(IDLE_INFRA_ADDR, IDLE_INFRA_BYTES);
	if (!c->infra) {
		release_mem_region(IDLE_INFRA_ADDR, IDLE_INFRA_BYTES);
		return -ENOMEM;
	}
	return 0;
}

/* CLK/PG gates are rechecked by read_route() before every MMIO sample. */
static bool idle_ready(struct bl8000_compositor *c)
{
	if (!c->idle_120 || !c->active_hz || keep_overlay || !c->first_frame ||
	    !c->sampled ||
	    !c->moving || c->error || c->pending || !c->gates ||
	    IS_ERR_OR_NULL(c->mmsys) || IS_ERR_OR_NULL(c->rdma) ||
	    IS_ERR_OR_NULL(c->main) || IS_ERR_OR_NULL(c->aux) ||
	    (c->slots != BIT(0) && c->slots != BIT(2)))
		return false;
	if (c->layers == 2)
		return c->retired && c->written;
	return c->layers == 1 && !c->retired && !c->written;
}

static int idle_check_route(struct bl8000_compositor *c)
{
	struct bl8000_route r;
	int ret = read_route(c, &r);

	if (ret)
		return ret;
	if (known_layers(&r, c->base) != 1 ||
	    main_slot(&r, c->base) != c->slots)
		return -ESTALE;
	/* Normalise only the one verified change made at first frame. */
	if (c->retired)
		r.aux.src = c->boot.aux.src;
	return same_route(c, &r) ? 0 : -ESTALE;
}

/* LK +be90..+c17c. Image +723400..+72368c, +72697c..+726b5c.
 * These are comparison vectors, never programming tables.
 */
static const u16 idle_offsets[IDLE_GOLDEN_COUNT] = {
	0x030, 0x034, 0x03c, 0x040, 0x0a8, 0x0ac,
	0x0b0, 0x0d0, 0x0d4, 0x0d8, 0x0dc, 0x0e8,
};

static const u32 idle_lk60[IDLE_GOLDEN_COUNT] = {
	0x83cb03a6, 0x83a6035b, 0x00000100, 0x88c00000,
	0x08bf0416, 0x03a703a6, 0x00000000, 0x0460043b,
	0x043b03f0, 0x03f003f0, 0x043b043b, 0x01c0019a,
};

static const u32 idle_image120[IDLE_GOLDEN_COUNT] = {
	0x8797074c, 0x874c06b7, 0x00000100, 0x08c00000,
	0x08bf082d, 0x074d074c, 0x00000000, 0x08c20877,
	0x087707e2, 0x07e207e2, 0x08770877, 0x03810336,
};

struct bl8000_idle_regs {
	unsigned int hz;
	u32 f4, f8, infra178, infra17c;
	u32 values[IDLE_GOLDEN_COUNT];
	u32 line, option, fifo_min, irq, main_irq, aux_irq, y0, y1;
	int infra_error;
	unsigned int infra_invalid;
};

static const char *idle_golden(const struct bl8000_idle_regs *s)
{
	if (s->option & BIT(29)) {
		if (!memcmp(s->values, idle_lk60, sizeof(idle_lk60)))
			return "lk60";
		if (s->line == 2214 &&
		    !memcmp(s->values, idle_image120, sizeof(idle_image120)))
			return "image120";
	}
	return "mixed";
}

static int idle_snapshot(struct bl8000_compositor *c,
			 struct bl8000_idle_regs *s)
{
	unsigned int i;
	unsigned int timeout;
	int ret;

	lockdep_assert_held(&plane_lock);
	if (!idle_ready(c))
		return -ENOLINK;
	ret = idle_check_route(c);
	if (ret)
		return ret;
	s->hz = c->active_hz;
	/* An extended front porch may leave OUT_Y stationary for over
	 * eight milliseconds at 60 Hz. Do not drop the idle constraint
	 * solely because the 120 Hz progress budget was too short.
	 */
	timeout = s->hz == 60 ? 12000 : s->hz == 90 ? 6000 : 2000;
	/* A short progress check only. The much longer frame-rate estimate
	 * stays with the separate cadence attribute, not every log sample.
	 */
	s->y0 = readl(c->rdma + RDMA_OUT_Y);
	if (s->y0 > BL_HEIGHT)
		return -EIO;
	ret = readl_poll_timeout(c->rdma + RDMA_OUT_Y, s->y1,
				 s->y1 < BL_HEIGHT && s->y1 != s->y0,
				 80, timeout);
	if (ret)
		return ret;
	ret = idle_check_route(c);
	if (ret)
		return ret;
	ret = regmap_read(c->mmsys, 0xf4, &s->f4);
	if (!ret)
		ret = regmap_read(c->mmsys, 0xf8, &s->f8);
	if (ret)
		return ret;
	if (s->f4 == U32_MAX || s->f8 == U32_MAX)
		return -EIO;
	for (i = 0; i < ARRAY_SIZE(idle_offsets); i++) {
		s->values[i] = readl(c->rdma + idle_offsets[i]);
		if (s->values[i] == U32_MAX)
			return -EIO;
	}
	s->line = readl(c->rdma + 0x1c);
	s->option = readl(c->rdma + 0x1a8);
	s->fifo_min = readl(c->rdma + 0x44);
	s->irq = readl(c->rdma + RDMA_IRQ);
	s->main_irq = readl(c->main + OVL_IRQ);
	s->aux_irq = readl(c->aux + OVL_IRQ);
	if (s->line == U32_MAX || s->option == U32_MAX ||
	    s->fifo_min == U32_MAX ||
	    s->irq == U32_MAX || s->main_irq == U32_MAX ||
	    s->aux_irq == U32_MAX)
		return -EIO;
	s->infra_error = c->infra_error;
	if (!s->infra_error && IS_ERR_OR_NULL(c->infra))
		s->infra_error = -ENODEV;
	if (!s->infra_error) {
		s->infra178 = readl(c->infra);
		s->infra17c = readl(c->infra + 4);
		/* Separate an all-ones MMIO read from a failed mapping.
		 * No writes to the shared infra memory controller here.
		 */
		s->infra_invalid = (s->infra178 == U32_MAX) |
				   ((s->infra17c == U32_MAX) << 1);
		if (s->infra_invalid)
			s->infra_error = -EIO;
	}
	return idle_check_route(c);
}

static ssize_t idle_show(struct kobject *kobj, struct kobj_attribute *attr,
			 char *buf)
{
	struct bl8000_idle_regs s = { };
	const char *infra = "unavailable";
	const u32 *r = s.values;
	char raw[24] = "-";
	bool mm;
	ssize_t n;
	int ret;

	(void)kobj;
	(void)attr;
	mutex_lock(&plane_lock);
	ret = idle_snapshot(&comp, &s);
	mutex_unlock(&plane_lock);
	if (ret)
		return scnprintf(buf, PAGE_SIZE,
				 "eligible=0 sample=none err=%d sodi=unknown infra=unavailable golden=unavailable\n",
				 ret);

	mm = (s.f4 & 0x3300) == 0x1100 && (s.f8 & 0x54a603) == 0x40002;
	if (!s.infra_error) {
		infra = (s.infra178 & 0xc) || (s.infra17c & 0x3000) ?
			"different" : "match";
		scnprintf(raw, sizeof(raw), "%x,%x", s.infra178, s.infra17c);
	}
	n = scnprintf(buf, PAGE_SIZE,
		      "eligible=1 sample=%s err=0 hz=%u y=%u,%u sodi=%s mm_f4_f8=%x,%x infra=%s infra_err=%d infra_178_17c=%s infra_invalid=%u infra_cause=%s ",
		      s.infra_error ? "partial" : "ok", s.hz, s.y0, s.y1,
		      mm ? "match" : "different", s.f4, s.f8,
		      infra, s.infra_error, raw, s.infra_invalid,
		      s.infra_invalid ? "all_ones" : s.infra_error ?
		      "mapping" : "none");
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "golden=%s gmc=%x,%x,%x fifo=%x low=%x threshold=%x,%x b0=%x dvfs=%x,%x,%x,%x e8=%x line=%x option=%x irq=%x,%x,%x rdma_uf=%u rdma_abnormal=%u "
		       "infra_dcm_boot=%s\n",
		       idle_golden(&s), r[0], r[1], r[2], r[3], s.fifo_min,
		       r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11],
		       s.line, s.option, s.irq, s.main_irq, s.aux_irq,
		       !!(s.irq & BIT(4)), !!(s.irq & BIT(3)),
		       mt6877_dcm_emi_boot());
	return n;
}
static struct kobj_attribute idle_attr = __ATTR_RO(idle);

static void __init idle_register(struct bl8000_compositor *c,
				 struct kobject *dir,
				 const struct bl8000_video *video,
				 const struct bl8000_panel_mode *v)
{
	c->idle_120 = !keep_overlay && video->confirmed && !c->error &&
		      c->sampled && c->moving && v && v->hz == 120 &&
		      v->vfp == 40 && v->vsa == 2 && v->vbp == 38 &&
		      v->hactive == BL_WIDTH && v->vactive == BL_HEIGHT;
	c->active_hz = c->idle_120 ? v->hz : 0;
	c->infra_error = c->idle_120 ? idle_map_infra(c) : -ENODEV;
	if (!sysfs_create_file(dir, &idle_attr.attr))
		return;
	if (c->infra) {
		iounmap(c->infra);
		c->infra = NULL;
		release_mem_region(IDLE_INFRA_ADDR, IDLE_INFRA_BYTES);
	}
	pr_warn("BL8000: idle diagnostics unavailable\n");
}

static struct regmap *__init mmsys_regmap(void)
{
	struct device_node *np;
	struct resource res;
	struct regmap *map = ERR_PTR(-ENODEV);

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-dispsys");
	if (np && of_device_is_available(np) &&
	    !of_address_to_resource(np, 0, &res) &&
	    res.start == MMSYS_BASE && resource_size(&res) == SZ_4K)
		map = syscon_node_to_regmap(np);
	of_node_put(np);
	return map;
}

static int __init map_planes(struct bl8000_compositor *c)
{
	c->step = "clocks";
	if (!c->rdma || !overlay_clocks(c))
		return -ENOLINK;
	c->step = "mmsys";
	c->mmsys = mmsys_regmap();
	if (IS_ERR(c->mmsys))
		return PTR_ERR(c->mmsys);
	c->step = "ovl0-2l";
	c->main = bl8000_map_block("mediatek,disp_ovl0_2l", OVL0_2L_BASE);
	if (IS_ERR(c->main))
		return PTR_ERR(c->main);
	c->step = "ovl0";
	c->aux = bl8000_map_block("mediatek,disp_ovl0", OVL0_BASE);
	if (IS_ERR(c->aux)) {
		bl8000_unmap_block(c->main, OVL0_2L_BASE);
		c->main = NULL;
		return PTR_ERR(c->aux);
	}
	return 0;
}

static int __init inspect_planes(struct bl8000_compositor *c,
				  const struct bl8000_video *video)
{
	struct bl8000_route r;
	int ret;
	u32 y, first;

	c->step = "snapshot";
	ret = read_route(c, &c->boot);
	if (ret)
		return ret;
	c->sampled = true;
	c->slots = main_slot(&c->boot, c->base);
	c->main_irq = readl(c->main + OVL_IRQ);
	c->aux_irq = readl(c->aux + OVL_IRQ);
	c->step = "route";
	if (!known_layers(&c->boot, c->base))
		return -ENOLINK;

	c->step = "motion";
	first = readl(c->rdma + RDMA_OUT_Y);
	ret = readl_poll_timeout(c->rdma + RDMA_OUT_Y, y,
				 y < BL_HEIGHT && y != first, 80, 40000);
	if (ret || first == U32_MAX)
		return ret ?: -EIO;
	c->moving = true;
	c->step = "changed";
	ret = read_route(c, &r);
	if (ret || !same_route(c, &r)) {
		c->slots = 0;
		return ret ?: -ESTALE;
	}

	c->layers = known_layers(&r, c->base);
	if (c->layers == 1) {
		c->step = "single";
		return 0;
	}
	c->step = "preserved";
	if (keep_overlay) {
		c->step = "keep-option";
		return 0;
	}
	if (!video->confirmed || !can_retire(&r, c->base))
		return -EOPNOTSUPP;
	c->step = "first-frame";
	c->pending = true;
	return 0;
}

void __init bl8000_scanout_init(struct kobject *dir,
				const struct bl8000_layout *layout,
				struct clk **gates,
				const struct bl8000_video *video)
{
	struct bl8000_compositor *c = &comp;
	const struct bl8000_panel_mode *v = video->timing;
	u32 fps = layout->fps100;

	c->rdma = video->rdma;
	c->gates = gates;
	c->base = layout->base;
	c->error = map_planes(c);
	if (!c->error)
		c->error = inspect_planes(c, video);
	/* For a bandwidth vote the LK interval alone is insufficient.
	 * Require matching vertical timing and a stable, moving composition.
	 */
	if (v && (fps < v->hz * 97U || fps > v->hz * 103U))
		v = NULL;
	if (!v && c->pending) {
		c->step = "rate-mismatch";
		c->error = -ERANGE;
		c->pending = false;
	}
	if (sysfs_create_file(dir, &planes_attr.attr))
		pr_warn("BL8000: layer diagnostics unavailable\n");
	if (sysfs_create_file(dir, &cadence_attr.attr))
		pr_warn("BL8000: scan diagnostics unavailable\n");
	bl8000_bandwidth_init(dir, v, c->layers);
	idle_register(c, dir, video, v);
	pr_info("BL8000: layers=%u slots=%x stage=%s error=%d\n",
		c->layers, c->slots, c->step, c->error);
}

/* Protect changes of the one nominal rate reported to the power monitor.
 * Verify the four end points of the display path and both documented
 * threshold profiles. This path cannot program RDMA, SODI or INFRA.
 */
int bl8000_rate_planes_check(void)
{
	struct bl8000_compositor *c = &comp;
	struct bl8000_idle_regs s = { };
	unsigned int i;
	int ret;

	lockdep_assert_held(&plane_lock);
	if (!idle_ready(c))
		return -ENOLINK;
	ret = idle_check_route(c);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(idle_offsets); i++)
		s.values[i] = readl(c->rdma + idle_offsets[i]);
	s.line = readl(c->rdma + 0x1c);
	s.option = readl(c->rdma + 0x1a8);
	if (s.line == U32_MAX || s.option == U32_MAX)
		return -EIO;
	if (strcmp(idle_golden(&s), "image120") &&
	    (strcmp(idle_golden(&s), "lk60") || s.line != 0xf0))
		return -ESTALE;
	return 0;
}

int bl8000_rate_planes_begin(unsigned int hz)
{
	int ret;

	mutex_lock(&plane_lock);
	ret = hz == comp.active_hz ? bl8000_rate_planes_check() : -ESTALE;
	if (ret)
		mutex_unlock(&plane_lock);
	return ret;
}

void bl8000_rate_planes_end(unsigned int hz)
{
	lockdep_assert_held(&plane_lock);
	comp.active_hz = hz;
	mutex_unlock(&plane_lock);
}

#ifdef CONFIG_DRM_BL8000_NATIVE
#include <linux/soc/mediatek/bl8000-native.h>
#include "bl8000-route.h"

#define NATIVE_PORT_BASE	0x14004380
#define NATIVE_PORT_LENGTH	8
#define NATIVE_L0_MODIFIER	0xfc0

static void __iomem *native_ports;
static const char *native_step = "unread";
static int native_result = -ENODATA;
static unsigned int native_checks, native_verified;
static const char *native_alpha = "unread";
static int native_mmu[2] = { -1, -1 };
static int native_source = -1;

/* The GCE client's DMA page must not overlap the verified LK bank.
 * This is only called between rate_planes_begin() and _end(). */
phys_addr_t bl8000_rate_bank(void)
{
	lockdep_assert_held(&plane_lock);
	return idle_ready(&comp) ? comp.base : 0;
}

static bool native_resource(struct device_node *np, const char *compat,
			    phys_addr_t addr)
{
	struct resource r;

	return np && of_device_is_available(np) &&
	       of_device_is_compatible(np, compat) &&
	       !of_address_to_resource(np, 0, &r) && r.start == addr &&
	       resource_size(&r) == SZ_4K;
}

/* Resolve phandles in the running DT. Numeric phandles are local to
 * an FDT and can change at boot. Do not take over the SMI or IOMMU.
 */
static int bl_native_port_map(void)
{
	struct device_node *ovl, *larb, *iommu, *owner;
	struct of_phandle_args spec;
	u32 id;
	unsigned int i;
	int ret = -ENODEV;

	lockdep_assert_held(&plane_lock);
	if (native_ports)
		return 0;
	ovl = of_find_node_by_path("/disp_ovl0_2l@14006000");
	if (!native_resource(ovl, "mediatek,mt6877-disp-ovl", OVL0_2L_BASE))
		goto put_ovl;
	larb = of_parse_phandle(ovl, "mediatek,larb", 0);
	iommu = of_find_node_by_path("/m4u@14016000");
	if (!native_resource(larb, "mediatek,smi_larb1", 0x14004000) ||
	    of_property_read_u32(larb, "mediatek,larb-id", &id) || id != 1 ||
	    !native_resource(iommu, "mediatek,iommu_v0", 0x14016000) ||
	    of_count_phandle_with_args(ovl, "iommus", "#iommu-cells") != 2)
		goto put;
	owner = of_parse_phandle(iommu, "mediatek,larbs", 1);
	if (owner != larb) {
		of_node_put(owner);
		goto put;
	}
	of_node_put(owner);
	for (i = 0; i < 2; ++i) {
		bool valid;

		if (of_parse_phandle_with_args(ovl, "iommus", "#iommu-cells", i, &spec))
			goto put;
		valid = spec.np == iommu && spec.args_count == 1 &&
			spec.args[0] == 0x21 - i;
		of_node_put(spec.np);
		if (!valid)
			goto put;
	}
	/* Exactly these two words, retained like the existing OVL mappings.
	 * There is no userspace mapping or write path for this window. */
	ret = -EBUSY;
	if (!request_mem_region(NATIVE_PORT_BASE, NATIVE_PORT_LENGTH, "bl8000-larb1-observe"))
		goto put;
	native_ports = ioremap(NATIVE_PORT_BASE, NATIVE_PORT_LENGTH);
	if (!native_ports) {
		release_mem_region(NATIVE_PORT_BASE, NATIVE_PORT_LENGTH);
		ret = -ENOMEM;
	} else {
		ret = 0;
	}
put:
	of_node_put(iommu);
	of_node_put(larb);
put_ovl:
	of_node_put(ovl);
	return ret;
}

static int bl_native_rdma(struct bl8000_compositor *c)
{
	struct bl8000_idle_regs r = { };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(idle_offsets); ++i)
		r.values[i] = readl(c->rdma + idle_offsets[i]);
	r.line = readl(c->rdma + 0x1c);
	r.option = readl(c->rdma + 0x1a8);
	if (r.option == U32_MAX || r.line == U32_MAX ||
	    (readl(c->rdma + RDMA_IRQ) & (BIT(3) | BIT(4))))
		return -EIO;
	if (strcmp(idle_golden(&r), "image120") &&
	    (strcmp(idle_golden(&r), "lk60") || r.line != 0xf0))
		return -ESTALE;
	return 0;
}

/* Called with scan_lock held. Nothing from a prior sample authorizes the
 * next transfer. Before and after each command, read two coherent sets. */
int bl8000_native_route(const struct bl8000_native_pool *pool, unsigned int slot)
{
	struct bl8000_compositor *c = &comp;
	struct bl8000_route r;
	unsigned int n;
	int ret;

	if (!bl8000_native_requested() || !pool || slot >= BL_NATIVE_SLOTS)
		return -EINVAL;
	ret = bl8000_native_link(pool->hz);
	mutex_lock(&plane_lock);
	native_checks++;
	native_alpha = "unread";
	native_source = -1;
	native_mmu[0] = native_mmu[1] = -1;
	native_step = "dsi";
	if (ret)
		goto out;
	native_step = "handoff";
	if (keep_overlay || !c->gates || c->base != pool->base ||
	    !c->sampled || !c->moving || c->error ||
	    IS_ERR_OR_NULL(c->rdma) || IS_ERR_OR_NULL(c->main) ||
	    IS_ERR_OR_NULL(c->aux) || IS_ERR_OR_NULL(c->mmsys)) {
		ret = -ENOLINK;
		goto out;
	}
	native_step = "larb-map";
	ret = bl_native_port_map();
	if (ret)
		goto out;
	for (n = 0; n < 2; ++n) {
		u32 p0, p1;

		native_step = "mmsys";
		ret = read_route(c, &r);
		if (ret)
			goto out;
		native_step = "larb";
		p0 = readl(native_ports);
		p1 = readl(native_ports + 4);
		/* Keep only non-address observations from this transaction.
		 * A diagnostic read later must never reaccess an idle LARB. */
		native_source = slot_of(c->base, r.main.addr);
		native_alpha = r.main.cfg == LK_BGRA ? "lk" :
			       r.main.cfg == 0x20ff ? "xr24" : "unknown";
		native_mmu[0] = p0 == U32_MAX ? -1 : !!(p0 & BIT(0));
		native_mmu[1] = p1 == U32_MAX ? -1 : !!(p1 & BIT(0));
		ret = bl_native_ports(p0, p1);
		if (ret)
			goto out;
		native_step = "ovl";
		ret = bl_native_planes(c, &r, pool->home, slot,
				       readl(c->main + NATIVE_L0_MODIFIER),
				       readl(c->main + OVL_IRQ), readl(c->aux + OVL_IRQ));
		if (ret)
			goto out;
		native_step = "rdma";
		ret = bl_native_rdma(c);
		if (ret)
			goto out;
	}
	native_verified++;
	native_step = "checked";
out:
	native_result = ret;
	mutex_unlock(&plane_lock);
	return ret;
}

ssize_t bl8000_native_route_format(char *buf, size_t len)
{
	ssize_t n;

	mutex_lock(&plane_lock);
	n = scnprintf(buf, len,
		      "route=%s error=%d checks=%u verified=%u translation=%s "
		      "port32=%d port33=%d slot=%d alpha=%s\n",
		      native_step, native_result, native_checks, native_verified,
		      !native_result ? "identity" :
		      native_result == -EOPNOTSUPP && !strcmp(native_step, "larb") ?
		      "unowned" : "unknown", native_mmu[0], native_mmu[1], native_source,
		      native_alpha);
	mutex_unlock(&plane_lock);
	return n;
}
#endif
