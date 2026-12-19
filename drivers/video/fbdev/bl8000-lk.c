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
#include <linux/fb.h>
#include <linux/initrd.h>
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
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <asm/cacheflush.h>
#include <asm/sections.h>
#include <dt-bindings/clock/mt6877-clk.h>

#include "bl8000-layout.h"
#include "bl8000-scanout.h"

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
	if (fb->kms_front || fb->preview)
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
