// SPDX-License-Identifier: GPL-2.0-only
/* Main ILI7807S video-mode handoff, BL8000 Image +759df8, +7657c8. */
#include <linux/bitfield.h>
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ioport.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>

#ifdef CONFIG_DRM_BL8000_LK
#include <drm/drm_modes.h>
#endif

#include "bl8000-scanout.h"

#ifdef CONFIG_DRM_BL8000_NATIVE
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/jiffies.h>
#include <linux/of_irq.h>
#include <linux/soc/mediatek/bl8000-dsi-irq.h>
#include <linux/soc/mediatek/bl8000-gce.h>
#include <linux/soc/mediatek/bl8000-native.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
static bool bl_irq_owns_link(void);
static void bl_irq_conflict(bool blank);
#endif

#ifdef BL8000_PANEL_DCS
static bool bl_panel_manual(void);
static int bl_panel_screen(bool on);
static void __init bl_panel_register(struct kobject *dir);
#endif

#define BL_DSI_BASE		0x14013000
#define BL_RDMA_BASE		0x14007000
#define DSI_START		0x000
#define DSI_VM_START		BIT(16)
#define DSI_INTSTA		0x00c
#define DSI_VM_CMD_DONE		BIT(5)
#define DSI_STREAM_ERROR	(BIT(12) | BIT(14))
#define DSI_CON			0x010
#define DSI_MODE		0x014
#define DSI_TXRX		0x018
#define DSI_PS			0x01c
#define DSI_VSA			0x020
#define DSI_VBP			0x024
#define DSI_VFP			0x028
#define DSI_VACT		0x02c
#define DSI_SIZE		0x038
#define DSI_HSA_WC		0x050
#define DSI_HBP_WC		0x054
#define DSI_HFP_WC		0x058
#define DSI_PHY_LCCON		0x104
#define DSI_VM_CMD_CON		0x130
#define DSI_VM_EN		BIT(0)
#define DSI_VM_VFP		BIT(5)
#define DSI_VM_STATE		0x164
#define RDMA_INTSTA		0x004
#define RDMA_ERRORS		(BIT(3) | BIT(4))
#define RDMA_GLOBAL_CON		0x010
#define RDMA_SIZE0		0x014
#define RDMA_SIZE1		0x018
#define RDMA_GMC0		0x030
#define RDMA_GMC1		0x034
#define RDMA_FIFO_CON		0x040
#define RDMA_FIFO_MIN		0x044
#define RDMA_OUT_Y		0x12c

/* Keep the actual registers even if no mode table matched. */
struct bl8000_timing {
	u32 con, mode, txrx, phy, ps, size, vm;
	u32 vsa, vbp, vfp, vact, hsa, hbp, hfp;
	u32 rdma, width, height, gmc0, gmc1, fifo;
	u32 dsi_int, rdma_int, rdma_min;
};

#define BAD_CONTROL	BIT(0)
#define BAD_MODE	BIT(1)
#define BAD_LANES	BIT(2)
#define BAD_PHY		BIT(3)
#define BAD_RDMA	BIT(4)
#define BAD_VERTICAL	BIT(5)
#define NO_DSI_ENABLE	BIT(6)
#define BAD_RDMA_SIZE	BIT(7)
#define BAD_DSC		BIT(8)
#define BAD_LK_WC	BIT(9)
#define BAD_LK_TX	BIT(10)
#define MODE_CHANGED	BIT(11)
#define NO_VM_SETUP	BIT(12)

enum link_state {
	LINK_UNAVAILABLE,
	LINK_ON,
	LINK_OFF,
	LINK_UNKNOWN,
	LINK_VIDEO_ONLY,
};

struct bl8000_link {
	void __iomem *dsi;
	void __iomem *rdma;
	struct regmap *gpio;
	enum bl8000_panel_id panel;
	const struct bl8000_panel_mode *mode;
	struct bl8000_timing boot;
	struct bl8000_timing last;
	u32 mismatch;
	bool sampled;
	bool read_only;
	enum link_state state;
	const char *step;
	bool submitted;
	unsigned int completed;
	int error;
};

static DEFINE_MUTEX(link_lock);
static struct bl8000_link lcd = {
	.step = "pending",
	.error = -ENODEV,
};

static int pin_field(struct regmap *map, u32 offset, u32 mask, u32 expected)
{
	unsigned int data;
	int ret = regmap_read(map, offset, &data);

	if (ret)
		return ret;
	return (data & mask) == expected ? 0 : -ENOLINK;
}

/* LK leaves reset 40, bias 102/108 and AVDD 109 high. Read only the mux,
 * direction and output latch. Never acquire the shared touch reset line.
 */
static int check_rails(struct bl8000_link *link)
{
	struct regmap *gpio = link->gpio;
	u32 bias = BIT(6) | BIT(12) | BIT(13);
	int ret;

	ret = pin_field(gpio, 0x350, GENMASK(3, 0), 0);
	if (!ret)
		ret = pin_field(gpio, 0x3c0, GENMASK(27, 24), 0);
	if (!ret)
		ret = pin_field(gpio, 0x3d0, GENMASK(23, 16), 0);
	if (!ret)
		ret = pin_field(gpio, 0x010, BIT(8), BIT(8));
	if (!ret)
		ret = pin_field(gpio, 0x110, BIT(8), BIT(8));
	if (!ret)
		ret = pin_field(gpio, 0x030, bias, bias);
	if (!ret)
		ret = pin_field(gpio, 0x130, bias, bias);
	return ret;
}

static void capture_timing(struct bl8000_link *link)
{
	struct bl8000_timing *t = &link->last;
	void __iomem *regs = link->dsi;
	void __iomem *rdma = link->rdma;

	t->con = readl(regs + DSI_CON);
	t->mode = readl(regs + DSI_MODE);
	t->txrx = readl(regs + DSI_TXRX);
	t->phy = readl(regs + DSI_PHY_LCCON);
	t->ps = readl(regs + DSI_PS);
	t->size = readl(regs + DSI_SIZE);
	t->vm = readl(regs + DSI_VM_CMD_CON);
	t->vsa = readl(regs + DSI_VSA);
	t->vbp = readl(regs + DSI_VBP);
	t->vfp = readl(regs + DSI_VFP);
	t->vact = readl(regs + DSI_VACT);
	t->hsa = readl(regs + DSI_HSA_WC);
	t->hbp = readl(regs + DSI_HBP_WC);
	t->hfp = readl(regs + DSI_HFP_WC);
	t->rdma = readl(rdma + RDMA_GLOBAL_CON);
	t->width = readl(rdma + RDMA_SIZE0);
	t->height = readl(rdma + RDMA_SIZE1);
	t->gmc0 = readl(rdma + RDMA_GMC0);
	t->gmc1 = readl(rdma + RDMA_GMC1);
	t->fifo = readl(rdma + RDMA_FIFO_CON);
	t->dsi_int = readl(regs + DSI_INTSTA);
	t->rdma_int = readl(rdma + RDMA_INTSTA);
	t->rdma_min = readl(rdma + RDMA_FIFO_MIN);
	if (!link->sampled) {
		link->boot = *t;
		link->sampled = true;
	}
}

/*
 * Image +75ec9c..+75ed60, LK +120c2..+12184, +12808..+12980.
 * The Linux preconfiguration sets CON[1]. LK can leave the video path
 * running without it. In that case require the additional LK packet
 * signature, then verify both counters. This never enables generic DCS.
 * bl8000-panel-sleep.inc has separate, explicit admission and transport.
 */
static const struct bl8000_panel_mode *
vertical_mode(const struct bl8000_link *link)
{
	static const u16 rates[] = { 60, 90, 120 };
	const struct bl8000_timing *t = &link->last;
	const struct bl8000_panel_mode *mode;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rates); i++) {
		mode = bl8000_panel_get_mode(link->panel, rates[i]);
		if (mode && mode->vfp == t->vfp && mode->vsa == t->vsa &&
		    mode->vbp == t->vbp && mode->vactive == t->vact)
			return mode;
	}
	return NULL;
}

static const struct bl8000_panel_mode *
video_mode(struct bl8000_link *link)
{
	const struct bl8000_timing *t = &link->last;
	const struct bl8000_panel_mode *mode = vertical_mode(link);
	bool lk = (t->hbp & 0xfff) == 68 && (t->hfp & 0xfff) == 56;
	bool dj = (t->hbp & 0xfff) == 56 && (t->hfp & 0xfff) == 44;
	u32 bad = 0;

	if (t->con & (BIT(0) | BIT(4)))
		bad |= BAD_CONTROL;
	if ((t->mode & 3) != 2)
		bad |= BAD_MODE;
	if ((t->txrx & 0x3f) != 0x3c)
		bad |= BAD_LANES;
	if ((t->phy & 3) != 1)
		bad |= BAD_PHY;
	if ((t->rdma & 0x13) != 1)
		bad |= BAD_RDMA;
	if (!mode)
		bad |= BAD_VERTICAL;
	else if (link->mode && mode != link->mode)
		bad |= MODE_CHANGED;
	if ((t->width & 0x1fff) != 1080 || (t->height & 0xfffff) != 2460)
		bad |= BAD_RDMA_SIZE;
	if ((t->ps & 0x77fff) != 0x50438 || t->size != 0x099c0168)
		bad |= BAD_DSC;
	/* Image +75eb94..+75ec2c uses 18/18 on DJ. LK uses 22/22. */
	if ((t->hsa & 0xfff) != 8 ||
	    !(lk || (dj && link->panel == BL8000_PANEL_DJ)))
		bad |= BAD_LK_WC;
	if (!(t->con & BIT(1))) {
		bad |= NO_DSI_ENABLE;
		if (!lk || t->vfp != 40)
			bad |= BAD_LK_WC;
		if (!(t->txrx & BIT(16)))
			bad |= BAD_LK_TX;
	}
	if ((t->vm & (DSI_VM_EN | DSI_VM_VFP)) != (DSI_VM_EN | DSI_VM_VFP))
		bad |= NO_VM_SETUP;
	if (link->mode && (link->boot.hbp != t->hbp ||
			   link->boot.hfp != t->hfp))
		bad |= MODE_CHANGED;
	link->mismatch = bad;
	if (bad & ~(NO_DSI_ENABLE | NO_VM_SETUP))
		return NULL;
	if (link->mode && !link->read_only && bad)
		return NULL;
	return mode;
}

struct bl8000_scan {
	struct bl8000_link *link;
	u32 states;
	u32 initial_y;
	bool advanced;
};

/*
 * LK +11856..+118b2 decodes the low byte of state7 in video mode.
 * The word counter at +168 belongs to command mode. Require both a
 * state transition and RDMA output row progress (Image +725440).
 */
static bool scan_advancing(struct bl8000_scan *scan)
{
	struct bl8000_link *link = scan->link;
	u32 state = readl(link->dsi + DSI_VM_STATE) & 0xff;
	u32 y = readl(link->rdma + RDMA_OUT_Y);

	if (!state || (state & (state - 1)) || y == U32_MAX)
		return false;
	scan->states |= state;
	if (y != scan->initial_y)
		scan->advanced = true;
	return scan->advanced && (scan->states & (scan->states - 1));
}

static int check_stream(struct bl8000_link *link)
{
	const struct bl8000_panel_mode *mode;
	struct bl8000_scan scan = { .link = link };
	bool ready;
	int ret;

	link->step = "clocks";
	ret = bl8000_display_clocked();
	if (ret)
		return ret;
	link->step = "rails";
	ret = check_rails(link);
	if (ret)
		return ret;
	link->step = "timing";
	capture_timing(link);
	mode = video_mode(link);
	if (!mode)
		return -ENOLINK;
	link->step = "scan";
	scan.initial_y = readl(link->rdma + RDMA_OUT_Y);
	if (scan.initial_y == U32_MAX)
		return -EIO;
	ret = readx_poll_timeout(scan_advancing, &scan, ready,
				 ready, 150, 50000);
	if (ret)
		return ret;
	if (!link->mode)
		link->read_only = !!link->mismatch;
	link->mode = mode;
	link->step = link->read_only ? "video-only" : "active";
	return 0;
}

/*
 * +759fd4..+75a00c and +7657c8..+765898. This dedicated, synchronous VM
 * path only accepts DCS display-on/off on VC0. No video stop, raw sysfs
 * packet interface, long payload FIFO or drop to command mode.
 */
static int bl8000_send_vm(void *ctx, bool dcs, const u8 *data, size_t len)
{
	struct bl8000_link *link = ctx;
	void __iomem *regs = link->dsi;
	u32 status, initial, start, packet;
	int ret;

	lockdep_assert_held(&link_lock);
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl_irq_owns_link()) {
		bl_irq_conflict(false);
		return -EBUSY;
	}
#endif
	if (!dcs || len != 1 || !data || (*data != 0x28 && *data != 0x29))
		return -EOPNOTSUPP;
	ret = check_stream(link);
	if (ret)
		return ret;
	if (link->read_only)
		return -EOPNOTSUPP;

	link->step = "vm-busy";
	start = readl(regs + DSI_START);
	if (start & DSI_VM_START)
		return -EBUSY;
	initial = readl(regs + DSI_INTSTA);
	packet = DSI_VM_EN | DSI_VM_VFP | (0x05U << 8) | ((u32)*data << 16);
	writel(packet, regs + DSI_VM_CMD_CON);
	/* INTSTA clears on zero. Preserve unrelated latched events. */
	writel((u32)~DSI_VM_CMD_DONE, regs + DSI_INTSTA);
	link->step = "vm-clear";
	if (readl(regs + DSI_INTSTA) & DSI_VM_CMD_DONE)
		return -EIO;

	link->step = "vm-ack";
	writel(start & ~DSI_VM_START, regs + DSI_START);
	link->submitted = true;
	writel(start | DSI_VM_START, regs + DSI_START);
	ret = readl_poll_timeout(regs + DSI_INTSTA, status,
				 status & DSI_VM_CMD_DONE, 100, 80000);
	writel(readl(regs + DSI_START) & ~DSI_VM_START, regs + DSI_START);
	writel((u32)~DSI_VM_CMD_DONE, regs + DSI_INTSTA);
	if (ret)
		return ret;
	if (status == U32_MAX || (status & ~initial & DSI_STREAM_ERROR))
		return -EIO;
	link->completed++;
	link->step = "active";
	return 0;
}

static const struct bl8000_panel_ops bl8000_active_ops = {
	.write = bl8000_send_vm,
};

/* Called only with PWM at zero and the backlight update lock held. */
int bl8000_dsi_screen(bool on)
{
	struct bl8000_link *link = &lcd;
	int ret = 0;

#ifdef BL8000_PANEL_DCS
	if (bl_panel_manual())
		return bl_panel_screen(on);
#endif
	mutex_lock(&link_lock);
	if (link->state == LINK_UNKNOWN) {
		ret = -EIO;
		goto out;
	}
#ifdef CONFIG_DRM_BL8000_NATIVE
	/* Leave the video stream and VM completion alone during the
	 * native session. The caller already owns the PWM transition. */
	if (bl_irq_owns_link()) {
		bl_irq_conflict(true);
		goto out;
	}
#endif
	if (link->state == LINK_UNAVAILABLE || link->read_only ||
	    !IS_ENABLED(CONFIG_BL8000_DSI_BLANK))
		goto out;
	if (!!on == (link->state == LINK_ON)) {
		/* A failed preflight left PWM dark but did not change DCS. */
		if (on && link->error) {
			ret = check_stream(link);
			link->error = ret;
		}
		goto out;
	}
	link->submitted = false;
	ret = bl8000_panel_display(link->panel, &bl8000_active_ops, link, on);
	link->error = ret;
	if (ret) {
		if (link->submitted)
			link->state = LINK_UNKNOWN;
		pr_err("BL8000 DSI: %s failed (%d), submitted=%d\n",
		       link->step, ret, link->submitted);
	} else {
		link->state = on ? LINK_ON : LINK_OFF;
	}
out:
	mutex_unlock(&link_lock);
	return ret;
}

static ssize_t panel_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	static const char * const states[] = {
		"unavailable", "on", "off", "unknown", "video-only",
	};
	struct bl8000_link *l = &lcd;
	ssize_t ret;

	mutex_lock(&link_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			 "state=%s path=%s stage=%s err=%d vfp=%u table_hz=%u done=%u\n",
			 states[l->state],
#ifdef BL8000_PANEL_DCS
			 bl_panel_manual() && !bl_irq_owns_link() ? "dcs-sleep" :
#endif
			 IS_ENABLED(CONFIG_BL8000_DSI_BLANK) &&
#ifdef CONFIG_DRM_BL8000_NATIVE
			 !bl_irq_owns_link() &&
#endif
			 l->state != LINK_UNAVAILABLE && !l->read_only ?
			 "dsi" : "pwm-only",
			 l->step, l->error, l->last.vfp,
			 l->mode ? l->mode->hz : 0, l->completed);
	mutex_unlock(&link_lock);
	return ret;
}
static struct kobj_attribute panel_attr = __ATTR_RO(panel);

/* Diagnostic reads never clear a latched event or try to start a link. */
static ssize_t stream_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	struct bl8000_link *l = &lcd;
	const struct bl8000_timing *t = &l->last;
	struct bl8000_link now;
	u32 si, ri, low;
	bool live;
	ssize_t ret;

	mutex_lock(&link_lock);
	if (!l->sampled) {
		ret = scnprintf(buf, PAGE_SIZE, "sample=none stage=%s\n",
				l->step);
		goto out;
	}
	live = l->dsi && l->rdma && !bl8000_display_clocked();
	/* Do not label the last command's register snapshot as live. */
	if (live) {
		now = *l;
		capture_timing(&now);
		live = now.last.dsi_int != U32_MAX &&
		       now.last.rdma_int != U32_MAX &&
		       now.last.rdma_min != U32_MAX &&
		       now.last.vfp != U32_MAX;
		if (live)
			t = &now.last;
	}
	si = t->dsi_int;
	ri = t->rdma_int;
	low = t->rdma_min;
	ret = scnprintf(buf, PAGE_SIZE,
			"check=%03x con=%x mode=%x txrx=%x phy=%x ps=%x size=%x vm=%x v=%u,%u,%u,%u hwc=%x,%x,%x rdma=%x dim=%x,%x gmc=%x,%x fifo=%x status=%s low=%x,%x irq0=%x,%x irq=%x,%x added=%x,%x\n",
			l->mismatch, t->con, t->mode, t->txrx, t->phy,
			t->ps, t->size, t->vm, t->vsa, t->vbp, t->vfp, t->vact,
			t->hsa, t->hbp, t->hfp, t->rdma, t->width, t->height,
			t->gmc0, t->gmc1, t->fifo, live ? "live" : "saved",
			l->boot.rdma_min, low, l->boot.dsi_int,
			l->boot.rdma_int, si, ri,
			si & ~l->boot.dsi_int & (u32)DSI_STREAM_ERROR,
			ri & ~l->boot.rdma_int & (u32)RDMA_ERRORS);
out:
	mutex_unlock(&link_lock);
	return ret;
}
static struct kobj_attribute stream_attr = __ATTR_RO(stream);

void __iomem *__init bl8000_map_block(const char *compatible,
				      phys_addr_t expected)
{
	struct device_node *np;
	struct resource res;
	void __iomem *base = IOMEM_ERR_PTR(-ENODEV);

	np = of_find_compatible_node(NULL, NULL, compatible);
	if (np && of_device_is_available(np) &&
	    !of_address_to_resource(np, 0, &res) &&
	    res.start == expected && resource_size(&res) == SZ_4K)
		base = of_io_request_and_map(np, 0, "bl8000-display");
	of_node_put(np);
	return base;
}

void __init bl8000_unmap_block(void __iomem *addr, phys_addr_t base)
{
	if (IS_ERR_OR_NULL(addr))
		return;
	iounmap(addr);
	release_mem_region(base, SZ_4K);
}

int __init bl8000_dsi_adopt(struct kobject *dir, enum bl8000_panel_id id,
			    struct bl8000_video *video)
{
	struct bl8000_link *l = &lcd;
	int ret;

	l->step = "clocks";
	ret = bl8000_display_clocked();
	if (ret)
		goto finish;
	l->step = "gpio";
	l->gpio = syscon_regmap_lookup_by_compatible("mediatek,gpio");
	if (IS_ERR(l->gpio)) {
		ret = PTR_ERR(l->gpio);
		goto finish;
	}
	l->step = "dsi-regs";
	l->dsi = bl8000_map_block("mediatek,mt6877-dsi", BL_DSI_BASE);
	if (IS_ERR(l->dsi)) {
		ret = PTR_ERR(l->dsi);
		goto finish;
	}
	l->step = "rdma-regs";
	l->rdma = bl8000_map_block("mediatek,disp_rdma0", BL_RDMA_BASE);
	if (IS_ERR(l->rdma)) {
		ret = PTR_ERR(l->rdma);
		goto finish;
	}
	l->panel = id;
	ret = check_stream(l);
	if (!ret)
		ret = bl8000_panel_prepare(id, &bl8000_active_ops, l, true);
finish:
	/* A rejected DSI command path still permits read-only diagnostics
	 * of the owned RDMA range. Never lend a failed or released mapping.
	 */
	if (!l->sampled) {
		bl8000_unmap_block(l->dsi, BL_DSI_BASE);
		bl8000_unmap_block(l->rdma, BL_RDMA_BASE);
		l->dsi = l->rdma = NULL;
	} else {
		video->rdma = l->rdma;
		video->confirmed = !ret;
		/* A bandwidth estimate can use an independently matched
		 * vertical timing, never as permission to transmit commands.
		 */
		video->timing = vertical_mode(l);
	}
	if (ret)
		l->mode = NULL;
	else
		l->state = l->read_only ? LINK_VIDEO_ONLY : LINK_ON;
	l->error = ret;
#ifdef BL8000_PANEL_DCS
	if (!ret)
		bl_panel_register(dir);
#endif
	if (sysfs_create_file(dir, &panel_attr.attr))
		pr_warn("BL8000: panel diagnostics unavailable\n");
	if (sysfs_create_file(dir, &stream_attr.attr))
		pr_warn("BL8000: stream diagnostics unavailable\n");
	return ret;
}

#ifdef CONFIG_DRM_BL8000_LK
int bl8000_display_mode(struct drm_display_mode *mode)
{
	const struct bl8000_panel_mode *v = lcd.mode;

	if (!v)
		return -ENOLINK;
	mode->hdisplay = v->hactive;
	mode->hsync_start = mode->hdisplay + v->hfp;
	mode->hsync_end = mode->hsync_start + v->hsa;
	mode->htotal = mode->hsync_end + v->hbp;
	mode->vdisplay = v->vactive;
	mode->vsync_start = mode->vdisplay + v->vfp;
	mode->vsync_end = mode->vsync_start + v->vsa;
	mode->vtotal = mode->vsync_end + v->vbp;
	mode->clock = v->clock_khz;
	mode->vrefresh = v->hz;
	/* LK uses 22/4/22 even on DJ. This clock describes the nominal
	 * software mode, not a PLL measurement or a requested rate change.
	 */
	if ((lcd.boot.hsa & 0xfff) == 8 && (lcd.boot.hbp & 0xfff) == 68 &&
	    (lcd.boot.hfp & 0xfff) == 56 && v->hfp != 22) {
		mode->hsync_start = mode->hdisplay + 22;
		mode->hsync_end = mode->hsync_start + 4;
		mode->htotal = mode->hsync_end + 22;
		mode->clock = DIV_ROUND_CLOSEST(mode->htotal * mode->vtotal *
						v->hz, 1000);
	}
	return 0;
}
#endif

/*
 * ILI7807S LS / DJ, one active video pipe. The mode tables in the Image
 * differ only in the vertical front porch. +758d10..+758dac selects bit
 * zero, +762ca0..+762d90 waits for DSI0 SOF then writes DSI_VFP. The LK
 * fallback uses the earlier guarded CPU write. The native profile must
 * use DSI_CFG0, even for rollback. Neither enters DSI command mode.
 */
struct bl8000_refresh {
	const char *stage;
	const char *rollback;
	int error, recovery;
	int vram_match;
	unsigned int requested, changes;
	bool allowed, submitted, write_ok, switched, blocked, held;
	u32 measured_mhz, failed_mhz;
	u64 at_ns;
};

static DEFINE_MUTEX(refresh_lock);
static struct bl8000_refresh rate = {
	.stage = "inherited",
	.rollback = "none",
	.vram_match = -1,
};

static bool rate_readable(const struct bl8000_timing *t)
{
	return t->con != U32_MAX && t->mode != U32_MAX &&
	       t->vfp != U32_MAX && t->dsi_int != U32_MAX &&
	       t->rdma_int != U32_MAX && t->rdma_min != U32_MAX &&
	       t->rdma != U32_MAX && t->vm != U32_MAX;
}

static int rate_read(struct bl8000_link *l, struct bl8000_timing *t)
{
	struct bl8000_link sample;
	int ret;

	lockdep_assert_held(&link_lock);
	if (!l->sampled || !l->dsi || !l->rdma || IS_ERR_OR_NULL(l->gpio))
		return -ENOLINK;
	ret = bl8000_display_clocked();
	if (ret)
		return ret;
	sample = *l;
	capture_timing(&sample);
	*t = sample.last;
	return rate_readable(t) ? 0 : -EIO;
}

static bool rate_fault(const struct bl8000_timing *t)
{
	return (t->rdma_int & RDMA_ERRORS) || (t->dsi_int & DSI_STREAM_ERROR);
}

static bool rate_pair(const struct bl8000_panel_mode *a,
		      const struct bl8000_panel_mode *b)
{
	return a && b && a->hactive == 1080 && a->vactive == 2460 &&
	       a->vsa == 2 && a->vbp == 38 && a->data_rate_mbps == 876 &&
	       b->clock_khz == a->clock_khz && b->hactive == a->hactive &&
	       b->hfp == a->hfp && b->hsa == a->hsa && b->hbp == a->hbp &&
	       b->vactive == a->vactive && b->vsa == a->vsa &&
	       b->vbp == a->vbp && b->data_rate_mbps == a->data_rate_mbps;
}

static bool video_signature(const struct bl8000_link *l,
			    const struct bl8000_timing *t, bool allow_off)
{
	const struct bl8000_timing *b = &l->boot;

	if (!l->mode || l->error || b->vfp != 40 || b->vsa != 2 ||
	    b->vbp != 38 || b->vact != 2460)
		return false;
	if (l->read_only) {
		/* Exact LK video handoff from the bench. The missing EN
		 * bit still forbids all DCS commands, including display off.
		 */
		if (l->state != LINK_VIDEO_ONLY ||
		    l->mismatch != NO_DSI_ENABLE ||
		    b->con != BIT(24) || b->mode != 2 ||
		    b->txrx != 0x1003c || b->phy != 0x1f1f01 ||
		    b->ps != 0x2c050438 || b->size != 0x099c0168 ||
		    b->hsa != 8 || b->hbp != 68 || b->hfp != 56 ||
		    b->vm != 0x21 || t->vm != b->vm)
			return false;
	} else if (l->mismatch || (l->state != LINK_ON &&
		   (!allow_off || l->state != LINK_OFF))) {
		return false;
	}
	return t->con == b->con && t->mode == b->mode &&
	       t->txrx == b->txrx && t->phy == b->phy &&
	       t->ps == b->ps && t->size == b->size &&
	       t->vsa == b->vsa && t->vbp == b->vbp &&
	       t->vact == b->vact && t->hsa == b->hsa &&
	       t->hbp == b->hbp && t->hfp == b->hfp &&
	       (t->vm & (DSI_VM_EN | DSI_VM_VFP)) ==
		       (DSI_VM_EN | DSI_VM_VFP) &&
	       (t->rdma & 0x13) == 1 && t->width == b->width &&
	       t->height == b->height && t->gmc0 == b->gmc0 &&
	       t->gmc1 == b->gmc1 && t->fifo == b->fifo;
}

static bool rate_signature(const struct bl8000_link *l,
			   const struct bl8000_timing *t)
{
	return video_signature(l, t, false);
}

static int rate_guard(struct bl8000_link *l,
		      const struct bl8000_panel_mode *m, bool restore)
{
	struct bl8000_timing t;
	int ret;

	ret = bl8000_rate_planes_check();
	if (!ret)
		ret = rate_read(l, &t);
	if (!ret)
		ret = check_rails(l);
	if (ret)
		return ret;
	if (!rate_signature(l, &t) || t.vfp != m->vfp)
		return -ESTALE;
	if (!restore && rate_fault(&t))
		return -EIO;
	if (readl(l->dsi + DSI_START) & DSI_VM_START)
		return -EBUSY;
	return 0;
}

/*
 * Observe four fresh high-to-low crossings, each with moving pixels.
 * OUT_Y may remain at zero or at the last row through vertical blanking.
 * Use an early active row and reject missed frames and stale samples.
 * On the last crossing return the sampled row for the guarded write.
 */
static int observe_rate(struct bl8000_link *l,
			const struct bl8000_panel_mode *m, u32 *row,
			struct bl8000_refresh *sample)
{
	ktime_t start = ktime_get();
	u32 prev = 0, first = 0, last = 0, last_us = 0, states = 0;
	unsigned int i, count = 0;
	bool high = false, uneven = false;

	sample->measured_mhz = 0;
	sample->at_ns = 0;
	for (i = 0; i < 1600; i++) {
		u32 state, y;
		u64 sample_ns;
		s64 us;
		int ret;

		ret = bl8000_display_clocked();
		if (ret)
			return ret;
		/* A preemption after the row read must not renew its age. */
		sample_ns = ktime_get_boot_ns();
		state = readl(l->dsi + DSI_VM_STATE);
		y = readl(l->rdma + RDMA_OUT_Y);
		us = ktime_us_delta(ktime_get(), start);
		if (state == U32_MAX || y > 2460)
			return -EIO;
		if (us < 0 || us > 105000)
			break;
		if (us - last_us > 1100)
			return -EAGAIN;
		last_us = us;
		state &= 0xff;
		if (state && !(state & (state - 1)))
			states |= state;
		if (y >= 1845)
			high = true;
		if (high && prev > 0 && prev < y && y >= 32 && y < 615) {
			high = false;
			if (!count)
				first = us;
			else if (us - last < 6000 || us - last > 21000)
				return -EAGAIN;
			else if ((us - last) * m->hz < 930000 ||
				 (us - last) * m->hz > 1070000)
				uneven = true;
			if (++count == 4) {
				if (!(states & (states - 1)))
					return -ENOLINK;
				sample->measured_mhz = 3000000000U / (us - first);
				sample->at_ns = sample_ns;
				*row = y;
				if (uneven ||
				    sample->measured_mhz < m->hz * 950U ||
				    sample->measured_mhz > m->hz * 1050U)
					return -ERANGE;
				return 0;
			}
			last = us;
		}
		prev = y;
		usleep_range(70, 120);
	}
	return -ETIMEDOUT;
}

static int rate_measure(struct bl8000_link *l,
			const struct bl8000_panel_mode *m, u32 *row)
{
	return observe_rate(l, m, row, &rate);
}

#ifdef CONFIG_DRM_BL8000_NATIVE
#include "bl8000-vfp.inc"
#endif

/* Only DSI_VFP is writable. The masked section has no polls or sleeps. */
static int rate_write(struct bl8000_link *l, u32 row,
		      const struct bl8000_panel_mode *old,
		      const struct bl8000_panel_mode *next, bool undo)
{
	struct bl8000_link sample = *l;
	unsigned long flags;
	u32 y, vfp;
	int ret;

#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl8000_native_requested())
		return rate_gce_write(l, old, next, undo);
#endif
	/* The first bandwidth sample predates the four frame crossings.
	 * Recheck the target before each actual store, including rollback.
	 * The controller lock is sleepable. A slow read expires this row.
	 * Preserve the original failure stage on an automatic rollback.
	 */
	if (!rate.submitted)
		rate.stage = "bandwidth-final";
	ret = bl8000_rate_bandwidth(next);
	if (ret)
		return ret;
	if (!rate.submitted)
		rate.stage = "window";
	if (ktime_get_boot_ns() - rate.at_ns >= 1000 * NSEC_PER_USEC)
		return -EAGAIN;
	/* Revalidate power and the MM route after the sleepable check. */
	ret = rate_guard(l, old, undo);
	if (ret)
		return ret;
	if (!rate.submitted) {
		rate.stage = "write";
		rate.allowed = true;
	}
	/* At least two row periods, without masking IRQs. */
	udelay(8);
	local_irq_save(flags);
	capture_timing(&sample);
	y = readl(l->rdma + RDMA_OUT_Y);
	vfp = sample.last.vfp;
	ret = -EAGAIN;
	if (y > row && y < 615 && vfp == old->vfp &&
	    ktime_get_boot_ns() - rate.at_ns < 1000 * NSEC_PER_USEC &&
	    rate_readable(&sample.last) &&
	    rate_signature(l, &sample.last) &&
	    !(readl(l->dsi + DSI_START) & DSI_VM_START) &&
	    (undo || !rate_fault(&sample.last))) {
		rate.submitted = true;
		rate.measured_mhz = 0;
		rate.at_ns = 0;
		writel(next->vfp, l->dsi + DSI_VFP);
		vfp = readl(l->dsi + DSI_VFP);
		/* Some controllers expose the new value at the next SOF. */
		ret = vfp == next->vfp || vfp == old->vfp ? 0 : -EIO;
	}
	local_irq_restore(flags);
	return ret;
}

static int rate_confirm(struct bl8000_link *l,
			const struct bl8000_panel_mode *m, bool undo)
{
	u32 row;
	int ret;

	/* Skip the frame in flight, even for the slowest target. */
	msleep(25);
	ret = rate_guard(l, m, undo);
	if (ret)
		return ret;
	if (!undo)
		rate.write_ok = true;
	ret = rate_measure(l, m, &row);
	if (!ret)
		ret = rate_guard(l, m, undo);
	return ret;
}

/* Roll back only the original pair and only while the old route is still
 * advancing. A lost write acknowledgment may leave either value latched.
 * No second attempt is made on an unrecognised route or stopped link.
 */
static int rate_undo(struct bl8000_link *l,
		     const struct bl8000_panel_mode *old,
		     const struct bl8000_panel_mode *next)
{
	struct bl8000_timing t;
	u32 row;
	int ret;

	msleep(25);
	ret = rate_read(l, &t);
	if (ret)
		return ret;
	if (t.vfp == old->vfp)
		return rate_confirm(l, old, true);
	ret = rate_guard(l, next, true);
	if (ret)
		return ret;
	ret = rate_measure(l, next, &row);
	/* A wrong period can be the very reason we are restoring. */
	if (ret && ret != -ERANGE)
		return ret;
	ret = rate_write(l, row, next, old, true);
	if (ret)
		return ret;
	return rate_confirm(l, old, true);
}

static int rate_change(struct bl8000_link *l,
		       const struct bl8000_panel_mode *next, bool restore)
{
	const struct bl8000_panel_mode *old = l->mode;
	u32 row;
	int ret;

	lockdep_assert_held(&refresh_lock);
	lockdep_assert_held(&link_lock);
	rate.stage = "profile";
	if (!rate_pair(old, next))
		return -EINVAL;
	rate.stage = "source";
	ret = rate_guard(l, old, restore || !rate.requested);
	if (ret)
		return ret;
	if (old != next) {
		rate.stage = "bandwidth";
		ret = bl8000_rate_bandwidth(next);
		if (ret)
			return ret;
	}
	rate.stage = "measure";
	ret = rate_measure(l, old, &row);
	if (ret)
		return ret;
	if (old == next) {
		ret = rate_guard(l, old, restore || !rate.requested);
		if (!ret && !rate.requested) {
			int match;

			rate.stage = "vram";
			match = bl8000_console_match();
			if (match < 0)
				return match;
			ret = rate_guard(l, old, true);
			if (ret)
				return ret;
			rate.vram_match = match;
			if (!match)
				return -EIO;
		}
		if (!ret)
			rate.stage = "measured";
		return ret;
	}

	ret = rate_write(l, row, old, next, restore);
	if (!ret) {
		rate.stage = "verify";
		ret = rate_confirm(l, next, restore);
	}
	if (ret) {
		if (!rate.submitted && !rate.held)
			return ret;
		rate.failed_mhz = rate.measured_mhz;
		rate.measured_mhz = 0;
		rate.at_ns = 0;
		rate.recovery = rate.held ? -EBUSY : rate_undo(l, old, next);
		if (rate.recovery) {
			rate.blocked = true;
			rate.rollback = "failed";
			rate.measured_mhz = 0;
			rate.at_ns = 0;
			l->mode = NULL;
			/* PWM-only operation is independent of DCS. */
			if (!l->read_only)
				l->state = LINK_UNKNOWN;
			l->step = "rate-unconfirmed";
			l->error = rate.recovery;
		} else {
			rate.rollback = "ok";
			l->last.vfp = old->vfp;
		}
		return ret;
	}
	l->mode = next;
	l->last.vfp = next->vfp;
	rate.changes++;
	rate.write_ok = true;
	rate.switched = true;
	rate.stage = restore ? "restored" : "verified";
	return 0;
}

static int rate_execute(unsigned int hz, bool restore)
{
	struct bl8000_link *l = &lcd;
	const struct bl8000_panel_mode *next;
	int ret = 0;
#ifdef CONFIG_DRM_BL8000_LK
	int publish;
#endif

	rate.stage = "kms";
#ifdef CONFIG_DRM_BL8000_LK
	ret = bl8000_kms_rate_begin();
	if (ret)
		return ret;
#endif
	rate.stage = "light";
#ifdef CONFIG_BACKLIGHT_BL8000
	ret = bl8000_light_begin();
#else
	ret = -EOPNOTSUPP;
#endif
	if (ret)
		goto kms;
	rate.stage = "console";
	ret = bl8000_console_begin();
	if (ret)
		goto light;
	mutex_lock(&link_lock);
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl_irq_owns_link()) {
		bl_irq_conflict(false);
		rate.stage = "native-irq";
		ret = -EBUSY;
		goto unlock;
	}
#endif
	rate.stage = "handoff";
	ret = -ENOLINK;
	if (!l->mode)
		goto unlock;
	next = hz ? bl8000_panel_get_mode(l->panel, hz) : l->mode;
	rate.stage = "planes";
	ret = bl8000_rate_planes_begin(l->mode->hz);
	if (ret)
		goto unlock;
	ret = rate_change(l, next, restore);
	bl8000_rate_planes_end(l->mode ? l->mode->hz : 0);
unlock:
	mutex_unlock(&link_lock);
	bl8000_console_end();
light:
#ifdef CONFIG_BACKLIGHT_BL8000
	bl8000_light_end();
#endif
kms:
#ifdef CONFIG_DRM_BL8000_LK
	publish = bl8000_kms_rate_end(rate.switched, rate.blocked);
	if (publish && !ret) {
		rate.stage = "kms-publish";
		rate.blocked = true;
		ret = publish;
	}
#endif
	return ret;
}

static ssize_t refresh_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	unsigned int hz;
	bool restore = false;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || count > 8 || memchr(buf, 0, count))
		return -EINVAL;
	if (sysfs_streq(buf, "measure"))
		hz = 0;
	else if (sysfs_streq(buf, "restore")) {
		/* Only a confirmed 120 Hz handoff can arm this interface. */
		hz = 120;
		restore = true;
	} else if (sysfs_streq(buf, "60"))
		hz = 60;
	else if (sysfs_streq(buf, "90"))
		hz = 90;
	else if (sysfs_streq(buf, "120"))
		hz = 120;
	else
		return -EINVAL;
	if (!mutex_trylock(&refresh_lock))
		return -EBUSY;
	if (rate.blocked) {
		mutex_unlock(&refresh_lock);
		return -EIO;
	}
	rate = (struct bl8000_refresh){
		.requested = hz,
		.changes = rate.changes,
		.rollback = "none",
		.vram_match = -1,
	};
	ret = rate_execute(hz, restore);
	rate.error = ret;
	mutex_unlock(&refresh_lock);
	return ret ? ret : (ssize_t)count;
}

/* Short, passive monitor snapshot. The IRQ flags are sticky indicators
 * (+725d00..+725e2c, +766180..+766294), not counters. Never clear them.
 */
static ssize_t refresh_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	struct bl8000_link *l = &lcd, snapshot;
	const struct bl8000_panel_mode *observed = NULL, *boot;
	struct bl8000_timing t = { };
	bool eligible = false;
	ssize_t n;
	int ret;

	if (!mutex_trylock(&refresh_lock))
		goto busy;
	if (!mutex_trylock(&link_lock)) {
		mutex_unlock(&refresh_lock);
		goto busy;
	}
	snapshot = *l;
	snapshot.last = l->boot;
	boot = vertical_mode(&snapshot);
	ret = rate_read(l, &t);
	if (!ret) {
		snapshot.last = t;
		observed = vertical_mode(&snapshot);
		eligible = observed && observed == l->mode && !rate.blocked &&
			   rate_signature(l, &t) && !rate_fault(&t);
#ifdef CONFIG_DRM_BL8000_NATIVE
		if (bl_irq_owns_link())
			eligible = false;
#endif
	}
	n = scnprintf(buf, PAGE_SIZE,
		      "available=%u hz=%u boot_hz=%u vfp=%u measured_mhz=%u stage=%s error=%d blocked=%u changes=%u requested=%u submitted=%u write_ok=%u switched=%u rollback=%s recovery=%d failed_mhz=%u at_ms=%llu live=%u read_err=%d eligible=%u applied_hz=%u vram_match=%d allowed=%u ",
		      !!observed, observed ? observed->hz : 0,
		      boot ? boot->hz : 0, ret ? 0 : t.vfp, rate.measured_mhz,
		      rate.stage, rate.error, rate.blocked, rate.changes,
		      rate.requested, rate.submitted, rate.write_ok,
		      rate.switched, rate.rollback, rate.recovery,
		      rate.failed_mhz,
		      (unsigned long long)(rate.at_ns / NSEC_PER_MSEC),
		      !ret, ret, eligible, l->mode ? l->mode->hz : 0,
		      ret || !observed || observed != l->mode ?
		      -1 : rate.vram_match, rate.allowed);
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl8000_native_requested())
		n += scnprintf(buf + n, PAGE_SIZE - n, "backend=gce6 held=%u ", rate.held);
#endif
	if (!ret)
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "rdma_uf=%u rdma_abnormal=%u dsi_uf=%u dsi_relay=%u fifo_min=%u\n",
			       !!(t.rdma_int & BIT(4)), !!(t.rdma_int & BIT(3)),
			       !!(t.dsi_int & BIT(12)), !!(t.dsi_int & BIT(14)),
			       t.rdma_min);
	else
		n += scnprintf(buf + n, PAGE_SIZE - n, "flags=unavailable\n");
	mutex_unlock(&link_lock);
	mutex_unlock(&refresh_lock);
	return n;
busy:
	return scnprintf(buf, PAGE_SIZE,
			 "available=0 live=0 stage=busy read_err=%d vram_match=-1\n",
			 -EBUSY);
}

#ifdef CONFIG_DRM_BL8000_NATIVE
#include "bl8000-dsi-irq.inc"
#endif

static struct kobj_attribute refresh_attr =
	__ATTR(refresh, 0600, refresh_show, refresh_store);

void __init bl8000_refresh_register(struct kobject *dir)
{
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (sysfs_create_file(dir, &dsi_irq_attr.attr))
		pr_warn("BL8000: DSI frame diagnostics unavailable\n");
#endif
	if (sysfs_create_file(dir, &refresh_attr.attr))
		pr_warn("BL8000: manual display rate unavailable\n");
}

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/*
 * Retained video only. The factory mtk_output_dsi_disable() also knows
 * how to stop video, enter ULPS and power down the DSI host. LK can leave
 * DSI_CON[1] clear on a working stream. Neither enabling that bit nor
 * guessing the cold state of the DSC encoder is a valid resume sequence.
 */
static int retained_timing(struct bl8000_link *l, struct bl8000_timing *t)
{
	int ret;

	ret = bl8000_rate_planes_check();
	if (!ret)
		ret = rate_read(l, t);
	if (!ret)
		ret = check_rails(l);
	if (ret)
		return ret;
	/* A DCS-blanked, still scanning panel must remain blanked. */
	if (!video_signature(l, t, true) || t->vfp != l->mode->vfp)
		return -ESTALE;
	if (readl(l->dsi + DSI_START) & DSI_VM_START)
		return -EBUSY;
	return 0;
}

static int retention_sample(struct bl8000_link *l,
			    struct bl8000_pm_video *sample,
			    const struct bl8000_pm_video *before)
{
	struct bl8000_refresh observation = { };
	struct bl8000_timing t;
	u32 row, vm;
	int ret;

	ret = retained_timing(l, &t);
	if (ret)
		return ret;
	sample->vfp = t.vfp;
	sample->hz = l->mode->hz;
	sample->vm = vm = t.vm;
	sample->state = l->state;
	if (before && (sample->vfp != before->vfp || sample->hz != before->hz ||
		       vm != before->vm || sample->state != before->state))
		return -ESTALE;

	/* Never change the last manual refresh report or clear sticky IRQs. */
	ret = observe_rate(l, l->mode, &row, &observation);
	sample->measured_mhz = observation.measured_mhz;
	if (ret)
		return ret;
	ret = bl8000_rate_bandwidth(l->mode);
	if (ret)
		return ret;
	ret = retained_timing(l, &t);
	if (ret)
		return ret;
	if (vm != t.vm)
		return -ESTALE;

	sample->dsi_irq = t.dsi_int & DSI_STREAM_ERROR;
	sample->rdma_irq = t.rdma_int & RDMA_ERRORS;
	if (t.rdma & BIT(0))
		sample->keep |= BL8000_KEEP_RDMA;
	if ((t.mode & 3) && sample->measured_mhz)
		sample->keep |= BL8000_KEEP_VIDEO;
	if (l->read_only || !bl8000_active_ops.control ||
	    !bl8000_active_ops.bias_write)
		sample->keep |= BL8000_KEEP_PANEL;
	return 0;
}

int bl8000_dsi_retention(struct bl8000_pm_video *sample,
			 const struct bl8000_pm_video *before)
{
	struct bl8000_link *l = &lcd;
	int attempt, ret = -ENOLINK;

	if (!mutex_trylock(&refresh_lock))
		return -EBUSY;
	mutex_lock(&link_lock);
#ifdef CONFIG_DRM_BL8000_NATIVE
	if (bl_irq_owns_link()) {
		bl_irq_conflict(false);
		ret = -EBUSY;
		goto out;
	}
#endif
	if (!l->mode || rate.blocked ||
	    bl8000_panel_get_mode(l->panel, l->mode->hz) != l->mode ||
	    (l->panel != BL8000_PANEL_DJ && l->panel != BL8000_PANEL_LS))
		goto out;
	ret = bl8000_rate_planes_begin(l->mode->hz);
	if (ret)
		goto out;
	/* A burst of resume IRQs can disqualify a cadence sample. Allow
	 * two fresh observations at wake and one retry at entry. A bad
	 * route, changed timing or lost power always stops immediately.
	 */
	for (attempt = 0; attempt < (before ? 3 : 2); attempt++) {
		if (attempt)
			usleep_range(2000, 2500);
		*sample = (struct bl8000_pm_video){ };
		ret = retention_sample(l, sample, before);
		if (ret != -EAGAIN && ret != -ERANGE)
			break;
	}
	bl8000_rate_planes_end(l->mode->hz);
out:
	mutex_unlock(&link_lock);
	mutex_unlock(&refresh_lock);
	return ret;
}
#endif

#ifdef CONFIG_DRM_BL8000_NATIVE
/* scan_lock prevents a concurrent refresh transaction. link_lock also
 * covers panel commands that only take the narrower DSI lock. */
unsigned int bl8000_native_rate_hz(void)
{
	unsigned int hz;

	mutex_lock(&link_lock);
	hz = lcd.mode && !rate.blocked && !bl8000_native_panel_dark() ?
	     lcd.mode->hz : 0;
	mutex_unlock(&link_lock);
	return hz;
}

int bl8000_native_link(unsigned int hz)
{
	struct bl8000_link *l = &lcd;
	struct bl8000_timing t;
	int ret = -ESTALE;

	mutex_lock(&link_lock);
	if (bl8000_native_panel_dark()) {
		ret = -EHOSTDOWN;
		goto out;
	}
	if (!l->mode || rate.blocked || !hz || l->mode->hz != hz ||
	    bl8000_panel_get_mode(l->panel, hz) != l->mode)
		goto out;
	ret = rate_read(l, &t);
	if (!ret)
		ret = check_rails(l);
	if (!ret && (!rate_signature(l, &t) || t.vfp != l->mode->vfp))
		ret = -ESTALE;
	if (!ret && rate_fault(&t))
		ret = -EIO;
	if (!ret && (readl(l->dsi + DSI_START) & DSI_VM_START))
		ret = -EBUSY;
out:
	mutex_unlock(&link_lock);
	return ret;
}
#endif

#ifdef BL8000_PANEL_DCS
#include <linux/soc/mediatek/bl8000-gce.h>
#include "bl8000-panel-sleep.inc"
#endif

/* A failed preflight before any panel packet leaves the panel awake, so
 * the backlight may be restored. Once a packet was submitted, the panel
 * state is ambiguous and the caller must keep PWM dark.
 */
bool bl8000_dsi_screen_off_safe(void)
{
	bool safe = false;

#ifdef BL8000_PANEL_DCS
	if (bl_panel_manual()) {
		mutex_lock(&link_lock);
		safe = !panel_pm.blocked && !panel_pm.asleep &&
		       !panel_pm.cleanup;
		mutex_unlock(&link_lock);
	}
#endif
	return safe;
}
