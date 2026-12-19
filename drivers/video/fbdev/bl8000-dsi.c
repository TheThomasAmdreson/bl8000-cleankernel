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

#include "bl8000-panel.h"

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
#define DSI_VSA			0x020
#define DSI_VBP			0x024
#define DSI_VFP			0x028
#define DSI_VACT		0x02c
#define DSI_PHY_LCCON		0x104
#define DSI_VM_CMD_CON		0x130
#define DSI_VM_EN		BIT(0)
#define DSI_VM_VFP		BIT(5)
#define DSI_VM_STATE		0x164
#define RDMA_GLOBAL_CON		0x010
#define RDMA_OUT_Y		0x12c

enum link_state {
	LINK_UNAVAILABLE,
	LINK_ON,
	LINK_OFF,
	LINK_UNKNOWN,
};

struct bl8000_link {
	void __iomem *dsi;
	void __iomem *rdma;
	struct regmap *gpio;
	enum bl8000_panel_id panel;
	const struct bl8000_panel_mode *mode;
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

/* Vertical register layout from +0x75ec9c..+0x75ed60. Do not equate LK's
 * fallback fps field with a measured refresh rate.
 */
static const struct bl8000_panel_mode *
video_mode(struct bl8000_link *link)
{
	static const u16 rates[] = { 60, 90, 120 };
	void __iomem *regs = link->dsi;
	const struct bl8000_panel_mode *mode;
	u32 vfp;
	unsigned int i;

	if ((readl(regs + DSI_CON) & (BIT(0) | BIT(1) | BIT(4))) != BIT(1) ||
	    (readl(regs + DSI_MODE) & 3) != 2 ||
	    (readl(regs + DSI_TXRX) & 0x3f) != 0x3c ||
	    (readl(regs + DSI_PHY_LCCON) & 3) != 1 ||
	    !(readl(link->rdma + RDMA_GLOBAL_CON) & BIT(0)))
		return NULL;

	vfp = readl(regs + DSI_VFP);
	for (i = 0; i < ARRAY_SIZE(rates); i++) {
		mode = bl8000_panel_get_mode(link->panel, rates[i]);
		if (mode && mode->vfp == vfp &&
		    mode->vsa == readl(regs + DSI_VSA) &&
		    mode->vbp == readl(regs + DSI_VBP) &&
		    mode->vactive == readl(regs + DSI_VACT))
			return mode;
	}
	return NULL;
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
	mode = video_mode(link);
	if (!mode || (link->mode && link->mode != mode))
		return -ENOLINK;
	link->step = "scan";
	scan.initial_y = readl(link->rdma + RDMA_OUT_Y);
	if (scan.initial_y == U32_MAX)
		return -EIO;
	ret = readx_poll_timeout(scan_advancing, &scan, ready,
				 ready, 150, 50000);
	if (ret)
		return ret;
	link->mode = mode;
	link->step = "active";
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
	if (link->state == LINK_UNAVAILABLE ||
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
		"unavailable", "on", "off", "unknown",
	};
	struct bl8000_link *l = &lcd;
	ssize_t ret;

	mutex_lock(&link_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			 "state=%s path=%s stage=%s err=%d vfp=%u table_hz=%u done=%u\n",
			 states[l->state],
			 IS_ENABLED(CONFIG_BL8000_DSI_BLANK) &&
			 l->state != LINK_UNAVAILABLE ? "dsi" : "pwm-only",
			 l->step, l->error, l->mode ? l->mode->vfp : 0,
			 l->mode ? l->mode->hz : 0, l->completed);
	mutex_unlock(&link_lock);
	return ret;
}
static struct kobj_attribute panel_attr = __ATTR_RO(panel);

static void __iomem *__init map_display_block(const char *compatible,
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

static void __init release_display_block(void __iomem *addr, phys_addr_t base)
{
	if (IS_ERR_OR_NULL(addr))
		return;
	iounmap(addr);
	release_mem_region(base, SZ_4K);
}

int __init bl8000_dsi_adopt(struct kobject *dir, enum bl8000_panel_id id)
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
	l->dsi = map_display_block("mediatek,mt6877-dsi", BL_DSI_BASE);
	if (IS_ERR(l->dsi)) {
		ret = PTR_ERR(l->dsi);
		goto finish;
	}
	l->step = "rdma-regs";
	l->rdma = map_display_block("mediatek,disp_rdma0", BL_RDMA_BASE);
	if (IS_ERR(l->rdma)) {
		ret = PTR_ERR(l->rdma);
		goto finish;
	}
	l->panel = id;
	ret = check_stream(l);
	if (!ret)
		ret = bl8000_panel_prepare(id, &bl8000_active_ops, l, true);
finish:
	if (ret) {
		release_display_block(l->dsi, BL_DSI_BASE);
		release_display_block(l->rdma, BL_RDMA_BASE);
		l->dsi = l->rdma = NULL;
		l->mode = NULL;
	} else {
		l->state = LINK_ON;
	}
	l->error = ret;
	if (sysfs_create_file(dir, &panel_attr.attr))
		pr_warn("BL8000: panel diagnostics unavailable\n");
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
	return 0;
}
#endif
