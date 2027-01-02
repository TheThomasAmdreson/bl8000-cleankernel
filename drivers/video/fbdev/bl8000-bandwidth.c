// SPDX-License-Identifier: GPL-2.0-only
/* Continuous BL8000 scanout is a memory client even when fbcon is idle. */
#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/of.h>
#include <linux/soc/mediatek/mt6877-dramc.h>
#include <linux/soc/mediatek/mt6877-pm-qos.h>
#include <linux/sysfs.h>

#include "bl8000-scanout.h"

#ifdef CONFIG_MT6877_HELIO_DVFSRC
struct bl8000_votes {
	struct mtk_pm_qos_request srt, hrt, core;
	struct clk *mm;
	unsigned long rate;
	unsigned int layers;
	u32 srt_mbs, hrt_mbs;
	u32 type;
	int boot_rate;
	int vopp;
	int clock_error;
	int error;
};

static struct bl8000_votes display = { .vopp = -1, .clock_error = -ENODEV };
static atomic_t dvfsrc_read_eagain_logged = ATOMIC_INIT(0);
static atomic_t dvfsrc_admission_logged = ATOMIC_INIT(0);

/*
 * Image +75c858..+75c8e8 (video), +721108..+7213ec (linear overlay),
 * +a1c450..+a1c474. Preserve integer truncation at each stage. The
 * physical planes count, not the number of copies in main video memory.
 */
static int bl8000_bandwidth(const struct bl8000_panel_mode *v, u32 type,
			    unsigned int layers, u32 *srt, u32 *hrt)
{
	unsigned int total, ratio, per_layer;
	u64 bytes, realtime;

	if (!v || !layers || layers > 2 || !type ||
	    v->hactive != 1080 || v->vactive != 2460 ||
	    v->vsa != 2 || v->vbp != 38 ||
	    !((v->hz == 120 && v->vfp == 40) ||
	      (v->hz == 90 && v->vfp == 889) ||
	      (v->hz == 60 && v->vfp == 2584)))
		return -EINVAL;
	bytes = (u64)v->hactive * v->vactive * 4;
	total = v->vactive + v->vfp + v->vsa + v->vbp;
	ratio = total * 100 / v->vactive;
	per_layer = bytes / 1000 * ratio / 100 * v->hz / 1000 * 133 / 100;
	realtime = bytes * v->hz / 1000 * total / v->vactive / 1000;
	*srt = per_layer * layers;
	*hrt = realtime * layers * 1000 / (type == 8 ? 880 : 900);
	return 0;
}

/* Validate all three parents. Do not select or reprogram one. */
static const char *display_source(struct clk *mm)
{
	struct clk *ck, *sel, *parent;

	if (!mm || strcmp(__clk_get_name(mm), "mm_disp_rdma0"))
		return NULL;
	ck = clk_get_parent(mm);
	if (!ck || strcmp(__clk_get_name(ck), "disp0_ck"))
		return NULL;
	sel = clk_get_parent(ck);
	if (!sel || strcmp(__clk_get_name(sel), "disp0_sel"))
		return NULL;
	parent = clk_get_parent(sel);
	return parent ? __clk_get_name(parent) : NULL;
}

/* The inherited clock must already match a board operating point.
 * Image +a1db04..+a1db48 requests a VCORE floor through class 5.
 */
static int __init display_vopp(struct bl8000_votes *q)
{
	struct device_node *np;
	const char *source = display_source(q->mm);
	unsigned long mhz = q->rate / 1000000UL;
	const char *property;
	u32 steps[4], desc[4], index;
	int ret = -1;

	if (!source || q->rate % 1000000UL || !__clk_is_enabled(q->mm))
		return -1;
	if (mhz == 546 && !strcmp(source, "mainpll_d4")) {
		index = 0;
		property = "disp_step0";
	} else if (mhz == 416 && !strcmp(source, "univpll_d6")) {
		index = 1;
		property = "disp_step1";
	} else {
		return -1;
	}

	np = of_find_compatible_node(NULL, NULL, "mediatek,mmdvfs_pmqos");
	if (!np)
		return -1;
	if (of_device_is_available(np) &&
	    !of_property_read_u32_array(np, "vopp_steps", steps, 4) &&
	    !of_property_read_u32_array(np, property, desc, 4) &&
	    desc[0] == mhz && desc[1] == 1 && !desc[2] &&
	    desc[3] == index + 10 && steps[index] == index + 1)
		ret = steps[index];
	of_node_put(np);
	return ret;
}

static int __init add_clock_vote(struct bl8000_votes *q)
{
	q->vopp = display_vopp(q);
	if (q->vopp < 0)
		return -ENODEV;
	return mtk_pm_qos_add_request(&q->core, MTK_PM_QOS_VCORE_OPP, q->vopp);
}

static int __init add_votes(struct bl8000_votes *q)
{
	int ret;

	ret = mtk_pm_qos_add_request(&q->srt, MTK_PM_QOS_MEMORY_BANDWIDTH,
				     q->srt_mbs);
	if (ret)
		return ret;
	ret = mtk_pm_qos_add_request(&q->hrt, MTK_PM_QOS_HRT_BANDWIDTH,
				     q->hrt_mbs);
	if (!ret)
		return 0;
	mtk_pm_qos_remove_request(&q->srt);
	return ret;
}

static ssize_t bandwidth_show(struct kobject *kobj,
			      struct kobj_attribute *attr, char *buf)
{
	struct bl8000_votes *q = &display;
	struct mt6877_display_status hw = { };
	const char *source = display_source(q->mm);
	int ret = mt6877_dvfsrc_display_status(&hw);

	return scnprintf(buf, PAGE_SIZE,
			 "vote=%d layers=%u srt=%u hrt=%u vopp=%d clock_vote=%d mm0=%lu mm=%lu source=%s type=%u dram0=%d dram=%d hw=%d srt100=%u hrt30=%u req=%x level=%x target=%x level_vopp=%d level_ddr=%d hrt_opp=%d forced=%u\n",
			 q->error, q->layers, q->srt_mbs, q->hrt_mbs, q->vopp,
			 q->clock_error, q->rate,
			 q->mm ? clk_get_rate(q->mm) : 0,
			 source ?: "unknown", q->type, q->boot_rate,
			 mtk_dramc_get_data_rate(), ret, hw.srt_units,
			 hw.hrt_units, hw.request, hw.level, hw.target,
			 hw.vcore_opp, hw.ddr_opp, hw.hrt_opp, hw.forced);
}
static struct kobj_attribute bandwidth_attr = __ATTR_RO(bandwidth);
#endif

/* VFP changes the time spent in blanking. The instantaneous scanout rate
 * stays the same. Never lower a vote inherited from the 120 Hz handoff.
 * Compare encoded units with commit_data, cases 4 and 12, before writing.
 */
int bl8000_rate_bandwidth(const struct bl8000_panel_mode *mode)
{
#ifdef CONFIG_MT6877_HELIO_DVFSRC
	struct bl8000_votes *q = &display;
	struct mt6877_display_status hw;
	const char *source;
	u32 srt, hrt, need_srt, need_hrt, reject = 0;
	int ret;

	if (q->error || q->clock_error || !q->mm || q->vopp < 1 ||
	    q->vopp > 2 || !__clk_is_enabled(q->mm) ||
	    !mtk_pm_qos_request_active(&q->srt) ||
	    !mtk_pm_qos_request_active(&q->hrt) ||
	    !mtk_pm_qos_request_active(&q->core))
		return -ENOLINK;
	source = display_source(q->mm);
	if (!source || clk_get_rate(q->mm) != q->rate ||
	    strcmp(source, q->vopp == 1 ? "mainpll_d4" : "univpll_d6"))
		return -ESTALE;
	ret = bl8000_bandwidth(mode, q->type, q->layers, &srt, &hrt);
	if (ret)
		return ret;
	if (srt / 100 > q->srt_mbs / 100 ||
	    DIV_ROUND_UP(hrt, 30) > DIV_ROUND_UP(q->hrt_mbs, 30))
		return -ERANGE;
	ret = mt6877_dvfsrc_display_status(&hw);
	need_srt = srt / 100;
	need_hrt = DIV_ROUND_UP(hrt, 30);
	if (ret) {
		if (ret == -EAGAIN &&
		    atomic_cmpxchg(&dvfsrc_read_eagain_logged, 0, 1) == 0)
			pr_err("BL8000 DVFSRC admission reject=status-read rc=%d need_srt=%u need_hrt=%u vote_srt=%u vote_hrt=%u vopp=%d\n",
					   ret, need_srt, need_hrt, q->srt_mbs,
					   q->hrt_mbs, q->vopp);
		return ret;
	}
	if (hw.target)
		reject |= BIT(0);
	if (hw.forced)
		reject |= BIT(1);
	if (hw.vcore_opp < 0 || hw.vcore_opp > q->vopp)
		reject |= BIT(2);
	if (hw.ddr_opp < 0 || hw.hrt_opp < 0 || hw.ddr_opp > hw.hrt_opp)
		reject |= BIT(3);
	if (((hw.request >> 4) & 7) > 4)
		reject |= BIT(4);
	if (((hw.request >> 4) & 7) < 4U - q->vopp)
		reject |= BIT(5);
	if (hw.srt_units < need_srt || hw.srt_units == 0xff)
		reject |= BIT(6);
	if (hw.hrt_units < need_hrt || hw.hrt_units == 0x3ff)
		reject |= BIT(7);
	if (reject) {
		if (atomic_cmpxchg(&dvfsrc_admission_logged, 0, 1) == 0)
			pr_err("BL8000 DVFSRC admission reject=0x%x target=%u forced=%u vcore=%d/%d request=0x%x req_level=%u ddr=%d hrt=%d srt=%u/%u hrt_units=%u/%u vote_srt=%u vote_hrt=%u\n",
				   reject, hw.target, hw.forced, hw.vcore_opp,
				   q->vopp, hw.request, (hw.request >> 4) & 7,
				   hw.ddr_opp, hw.hrt_opp, hw.srt_units, need_srt,
				   hw.hrt_units, need_hrt, q->srt_mbs, q->hrt_mbs);
		return -EAGAIN;
	}
	return 0;
#else
	return -EOPNOTSUPP;
#endif
}

void __init bl8000_clock_vote(struct clk *mm)
{
#ifdef CONFIG_MT6877_HELIO_DVFSRC
	struct bl8000_votes *q = &display;

	q->mm = mm;
	q->rate = clk_get_rate(mm);
	q->clock_error = add_clock_vote(q);
	pr_info("BL8000: inherited mm=%lu vopp=%d request=%d\n",
		q->rate, q->vopp, q->clock_error);
#endif
}

void __init bl8000_bandwidth_init(struct kobject *dir,
				  const struct bl8000_panel_mode *mode,
				  unsigned int layers)
{
#ifdef CONFIG_MT6877_HELIO_DVFSRC
	struct bl8000_votes *q = &display;

	q->layers = layers;
	q->error = -ENODEV;
	if (mtk_dramc_ready()) {
		q->type = mtk_dramc_get_ddr_type();
		q->boot_rate = mtk_dramc_get_data_rate();
		q->error = bl8000_bandwidth(mode, q->type, layers,
					     &q->srt_mbs, &q->hrt_mbs);
		if (!q->error)
			q->error = add_votes(q);
	}
	/* The display survives a blank. Hold the requests for the lifetime
	 * of the scanout, including when a plane has only been masked.
	 */
	pr_info("BL8000: display mm=%lu layers=%u srt=%u hrt=%u vopp=%d vote=%d\n",
		q->rate, q->layers, q->srt_mbs, q->hrt_mbs, q->vopp, q->error);
	if (sysfs_create_file(dir, &bandwidth_attr.attr))
		pr_warn("BL8000: bandwidth diagnostics unavailable\n");
#endif
}
