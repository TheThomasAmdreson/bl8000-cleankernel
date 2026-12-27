// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 Helio DVFSRC. Image +0x1c046b4, +0x1c04b00,
 * +0xe26154..+0xe26e28, +0xe27b18..+0xe280b4, +0xe28aa4..+0xe29794.
 */
#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/soc/mediatek/mt6877-devinfo.h>
#include <linux/soc/mediatek/mt6877-dramc.h>
#include <linux/soc/mediatek/mt6877-pm-qos.h>

#include "internal.h"

#define DVFSRC_SMC		0xc2000226
#define SPM_INIT		0
#define SPM_ENABLE		1
#define SPM_PW_CMD		3
#define SPM_STATUS		5
#define DVFS_BASIC		0x000
#define DVFS_MODEL		0x008
#define DVFS_REQ		0x00c
#define DVFS_SCP		0x06c
#define DVFS_INT		0x0c4
#define DVFS_INT_EN		0x0c8
#define DVFS_INT_CLR		0x0cc
#define DVFS_VCORE_ARG		0x610
#define DVFS_LEVEL		0xd44
#define DVFS_TARGET		0xd48
#define DVFS_FORCE		0xd70
#define DVFS_VCORE_STEP		6250
#define DVFS_VCORE_BASE		400000

struct level_map {
	u8 vcore;
	u8 ddr;
};

struct dvfs_reg {
	u16 offset;
	u32 value;
};

#include "tables.h"

struct mt6877_dvfsrc;

struct dvfs_notify {
	struct notifier_block nb;
	struct mt6877_dvfsrc *rc;
	u8 request;
};

struct mt6877_dvfsrc {
	struct device *dev;
	void __iomem *base;
	void __iomem *spm;
	struct regulator *supply;
	struct mutex lock;
	struct dvfs_notify notify[ARRAY_SIZE(qos_map)];
	struct mtk_pm_qos_request req[8];
	u32 flag;
	u32 rsv;
	bool enabled;
	bool forced;
};

static const u8 request_class[] = {
	MTK_PM_QOS_MEMORY_EXT_BANDWIDTH,
	MTK_PM_QOS_DDR_OPP,
	MTK_PM_QOS_VCORE_OPP,
	MTK_PM_QOS_SCP_VCORE_REQUEST,
	MTK_PM_QOS_POWER_MODEL_DDR_REQUEST,
	MTK_PM_QOS_POWER_MODEL_VCORE_REQUEST,
	MTK_PM_QOS_VCORE_DVFS_FORCE_OPP,
	MTK_PM_QOS_HRT_BANDWIDTH,
};
static const u8 request_init[] = { 0, 0, 0, 16, 0, 0, 32, 0 };

static u32 vcore_uv[5], dram_khz[8];
static bool vcore_ready, dram_ready;
static bool vcore_complete;
static struct mt6877_dvfsrc *controller;
static int controller_error = -EPROBE_DEFER;

static int spm_call(unsigned int cmd, u32 arg, u32 data)
{
	struct arm_smccc_res res;

	arm_smccc_smc(DVFSRC_SMC, cmd, arg, data, 0, 0, 0, 0, &res);
	return (s32)res.a0;
}

static u32 scale_uv(u32 uv, u32 mode)
{
	if (mode == 3)
		return rounddown(uv * 95 / 100, DVFS_VCORE_STEP);
	if (mode == 1)
		return roundup(uv * 105 / 100, DVFS_VCORE_STEP);
	return uv;
}

/* +0x1c046d4. PMIC command indices and level numbers are identical here.
 * No writable voltage table and no fallback when calibration is missing.
 */
static int __init dvfsrc_setup_vcore(void)
{
	struct device_node *np;
	struct resource res;
	void __iomem *base;
	u32 rsv, mode, variant, bin, trim, efuse;
	unsigned int i;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	if (devinfo_get_size() <= 210)
		return -ENODATA;
	np = of_find_compatible_node(NULL, NULL, "mediatek,dvfsrc");
	if (!np)
		return -ENODEV;
	if (!of_device_is_available(np) || of_address_to_resource(np, 0, &res) ||
	    res.start != 0x10012000 || resource_size(&res) < 0x1000) {
		of_node_put(np);
		return -EINVAL;
	}
	base = of_iomap(np, 0);
	of_node_put(np);
	if (!base)
		return -ENOMEM;
	rsv = readl(base + DVFS_VCORE_ARG);
	iounmap(base);
	mode = rsv & 3;
	variant = (rsv >> 20) & 3;
	efuse = get_devinfo_with_index(210);
	bin = (efuse >> 4) & 0xf;
	trim = efuse & 0xf;

	vcore_uv[0] = variant ? 750000 : 725000;
	vcore_uv[1] = 725000;
	if ((rsv & BIT(7)) && variant == 1 && trim != 1 && trim != 2 &&
	    bin < ARRAY_SIZE(vcore_bins[0]))
		vcore_uv[1] -= vcore_bins[!!(rsv & BIT(6))][bin] * DVFS_VCORE_STEP;
	vcore_uv[2] = 650000;
	vcore_uv[3] = 600000;
	if ((rsv & BIT(16)) || trim == 1)
		vcore_uv[4] = 600000;
	else if (trim == 2)
		vcore_uv[4] = 575000;
	else
		vcore_uv[4] = 550000;

	for (i = 0; i < ARRAY_SIZE(vcore_uv); i++) {
		vcore_uv[i] = scale_uv(vcore_uv[i], mode);
		if (vcore_uv[i] < DVFS_VCORE_BASE ||
		    (i && vcore_uv[i] > vcore_uv[i - 1]))
			return -ERANGE;
	}
	for (i = 0; i < ARRAY_SIZE(vcore_uv); i++) {
		u32 code = DIV_ROUND_UP(vcore_uv[i] - DVFS_VCORE_BASE,
					DVFS_VCORE_STEP);

		ret = spm_call(SPM_PW_CMD, i, code);
		if (ret < 0) {
			pr_err("dvfsrc: PWRAP command %u failed: %d\n", i, ret);
			return -EIO;
		}
	}
	vcore_ready = true;
	return 0;
}

static int __init dvfsrc_opp_init(void)
{
	int ret = dvfsrc_setup_vcore();

	smp_store_release(&vcore_complete, true);
	return ret;
}
/* Registration +0x1cb8838, level 5s. */
fs_initcall_sync(dvfsrc_opp_init);

/* Image +0x8b051c calls get_vcore_uv_table (+0xe27ae0). */
int mt6877_dvfsrc_vcore_uv(unsigned int level)
{
	if (level >= ARRAY_SIZE(vcore_uv))
		return -EINVAL;
	if (!smp_load_acquire(&vcore_complete))
		return -EPROBE_DEFER;
	if (!vcore_ready)
		return -ENODEV;
	return vcore_uv[level];
}

static int dvfsrc_read_dram_steps(void)
{
	unsigned int i;

	if (dram_ready)
		return 0;
	if (!mtk_dramc_ready())
		return -EPROBE_DEFER;
	for (i = 0; i < ARRAY_SIZE(dram_khz); i++) {
		int mhz = mtk_dramc_get_steps_freq(i);

		if (mhz <= 0 || mhz > U32_MAX / 1000)
			return -ERANGE;
		dram_khz[i] = mhz * 1000U;
	}
	dram_ready = true;
	return 0;
}

static int __init dvfsrc_dram_opp_init(void)
{
	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	return dvfsrc_read_dram_steps();
}
device_initcall_sync(dvfsrc_dram_opp_init);

static void dvfs_update(struct mt6877_dvfsrc *rc, u32 reg, u32 mask, u32 value)
{
	u32 old = readl(rc->base + reg);

	writel((old & ~mask) | (value & mask), rc->base + reg);
}

static u32 level_now(struct mt6877_dvfsrc *rc)
{
	u32 bitmap = readl(rc->base + DVFS_LEVEL);

	return bitmap ? __ffs(bitmap) : ARRAY_SIZE(level_map);
}

static bool meets_target(struct mt6877_dvfsrc *rc, bool core, u32 target)
{
	u32 level = level_now(rc);

	if (level >= ARRAY_SIZE(level_map))
		return false;
	return (core ? level_map[level].vcore : level_map[level].ddr) <= target;
}

static int wait_target(struct mt6877_dvfsrc *rc, bool core, u32 target)
{
	unsigned int i;
	u32 pending;

	if (rc->forced)
		return 0;
	udelay(1);
	if (readl_poll_timeout_atomic(rc->base + DVFS_TARGET, pending,
				      !pending, 1, 1000))
		return -ETIMEDOUT;
	udelay(1);
	for (i = 0; i < 1000; i++) {
		if (meets_target(rc, core, target))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

/* The PM QoS notification cannot propagate a failed hardware transition.
 * Check the same request field and level as commit_data, case 8. This
 * function is sleepable and must be called after dropping the QoS lock.
 */
int mt6877_dvfsrc_check_scp(unsigned int gear)
{
	struct mt6877_dvfsrc *rc = smp_load_acquire(&controller);
	int ret;

	if (gear >= ARRAY_SIZE(vcore_uv))
		return -EINVAL;
	if (!rc)
		return READ_ONCE(controller_error);
	mutex_lock(&rc->lock);
	if (!rc->enabled)
		ret = -ENODEV;
	else if (((readl(rc->base + DVFS_SCP) >> 12) & 7) != gear)
		ret = -EAGAIN;
	else if (rc->forced)
		ret = meets_target(rc, true, 4 - gear) ? 0 : -EBUSY;
	else
		ret = wait_target(rc, true, 4 - gear);
	mutex_unlock(&rc->lock);
	return ret;
}

static unsigned int isp_hrt_level(struct mt6877_dvfsrc *rc, u32 bw)
{
	bool variant = rc->rsv & GENMASK(21, 20);

	if (bw < 1920)
		return 7;
	if (bw < 2880)
		return 6;
	if (bw < 3840)
		return 5;
	if (bw < 4478)
		return 4;
	if (bw < 6400)
		return 3;
	if (bw < (variant ? 9407 : 10452))
		return 2;
	return bw < (variant ? 11432 : 12627);
}

/* A PM QoS request can outlive a failed or pending transition. Sample
 * LEVEL on both sides of the requests and reject ambiguous bitmaps. Keep
 * the raw registers available to observers during a hardware transition.
 */
int mt6877_dvfsrc_display_status(struct mt6877_display_status *status)
{
	/* Paired with publication after a complete controller probe. */
	struct mt6877_dvfsrc *rc = smp_load_acquire(&controller);
	u32 target, level;
	unsigned int index;
	int ret = 0;

	*status = (struct mt6877_display_status){
		.vcore_opp = -1, .ddr_opp = -1, .hrt_opp = -1,
	};
	if (!rc)
		return READ_ONCE(controller_error);
	mutex_lock(&rc->lock);
	if (!rc->enabled) {
		ret = -ENODEV;
		goto out;
	}
	target = readl(rc->base + DVFS_TARGET);
	level = readl(rc->base + DVFS_LEVEL);
	status->srt_units = readl(rc->base + 0x26c) & 0xff;
	status->hrt_units = readl(rc->base + 0x290) & 0x3ff;
	status->request = readl(rc->base + DVFS_REQ);
	status->level = readl(rc->base + DVFS_LEVEL);
	status->target = readl(rc->base + DVFS_TARGET);
	status->forced = rc->forced;
	if (target || status->target || level != status->level ||
	    !level || (level & (level - 1)))
		goto out;
	index = __ffs(level);
	if (index >= ARRAY_SIZE(level_map))
		goto out;
	status->vcore_opp = level_map[index].vcore;
	status->ddr_opp = level_map[index].ddr;
	/* Same HRT encoding and OPP table as commit_data(), case 12. */
	if (status->hrt_units != 0x3ff)
		status->hrt_opp = isp_hrt_level(rc, status->hrt_units * 30);
out:
	mutex_unlock(&rc->lock);
	return ret;
}

static int dvfs_force(struct mt6877_dvfsrc *rc, u32 target, bool wait)
{
	unsigned int i;
	int ret = 0;

	if (target >= ARRAY_SIZE(level_map)) {
		dvfs_update(rc, DVFS_BASIC, BIT(15), 0);
		writel(0, rc->base + DVFS_FORCE);
		rc->forced = false;
		return 0;
	}
	rc->forced = true;
	writel(BIT(target), rc->base + DVFS_FORCE);
	dvfs_update(rc, DVFS_BASIC, BIT(15), BIT(15));
	if (wait) {
		for (i = 0; i < 1000 && level_now(rc) != target; i++)
			udelay(1);
		if (i == 1000)
			ret = -ETIMEDOUT;
	}
	writel(0, rc->base + DVFS_FORCE);
	return ret;
}

static int commit_data(struct mt6877_dvfsrc *rc, u8 request, s32 value, bool wait)
{
	static const u16 bandwidth_reg[14] = {
		[2] = 0x264, [3] = 0x268, [4] = 0x26c, [5] = 0x270, [13] = 0x260,
	};
	u32 v;
	int ret = 0;

	if (wait && spm_call(SPM_STATUS, 0, 0) == 0) {
		if (spm_call(SPM_INIT, 0, 0) < 0 ||
		    spm_call(SPM_ENABLE, 0x400, 0) < 0)
			return -EIO;
	}

	switch (request) {
	case 1:
		/* The factory switch starts at 2. */
		break;
	case 2:
	case 3:
	case 4:
	case 5:
	case 13:
		v = min_t(u32, max(value, 0) / 100, 255);
		writel(v, rc->base + bandwidth_reg[request]);
		break;
	case 6:
		v = min_t(u32, value, 7);
		dvfs_update(rc, DVFS_REQ, GENMASK(14, 12), (7 - v) << 12);
		if (wait)
			ret = wait_target(rc, false, v);
		break;
	case 7:
		if (value < 0)
			return -EINVAL;
		v = min_t(u32, value, 4);
		dvfs_update(rc, DVFS_REQ, GENMASK(6, 4), (4 - v) << 4);
		if (wait)
			ret = wait_target(rc, true, v);
		if (wait && !rc->forced && rc->supply) {
			int uv = regulator_get_voltage(rc->supply);

			if (uv > 0 && uv < vcore_uv[v])
				dev_warn_ratelimited(rc->dev,
						     "VCORE readback %d below %u\n",
						     uv, vcore_uv[v]);
		}
		break;
	case 8:
		v = (u32)value > 4 ? 0 : value;
		dvfs_update(rc, DVFS_SCP, GENMASK(14, 12), v << 12);
		if (wait)
			ret = wait_target(rc, true, 4 - v);
		break;
	case 9:
		v = (u32)value > 7 ? 0 : value;
		dvfs_update(rc, DVFS_MODEL, GENMASK(14, 12), v << 12);
		break;
	case 10:
		v = (u32)value > 4 ? 0 : value;
		dvfs_update(rc, DVFS_MODEL, GENMASK(6, 4), v << 4);
		break;
	case 11:
		ret = dvfs_force(rc, value, wait);
		break;
	case 12:
		v = DIV_ROUND_UP((u32)max(value, 0), 30);
		writel(min_t(u32, v, 1023), rc->base + 0x290);
		if (wait)
			ret = wait_target(rc, false, isp_hrt_level(rc, v * 30));
		break;
	default:
		return -EINVAL;
	}
	return ret;
}

static int dvfsrc_notify(struct notifier_block *nb, unsigned long value, void *data)
{
	struct dvfs_notify *event = container_of(nb, struct dvfs_notify, nb);
	struct mt6877_dvfsrc *rc = event->rc;
	int ret = 0;

	mutex_lock(&rc->lock);
	if (rc->enabled)
		ret = commit_data(rc, event->request, value, true);
	mutex_unlock(&rc->lock);
	if (ret)
		dev_err_ratelimited(rc->dev, "QoS request %u failed: %d\n",
				    event->request, ret);
	return NOTIFY_OK;
}

static irqreturn_t helio_dvfsrc_interrupt(int irq, void *arg)
{
	struct mt6877_dvfsrc *rc = arg;
	u32 status = readl(rc->base + DVFS_INT);

	writel(status, rc->base + DVFS_INT_CLR);
	writel(0, rc->base + DVFS_INT_CLR);
	if (status & BIT(1)) {
		dvfs_update(rc, DVFS_INT_EN, BIT(1), 0);
		dev_warn_ratelimited(rc->dev, "DVFS transition timeout\n");
	}
	if (status & BIT(2)) {
		u32 level = level_now(rc);

		if (level < ARRAY_SIZE(level_map))
			dev_dbg(rc->dev, "level %u %u uV %u kHz target %#x\n",
				level, vcore_uv[level_map[level].vcore],
				dram_khz[level_map[level].ddr],
				readl(rc->base + DVFS_TARGET));
	}
	return IRQ_HANDLED;
}

static int dvfsrc_platform_init(struct mt6877_dvfsrc *rc)
{
	unsigned int i;
	u32 flags;
	int ret;

	ret = mtk_dbgtop_cfg_dvfsrc();
	if (ret)
		return ret;
	ret = mt6877_qos_enable_dvfsrc();
	if (ret)
		dev_warn(rc->dev, "SSPM QoS enable: %d\n", ret);
	for (i = 0; i < ARRAY_SIZE(qos_map); i++) {
		ret = commit_data(rc, i + 1, mtk_pm_qos_request(qos_map[i]), false);
		if (ret)
			return ret;
	}
	flags = 0x400 | ((rc->flag & 3) << 3);
	spm_call(SPM_STATUS, 0, 0);
	if (spm_call(SPM_INIT, 0, 0) < 0 ||
	    spm_call(SPM_ENABLE, flags, 0) < 0)
		return -EIO;

	rc->rsv = readl(rc->base + DVFS_VCORE_ARG);
	if (rc->rsv & GENMASK(21, 20))
		writel(0x7000, rc->base + 0x18);
	for (i = 0; i < ARRAY_SIZE(init_regs); i++)
		writel(init_regs[i].value, rc->base + init_regs[i].offset);
	if (rc->rsv & GENMASK(21, 20)) {
		writel(0x2ca82ca8, rc->base + 0xd38);
		writel(0x24bf1900, rc->base + 0xac8);
		writel(0x2ca72ca7, rc->base + 0xd3c);
		writel(0x24be18ff, rc->base + 0xad4);
		writel(0, rc->base + 0x18);
	}
	rc->enabled = true;
	return 0;
}

/* +0xe280d0 requests vgpu11 by name. The factory DT names the PMIC
 * output but omits vgpu11-supply on dvfsrc. Avoid permanently caching
 * the dummy regulator when the real provider is still in deferred probe.
 */
static int dvfsrc_get_supply(struct mt6877_dvfsrc *rc)
{
	struct device_node *np;
	const char *name;
	bool expected;
	int ret;

	rc->supply = devm_regulator_get_optional(rc->dev, "vgpu11");
	if (!IS_ERR(rc->supply))
		return 0;
	ret = PTR_ERR(rc->supply);
	rc->supply = NULL;
	if (ret != -ENODEV)
		return ret;

	np = of_find_node_by_name(NULL, "buck_vgpu11");
	expected = np && of_device_is_available(np) &&
		!of_property_read_string(np, "regulator-name", &name) &&
		!strcmp(name, "vgpu11");
	of_node_put(np);
	if (expected)
		return -EPROBE_DEFER;
	dev_warn(rc->dev, "vgpu11 not described, skipping readback\n");
	return 0;
}

static int dvfsrc_start(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_dvfsrc *rc;
	struct resource *res;
	int irq, ret;
	unsigned int i, nreq = 0, nnotify = 0;

	if (!of_machine_is_compatible("mediatek,MT6877") || !vcore_ready)
		return -ENODEV;
	ret = dvfsrc_read_dram_steps();
	if (ret)
		return ret;
	if (spm_call(SPM_STATUS, 0, 0) <= 0)
		return -ENODEV;
	rc = devm_kzalloc(dev, sizeof(*rc), GFP_KERNEL);
	if (!rc)
		return -ENOMEM;
	rc->dev = dev;
	mutex_init(&rc->lock);
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x10012000 || resource_size(res) < 0x1000)
		return -EINVAL;
	rc->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(rc->base))
		return PTR_ERR(rc->base);
	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (!res || res->start != 0x10006000 || resource_size(res) < 0x1000)
		return -EINVAL;
	rc->spm = devm_ioremap(dev, res->start, resource_size(res));
	if (!rc->spm)
		return -ENOMEM;
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	ret = dvfsrc_get_supply(rc);
	if (ret)
		return ret;

	of_property_read_u32(dev->of_node, "dvfsrc_flag", &rc->flag);
	for (i = 0; i < ARRAY_SIZE(request_class); i++) {
		ret = mtk_pm_qos_add_request(&rc->req[i], request_class[i],
					     request_init[i]);
		if (ret)
			goto undo;
		nreq++;
	}
	for (i = 0; i < ARRAY_SIZE(qos_map); i++) {
		rc->notify[i].rc = rc;
		rc->notify[i].request = i + 1;
		rc->notify[i].nb.notifier_call = dvfsrc_notify;
		ret = mtk_pm_qos_add_notifier(qos_map[i], &rc->notify[i].nb);
		if (ret)
			goto undo;
		nnotify++;
	}
	mutex_lock(&rc->lock);
	ret = dvfsrc_platform_init(rc);
	mutex_unlock(&rc->lock);
	if (ret)
		goto undo;

	/* +0xe295c8 and +0xe295d8 release the two initial OPP 0 votes. */
	mtk_pm_qos_update_request(&rc->req[1], 16);
	mtk_pm_qos_update_request(&rc->req[2], 16);
	ret = devm_request_irq(dev, irq, helio_dvfsrc_interrupt, 0,
			       "helio-dvfsrc", rc);
	if (!ret) {
		platform_set_drvdata(pdev, rc);
		return 0;
	}
undo:
	while (nnotify) {
		i = --nnotify;
		mtk_pm_qos_remove_notifier(qos_map[i], &rc->notify[i].nb);
	}
	while (nreq)
		mtk_pm_qos_remove_request(&rc->req[--nreq]);
	return ret;
}

static int helio_dvfsrc_probe(struct platform_device *pdev)
{
	int ret;

	if (smp_load_acquire(&controller))
		return -EBUSY;
	ret = dvfsrc_start(pdev);
	if (!ret)
		smp_store_release(&controller, platform_get_drvdata(pdev));
	else if (ret != -EPROBE_DEFER)
		WRITE_ONCE(controller_error, -ENODEV);
	return ret;
}

static const struct of_device_id helio_dvfsrc_match[] = {
	{ .compatible = "mediatek,dvfsrc" },
	{ }
};

static struct platform_driver helio_dvfsrc_driver = {
	.probe = helio_dvfsrc_probe,
	.driver = {
		.name = "helio-dvfsrc",
		.of_match_table = helio_dvfsrc_match,
		.suppress_bind_attrs = true,
	},
};

static int __init helio_dvfsrc_init(void)
{
	return platform_driver_register(&helio_dvfsrc_driver);
}
/* Registration +0x1cb9f20, level 7s. */
late_initcall_sync(helio_dvfsrc_init);
