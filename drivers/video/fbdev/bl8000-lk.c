// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 main display. See Documentation/bl8000/display-handoff.rst.
 * Keep the active hardware pipeline and give fbdev its own bounded shadow.
 */
#include <linux/bitmap.h>
#include <linux/capability.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/console.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/initrd.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mfd/syscon.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_graph.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/sysfs.h>
#include <linux/suspend.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <asm/cacheflush.h>
#include <asm/sections.h>
#include <dt-bindings/clock/mt6877-clk.h>

#include "bl8000-layout.h"
#include "bl8000-scanout.h"
#ifdef CONFIG_DRM_BL8000_NATIVE
#include "bl8000-native-layout.h"
#endif

#define BL_PG_MASK		BIT(18)
#define BL_UPDATE_MS		40

struct bl8000_fb {
	struct bl8000_layout layout;
	struct fb_info *info;
	struct kobject *dir;
	bool kms_front;
	struct file *preview;
	unsigned int previews;
	unsigned int preview_match;
	bool connected;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	bool restoring_kms;
#endif
	bool first_frame;
	u8 *staging;
	unsigned int deferred;
	unsigned int kms_copies;
	int kms_error;
	struct fb_deferred_io defio;
	struct delayed_work copy;
	spinlock_t dirty_lock;
	DECLARE_BITMAP(rows, BL_HEIGHT);
	u32 palette[16];
	u8 *vram;
	struct clk *domain;
	struct clk *gates[CLK_MM_NR_CLK];
	struct clk *pwm;
	unsigned long held;
	struct regmap *spm;
	const char *step;
	int link;
	int result;
};

/* Process context only. fbcon notifies the worker from atomic contexts. */
static DEFINE_MUTEX(scan_lock);

/* Single built-in owner. No bind/unbind or hot removal of this boot display. */
static struct bl8000_fb main_fb = {
	.step = "pending",
	.link = -EPROBE_DEFER,
};

int bl8000_display_ready(void)
{
	/* Paired with publication of the checked pipeline in bl8000_init. */
	return smp_load_acquire(&main_fb.link);
}

#ifdef CONFIG_SND_SOC_AW88394
/* Factory DT 2689..2706, 5772, 7230..7252, 8062 and 8076. GPIO107 is
 * also a tiny-panel PWM and an alternate full-size panel enable. The
 * board has no tiny-panel driver. Never switch its mux or either rail
 * on behalf of the amplifier, even if the main display is blanked.
 */
int bl8000_pa_panel_permit(void)
{
	static const struct {
		u16 offset;
		u32 mask, expected;
	} pins[] = {
		{ 0x3d0, GENMASK(15, 12), 0 }, /* 107 in GPIO mode */
		{ 0x410, GENMASK(11, 8), 0 },  /* tiny BL supply, GPIO138 */
		{ 0x040, BIT(10), BIT(10) }, { 0x140, BIT(10), 0 },
		{ 0x440, GENMASK(19, 16), 0 }, /* tiny 3V3, GPIO164 */
		{ 0x050, BIT(4), BIT(4) }, { 0x150, BIT(4), 0 },
	};
	struct device_node *node;
	struct resource res;
	struct regmap *map;
	unsigned int i, value;
	int ret;

	if (bl8000_display_ready() || !smp_load_acquire(&main_fb.connected) ||
	    (main_fb.layout.panel != BL8000_PANEL_DJ &&
	     main_fb.layout.panel != BL8000_PANEL_LS))
		return -ENODEV;
	node = of_find_node_by_path("/i2c6@11f00000/gate_ic@11");
	ret = node && !of_device_is_available(node) ? 0 : -EBUSY;
	of_node_put(node);
	if (ret)
		return ret;
	node = of_find_compatible_node(NULL, NULL, "mediatek,gpio");
	if (!node)
		return -ENODEV;
	if (!of_device_is_available(node) || of_address_to_resource(node, 0, &res) ||
	    res.start != 0x10005000 || resource_size(&res) != SZ_4K) {
		of_node_put(node);
		return -ENODEV;
	}
	map = syscon_node_to_regmap(node);
	of_node_put(node);
	if (IS_ERR(map))
		return PTR_ERR(map);
	for (i = 0; i < ARRAY_SIZE(pins); ++i) {
		ret = regmap_read(map, pins[i].offset, &value);
		if (ret || (value & pins[i].mask) != pins[i].expected)
			return ret ?: -EBUSY;
	}
	return 0;
}
#endif

static const char *panel_name(enum bl8000_panel_id panel)
{
	switch (panel) {
	case BL8000_PANEL_LS:
		return "LS";
	case BL8000_PANEL_DJ:
		return "DJ";
	default:
		return "unknown";
	}
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	struct bl8000_fb *fb = &main_fb;
	ssize_t ret;

	mutex_lock(&scan_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			"stage=%s result=%d link=%d panel=%s fps100=%u vram=%u gates=%08lx kms_front=%u kms_copies=%u kms_error=%d preview=%d shows=%u match=%x first=%d deferred=%u\n",
			fb->step, fb->result, bl8000_display_ready(),
			panel_name(fb->layout.panel),
			fb->layout.fps100, fb->layout.size, fb->held,
			fb->kms_front, fb->kms_copies, fb->kms_error,
			!!fb->preview, fb->previews, fb->preview_match,
			fb->first_frame, fb->deferred);
	mutex_unlock(&scan_lock);
	return ret;
}

static struct kobj_attribute status_attr = __ATTR_RO(status);

int bl8000_console_begin(void)
{
	struct bl8000_fb *fb = &main_fb;
	int ret;

	/* Paired with publishing the initial scanout in bl8000_connect. */
	if (!smp_load_acquire(&fb->connected))
		return -ENODEV;
	if (!mutex_trylock(&scan_lock))
		return -EBUSY;
	if (fb->result || !fb->info || !fb->first_frame)
		ret = -ENOLINK;
	else if (fb->kms_front || fb->preview)
		ret = -EBUSY;
	else
		return 0;
	mutex_unlock(&scan_lock);
	return ret;
}

/* CPU view of the last copy only, never a read of the panel or the
 * changing fbcon shadow. Skip the invisible eight pixels of row padding.
 * This relatively long check is reserved for an explicit measurement.
 */
static int bl8000_frame_match(bool allow_kms)
{
	struct bl8000_fb *fb = &main_fb;
	unsigned int slots = bl8000_scanout_slots();
	unsigned int offset, row;

	lockdep_assert_held(&scan_lock);
	if (!fb->vram || !fb->staging || !fb->first_frame ||
	    (fb->kms_front && !allow_kms) || fb->preview ||
	    (slots != BIT(0) && slots != BIT(2)))
		return -ENOLINK;
	offset = slots == BIT(0) ? 0 : 2 * BL_FRAME;
	if (offset + BL_BYTES > fb->layout.size)
		return -ERANGE;
	for (row = 0; row < BL_HEIGHT; row++) {
		unsigned int start = row * BL_PITCH;

		if (memcmp(fb->vram + offset + start, fb->staging + start,
			   BL_WIDTH * 4))
			return 0;
		if (!(row % 128))
			cond_resched();
	}
	return 1;
}

int bl8000_console_match(void)
{
	return bl8000_frame_match(false);
}

void bl8000_console_end(void)
{
	mutex_unlock(&scan_lock);
}

static enum bl8000_panel_id __init bl8000_panel_endpoint(void)
{
	struct device_node *host, *ep, *panel;
	struct resource res;
	enum bl8000_panel_id id = 0;
	u32 reg;

	host = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-dsi");
	if (!host || !of_device_is_available(host) ||
	    of_address_to_resource(host, 0, &res) ||
	    res.start != 0x14013000 || resource_size(&res) != SZ_4K)
		goto put_host;
	ep = of_graph_get_next_endpoint(host, NULL);
	if (!ep)
		goto put_host;
	panel = of_graph_get_remote_port_parent(ep);
	of_node_put(ep);
	if (panel && panel->parent == host && of_device_is_available(panel) &&
	    !of_property_read_u32(panel, "reg", &reg)) {
		if (!reg && of_device_is_compatible(panel,
						   "truly,ili7807s,120hz,vdo"))
			id = BL8000_PANEL_LS;
		else if (reg == 1 &&
			 of_device_is_compatible(panel,
						 "truly,ili7807s,120hz,vdo,dj"))
			id = BL8000_PANEL_DJ;
	}
	of_node_put(panel);
put_host:
	of_node_put(host);
	return id;
}

static bool __init framebuffer_block(const struct device_node *np)
{
	const char *name = kbasename(np->full_name);

	if (strncmp(name, "mblock-", 7))
		return false;
	name += 7;
	if (!isdigit(*name))
		return false;
	while (isdigit(*name))
		name++;
	return !strcmp(name, "-framebuffer") &&
		of_device_is_compatible(np, "mediatek,framebuffer");
}

static bool __init overlap(u64 base, u64 size, u64 other, u64 length)
{
	if (!size || !length)
		return false;
	return base <= other ? other - base < size : base - other < length;
}

/*
 * LK +0x397a reserves a mapped RAM mblock. Even an accurate tag is not
 * proof that the reservation survived. Never reserve arbitrary RAM late
 * and never ioremap() the arm64 linear mapping with conflicting attributes.
 */
static int __init bl8000_reservation(struct bl8000_fb *fb)
{
	struct bl8000_layout *l = &fb->layout;
	struct device_node *root, *np;
	struct reserved_mem *r;
	const __be32 *reg;
	unsigned long pfn, limit;
	u64 base, size;
	int len, i, matches = 0;

	if (overlap(l->base, l->size, __pa_symbol(_text), _end - _text))
		return -EBUSY;
#ifdef CONFIG_BLK_DEV_INITRD
	if (initrd_start && overlap(l->base, l->size, __pa(initrd_start),
				   initrd_end - initrd_start))
		return -EBUSY;
#endif
	root = of_find_node_by_path("/reserved-memory");
	if (!root)
		return -ENOENT;
	if (!of_device_is_available(root) || of_n_addr_cells(root) != 2 ||
	    of_n_size_cells(root) != 2 ||
	    !of_find_property(root, "ranges", &len) || len) {
		of_node_put(root);
		return -EINVAL;
	}
	for_each_available_child_of_node(root, np) {
		r = of_reserved_mem_lookup(np);
		reg = of_get_property(np, "reg", &len);
		if (!reg) {
			if (r && overlap(l->base, l->size, r->base, r->size))
				goto invalid;
			continue;
		}
		if (len < 16 || len % 16)
			goto invalid;
		for (i = 0; i < len / 4; i += 4) {
			base = of_read_number(reg + i, 2);
			size = of_read_number(reg + i + 2, 2);
			if (!overlap(l->base, l->size, base, size))
				continue;
			if (len != 16 || !r || !framebuffer_block(np) ||
			    base != l->base || size != l->size ||
			    r->base != base || r->size != size ||
			    of_property_read_bool(np, "no-map") ||
			    of_property_read_bool(np, "reusable"))
				goto invalid;
			matches++;
		}
	}
	of_node_put(root);
	if (matches != 1)
		return -ENOENT;

	limit = PHYS_PFN(l->base + l->size);
	for (pfn = PHYS_PFN(l->base); pfn < limit; pfn++)
		if (!pfn_valid(pfn) || !PageReserved(pfn_to_page(pfn)))
			return -EPERM;
	fb->vram = __va(l->base);
	return 0;
invalid:
	of_node_put(np);
	of_node_put(root);
	return -EINVAL;
}

/* Match both SPM status banks and the DISP controller before touching MM.
 * No global clk_ignore_unused, reset, forced ACK or voltage change.
 */
static int bl8000_power_ok(struct regmap *spm)
{
	unsigned int first, second, ctrl;
	int ret;

	ret = regmap_read(spm, 0xef0, &first);
	if (!ret)
		ret = regmap_read(spm, 0xef4, &second);
	if (!ret)
		ret = regmap_read(spm, 0xe48, &ctrl);
	if (ret)
		return ret;
	if (!(first & second & BL_PG_MASK) ||
	    (ctrl & (BIT(0) | BIT(1) | BIT(4) | BIT(8) | BIT(12))) != BIT(0))
		return -EHOSTDOWN;
	return 0;
}

int bl8000_display_clocked(void)
{
	static const unsigned int ids[] = {
		CLK_MM_DSI0, CLK_MM_DSI0_DSI_DOMAIN,
		CLK_MM_DISP_RDMA0, CLK_MM_DISP_DSC_WRAP,
	};
	struct bl8000_fb *fb = &main_fb;
	unsigned int i;
	int ret;

	ret = bl8000_display_ready();
	if (ret)
		return ret;
	ret = bl8000_power_ok(fb->spm);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(ids); i++)
		if (!fb->gates[ids[i]] || !__clk_is_enabled(fb->gates[ids[i]]))
			return -ENOLINK;
	return 0;
}

/*
 * The LK display never releases its buffers. Keep the matching CCF references
 * for the full boot, including after a later fbdev allocation failure.
 * Dropping the last reference on error would tear down the inherited path.
 */
static int __init bl8000_keep_clocks(struct bl8000_fb *fb)
{
	struct of_phandle_args spec = { .args_count = 1 };
	struct device_node *pwm;
	struct clk *clk, *mux;
	int ret;
	unsigned int i;

	/* Independent of the buffer layout: don't extinguish an inherited
	 * LCD if LK supplied a malformed tag or a bad memory reservation.
	 */
	pwm = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-disp-pwm");
	if (pwm && of_device_is_available(pwm)) {
		clk = of_clk_get_by_name(pwm, "main");
		mux = of_clk_get_by_name(pwm, "mm");
		if (!IS_ERR(clk)) {
			if (!IS_ERR(mux) &&
			    !strcmp(__clk_get_name(clk), "ifrao_disp_pwm") &&
			    !strcmp(__clk_get_name(mux), "disp_pwm_sel") &&
			    __clk_is_enabled(mux) && __clk_is_enabled(clk) &&
			    !clk_prepare_enable(clk))
				fb->pwm = clk;
			else
				clk_put(clk);
		}
		if (!IS_ERR(mux))
			clk_put(mux);
	}
	of_node_put(pwm);

	fb->step = "spm";
	fb->spm = syscon_regmap_lookup_by_compatible("mediatek,mt6877-scpsys");
	if (IS_ERR(fb->spm))
		return PTR_ERR(fb->spm);
	ret = bl8000_power_ok(fb->spm);
	if (ret)
		return ret;

	fb->step = "power-clock";
	spec.np = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-scpsys");
	if (!spec.np)
		return -ENODEV;
	spec.args[0] = CLK_PG_DISP;
	clk = of_clk_get_from_provider(&spec);
	of_node_put(spec.np);
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	if (!clk_hw_is_prepared(__clk_get_hw(clk))) {
		clk_put(clk);
		return -EHOSTDOWN;
	}
	ret = clk_prepare_enable(clk);
	if (ret) {
		clk_put(clk);
		return ret;
	}
	fb->domain = clk;
	ret = bl8000_power_ok(fb->spm);
	if (ret)
		return ret;

	fb->step = "display-clocks";
	spec.np = of_find_compatible_node(NULL, NULL,
					  "mediatek,mt6877-dispsys");
	if (!spec.np)
		return -ENODEV;
	for (i = 0; i < CLK_MM_NR_CLK; i++) {
		spec.args[0] = i;
		clk = of_clk_get_from_provider(&spec);
		if (IS_ERR(clk)) {
			ret = PTR_ERR(clk);
			break;
		}
		if (!__clk_is_enabled(clk)) {
			clk_put(clk);
			continue;
		}
		ret = clk_prepare_enable(clk);
		if (ret) {
			clk_put(clk);
			break;
		}
		fb->gates[i] = clk;
		fb->held |= BIT(i);
	}
	of_node_put(spec.np);
	/* A retained MM clock needs its own floor even if the fb allocation
	 * or later topology checks fail. No vote for a stopped clock.
	 */
	clk = fb->gates[CLK_MM_DISP_RDMA0];
	if (clk && __clk_is_enabled(clk) && !bl8000_power_ok(fb->spm))
		bl8000_clock_vote(clk);
	if (ret)
		return ret;
	if (!(fb->held & BIT(CLK_MM_DSI0)) ||
	    !(fb->held & BIT(CLK_MM_DISP_RDMA0)) ||
	    !(fb->held & (BIT(CLK_MM_DISP_OVL0) | BIT(CLK_MM_DISP_OVL0_2L))))
		return -ENOLINK;

	return 0;
}

static void bl8000_dirty(struct fb_info *info, unsigned int first,
			  unsigned int end);

/* Copy only to the observed main slot, or both verified main slots if
 * LK's choice could not be resolved. Slot 1 is never a copy target.
 */
static void bl8000_push_rows(struct bl8000_fb *fb, unsigned int first,
			      unsigned int end)
{
	unsigned int slots = bl8000_scanout_slots();
	unsigned int slot, next;

	for (; first < end; first = next) {
		size_t offset = first * BL_PITCH;
		size_t bytes;

		next = min(first + 32U, end);
		bytes = (next - first) * BL_PITCH;
		bl8000_scanout_pace(first, next);
		for (slot = 0; slot <= 2; slot += 2) {
			u8 *dst = fb->vram + slot * BL_FRAME + offset;

			if (!(slots & BIT(slot)))
				continue;
			memcpy(dst, fb->staging + offset, bytes);
			__clean_dcache_area_poc(dst, bytes);
		}
		cond_resched();
	}
	/* Publish completed cache maintenance before any subsequent update. */
	wmb();
}

static void bl8000_copy_rows(struct bl8000_fb *fb, unsigned int first,
			      unsigned int end)
{
	size_t offset = first * BL_PITCH;

	if (!bl8000_scanout_slots())
		return;
	/* A VT scroll may change most rows in a single transaction. Never
	 * wait for a frame boundary while holding the global console lock.
	 */
	if (!console_trylock()) {
		fb->deferred++;
		bl8000_dirty(fb->info, first, end);
		return;
	}
	memcpy(fb->staging + offset, fb->info->screen_buffer + offset,
	       (end - first) * BL_PITCH);
	console_unlock();
	bl8000_push_rows(fb, first, end);
	if (!fb->first_frame && !first && end == BL_HEIGHT) {
		fb->first_frame = true;
		bl8000_scanout_first_frame();
	}
}

static void bl8000_copy(struct work_struct *work)
{
	struct bl8000_fb *fb = container_of(to_delayed_work(work),
					    struct bl8000_fb, copy);
	DECLARE_BITMAP(rows, BL_HEIGHT);
	unsigned long flags, first, end;

	spin_lock_irqsave(&fb->dirty_lock, flags);
	bitmap_copy(rows, fb->rows, BL_HEIGHT);
	bitmap_zero(fb->rows, BL_HEIGHT);
	spin_unlock_irqrestore(&fb->dirty_lock, flags);

	mutex_lock(&scan_lock);
	if (!fb->connected || fb->kms_front || fb->preview)
		goto done;
	for (first = find_first_bit(rows, BL_HEIGHT); first < BL_HEIGHT;
	     first = find_next_bit(rows, BL_HEIGHT, end)) {
		end = find_next_zero_bit(rows, BL_HEIGHT, first);
		bl8000_copy_rows(fb, first, end);
	}
done:
	mutex_unlock(&scan_lock);
}

/* The console shadow stays private. A modeset cannot expose its contents
 * as an uninitialised GEM object or give userspace direct access to VRAM.
 */
static int bl8000_present(const void *src, size_t size, u32 pitch,
			   struct file *preview)
{
	struct bl8000_fb *fb = &main_fb;
	unsigned int x, y;
	u8 *dst;
	int ret;

	if (!src || !IS_ALIGNED((unsigned long)src, 4) || (pitch & 3) ||
	    pitch < BL_WIDTH * 4 || pitch > PAGE_ALIGN(BL_WIDTH * 4) ||
	    size < (size_t)pitch * BL_HEIGHT)
		return -EINVAL;
	if (fb->result || !fb->info)
		return -ENODEV;
	if (!bl8000_scanout_slots())
		return -ENOLINK;
	mutex_lock(&scan_lock);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (!fb->connected && (preview || !fb->restoring_kms)) {
		ret = -EHOSTDOWN;
		goto out;
	}
#endif
#ifdef BL8000_PANEL_DCS
	if (bl8000_native_panel_dark()) {
		ret = -EHOSTDOWN;
		goto out;
	}
#endif
	if (fb->preview || (preview && fb->kms_front)) {
		ret = -EBUSY;
		goto out;
	}
	ret = bl8000_display_clocked();
	if (ret)
		goto out;
	fb->preview = preview;
	fb->kms_front = !preview;
	dst = fb->staging;
	for (y = 0; y < BL_HEIGHT; y++) {
		const u32 *line = (const u32 *)((const u8 *)src + y * pitch);
		u32 *target = (u32 *)(dst + y * BL_PITCH);

		for (x = 0; x < BL_WIDTH; x++)
			target[x] = READ_ONCE(line[x]) | 0xff000000;
		for (; x < BL_PITCH / 4; x++)
			target[x] = 0xff000000;
		if (!(y % 128))
			cond_resched();
	}
	bl8000_push_rows(fb, 0, BL_HEIGHT);
	if (preview)
		fb->previews++;
	else
		fb->kms_copies++;
out:
	if (!preview)
		fb->kms_error = ret;
	mutex_unlock(&scan_lock);
	return ret;
}

int bl8000_display_present(const void *src, size_t size, u32 pitch)
{
	return bl8000_present(src, size, pitch, NULL);
}

void bl8000_display_restore(void)
{
	struct bl8000_fb *fb = &main_fb;

	mutex_lock(&scan_lock);
	if (fb->kms_front) {
		fb->kms_front = false;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
		if (fb->connected)
#endif
			bl8000_copy_rows(fb, 0, BL_HEIGHT);
	}
	mutex_unlock(&scan_lock);
}

/*
 * One complete write, one owner until the last close. The preview does
 * not use the VT shadow, even when the DSI/KMS probe was unsuccessful.
 * The file has no read, ioctl, seek or mmap operations.
 */
static ssize_t bl8000_preview_write(struct file *file, const char __user *data,
				    size_t count, loff_t *pos)
{
	void *copy;
	int ret;

	(void)pos;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (count != BL_BYTES)
		return -EINVAL;
	copy = vmemdup_user(data, count);
	if (IS_ERR(copy))
		return PTR_ERR(copy);
	ret = bl8000_present(copy, count, BL_PITCH, file);
	kvfree(copy);
	return ret ? ret : (ssize_t)count;
}

static int bl8000_preview_release(struct inode *inode, struct file *file)
{
	struct bl8000_fb *fb = &main_fb;
	unsigned int slot, slots = bl8000_scanout_slots();

	(void)inode;
	mutex_lock(&scan_lock);
	if (fb->preview == file) {
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
		if (!fb->connected) {
			fb->preview = NULL;
			mutex_unlock(&scan_lock);
			return 0;
		}
#endif
		/* CPU readback only. This cannot attest to the LCD image. */
		fb->preview_match = 0;
		for (slot = 0; slot <= 2; slot += 2)
			if ((slots & BIT(slot)) &&
			    !memcmp(fb->vram + slot * BL_FRAME, fb->staging,
				    BL_BYTES))
				fb->preview_match |= BIT(slot);
		fb->preview = NULL;
		bl8000_copy_rows(fb, 0, BL_HEIGHT);
	}
	mutex_unlock(&scan_lock);
	return 0;
}

static const struct file_operations bl8000_preview_ops = {
	.owner = THIS_MODULE,
	.open = nonseekable_open,
	.write = bl8000_preview_write,
	.release = bl8000_preview_release,
	.llseek = no_llseek,
};

static struct miscdevice bl8000_preview = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "bl8000-preview",
	.fops = &bl8000_preview_ops,
	.mode = 0600,
};

static void bl8000_dirty(struct fb_info *info, unsigned int first,
			  unsigned int end)
{
	struct bl8000_fb *fb = info->par;
	unsigned long flags;

	end = min(end, BL_HEIGHT);
	if (first >= end)
		return;
	spin_lock_irqsave(&fb->dirty_lock, flags);
	bitmap_set(fb->rows, first, end - first);
	spin_unlock_irqrestore(&fb->dirty_lock, flags);
	/* Pair with publication after the scanout inspection. */
	if (smp_load_acquire(&fb->connected))
		schedule_delayed_work(&fb->copy,
				      msecs_to_jiffies(BL_UPDATE_MS));
}

static ssize_t bl8000_write(struct fb_info *info, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	loff_t start = *ppos;
	ssize_t ret;

	if (start < 0 || start > BL_BYTES)
		return -EINVAL;
	count = min_t(size_t, count, BL_BYTES - start);
	if (!count)
		return 0;
	ret = fb_sys_write(info, buf, count, ppos);
	if (ret > 0)
		bl8000_dirty(info, start / BL_PITCH,
			      DIV_ROUND_UP(*ppos, BL_PITCH));
	return ret;
}

static void bl8000_fillrect(struct fb_info *info,
			     const struct fb_fillrect *rect)
{
	sys_fillrect(info, rect);
	bl8000_dirty(info, rect->dy, rect->dy + rect->height);
}

static void bl8000_copyarea(struct fb_info *info,
			     const struct fb_copyarea *area)
{
	sys_copyarea(info, area);
	bl8000_dirty(info, area->dy, area->dy + area->height);
}

static void bl8000_imageblit(struct fb_info *info, const struct fb_image *image)
{
	sys_imageblit(info, image);
	bl8000_dirty(info, image->dy, image->dy + image->height);
}

static void bl8000_mmap_dirty(struct fb_info *info, struct list_head *pages)
{
	struct page *page;
	unsigned long pos;

	list_for_each_entry(page, pages, lru) {
		pos = page->index << PAGE_SHIFT;
		if (pos >= BL_BYTES)
			continue;
		bl8000_dirty(info, pos / BL_PITCH,
			      DIV_ROUND_UP(pos + PAGE_SIZE, BL_PITCH));
	}
}

static int bl8000_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	unsigned long pages = PAGE_ALIGN(BL_BYTES) >> PAGE_SHIFT;

	if (vma->vm_pgoff >= pages ||
	    vma_pages(vma) > pages - vma->vm_pgoff ||
	    (vma->vm_flags & VM_EXEC) || !(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	vma->vm_flags &= ~VM_MAYEXEC;
	return fb_deferred_io_mmap(info, vma);
}

static int bl8000_setcolreg(unsigned int reg, unsigned int red,
			    unsigned int green, unsigned int blue,
			    unsigned int transp, struct fb_info *info)
{
	u32 *p = info->pseudo_palette;

	if (reg >= 16)
		return -EINVAL;
	p[reg] = 0xff000000 | ((red >> 8) << 16) | ((green >> 8) << 8) |
		 (blue >> 8);
	return 0;
}

static struct fb_ops bl8000_ops = {
	.owner = THIS_MODULE,
	.fb_read = fb_sys_read,
	.fb_write = bl8000_write,
	.fb_fillrect = bl8000_fillrect,
	.fb_copyarea = bl8000_copyarea,
	.fb_imageblit = bl8000_imageblit,
	.fb_setcolreg = bl8000_setcolreg,
};

/* No physical address is exported. All CPU access goes to a private fb. */
static int __init bl8000_publish(struct bl8000_fb *fb)
{
	struct fb_info *info;
	int ret;

	info = framebuffer_alloc(0, NULL);
	if (!info)
		return -ENOMEM;
	info->screen_buffer = vzalloc(PAGE_ALIGN(BL_BYTES));
	if (!info->screen_buffer) {
		ret = -ENOMEM;
		goto free_info;
	}
	fb->staging = vzalloc(BL_BYTES);
	if (!fb->staging) {
		ret = -ENOMEM;
		goto free_buffer;
	}
	memset32((u32 *)info->screen_buffer, 0xff000000, BL_BYTES / 4);

	spin_lock_init(&fb->dirty_lock);
	INIT_DELAYED_WORK(&fb->copy, bl8000_copy);
	fb->info = info;
	info->par = fb;
	info->fbops = &bl8000_ops;
	info->flags = FBINFO_DEFAULT | FBINFO_VIRTFB;
	info->screen_size = BL_BYTES;
	info->pseudo_palette = fb->palette;
	info->fix = (struct fb_fix_screeninfo) {
		.id = "bl8000-lk",
		.type = FB_TYPE_PACKED_PIXELS,
		.visual = FB_VISUAL_TRUECOLOR,
		.accel = FB_ACCEL_NONE,
		.line_length = BL_PITCH,
		.smem_len = BL_BYTES,
	};
	info->var = (struct fb_var_screeninfo) {
		.xres = BL_WIDTH, .xres_virtual = BL_WIDTH,
		.yres = BL_HEIGHT, .yres_virtual = BL_HEIGHT,
		.bits_per_pixel = 32,
		.red = { 16, 8, 0 }, .green = { 8, 8, 0 },
		.blue = { 0, 8, 0 }, .transp = { 24, 8, 0 },
		.width = -1, .height = -1,
		.activate = FB_ACTIVATE_NOW,
		.vmode = FB_VMODE_NONINTERLACED,
	};
	ret = fb_alloc_cmap(&info->cmap, 16, 0);
	if (ret)
		goto free_buffer;
	fb->defio.delay = msecs_to_jiffies(BL_UPDATE_MS);
	fb->defio.deferred_io = bl8000_mmap_dirty;
	info->fbdefio = &fb->defio;
	fb_deferred_io_init(info);
	/* fb_deferred_io_init installs an unbounded mmap op in 4.19. */
	info->fbops->fb_mmap = bl8000_mmap;
	ret = register_framebuffer(info);
	if (!ret)
		return 0;
	fb_deferred_io_cleanup(info);
	cancel_delayed_work_sync(&fb->copy);
	fb_dealloc_cmap(&info->cmap);
free_buffer:
	vfree(fb->staging);
	fb->staging = NULL;
	vfree(info->screen_buffer);
free_info:
	framebuffer_release(info);
	fb->info = NULL;
	return ret;
}

static int __init bl8000_handoff(struct bl8000_fb *fb)
{
	const u8 *tag;
	enum bl8000_panel_id panel;
	int len, ret;

	fb->step = "dsi-graph";
	panel = bl8000_panel_endpoint();
	if (!panel)
		return -ENODEV;
	ret = bl8000_keep_clocks(fb);
	if (ret)
		return ret;
	fb->step = "videolfb";
	tag = of_get_property(of_chosen, "atag,videolfb", &len);
	if (!tag)
		return -ENOENT;
	ret = bl8000_read_layout(tag, len, &fb->layout);
	if (ret)
		return ret;
	fb->step = "panel-mismatch";
	if (panel != fb->layout.panel)
		return -ENODEV;
	return 0;
}

static int __init bl8000_register_fb(struct bl8000_fb *fb)
{
	int ret;

	fb->step = "reservation";
	ret = bl8000_reservation(fb);
	if (ret)
		return ret;
	fb->step = "fbdev";
	ret = bl8000_publish(fb);
	if (ret)
		return ret;
	bl8000_preview.parent = fb->info->dev;
	ret = misc_register(&bl8000_preview);
	if (ret)
		pr_warn("BL8000: preview unavailable (%d)\n", ret);
	fb->step = "active";
	return 0;
}

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
static void __init bl8000_sleep_register(struct kobject *dir);
#endif

static void __init bl8000_connect(struct bl8000_fb *fb)
{
	struct bl8000_video video = { };
	int ret;

	if (fb->result || !fb->info)
		return;
	if (!fb->dir)
		goto start_console;
	ret = bl8000_dsi_adopt(fb->dir, fb->layout.panel, &video);
	bl8000_scanout_init(fb->dir, &fb->layout, fb->gates, &video);
	if (!bl8000_scanout_slots()) {
		fb->step = "shadow-only";
		pr_warn("BL8000: incompatible live buffers, no scanout writes\n");
		goto start_console;
	}
	if (ret) {
		pr_warn("BL8000: DSI handoff unavailable (%d), keeping fbdev\n",
			ret);
		goto start_console;
	}
#ifdef CONFIG_DRM_BL8000_LK
	ret = bl8000_kms_register(fb->info->dev);
	if (ret)
		pr_warn("BL8000: KMS registration failed (%d), fbdev retained\n",
			ret);
#endif
#ifdef CONFIG_DRM_BL8000_NATIVE
	bl_direct_files(fb->dir);
#endif
	bl8000_refresh_register(fb->dir);
start_console:
	/* Registering fbcon can dirty the shadow before clocks/planes have
	 * been inspected. The first transfer must cover the entire screen.
	 */
	bl8000_dirty(fb->info, 0, BL_HEIGHT);
	/* Publish the selected slots before accepting work from fbcon. */
	smp_store_release(&fb->connected, true);
	schedule_delayed_work(&fb->copy, 0);
}

/*
 * MT6877 SCPSYS defers until its suppliers probe. 4.19 flushes that
 * queue in deferred_probe_initcall (late). drivers/video precedes
 * drivers/clk in this tree, so this late_sync runs before unused clocks
 * and power domains are disabled. Keep dependent steps in this call.
 */
static int __init bl8000_init(void)
{
	struct bl8000_fb *fb = &main_fb;
	struct kobject *dir;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	ret = bl8000_handoff(fb);
	/* Publish domain and gate handles to bl8000_display_ready(). PWM
	 * adoption does not require mapping the framebuffer.
	 */
	smp_store_release(&fb->link, ret == -EPROBE_DEFER ? -ENODEV : ret);
	if (!ret)
		ret = bl8000_register_fb(fb);
	fb->result = ret;
	dir = kobject_create_and_add("bl8000_display", kernel_kobj);
	if (dir) {
		if (sysfs_create_file(dir, &status_attr.attr))
			kobject_put(dir);
		else
			fb->dir = dir;
	}
	if (ret)
		pr_err("BL8000 display: %s failed (%d), keeping USB console\n",
		       fb->step, ret);
	else
		pr_info("BL8000 display: ILI7807S %s, %ux%u stride %u, LK %u/100 Hz\n",
			panel_name(fb->layout.panel), BL_WIDTH, BL_HEIGHT,
			BL_PITCH, fb->layout.fps100);
	bl8000_connect(fb);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (fb->dir)
		bl8000_sleep_register(fb->dir);
#endif
	if (!fb->result && fb->dir)
		bl8000_touch_status_init(fb->dir);
#ifdef CONFIG_BACKLIGHT_BL8000
	if (!bl8000_display_ready()) {
		ret = bl8000_backlight_register();
		if (ret)
			pr_warn("BL8000: backlight registration failed (%d)\n",
				ret);
	}
#endif
	return fb->result;
}
late_initcall_sync(bl8000_init);

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/*
 * The platform begin/end hooks bracket device PM, with tasks frozen and
 * the console available. Take no driver, console or DRM lock across PM.
 * The LCD continues to scan. Never infer a powered-off panel from PWM=0.
 */
struct bl8000_sleep {
	struct bl8000_pm_video before, after;
	const char *stage;
	unsigned int attempts, resumed, level, keep, slots;
	bool armed, blocked, touch, dark, kms, saved, frozen;
#ifdef BL8000_PANEL_DCS
	bool panel_restore;
#endif
	int error, recovery, kms_error, pwm_error, touch_error, match;
};

static DEFINE_MUTEX(sleep_lock);
static struct bl8000_sleep display_sleep = {
	.stage = "idle",
	.match = -1,
};

/* Safe to consult without sleeping. Publish a snapshot only after all
 * owners have quiesced. A live RDMA, clock reference, inaccessible cold
 * panel transport or retained touch RAM independently vetoes MM loss.
 */
bool bl8000_display_power_collapse_ready(void)
{
	struct bl8000_sleep *s = &display_sleep;

	return smp_load_acquire(&s->armed) && READ_ONCE(s->frozen) &&
	       READ_ONCE(s->dark) && !READ_ONCE(s->keep) &&
	       !READ_ONCE(s->blocked);
}

/* The two LK OCP2131 descriptors (+cdb4c and +e7108) select bus 7
 * and 7-bit address 0x3e. Merely finding the controller or its unrelated
 * neighbour gate_ic@11 is insufficient. Look for a bound owner without
 * creating a client, probing the address or initiating any transfer.
 */
static bool bl8000_bias_bound(void)
{
#if IS_REACHABLE(CONFIG_I2C)
	struct device_node *bus, *np;
	struct resource r;
	struct i2c_client *client;
	bool bound = false;
	u32 id;

	bus = of_find_node_by_path("/i2c7@11d01000");
	if (!bus)
		return false;
	if (!of_device_is_available(bus) ||
	    !of_device_is_compatible(bus, "mediatek,i2c") ||
	    of_property_read_u32(bus, "id", &id) || id != 7 ||
	    of_address_to_resource(bus, 0, &r) ||
	    r.start != 0x11d01000 || resource_size(&r) != SZ_4K ||
	    of_address_to_resource(bus, 1, &r) || r.start != 0x10220880)
		goto out;
	for_each_available_child_of_node(bus, np) {
		if (!of_device_is_compatible(np, "mediatek,I2C_LCD_BIAS") ||
		    of_property_read_u32(np, "reg", &id) || id != 0x3e)
			continue;
		client = of_find_i2c_device_by_node(np);
		if (client) {
			if (device_trylock(&client->dev)) {
				bound = client->adapter->dev.of_node == bus &&
					client->addr == 0x3e &&
					!(client->flags & I2C_CLIENT_TEN) &&
					device_is_bound(&client->dev);
				device_unlock(&client->dev);
			}
			put_device(&client->dev);
		}
		of_node_put(np);
		break;
	}
out:
	of_node_put(bus);
	return bound;
#else
	return false;
#endif
}

static int bl8000_sleep_preflight(struct bl8000_fb *fb,
				   struct bl8000_sleep *s)
{
	int ret = 0;

	if (pm_suspend_target_state != PM_SUSPEND_TO_IDLE)
		return -EOPNOTSUPP;
	if (!smp_load_acquire(&fb->connected))
		return -ENOLINK;
	mutex_lock(&scan_lock);
	s->slots = bl8000_scanout_slots();
	if (fb->result || !fb->info || !fb->staging || !fb->vram ||
	    !fb->first_frame || (s->slots != BIT(0) && s->slots != BIT(2)))
		ret = -ENOLINK;
	else if (fb->preview || fb->info->state != FBINFO_STATE_RUNNING)
		ret = -EBUSY;
	mutex_unlock(&scan_lock);
	if (ret)
		return ret;

	s->stage = "video";
	ret = bl8000_dsi_retention(&s->before, NULL);
	if (ret)
		return ret;
	s->keep = s->before.keep;
	if (fb->held || fb->domain || fb->pwm)
		s->keep |= BL8000_KEEP_CLOCKS;
	if (!bl8000_bias_bound())
		s->keep |= BL8000_KEEP_BIAS;
	return 0;
}

static int bl8000_sleep_freeze(struct bl8000_fb *fb,
				struct bl8000_sleep *s)
{
	mutex_lock(&scan_lock);
	if (fb->preview || fb->kms_front || !fb->connected ||
	    s->slots != bl8000_scanout_slots()) {
		mutex_unlock(&scan_lock);
		return -EBUSY;
	}
	/* A worker already queued by fbcon rechecks this under scan_lock.
	 * Redraw the entire shadow on return, including dirtied mmap rows.
	 */
	smp_store_release(&fb->connected, false);
	mutex_unlock(&scan_lock);
	cancel_delayed_work_sync(&fb->copy);
	console_lock();
	fb_set_suspend(fb->info, 1);
	console_unlock();
	s->frozen = true;
	return 0;
}

static int bl8000_sleep_frame(struct bl8000_fb *fb, struct bl8000_sleep *s)
{
	bool front;
	int ret;

	/* No preview, no copy worker, and the blocking atomic restore
	 * has completed. On a KMS error retain the console as a fallback.
	 */
	if (s->slots != bl8000_scanout_slots())
		return -ESTALE;
	mutex_lock(&scan_lock);
	front = fb->kms_front;
	mutex_unlock(&scan_lock);
	if (!front) {
		console_lock();
		memcpy(fb->staging, fb->info->screen_buffer, BL_BYTES);
		console_unlock();
	}
	mutex_lock(&scan_lock);
	ret = front == fb->kms_front ? bl8000_display_clocked() : -ESTALE;
	if (!ret && !front)
		bl8000_push_rows(fb, 0, BL_HEIGHT);
	if (!ret) {
		s->match = bl8000_frame_match(true);
		if (s->match != 1)
			ret = s->match < 0 ? s->match : -EIO;
	}
	mutex_unlock(&scan_lock);
	return ret;
}

/* Entry failure and an aborted system suspend unwind the same completed
 * steps. Once storage or link state is untrusted no push or relight is
 * attempted. Keep the RAM console and USB diagnostics available.
 */
static int bl8000_sleep_restore(struct bl8000_fb *fb, struct bl8000_sleep *s)
{
	int ret = 0;

	if (s->dark) {
		s->stage = "resume-video";
		ret = bl8000_dsi_retention(&s->after, &s->before);
	}
	if (s->frozen) {
		console_lock();
		fb_set_suspend(fb->info, 0);
		console_unlock();
	}
#ifdef CONFIG_DRM_BL8000_LK
	if (s->saved) {
		mutex_lock(&scan_lock);
		fb->restoring_kms = !ret;
		mutex_unlock(&scan_lock);
		s->kms_error = bl8000_kms_resume(!ret);
		mutex_lock(&scan_lock);
		fb->restoring_kms = false;
		if (!s->kms_error && fb->kms_front != s->kms)
			s->kms_error = -EIO;
		mutex_unlock(&scan_lock);
	}
#endif
	if (!ret && s->frozen) {
		s->stage = "resume-frame";
		ret = bl8000_sleep_frame(fb, s);
		if (!ret) {
			s->stage = "resume-scan";
			ret = bl8000_dsi_retention(&s->after, &s->before);
		}
	}
#ifdef BL8000_PANEL_DCS
	/* Restore the console before exposing the first illuminated frame.
	 * An already manually sleeping panel stays asleep across suspend. */
	if (!ret && s->panel_restore) {
		s->stage = "resume-dcs";
		mutex_lock(&scan_lock);
		ret = bl8000_panel_pm_exit();
		mutex_unlock(&scan_lock);
	}
#endif
	if (ret) {
		s->blocked = true;
		mutex_lock(&scan_lock);
		smp_store_release(&fb->connected, false);
		smp_store_release(&fb->link, ret);
		mutex_unlock(&scan_lock);
	} else if (s->frozen) {
		mutex_lock(&scan_lock);
		smp_store_release(&fb->connected, true);
		mutex_unlock(&scan_lock);
		bl8000_dirty(fb->info, 0, BL_HEIGHT);
	}
#ifdef CONFIG_BACKLIGHT_BL8000
	if (s->dark) {
		s->pwm_error = bl8000_light_resume(!ret);
		if (!ret && s->pwm_error) {
			s->stage = "resume-light";
			s->blocked = true;
			ret = s->pwm_error;
		}
	}
#endif
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY
	if (s->touch) {
		s->touch_error = bl8000_touch_resume(!ret);
		if (!ret && s->touch_error) {
			s->stage = "resume-touch";
			ret = s->touch_error;
		}
	}
#endif
	if (!ret && s->kms_error) {
		s->stage = "resume-kms";
		ret = s->kms_error;
	}
	return ret;
}

int bl8000_display_suspend(int *restore)
{
	struct bl8000_fb *fb = &main_fb;
	struct bl8000_sleep *s = &display_sleep;
	const char *stage;
	int ret;

	*restore = 0;
	mutex_lock(&sleep_lock);
	if (s->armed || s->blocked) {
		ret = s->armed ? -EBUSY : -EIO;
		goto out;
	}
	*s = (struct bl8000_sleep){
		.stage = "preflight", .attempts = s->attempts + 1,
		.resumed = s->resumed, .match = -1,
	};
	ret = bl8000_sleep_preflight(fb, s);
	if (ret)
		goto fail;
#if defined(CONFIG_TOUCHSCREEN_BL8000_ILI) || \
	defined(CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY)
	s->stage = "touch";
	ret = bl8000_touch_suspend(&s->touch);
	if (ret)
		goto fail;
	if (s->touch)
		s->keep |= BL8000_KEEP_TOUCH;
#endif
	s->stage = "light";
#ifdef CONFIG_BACKLIGHT_BL8000
	ret = bl8000_light_suspend(&s->level);
#else
	ret = -EOPNOTSUPP;
#endif
	if (ret)
		goto fail;
	s->dark = true;
#ifdef CONFIG_DRM_BL8000_LK
	s->stage = "kms";
	ret = bl8000_kms_suspend(&s->kms);
	if (ret)
		goto fail;
	s->saved = true;
#endif
	s->stage = "fbcon";
	ret = bl8000_sleep_freeze(fb, s);
	if (ret)
		goto fail;
#ifdef BL8000_PANEL_DCS
	/* Input and PWM have quiesced; DRM and fbcon are frozen. A failed
	 * or cancelled entry uses the regular restore path below. */
	s->stage = "suspend-dcs";
	mutex_lock(&scan_lock);
	ret = bl8000_panel_pm_enter(&s->panel_restore);
	mutex_unlock(&scan_lock);
	if (ret)
		goto fail;
#endif
	s->stage = "retained";
	smp_store_release(&s->armed, true);
	goto out;
fail:
	stage = s->stage;
	s->error = ret;
	s->recovery = bl8000_sleep_restore(fb, s);
	*restore = s->recovery;
	s->stage = stage;
out:
	mutex_unlock(&sleep_lock);
	return ret;
}

int bl8000_display_resume(void)
{
	struct bl8000_sleep *s = &display_sleep;
	int ret = 0;

	mutex_lock(&sleep_lock);
	if (s->armed) {
		smp_store_release(&s->armed, false);
		ret = bl8000_sleep_restore(&main_fb, s);
		s->error = ret;
		if (!ret) {
			s->stage = "restored";
			s->resumed++;
		}
	}
	mutex_unlock(&sleep_lock);
	return ret;
}

static ssize_t sleep_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	const struct bl8000_sleep *s = &display_sleep;
	ssize_t n;

	mutex_lock(&sleep_lock);
	n = scnprintf(buf, PAGE_SIZE,
		      "stage=%s error=%d recovery=%d armed=%u blocked=%u attempts=%u restored=%u panel=%s keep=%x collapse_ready=%u ",
		      s->stage, s->error, s->recovery, s->armed, s->blocked,
		      s->attempts, s->resumed, panel_name(main_fb.layout.panel),
		      s->keep, bl8000_display_power_collapse_ready());
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "hz=%u vfp=%u before_mhz=%u after_mhz=%u rdma=%x,%x dsi=%x,%x ",
		       s->before.hz, s->before.vfp, s->before.measured_mhz,
		       s->after.measured_mhz, s->before.rdma_irq,
		       s->after.rdma_irq, s->before.dsi_irq, s->after.dsi_irq);
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "level=%u kms=%u touch=%u vram_match=%d kms_err=%d pwm_err=%d touch_err=%d\n",
		       s->level, s->kms, s->touch, s->match, s->kms_error,
		       s->pwm_error, s->touch_error);
	mutex_unlock(&sleep_lock);
	return n;
}

static struct kobj_attribute sleep_attr = __ATTR(sleep, 0400, sleep_show, NULL);

static void __init bl8000_sleep_register(struct kobject *dir)
{
	if (sysfs_create_file(dir, &sleep_attr.attr))
		pr_warn("BL8000: display sleep diagnostics unavailable\n");
}
#endif

#ifdef CONFIG_DRM_BL8000_NATIVE
/* Opt-in via the dedicated boot image. Unknown or duplicate selections
 * cannot convert a working console boot into an experimental DMA session.
 */
static bool native_seen __initdata;
static bool native_requested __ro_after_init;

static int __init bl8000_native_profile(char *arg)
{
	native_requested = !native_seen && arg && !strcmp(arg, "native");
	native_seen = true;
	return 1;
}
__setup("bl8000.kms=", bl8000_native_profile);

bool bl8000_native_requested(void)
{
	return native_requested;
}

/* The DRM owner keeps its own mutex across a scanout transaction. This
 * second lock also serializes with fbcon copy work, preview, and suspend.
 * Successful callers must finish with bl8000_native_unlock(). No console
 * lock is taken here. In particular the IRQ never takes this mutex.
 */
int bl8000_native_lock(struct bl8000_native_pool *pool, bool owned)
{
	struct bl8000_fb *fb = &main_fb;
	unsigned int attempt;
	int ret;

	BUILD_BUG_ON(BL_FRAME != BL_NATIVE_FRAME);
	BUILD_BUG_ON(BL_PITCH != BL_NATIVE_PITCH);
	BUILD_BUG_ON(BL_WIDTH != BL_NATIVE_WIDTH || BL_HEIGHT != BL_NATIVE_HEIGHT);
	BUILD_BUG_ON(BL_FRAME % PAGE_SIZE);
	BUILD_BUG_ON(PAGE_SIZE != SZ_4K);
	if (!native_requested || !pool)
		return -EOPNOTSUPP;
	mutex_lock(&scan_lock);
	if (fb->result || !fb->info || !fb->staging || !fb->vram ||
	    !fb->connected || !fb->first_frame ||
	    fb->info->state != FBINFO_STATE_RUNNING)
		ret = -ENOLINK;
	else if (fb->preview || fb->kms_front != owned)
		ret = -EBUSY;
	else
		ret = bl_native_layout(fb->layout.base, fb->layout.size,
				       bl8000_scanout_slots(), pool);
	if (!ret)
		ret = bl8000_display_clocked();
	if (!ret) {
		const struct bl8000_panel_mode *m;

		pool->hz = bl8000_native_rate_hz();
		m = bl8000_panel_get_mode(fb->layout.panel, pool->hz);
		if (!bl_native_rate(pool->hz) || !m ||
		    m->hactive != BL_WIDTH || m->vactive != BL_HEIGHT)
			ret = -ESTALE;
		/* Keep the existing conservative reservation, including the
		 * second layer's vote after retiring the boot overlay. */
		else {
			/* GPU power votes can leave DVFSRC's target pending briefly.
			 * Retry only this read-only admission check; never change the
			 * existing bandwidth or OPP limits to get past a transition.
			 */
			for (attempt = 0; attempt < 50; attempt++) {
				ret = bl8000_rate_bandwidth(m);
				if (ret != -EAGAIN)
					break;
				if (attempt + 1 < 50)
					usleep_range(100, 200);
			}
			if (attempt)
				pr_info("BL8000 native bandwidth admission retries=%u result=%d\n",
					attempt, ret);
		}
	}
	if (ret)
		mutex_unlock(&scan_lock);
	return ret;
}

void bl8000_native_unlock(bool retain, int error)
{
	struct bl8000_fb *fb = &main_fb;
	bool redraw;

	lockdep_assert_held(&scan_lock);
	redraw = fb->kms_front && !retain;
	fb->kms_front = retain;
	fb->kms_error = error;
	/* The board and DRM have confirmed the console address before
	 * handback. Repaint all rows including changes lost while paused.
	 * If release is uncertain the caller must retain ownership.
	 */
	if (redraw)
		bl8000_dirty(fb->info, 0, BL_HEIGHT);
	mutex_unlock(&scan_lock);
}
#endif
