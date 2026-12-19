// SPDX-License-Identifier: GPL-2.0-only
/* Main ILI7807S video-mode handoff, BL8000 Image +759df8, +7657c8. */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/sysfs.h>

#ifdef CONFIG_DRM_BL8000_LK
#include <drm/drm_modes.h>
#endif

#include "bl8000-scanout.h"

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
 * signature, then verify both counters. Never enable DCS on this path.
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

	mutex_lock(&link_lock);
	if (link->state == LINK_UNKNOWN) {
		ret = -EIO;
		goto out;
	}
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
			 IS_ENABLED(CONFIG_BL8000_DSI_BLANK) &&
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
	si = live ? readl(l->dsi + DSI_INTSTA) : t->dsi_int;
	ri = live ? readl(l->rdma + RDMA_INTSTA) : t->rdma_int;
	low = live ? readl(l->rdma + RDMA_FIFO_MIN) : t->rdma_min;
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
