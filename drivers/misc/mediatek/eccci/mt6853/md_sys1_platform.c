// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2019 MediaTek Inc.
 * BL8000 MD1 power and platform operations. The callback ABI and verified
 * MT6877 paths are adapted from ruby GPL ECCCI mt6853/md_sys1_platform.c.
 * See Documentation/bl8000/md-power.rst for factory Image and LK offsets.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/mfd/mt6359p-lbat.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/soc/mediatek/mt6877-md-power.h>
#include <linux/soc/mediatek/mt6877-sspm.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <dt-bindings/clock/mt6877-clk.h>

#include "../modem_sys.h"
#if IS_BUILTIN(CONFIG_MTK_NET_CCMNI)
#include "../hif/ccci_hif_dpmaif.h"
#endif
#include "md_sys1_platform.h"
#include "modem_secure_base.h"
#include "md1-rails.h"
#ifdef CONFIG_BL8000_POWER
#include "../../../../power/supply/bl8000-power-internal.h"
#endif

#define MD1_HIFS		(BIT(CCIF_HIF_ID) | BIT(DPMAIF_HIF_ID))
#define MD1_CLK_MODE		GENMASK(9, 8)
#define MD1_SPM_CFG		0x0b160001
#define MD1_SPM_SOURCE		BIT(15)
#define MD1_SPM_REG		8
#define MD1_CHECK_COUNT		100
#define MD1_CHECK_MS		20
#define MD1_WATCH_MS		1000

struct mt6877_md_power {
	struct ccci_plat_val plat;
	struct platform_device *pdev;
	struct clk *gate;
	struct regmap *top;
	struct regmap *spm;
	struct md1_rails rails;
	struct mutex lock;
	struct notifier_block low;
	struct delayed_work monitor;
	unsigned int top_restore;
	unsigned int top_expected;
	int error;
	int cleanup;
	atomic_t battery_fault;
	bool active;
	bool adopted;
	bool gate_held;
	bool gate_uncertain;
	bool flight_owned;
	bool flight;
	bool top_owned;
	bool released;
	bool stopping;
	bool removed;
	bool suspended;
};

static struct mt6877_md_power *md1_context(struct ccci_modem *md)
{
	struct mt6877_md_power *p;

	if (!md || md->index || !md->hw_info)
		return NULL;
	p = md->hw_info->power;
	return p && p->pdev == md->plat_dev ? p : NULL;
}

bool mt6877_md_power_active(struct ccci_modem *md)
{
	struct mt6877_md_power *p = md1_context(md);

	return p && smp_load_acquire(&p->active);
}

int mt6877_md_power_error(struct ccci_modem *md)
{
	struct mt6877_md_power *p = md1_context(md);

	return p ? READ_ONCE(p->cleanup) ?: READ_ONCE(p->error) : -ENODEV;
}

static int md1_start_allowed(struct mt6877_md_power *p)
{
	int ret;

	if (!p || p->removed)
		return -ENODEV;
	if (p->stopping || p->suspended)
		return -EBUSY;
	if (p->cleanup)
		return p->cleanup;
	if (atomic_read(&p->battery_fault))
		return -EHOSTDOWN;
	ret = bl8000_md_hif_permit(0);
	return ret ?: bl8000_md_start_permit(0);
}

int mt6877_md_runtime_ready(struct ccci_modem *md)
{
	struct mt6877_md_power *p = md1_context(md);
	int ret;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	ret = md1_start_allowed(p);
	if (!ret && (!p->active || !p->adopted || !p->gate_held ||
		     p->gate_uncertain || !p->released || p->flight ||
		     p->error))
		ret = -EHOSTDOWN;
	mutex_unlock(&p->lock);
	return ret;
}

/* The hardware low-voltage comparators remain owned by mt-pmic. This
 * is a separate bench admission check using the same range as 0.6.
 * No guessed SOC, modem TX power or battery current limit.
 */
static int md1_battery_check(void)
{
#ifdef CONFIG_BL8000_POWER
	struct bl8000_battery_reading r;
	u64 now;
	int i, ret;

	/* The shared ADC consumer uses trylock. A concurrent battery
	 * sample is transient. Never substitute an older measurement. */
	for (i = 0; i < 5; i++) {
		ret = bl8000_battery_snapshot(&r);
		if (ret != -EBUSY)
			break;
		usleep_range(10000, 20000);
	}
	if (ret)
		return ret;
	now = ktime_get_boot_ns();
	if (!r.time_ns || now < r.time_ns || now - r.time_ns > 2 * NSEC_PER_SEC)
		return -ESTALE;
	if (r.uv < 3495000 || r.uv >= 4450000 ||
	    r.decic < 160 || r.decic >= 390)
		return -ERANGE;
	return 0;
#else
	return -EOPNOTSUPP;
#endif
}

static int md1_low_battery(struct notifier_block *nb, unsigned long event,
			    void *data)
{
	struct mt6877_md_power *p =
		container_of(nb, struct mt6877_md_power, low);

	atomic_set(&p->battery_fault, event != MT6359P_LBAT_NORMAL);
	if (event != MT6359P_LBAT_NORMAL && smp_load_acquire(&p->active))
		bl8000_md_request_stop(-EHOSTDOWN);
	return NOTIFY_OK;
}

static void md1_monitor(struct work_struct *work)
{
	struct mt6877_md_power *p = container_of(to_delayed_work(work),
						struct mt6877_md_power, monitor);
	bool on;
	int ret;

	if (!smp_load_acquire(&p->active))
		return;
	ret = md1_battery_check();
	mutex_lock(&p->lock);
	if (p->active && p->released && !p->stopping && !p->removed) {
		if (!ret)
			ret = md1_start_allowed(p);
		if (!ret)
			ret = mt6877_md1_pg_state(p->gate, &on);
		if (!ret && (!on || !p->gate_held || p->gate_uncertain))
			ret = -EHOSTDOWN;
		if (ret) {
			WRITE_ONCE(p->error, ret);
			bl8000_md_request_stop(ret);
		} else {
			schedule_delayed_work(&p->monitor,
					      msecs_to_jiffies(MD1_WATCH_MS));
		}
	}
	mutex_unlock(&p->lock);
}

/* No caller-controlled service ID or address. Shadow status words stay
 * inside this driver. The firmware owns PLL sequencing on this platform.
 */
static int md1_power_call(unsigned int operation)
{
	struct arm_smccc_res res;

	switch (operation) {
	case MD_CHECK_DONE:
	case MD_CHECK_FLAG:
	case MD_BOOT_STATUS:
	case MD_KERNEL_BOOT_UP:
		break;
	default:
		return -EINVAL;
	}

	arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL, MD_POWER_CONFIG,
		      operation, 0, 0, 0, 0, 0, &res);
	if (operation == MD_CHECK_FLAG)
		return (s32)res.a0 < 0 ? -EIO : 0;
	if (operation == MD_CHECK_DONE && (s32)res.a0 > 0)
		return -EAGAIN;
	return res.a0 ? -EIO : 0;
}

static int flight_mode_set_by_atf(struct mt6877_md_power *p, bool flight)
{
	struct arm_smccc_res res;
	int ret;

	if (!flight) {
		ret = md1_start_allowed(p);
		if (ret)
			return ret;
		/* A lost response does not prove the state was unchanged. */
		p->flight_owned = true;
	} else if (!p->flight_owned) {
		return -EPERM;
	}
	arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL, MD_FLIGHT_MODE_SET,
		      flight, 0, 0, 0, 0, 0, &res);
	if (res.a0)
		return -EIO;
	p->flight = flight;
	return 0;
}

static int md1_top_set(struct mt6877_md_power *p, u32 mode)
{
	unsigned int value;
	int ret;

	ret = regmap_update_bits(p->top, 0, MD1_CLK_MODE, mode);
	if (ret)
		return ret;
	mb();
	ret = regmap_read(p->top, 0, &value);
	return ret ?: ((value & MD1_CLK_MODE) == mode ? 0 : -EIO);
}

static int md1_top_unwind(struct mt6877_md_power *p)
{
	unsigned int value;
	int ret;

	if (!p->top_owned)
		return 0;
	ret = regmap_read(p->top, 0, &value);
	if (ret)
		return ret;
	value &= MD1_CLK_MODE;
	if (value != p->top_restore) {
		if (value != p->top_expected)
			return -ESTALE;
		ret = md1_top_set(p, p->top_restore);
		if (ret)
			return ret;
	}
	p->top_owned = false;
	return 0;
}

/* LK +1ce4e..+1ce70 set both bits before starting MD1. Reject an
 * inconsistent handoff, rather than activating the source in its place.
 * The stock off path leaves the inherited SPM request asserted.
 */
static int md1_spm_check(struct mt6877_md_power *p)
{
	unsigned int cfg, source;
	int ret;

	ret = regmap_read(p->spm, 0, &cfg);
	if (!ret)
		ret = regmap_read(p->spm, MD1_SPM_REG, &source);
	if (ret)
		return ret;
	if (cfg == U32_MAX || source == U32_MAX ||
	    !(cfg & BIT(0)) || !(source & MD1_SPM_SOURCE))
		return -ENOLINK;
	return 0;
}

static int md1_spm_on(struct mt6877_md_power *p)
{
	unsigned int source;
	int ret;

	ret = md1_spm_check(p);
	if (!ret)
		ret = md1_start_allowed(p);
	if (ret)
		return ret;
	ret = regmap_write(p->spm, 0, MD1_SPM_CFG);
	if (ret)
		return ret;
	mb();
	ret = regmap_read(p->spm, MD1_SPM_REG, &source);
	if (ret)
		return ret;
	if (!(source & MD1_SPM_SOURCE) || source == U32_MAX)
		return -ESTALE;
	/* +9224f4 sets bit 15, not the MT6853 bit 21. Preserve all
	 * other clients' live bits rather than replaying a saved word.
	 */
	ret = md1_start_allowed(p);
	if (!ret)
		ret = regmap_write_bits(p->spm, MD1_SPM_REG,
					MD1_SPM_SOURCE, MD1_SPM_SOURCE);
	mb();
	return ret ?: md1_spm_check(p);
}

static int md1_preflight(struct mt6877_md_power *p, bool inherited)
{
	bool on;
	int ret;

	if (p->active)
		return -EBUSY;
	if (!mt6877_sspm_ready())
		return -ENODEV;
	ret = md1_start_allowed(p);
	if (!ret)
		ret = md1_battery_check();
	if (!ret)
		ret = mt6877_md1_clkbuf_ready();
	if (!ret && inherited)
		ret = md1_rails_prepare(&p->rails, false);
	if (!ret)
		ret = md1_spm_check(p);
	if (!ret)
		ret = mt6877_md1_pg_state(p->gate, &on);
	if (ret)
		return ret;
	if (on != inherited || __clk_get_enable_count(p->gate))
		return -EBUSY;
	return md1_start_allowed(p);
}

static int md1_take_gate(struct mt6877_md_power *p)
{
	bool on;
	int ret;

	ret = md1_start_allowed(p);
	if (ret)
		return ret;
	if (__clk_get_enable_count(p->gate))
		return -EBUSY;
	p->gate_uncertain = true;
	ret = clk_prepare_enable(p->gate);
	if (!ret)
		p->gate_held = true;
	if (mt6877_md1_pg_state(p->gate, &on))
		return ret ?: -EIO;
	p->gate_uncertain = on != p->gate_held;
	if (p->gate_uncertain)
		return ret ?: -EIO;
	return ret;
}

static int md1_drop_gate(struct mt6877_md_power *p)
{
	bool on;
	int ret;

	if (p->gate_held) {
		if (__clk_get_enable_count(p->gate) != 1)
			return -EBUSY;
		p->gate_uncertain = true;
		clk_disable_unprepare(p->gate);
		p->gate_held = false;
	}
	if (!p->gate_uncertain)
		return 0;
	ret = mt6877_md1_pg_state(p->gate, &on);
	if (ret || on)
		return ret ?: -EBUSY;
	p->gate_uncertain = false;
	return 0;
}

static int md1_unwind(struct mt6877_md_power *p)
{
	int ret;

	lockdep_assert_held(&p->lock);
	ret = md1_drop_gate(p);
	if (!ret && p->flight_owned) {
		ret = flight_mode_set_by_atf(p, true);
		if (!ret)
			p->flight_owned = false;
	}
	if (!ret)
		ret = md1_top_unwind(p);
	if (!ret)
		ret = md1_pmic_setting_off(&p->rails);
	if (ret && !p->cleanup)
		WRITE_ONCE(p->cleanup, ret);
	if (!ret) {
		p->released = false;
		smp_store_release(&p->active, false);
	}
	return ret;
}

/* +91fb50 in the factory probe adopts the clock already turned on by
 * LK. Defer that reference until the owner has checked BOTH permits.
 * On a cold or inconsistent handoff we cannot infer a loaded modem.
 */
static int md_start_platform(struct ccci_modem *md)
{
	struct mt6877_md_power *p = md1_context(md);
	unsigned int i, top;
	int ret, cleanup;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	ret = md1_start_allowed(p);
	if (ret)
		goto out;
	if (p->adopted) {
		ret = p->active ? -EBUSY : 0;
		goto out;
	}
	if (!(md->per_md_data.config.setting & MD_SETTING_FIRST_BOOT)) {
		ret = -EPROTO;
		goto out;
	}
	ret = md1_preflight(p, true);
	if (!ret)
		ret = regmap_read(p->top, 0, &top);
	if (ret)
		goto out;
	if (top == U32_MAX) {
		ret = -EIO;
		goto out;
	}

	smp_store_release(&p->active, true);
	ret = md1_take_gate(p);
	if (ret)
		goto release;
	/* The verified inherited domain is now ours to put into the
	 * factory gated state. +921e60..+921e98 polls at most 100 times.
	 */
	p->flight_owned = true;
	p->top_expected = top & MD1_CLK_MODE;
	p->top_restore = MD1_CLK_MODE;
	p->top_owned = true;
	for (i = 0; i < MD1_CHECK_COUNT; i++) {
		ret = md1_start_allowed(p);
		if (ret)
			break;
		ret = md1_power_call(MD_CHECK_DONE);
		if (ret != -EAGAIN)
			break;
		msleep(MD1_CHECK_MS);
	}
	if (ret == -EAGAIN && i == MD1_CHECK_COUNT)
		ret = -ETIMEDOUT;
	if (!ret)
		ret = md1_start_allowed(p);
	if (!ret)
		ret = md1_power_call(MD_CHECK_FLAG);
	if (!ret)
		ret = md1_power_call(MD_BOOT_STATUS);
release:
	/* +922070 powers down the LK handoff even on check failure. */
	cleanup = md1_unwind(p);
	ret = ret ?: cleanup;
	if (!ret)
		p->adopted = true;
out:
	WRITE_ONCE(p->error, ret);
	mutex_unlock(&p->lock);
	return ret;
}

/* +922144..+922a28. The source is SPM +8 bit 15 on MT6877.
 * There is no MT6853-style write to INFRACFG +0xf0c.
 */
static int md_cd_power_on(struct ccci_modem *md)
{
	struct mt6877_md_power *p = md1_context(md);
	unsigned int top;
	int ret;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	if (!p->adopted || !p->flight || p->released) {
		ret = -EPROTO;
		goto out;
	}
	ret = md1_preflight(p, false);
	if (!ret)
		ret = regmap_read(p->top, 0, &top);
	if (ret)
		goto out;
	if (top == U32_MAX || (top & MD1_CLK_MODE) != MD1_CLK_MODE) {
		ret = -ESTALE;
		goto out;
	}
	smp_store_release(&p->active, true);
	ret = md1_rails_prepare(&p->rails, true);
	if (ret)
		goto undo;
	ret = md1_start_allowed(p);
	if (ret)
		goto undo;
	p->top_restore = top & MD1_CLK_MODE;
	p->top_expected = 0;
	p->top_owned = true;
	ret = md1_top_set(p, 0);
	if (!ret)
		ret = md1_spm_on(p);
	if (!ret)
		ret = flight_mode_set_by_atf(p, false);
	if (!ret)
		ret = md1_take_gate(p);
	if (!ret)
		ret = md1_start_allowed(p);
	if (!ret)
		goto out;
undo:
	/* A late failure after MTCMOS may leave a live HIF. Only its
	 * owner may drain IRQs and DMA before the physical power-off.
	 */
	if ((p->gate_held || p->gate_uncertain) && bl8000_hif_suspend_ready())
		bl8000_md_request_stop(ret);
	else
		md1_unwind(p);
out:
	WRITE_ONCE(p->error, ret);
	mutex_unlock(&p->lock);
	return ret;
}

/* Only this point releases the modem to execute the image already
 * accepted by LK. A response error never triggers a retry here.
 */
static int md_cd_let_md_go(struct ccci_modem *md)
{
	struct mt6877_md_power *p = md1_context(md);
	bool on;
	int ret;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	if (!p->active || !p->adopted || p->released || p->flight ||
	    !p->gate_held || p->gate_uncertain || p->error) {
		ret = -EPROTO;
		goto out;
	}
	ret = md1_start_allowed(p);
	if (!ret)
		ret = md1_battery_check();
	if (!ret)
		ret = mt6877_md1_pg_state(p->gate, &on);
	if (!ret && !on)
		ret = -EHOSTDOWN;
	if (!ret)
		ret = md1_start_allowed(p);
	if (!ret) {
		p->released = true;
		ret = md1_power_call(MD_KERNEL_BOOT_UP);
	}
	if (!ret)
		ret = md1_start_allowed(p);
	if (!ret)
		schedule_delayed_work(&p->monitor, msecs_to_jiffies(MD1_WATCH_MS));
	else
		bl8000_md_request_stop(ret);
out:
	WRITE_ONCE(p->error, ret);
	mutex_unlock(&p->lock);
	return ret;
}

static int md_cd_power_off(struct ccci_modem *md, unsigned int timeout)
{
	struct mt6877_md_power *p = md1_context(md);
	int ret;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	if (!p->active || p->stopping) {
		ret = p->stopping ? -EBUSY : 0;
		mutex_unlock(&p->lock);
		return ret;
	}
	if (bl8000_hif_suspend_ready()) {
		mutex_unlock(&p->lock);
		return -EBUSY;
	}
	p->stopping = true;
	mutex_unlock(&p->lock);
	cancel_delayed_work_sync(&p->monitor);
	mutex_lock(&p->lock);
	/* A later withdrawal of permission to start does not withdraw
	 * permission to release the resources owned by this attempt.
	 */
	ret = md1_unwind(p);
	p->stopping = false;
	mutex_unlock(&p->lock);
	return ret;
}

static int md1_soft_power(struct ccci_modem *md, bool flight)
{
	struct mt6877_md_power *p = md1_context(md);
	int ret;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	if (!p->active || !p->released || !p->gate_held || p->stopping ||
	    p->cleanup || p->error)
		ret = -EHOSTDOWN;
	else if (p->flight == flight)
		ret = 0;
	else {
		ret = flight_mode_set_by_atf(p, flight);
		if (ret) {
			WRITE_ONCE(p->error, ret);
			bl8000_md_request_stop(ret);
		}
	}
	mutex_unlock(&p->lock);
	return ret;
}

static int md_cd_soft_power_on(struct ccci_modem *md, unsigned int mode)
{
	return md1_soft_power(md, false);
}

static int md_cd_soft_power_off(struct ccci_modem *md, unsigned int mode)
{
	return md1_soft_power(md, true);
}

/* mddriver has already mapped the two DT CCIF resources. No speculative
 * access to MD-local reset, PLL/debug windows, or a second release path.
 */
static int md_cd_io_remap_md_side_register(struct ccci_modem *md)
{
	struct mt6877_md_power *p = md1_context(md);

	if (!p || !md->private_data || !md->hw_info->ap_ccif_base ||
	    !md->hw_info->md_ccif_base || md->hif_flag != MD1_HIFS)
		return -ENODEV;
	return bl8000_md_start_permit(0);
}

static struct ccci_plat_ops md_cd_plat_ptr = {
	.remap_md_reg = md_cd_io_remap_md_side_register,
	.soft_power_off = md_cd_soft_power_off,
	.soft_power_on = md_cd_soft_power_on,
	.start_platform = md_start_platform,
	.power_on = md_cd_power_on,
	.let_md_go = md_cd_let_md_go,
	.power_off = md_cd_power_off,
};

static bool md1_resource(struct device_node *np, unsigned int index,
			 phys_addr_t expected)
{
	struct resource resource;

	return np && !of_address_to_resource(np, index, &resource) &&
	       resource.start == expected && resource_size(&resource) == SZ_4K;
}

static bool md1_dt_matches(struct device_node *np)
{
	static const struct {
		const char *key;
		u32 value;
	} fields[] = {
		{ "mediatek,md_id", 0 },
		{ "mediatek,md_generation", MD_GENERATION },
		{ "mediatek,ap_plat_info", 6877 },
		{ "mediatek,mdhif_type", MD1_HIFS },
		{ "mediatek,offset_apon_md1", CCCI_EE_OFFSET_EPON_MD1 },
		{ "mediatek,cldma_capability", 0x0e },
	};
	static const u32 interrupts[] = {
		0, 110, IRQ_TYPE_EDGE_RISING,
		0, 238, IRQ_TYPE_LEVEL_HIGH,
		0, 239, IRQ_TYPE_LEVEL_HIGH,
	};
	struct of_phandle_args clock;
	struct device_node *infra;
	u32 irqs[ARRAY_SIZE(interrupts)], val;
	unsigned int i;
	bool ok;

	if (!np || !of_machine_is_compatible("mediatek,MT6877") ||
	    !of_device_is_available(np) ||
	    !of_device_is_compatible(np, "mediatek,mddriver") ||
	    !md1_resource(np, 0, MD1_AP_CCIF_ADDR) ||
	    !md1_resource(np, 1, MD1_MD_CCIF_ADDR))
		return false;
	for (i = 0; i < ARRAY_SIZE(fields); i++)
		if (of_property_count_u32_elems(np, fields[i].key) != 1 ||
		    of_property_read_u32(np, fields[i].key, &val) ||
		    val != fields[i].value)
			return false;
	if (of_property_count_u32_elems(np, "interrupts") != ARRAY_SIZE(irqs) ||
	    of_property_read_u32_array(np, "interrupts", irqs, ARRAY_SIZE(irqs)) ||
	    memcmp(irqs, interrupts, sizeof(irqs)) ||
	    of_property_count_u32_elems(np, "ccci-infracfg") != 1 ||
	    of_property_match_string(np, "clock-names", "scp-sys-md1-main") != 0 ||
	    of_parse_phandle_with_args(np, "clocks", "#clock-cells", 0, &clock))
		return false;

	ok = clock.args_count == 1 && clock.args[0] == CLK_PG_MD &&
	     of_device_is_compatible(clock.np, "mediatek,mt6877-scpsys") &&
	     of_device_is_available(clock.np) &&
	     md1_resource(clock.np, 0, MD1_SPM_ADDR) &&
	     md1_resource(clock.np, 1, MD1_INFRA_ADDR);
	of_node_put(clock.np);
	if (!ok)
		return false;
	infra = of_parse_phandle(np, "ccci-infracfg", 0);
	ok = infra && of_device_is_available(infra) &&
	     of_device_is_compatible(infra, "mediatek,mt6877-infracfg_ao") &&
	     md1_resource(infra, 0, MD1_INFRA_ADDR);
	of_node_put(infra);
	return ok;
}

static struct regmap *md1_syscon(const char *path, const char *compatible,
				  phys_addr_t base)
{
	struct device_node *np = of_find_node_by_path(path);
	struct regmap *map = ERR_PTR(-ENODEV);

	if (np && of_device_is_available(np) &&
	    of_device_is_compatible(np, compatible) && md1_resource(np, 0, base))
		map = syscon_node_to_regmap(np);
	of_node_put(np);
	return map;
}

static int md1_get_irqs(struct platform_device *dev, struct md_hw_info *hw)
{
	unsigned int * const ids[] = {
		&hw->md_wdt_irq_id, &hw->ap_ccif_irq0_id, &hw->ap_ccif_irq1_id,
	};
	static const unsigned int hwirqs[] = { 142, 270, 271 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ids); i++) {
		struct irq_data *d;
		int irq = platform_get_irq(dev, i);

		if (irq <= 0)
			return irq ?: -ENXIO;
		d = irq_get_irq_data(irq);
		if (!d || irqd_to_hwirq(d) != hwirqs[i])
			return -EINVAL;
		*ids[i] = irq;
	}
	hw->md_wdt_irq_flags = IRQF_TRIGGER_RISING;
	hw->ap_ccif_irq0_flags = IRQF_TRIGGER_HIGH;
	hw->ap_ccif_irq1_flags = IRQF_TRIGGER_HIGH;
	return 0;
}

static void md1_unsubscribe(void *data)
{
	struct mt6877_md_power *p = data;

	mt6359p_lbat_unregister_notifier(&p->low, true);
	cancel_delayed_work_sync(&p->monitor);
}

/* Resource discovery only. No dummy clk_prepare, bus reset, SMC, MMIO
 * writes, local PLL mappings or lookups of an arbitrary CCIF instance.
 */
int md_cd_get_modem_hw_info(struct platform_device *pdev,
			    struct ccci_dev_cfg *cfg, struct md_hw_info *hw)
{
	struct mt6877_md_power *p;
	struct device *dev;
	struct device_node *np;
	int ret;

	if (!pdev || !cfg || !hw)
		return -EINVAL;
	dev = &pdev->dev;
	np = dev->of_node;
	if (!md1_dt_matches(np))
		return -ENODEV;
	ret = bl8000_md_hif_permit(0);
	if (ret)
		return ret;

	memset(cfg, 0, sizeof(*cfg));
	memset(hw, 0, sizeof(*hw));
	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	p->pdev = pdev;
	mutex_init(&p->lock);
	atomic_set(&p->battery_fault, 0);
	INIT_DELAYED_WORK(&p->monitor, md1_monitor);
	ret = md1_get_irqs(pdev, hw);
	if (ret)
		return ret;
	p->gate = devm_clk_get(dev, "scp-sys-md1-main");
	if (IS_ERR(p->gate))
		return PTR_ERR(p->gate);
	if (strcmp(__clk_get_name(p->gate), "PG_MD"))
		return -EINVAL;
	p->top = md1_syscon("/syscon@10000000", "mediatek,mt6877-topckgen",
			    MD1_TOP_ADDR);
	if (IS_ERR(p->top))
		return PTR_ERR(p->top);
	p->spm = md1_syscon("/power-controller@10006000", "mediatek,mt6877-scpsys",
			    MD1_SPM_ADDR);
	if (IS_ERR(p->spm))
		return PTR_ERR(p->spm);
	/* Like +91f940/+91f950 these are shared views with the HIF.
	 * The HIF alone touches the CCIF registers under its clock lock.
	 */
	hw->ap_ccif_base = (unsigned long)devm_ioremap(dev, MD1_AP_CCIF_ADDR, SZ_4K);
	hw->md_ccif_base = (unsigned long)devm_ioremap(dev, MD1_MD_CCIF_ADDR, SZ_4K);
	p->plat.infra_ao_base = devm_ioremap(dev, MD1_INFRA_ADDR, SZ_4K);
	if (!hw->ap_ccif_base || !hw->md_ccif_base || !p->plat.infra_ao_base)
		return -ENOMEM;
	p->low.notifier_call = md1_low_battery;
	ret = mt6359p_lbat_register_notifier(&p->low, true);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, md1_unsubscribe, p);
	if (ret)
		return ret;

	cfg->index = MD_SYS1;
	cfg->capability = 0x0e;
	p->plat.md_gen = MD_GENERATION;
	p->plat.offset_epof_md1 = CCCI_EE_OFFSET_EPOF_MD1;
	hw->md_gen = MD_GENERATION;
	hw->sram_size = CCIF_SRAM_SIZE;
	hw->plat_ptr = &md_cd_plat_ptr;
	hw->plat_val = &p->plat;
	hw->power = p;
	return 0;
}

/* Suspend is valid only after the common owner drained the HIF and
 * stopped MD1. Never resume traffic or boot a modem in a PM callback.
 */
int ccci_modem_plt_suspend(struct ccci_modem *md)
{
	if (!md || md->index)
		return -ENODEV;
	if (mt6877_md_power_active(md))
		return -EBUSY;
	return bl8000_hif_suspend_ready();
}

void ccci_modem_restore_reg(struct ccci_modem *md)
{
	if (md && !md->index && mt6877_md_power_active(md))
		bl8000_md_request_stop(-ESTALE);
}

void ccci_modem_plt_resume(struct ccci_modem *md)
{
	ccci_modem_restore_reg(md);
}

int ccci_modem_suspend(struct platform_device *dev, pm_message_t state)
{
	struct ccci_modem *md = dev->dev.platform_data;
	struct mt6877_md_power *p = md1_context(md);
	int ret;

	if (!p)
		return -ENODEV;
	if (!mutex_trylock(&p->lock))
		return -EBUSY;
	ret = ccci_modem_plt_suspend(md);
	if (!ret)
		p->suspended = true;
	mutex_unlock(&p->lock);
	return ret;
}

int ccci_modem_resume(struct platform_device *dev)
{
	struct mt6877_md_power *p = md1_context(dev->dev.platform_data);

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	p->suspended = false;
	mutex_unlock(&p->lock);
	return 0;
}

int ccci_modem_pm_suspend(struct device *dev)
{
	return ccci_modem_suspend(to_platform_device(dev), PMSG_SUSPEND);
}

int ccci_modem_pm_resume(struct device *dev)
{
	return ccci_modem_resume(to_platform_device(dev));
}

int ccci_modem_pm_restore_noirq(struct device *dev)
{
	struct ccci_modem *md = dev->platform_data;
	struct mt6877_md_power *p = md1_context(md);

	if (!p || mt6877_md_power_active(md))
		return -EBUSY;
	p->adopted = false;
	md->per_md_data.config.setting |= MD_SETTING_RELOAD | MD_SETTING_FIRST_BOOT;
	return 0;
}

int ccci_modem_suspend_noirq(struct device *dev)
{
	int ret = ccci_modem_plt_suspend(dev->platform_data);

#if IS_BUILTIN(CONFIG_MTK_NET_CCMNI)
	if (!ret)
		ret = dpmaif_suspend_noirq(dev);
#endif
	return ret;
}

int ccci_modem_resume_noirq(struct device *dev)
{
#if IS_BUILTIN(CONFIG_MTK_NET_CCMNI)
	return dpmaif_resume_noirq(dev);
#else
	return bl8000_hif_suspend_ready();
#endif
}

int ccci_modem_remove(struct platform_device *dev)
{
	struct ccci_modem *md = dev->dev.platform_data;
	struct mt6877_md_power *p = md1_context(md);

	if (!p)
		return 0;
	mutex_lock(&p->lock);
	p->removed = true;
	mutex_unlock(&p->lock);
	cancel_delayed_work_sync(&p->monitor);
	if (mt6877_md_power_active(md))
		return bl8000_md_shutdown_sync();
	return 0;
}

void ccci_modem_shutdown(struct platform_device *dev)
{
	struct ccci_modem *md = dev->dev.platform_data;
	int ret;

	/* Reuse the single owner, also called earlier by its reboot
	 * notifier. Quiesce HIF before dropping PG_MD and its grants.
	 */
	ret = bl8000_md_shutdown_sync();
	if (!ret && (mt6877_md_power_active(md) || bl8000_hif_suspend_ready()))
		ret = -EBUSY;
	if (ret)
		dev_err(&dev->dev, "MD1 shutdown unconfirmed (%d)\n", ret);
}
