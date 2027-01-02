// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000, one exclusive MT6877 GCE display client at a time.
 * See Documentation/bl8000/display-gce.rst. This is not a generic mailbox
 * provider. Never accept a caller's instruction, event, MMIO or DMA target.
 * All non-thread controller registers are read-only. No global reset,
 * token initialisation, timer, secure execution or other thread access.
 */
#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/soc/mediatek/bl8000-native.h>
#include <dt-bindings/clock/mt6877-clk.h>

#include "bl8000-layout.h"
#include <linux/soc/mediatek/bl8000-gce.h>
#include "bl8000-gce-packet.h"

#define GCE_BASE		0x10228000
#define GCE_WINDOW		SZ_16K
#define GCE_SPI			247U
#define GCE_TIMEOUT_MS		70U
#define GCE_IRQ_STATUS		0x010
#define GCE_LOADED		0x018
#define GCE_IRQ_ALL		GENMASK(GCE_THREADS - 1, 0)

/* Offsets relative to thread 0. cmdq_probe +0xe1d348..e1d3e0 sets the first offset
 * to 0x100, stride to 0x80. The registers below are relative to GCE. */
#define THR_STRIDE		0x080
#define THR_RESET		0x100
#define THR_ENABLE		0x104
#define THR_SUSPEND		0x108
#define THR_STATUS		0x10c
#define THR_IRQ_STATUS		0x110
#define THR_IRQ_ENABLE		0x114
#define THR_PC			0x120
#define THR_END			0x124
#define THR_PRIORITY		0x140
#define THR_CONFIG		0x150

struct display_gce {
	struct device *dev;
	struct clk_bulk_data clocks[2];
	void __iomem *regs;
	__le64 *packet;
	dma_addr_t dma;
	phys_addr_t base;
	int irq;

	/* Only this completion, status and armed flag are shared with IRQ. */
	struct completion finished;
	atomic_t armed;
	u32 status;

	bool ready, tested, busy, blocked, dsi_client;
	unsigned int vfp_tests, vfp_submits, vfp_done;
	const char *phase;
	unsigned int tests, submits, done, faults, timeouts;
	int error, stop_error;
};

static DEFINE_MUTEX(gce_lock);
static struct display_gce gce = {
	.clocks = { { .id = "gce" }, { .id = "gce-timer" } },
	.phase = "off",
};

static bool gce_regs(struct device_node *np, resource_size_t expected,
		     resource_size_t bytes)
{
	struct resource r;

	return of_device_is_available(np) &&
	       of_property_count_u32_elems(np, "reg") == 4 &&
	       !of_address_to_resource(np, 0, &r) &&
	       r.start == expected && resource_size(&r) == bytes;
}

static bool gce_clock(struct device_node *np, int index, u32 id)
{
	struct of_phandle_args spec;
	bool ok;

	if (of_property_match_string(np, "clock-names", gce.clocks[index].id) != index ||
	    of_parse_phandle_with_args(np, "clocks", "#clock-cells", index, &spec))
		return false;
	ok = spec.args_count == 1 && spec.args[0] == id &&
	     of_device_is_compatible(spec.np, "mediatek,mt6877-infracfg_ao") &&
	     gce_regs(spec.np, 0x10001000, SZ_4K);
	of_node_put(spec.np);
	return ok;
}

/* Names and specifiers must identify the same, exact controller. */
static bool gce_event(struct device_node *disp, struct device_node *ctrl,
		      const char *name, int index, u32 code)
{
	struct of_phandle_args spec;
	bool ok;

	if (of_property_match_string(disp, "gce-event-names", name) != index ||
	    of_parse_phandle_with_args(disp, "gce-events", "#gce-event-cells",
					index, &spec))
		return false;
	ok = spec.np == ctrl && spec.args_count == 1 && spec.args[0] == code;
	of_node_put(spec.np);
	return ok;
}

static bool gce_wiring(struct device_node *ctrl)
{
	struct of_phandle_args spec;
	struct device_node *disp, *node;
	bool ok;

	if (!ctrl || !of_device_is_compatible(ctrl, "mediatek,mt6877-gce") ||
	    !gce_regs(ctrl, GCE_BASE, GCE_WINDOW) ||
	    of_find_property(ctrl, "iommus", NULL) ||
	    of_find_property(ctrl, "interrupts-extended", NULL) ||
	    of_property_count_u32_elems(ctrl, "interrupts") != 6 ||
	    of_property_count_u32_elems(ctrl, "clocks") != 4 ||
	    of_property_count_strings(ctrl, "clock-names") != 2 ||
	    !gce_clock(ctrl, 0, CLK_IFRAO_GCE) ||
	    !gce_clock(ctrl, 1, CLK_IFRAO_GCE_26M) ||
	    of_irq_parse_one(ctrl, 0, &spec))
		return false;
	ok = of_device_is_compatible(spec.np, "arm,gic-v3") &&
	     spec.args_count == 3 && !spec.args[0] &&
	     spec.args[1] == GCE_SPI && spec.args[2] == IRQ_TYPE_LEVEL_HIGH;
	of_node_put(spec.np);
	if (!ok)
		return false;
	/* +0x71f3b8..d0 and +0x753078..90 register the component's
	 * own command descriptor, not dispsys_config's subsystem list. */
	node = of_find_node_by_path("/disp_ovl0_2l@14006000");
	ok = node && of_device_is_compatible(node, "mediatek,mt6877-disp-ovl") &&
	     gce_regs(node, 0x14006000, SZ_4K) &&
	     !of_find_property(node, "gce-subsys", NULL);
	of_node_put(node);
	if (!ok)
		return false;
	disp = of_find_node_by_path("/dispsys_config@14000000");
	if (!disp)
		return false;
	node = of_parse_phandle(disp, "mediatek,mailbox-gce", 0);
	ok = node == ctrl && gce_regs(disp, 0x14000000, SZ_4K) &&
	     of_device_is_compatible(disp, "mediatek,mt6877-mmsys") &&
	     of_property_count_strings(disp, "gce-client-names") == 6 &&
	     of_property_match_string(disp, "gce-client-names", "CLIENT_CFG0") == 0 &&
	     of_property_count_u32_elems(disp, "mboxes") == 24 &&
	     of_property_count_u32_elems(disp, "gce-subsys") == 9 &&
	     of_property_count_strings(disp, "gce-event-names") == 12 &&
	     of_property_count_u32_elems(disp, "gce-events") == 24 &&
	     gce_event(disp, ctrl, "disp_dsi0_eof", 4, GCE_DSI_EOF) &&
	     gce_event(disp, ctrl, "disp_dsi0_sof0", 11, GCE_DSI_SOF);
	of_node_put(node);
	if (ok) {
		ok = !of_parse_phandle_with_args(disp, "mboxes", "#mbox-cells", 0, &spec);
		if (ok) {
			ok = spec.np == ctrl && spec.args_count == 3 &&
			     !spec.args[0] && !spec.args[1] &&
			     spec.args[2] == GCE_CFG_PRIORITY;
			of_node_put(spec.np);
		}
	}
	if (ok) {
		ok = !of_parse_phandle_with_args(disp, "gce-subsys",
						   "#gce-subsys-cells", 0, &spec);
		if (ok) {
			ok = spec.np == ctrl && spec.args_count == 2 &&
			     spec.args[0] == 0x14000000 &&
			     spec.args[1] == GCE_DISP_SUBSYS;
			of_node_put(spec.np);
		}
	}
	of_node_put(disp);
	return ok;
}

/* DSI +75cc60..74 passes the DSI node, not MMSYS, to the component
 * initializer. +73b9ac..ba20 constructs CLIENT_DSI_CFG0 and looks it up
 * by name. The observed DT has this client at index 5, hardware thread
 * 6, priority 3. Do not take the VFP path on a differently wired tree. */
static bool gce_vfp_wiring(struct device_node *ctrl)
{
	struct of_phandle_args spec;
	struct device_node *disp, *node;
	bool ok;

	node = of_find_node_by_path("/dsi@14013000");
	ok = node && of_device_is_compatible(node, "mediatek,dsi0") &&
	     of_device_is_compatible(node, "mediatek,mt6877-dsi") &&
	     gce_regs(node, 0x14013000, SZ_4K) &&
	     !of_find_property(node, "gce-subsys", NULL);
	of_node_put(node);
	if (!ok)
		return false;
	disp = of_find_node_by_path("/dispsys_config@14000000");
	if (!disp)
		return false;
	ok = of_property_match_string(disp, "gce-client-names",
				      "CLIENT_DSI_CFG0") == 5 &&
	     !of_parse_phandle_with_args(disp, "mboxes", "#mbox-cells", 5, &spec);
	if (ok) {
		ok = spec.np == ctrl && spec.args_count == 3 &&
		     spec.args[0] == GCE_DSI_THREAD && !spec.args[1] &&
		     spec.args[2] == GCE_DSI_PRIORITY;
		of_node_put(spec.np);
	}
	of_node_put(disp);
	return ok;
}

static bool gce_layout(phys_addr_t base, u32 frame_bytes)
{
	struct bl8000_layout layout;
	const u8 *tag;
	int len;

	BUILD_BUG_ON(BL_FRAME != BL_NATIVE_FRAME || BL_NATIVE_SLOTS != 3);
	BUILD_BUG_ON(PAGE_SIZE != SZ_4K);
	if (!of_chosen || !gce_known_bank(base, frame_bytes))
		return false;
	tag = of_get_property(of_chosen, "atag,videolfb", &len);
	return tag && !bl8000_read_layout(tag, len, &layout) &&
	       layout.base == base && layout.size == BL_VRAM;
}

/* The parent has already checked all pages and exclusive display ownership.
 * Recheck gates on every job, for the full phase of any possible DMA. */
static int gce_clock_on(struct display_gce *g)
{
	int i, ret;

	ret = bl8000_display_clocked();
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(g->clocks); ++i)
		if (__clk_get_enable_count(g->clocks[i].clk) ||
		    __clk_is_enabled(g->clocks[i].clk))
			return -EBUSY;
	ret = clk_bulk_enable(ARRAY_SIZE(g->clocks), g->clocks);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(g->clocks); ++i)
		if (!__clk_is_enabled(g->clocks[i].clk) ||
		    __clk_get_enable_count(g->clocks[i].clk) != 1) {
			clk_bulk_disable(ARRAY_SIZE(g->clocks), g->clocks);
			return -EHOSTDOWN;
		}
	return 0;
}

/* Channel and thread are immutable between request_irq and free_irq.
 * Keep global status offsets relative to the controller itself. */
static unsigned int gce_thread(struct display_gce *g)
{
	return g->dsi_client ? GCE_DSI_THREAD : 0;
}

static void __iomem *gce_channel(struct display_gce *g)
{
	return g->regs + gce_thread(g) * THR_STRIDE;
}

/* +0xe1d77c..d7d0: the common status is active-low. +0xe195b4
 * reads loaded threads. Never acknowledge global or foreign interrupts. */
static int gce_quiet(struct display_gce *g)
{
	void __iomem *r = gce_channel(g);

	if (readl(g->regs + GCE_LOADED) ||
	    (readl(g->regs + GCE_IRQ_STATUS) & GCE_IRQ_ALL) != GCE_IRQ_ALL)
		return -EBUSY;
	if (readl(r + THR_ENABLE) || readl(r + THR_RESET) ||
	    readl(r + THR_SUSPEND) || readl(r + THR_IRQ_ENABLE) ||
	    readl(r + THR_IRQ_STATUS))
		return -EBUSY;
	return 0;
}

/* Image +0xe1ad1c..84: read pending, W0C just the observed thread bits.
 * Only a single job can be armed. On stale/unexpected completion mask our
 * exclusive line and let the issuing process fail closed, not spin here. */
static irqreturn_t gce_irq(int irq, void *arg)
{
	struct display_gce *g = arg;
	u32 status;

	if (!atomic_xchg(&g->armed, 0))
		return IRQ_NONE;
	disable_irq_nosync(irq);
	status = readl(gce_channel(g) + THR_IRQ_STATUS);
	if ((readl(g->regs + GCE_IRQ_STATUS) & GCE_IRQ_ALL) !=
	    (GCE_IRQ_ALL & ~BIT(gce_thread(g))) ||
	    status & ~GCE_IRQ_MASK)
		status = 0;
	if (status)
		writel(~status, gce_channel(g) + THR_IRQ_STATUS);
	WRITE_ONCE(g->status, status);
	complete(&g->finished);
	return IRQ_HANDLED;
}

static int gce_reset(struct display_gce *g)
{
	u32 v;

	/* +0xe190d8..128. Only local warm reset; no +0x30 global write. */
	writel(1, gce_channel(g) + THR_RESET);
	return readl_poll_timeout_atomic(gce_channel(g) + THR_RESET, v,
					 !(v & BIT(0)), 1, 10);
}

static int gce_stop(struct display_gce *g, bool aborting)
{
	void __iomem *r = gce_channel(g);
	u32 v;
	int ret;

	writel(0, r + THR_IRQ_ENABLE);
	if (aborting && (readl(r + THR_ENABLE) & BIT(0))) {
		/* +0xe1ac0c..8c. No queue takeover, no fetch restart. */
		writel(1, r + THR_SUSPEND);
		ret = readl_poll_timeout_atomic(r + THR_STATUS, v,
					(v != U32_MAX && (v & BIT(1))), 1, 100);
		if (ret)
			return ret;
	}
	/* +0xe1c310..24. Leave PC and packet pinned if reset is unproven. */
	ret = gce_reset(g);
	if (ret)
		return ret;
	writel(0, r + THR_ENABLE);
	writel(0, r + THR_SUSPEND);
	ret = readl_poll_timeout_atomic(r + THR_ENABLE, v, !v, 1, 100);
	if (ret)
		return ret;
	v = readl(r + THR_IRQ_STATUS);
	if (v & ~GCE_IRQ_MASK)
		return -EIO;
	if (v)
		writel(~v, r + THR_IRQ_STATUS);
	return gce_quiet(g);
}

static int gce_submit(struct display_gce *g, int n, bool *submitted)
{
	void __iomem *r = gce_channel(g);
	u32 first, end;
	unsigned long waited;
	unsigned int priority = g->dsi_client ? GCE_DSI_PRIORITY : GCE_CFG_PRIORITY;
	int ret;

	lockdep_assert_held(&gce_lock);
	if (n < 0)
		return n;
	g->phase = "gates";
	ret = gce_clock_on(g);
	if (ret)
		goto fault;
	g->phase = "ownership";
	ret = gce_quiet(g);
	if (ret)
		goto disable;

	g->phase = "warm";
	smp_store_release(&g->busy, true);
	ret = gce_reset(g);
	if (ret) {
		g->stop_error = ret;
		goto fault;
	}
	g->phase = "arm";
	first = (u32)(g->dma >> GCE_SHIFT);
	end = first + n;
	reinit_completion(&g->finished);
	WRITE_ONCE(g->status, 0);
	/* Image +0xe1e7d0..874. END is exclusive. All words of the fixed
	 * packet are visible to GCE before its thread is enabled. */
	dma_wmb();
	writel(0, r + THR_CONFIG);
	writel(priority, r + THR_PRIORITY);
	writel(end, r + THR_END);
	writel(first, r + THR_PC);
	writel(GCE_IRQ_MASK, r + THR_IRQ_ENABLE);
	if (readl(r + THR_END) != end || readl(r + THR_PC) != first ||
	    readl(r + THR_IRQ_ENABLE) != GCE_IRQ_MASK ||
	    (g->dsi_client && readl(r + THR_PRIORITY) != priority) ||
	    readl(r + THR_IRQ_STATUS) || readl(r + THR_ENABLE) ||
	    readl(g->regs + GCE_LOADED)) {
		ret = -EIO;
		goto stop;
	}
	g->phase = "event";
	g->submits++;
	if (submitted) {
		*submitted = true;
		g->vfp_submits++;
	}
	atomic_set(&g->armed, 1);
	writel(1, r + THR_ENABLE);
	enable_irq(g->irq);
	waited = wait_for_completion_timeout(&g->finished,
					     msecs_to_jiffies(GCE_TIMEOUT_MS));
	/* The winner disables the exclusive line exactly once. An interrupt
	 * that raced a timeout never validates this packet or the next one. */
	if (atomic_xchg(&g->armed, 0))
		disable_irq(g->irq);
	else
		synchronize_irq(g->irq);
	if (!waited) {
		g->timeouts++;
		ret = -ETIMEDOUT;
	} else {
		g->phase = "end";
		ret = gce_verdict(READ_ONCE(g->status), readl(r + THR_PC),
				  readl(r + THR_END), end);
		if (readl(r + THR_IRQ_STATUS) || readl(r + THR_ENABLE) != 1)
			ret = -EIO;
	}
stop:
	g->stop_error = gce_stop(g, ret != 0);
	if (g->stop_error) {
		if (!ret) {
			g->phase = "release";
			ret = g->stop_error;
		}
		/* Never gate clocks, free or repurpose a submitted packet
		 * while a fetch cannot be ruled out. The owner holds VRAM. */
		goto fault;
	}
	smp_store_release(&g->busy, false);
disable:
	clk_bulk_disable(ARRAY_SIZE(g->clocks), g->clocks);
	if (!ret) {
		g->done++;
		if (submitted)
			g->vfp_done++;
		g->tested = !submitted;
		g->phase = "complete";
		return 0;
	}
fault:
	g->error = ret;
	g->blocked = true;
	g->faults++;
	return ret;
}

static int gce_run(struct display_gce *g, unsigned int slot,
		   unsigned int from, unsigned int home)
{
	int n;

	lockdep_assert_held(&gce_lock);
	if (!g->ready)
		return -ENODEV;
	if (g->busy || g->blocked || g->dsi_client)
		return -EBUSY;
	if (slot == GCE_NO_CHANGE)
		g->tests++;
	else if (!g->tested)
		return -EAGAIN;
	g->phase = "packet";
	n = gce_packet(g->packet, GCE_WORDS, g->base, BL_NATIVE_FRAME,
		       slot, from, home);
	return gce_submit(g, n, NULL);
}

bool bl8000_gce_idle(void)
{
	return !smp_load_acquire(&gce.busy);
}

int bl8000_gce_test(void)
{
	int ret;

	mutex_lock(&gce_lock);
	ret = gce_run(&gce, GCE_NO_CHANGE, GCE_NO_CHANGE, 0);
	mutex_unlock(&gce_lock);
	return ret;
}

int bl8000_gce_switch(unsigned int from, unsigned int to, unsigned int home)
{
	int ret;

	/* The display owner checks the live OVL source under its scanout
	 * lock. Only an index in the pinned LK bank crosses this interface. */
	if (from >= BL_NATIVE_SLOTS || to >= BL_NATIVE_SLOTS || from == to ||
	    (home != 0 && home != 2))
		return -EINVAL;
	mutex_lock(&gce_lock);
	ret = gce_run(&gce, to, from, home);
	mutex_unlock(&gce_lock);
	return ret;
}

static void gce_free(struct display_gce *g)
{
	lockdep_assert_held(&gce_lock);
	free_irq(g->irq, g);
	dma_free_coherent(g->dev, PAGE_SIZE, g->packet, g->dma);
	g->packet = NULL;
	clk_bulk_unprepare(ARRAY_SIZE(g->clocks), g->clocks);
	clk_bulk_put(ARRAY_SIZE(g->clocks), g->clocks);
	iounmap(g->regs);
	release_mem_region(GCE_BASE, GCE_WINDOW);
	g->regs = NULL;
	g->ready = false;
	g->tested = false;
	g->base = 0;
}

static int gce_open(struct display_gce *g, phys_addr_t base, u32 frame_bytes,
		    bool dsi)
{
	struct device *dev = g->dev;
	int ret;

	lockdep_assert_held(&gce_lock);
	if (!dev || !bl8000_native_requested())
		return -ENODEV;
	if (g->busy)
		return -EBUSY;
	if (g->ready && (dsi || g->dsi_client))
		return -EBUSY;
	if (g->ready)
		return g->blocked ? -EIO :
		       (g->base == base && frame_bytes == BL_NATIVE_FRAME ? 0 : -ESTALE);
	g->dsi_client = dsi;
	g->blocked = false;
	g->error = 0;
	g->stop_error = 0;
	g->phase = "layout";
	if (!gce_layout(base, frame_bytes))
		return -EINVAL;
	g->phase = "wiring";
	if (!gce_wiring(dev->of_node) || (dsi && !gce_vfp_wiring(dev->of_node)))
		return -ENODEV;
	g->phase = "resource";
	g->regs = of_io_request_and_map(dev->of_node, 0, "bl8000-gce");
	if (IS_ERR(g->regs)) {
		ret = PTR_ERR(g->regs);
		g->regs = NULL;
		return ret;
	}
	g->phase = "clocks";
	ret = clk_bulk_get(dev, ARRAY_SIZE(g->clocks), g->clocks);
	if (ret)
		goto unmap;
	ret = clk_bulk_prepare(ARRAY_SIZE(g->clocks), g->clocks);
	if (ret)
		goto put;
	g->phase = "allocation";
	g->packet = dma_alloc_coherent(dev, PAGE_SIZE, &g->dma, GFP_KERNEL);
	if (!g->packet) {
		ret = -ENOMEM;
		goto unprepare;
	}
	if (!gce_known_dma(g->dma, base)) {
		ret = -ERANGE;
		goto packet;
	}
	g->phase = "gates";
	ret = gce_clock_on(g);
	if (ret)
		goto packet;
	g->phase = "ownership";
	ret = gce_quiet(g);
	if (ret)
		goto disable;
	init_completion(&g->finished);
	atomic_set(&g->armed, 0);
	g->phase = "irq";
	ret = request_irq(g->irq, gce_irq, IRQF_NO_THREAD, "bl8000-gce", g);
	if (!ret)
		disable_irq(g->irq);
disable:
	clk_bulk_disable(ARRAY_SIZE(g->clocks), g->clocks);
	if (!ret) {
		g->base = base;
		g->ready = true;
		g->phase = "ready";
		return 0;
	}
packet:
	dma_free_coherent(dev, PAGE_SIZE, g->packet, g->dma);
	g->packet = NULL;
unprepare:
	clk_bulk_unprepare(ARRAY_SIZE(g->clocks), g->clocks);
put:
	clk_bulk_put(ARRAY_SIZE(g->clocks), g->clocks);
unmap:
	iounmap(g->regs);
	release_mem_region(GCE_BASE, GCE_WINDOW);
	g->regs = NULL;
	return ret;
}

int bl8000_gce_init(phys_addr_t base, u32 frame_bytes)
{
	int ret;

	mutex_lock(&gce_lock);
	ret = gce_open(&gce, base, frame_bytes, false);
	if (ret && !gce.ready) {
		gce.error = ret;
		gce.blocked = true;
	}
	mutex_unlock(&gce_lock);
	return ret;
}

int bl8000_gce_vfp_begin(phys_addr_t base)
{
	int n, ret;

	mutex_lock(&gce_lock);
	ret = gce_open(&gce, base, BL_NATIVE_FRAME, true);
	if (ret) {
		if (!gce.ready) {
			gce.error = ret;
			gce.blocked = true;
		}
		goto out;
	}
	gce.phase = "vfp-test";
	gce.vfp_tests++;
	gce.tests++;
	n = gce_vfp_packet(gce.packet, GCE_WORDS, 0);
	ret = gce_submit(&gce, n, NULL);
	if (ret && !gce.busy)
		gce_free(&gce);
out:
	mutex_unlock(&gce_lock);
	return ret;
}

int bl8000_gce_vfp_write(unsigned int hz, bool *submitted)
{
	int n, ret;

	if (!submitted)
		return -EINVAL;
	*submitted = false;
	if (!hz)
		return -EINVAL;
	mutex_lock(&gce_lock);
	if (!gce.dsi_client || !gce.ready || gce.busy ||
	    gce.blocked || !gce.tested) {
		ret = -EBUSY;
		goto out;
	}
	gce.phase = "vfp";
	n = gce_vfp_packet(gce.packet, GCE_WORDS, hz);
	ret = gce_submit(&gce, n, submitted);
out:
	mutex_unlock(&gce_lock);
	return ret;
}

int bl8000_gce_exit(void)
{
	int ret = 0;

	mutex_lock(&gce_lock);
	if (gce.busy)
		ret = -EBUSY;
	else if (gce.ready)
		gce_free(&gce);
	mutex_unlock(&gce_lock);
	return ret;
}

ssize_t bl8000_gce_format(char *buf, size_t size)
{
	const char *label;
	ssize_t len;

	mutex_lock(&gce_lock);
	label = gce.busy ? "held" : gce.blocked ? "blocked" :
		!gce.ready ? "off" : gce.tested ? "tested" : "ready";
	len = scnprintf(buf, size,
			"gce=%s error=%d stop_error=%d phase=%s tests=%u submits=%u done=%u faults=%u timeouts=%u idle=%u "
			"thread=%u vfp_tests=%u vfp_submits=%u vfp_done=%u\n",
			label, gce.error, gce.stop_error, gce.phase, gce.tests,
			gce.submits, gce.done, gce.faults, gce.timeouts, !gce.busy,
			gce_thread(&gce), gce.vfp_tests, gce.vfp_submits, gce.vfp_done);
	mutex_unlock(&gce_lock);
	return len;
}

/* Let the platform bus establish the controller's own DMA ops. No region,
 * clock or IRQ is claimed until the explicit native handoff check. */
static int gce_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct irq_data *data;
	int irq, ret;

	if (!bl8000_native_requested() || !gce_wiring(dev->of_node))
		return -ENODEV;
	irq = platform_get_irq(pdev, 0);
	if (irq <= 0)
		return irq ?: -ENXIO;
	data = irq_get_irq_data(irq);
	if (!data || irqd_to_hwirq(data) != GCE_SPI + 32 ||
	    irqd_get_trigger_type(data) != IRQ_TYPE_LEVEL_HIGH)
		return -ENXIO;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	mutex_lock(&gce_lock);
	if (gce.dev) {
		ret = -EBUSY;
	} else {
		gce.dev = get_device(dev);
		gce.irq = irq;
	}
	mutex_unlock(&gce_lock);
	return ret;
}

static int gce_remove(struct platform_device *pdev)
{
	mutex_lock(&gce_lock);
	if (gce.dev == &pdev->dev && !gce.busy) {
		if (gce.ready)
			gce_free(&gce);
		put_device(gce.dev);
		gce.dev = NULL;
	}
	mutex_unlock(&gce_lock);
	return 0;
}

static const struct of_device_id gce_matches[] = {
	{ .compatible = "mediatek,mt6877-gce" },
	{ }
};

static struct platform_driver display_gce_driver = {
	.probe = gce_probe,
	.remove = gce_remove,
	.driver = {
		.name = "bl8000-display-gce",
		.of_match_table = gce_matches,
		.suppress_bind_attrs = true,
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
	},
};

static int __init display_gce_register(void)
{
	if (!bl8000_native_requested())
		return 0;
	return platform_driver_register(&display_gce_driver);
}
device_initcall(display_gce_register);
