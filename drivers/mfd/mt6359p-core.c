// SPDX-License-Identifier: GPL-2.0
/*
 * MT6359P on MT6877. The factory mt6358_probe selects its MT6359 branch
 * by HWCID. Initial interrupt masking uses PWRAP directly. The second
 * register map delegates writes and masked updates to the SSPM.
 */
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/mfd/core.h>
#ifdef CONFIG_BL8000_GPU_POWER
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/soc/mediatek/mt6877-gpu.h>
#endif
#include <linux/mfd/mt6359p-lbat.h>
#include <linux/mfd/mt6359p-rtc.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/mt6877-sspm.h>
#include <linux/suspend.h>
#include <linux/wakeup_reason.h>
#include <asm/unaligned.h>

#include "mt6359p.h"

#define MT6359P_IRQ_TOP			0x019e
#define MT6359P_IRQ_LDO_EN1		0x1b1a
#define MT6359P_IRQ_COUNT		145
#define MT6359P_IPI_CHAN		2
#define MT6359P_IPI_CONFIG		0x201
#define MT6359P_IPI_TIMEOUT_MS		2000

/* BL8000 /pinctrl and /pwrap@10026000/mt6359-pmic. These are domain
 * numbers, never Linux IRQ numbers. Both edges use the same EINT.
 */
#define MT6359P_PARENT_EINT		122
#define MT6359P_PWR_PRESS		48
#define MT6359P_PWR_RELEASE		50
#define MT6359P_RTC_LINE		64
#define MT6359P_PWR_BITS		(BIT(0) | BIT(2))
#define MT6359P_RTC_BIT			BIT(0)
#define MT6359P_KEY_STATUS		0x002a
#define MT6359P_PWRKEY_RELEASED		BIT(1)

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
struct mt6359p_wake {
	u32 cycle, interrupts, edges;
	unsigned int psc, rtc, psc_en, rtc_en;
	unsigned int first, last;
	int check, io_error, key_level;
	bool tracking, down, noirq, resumed;
};
#endif

struct mt6359p_irq_group {
	u8 first;
	u8 banks;
	u8 top_bit;
	u16 enable;
	u16 status;
};

/*
 * Image +0x1e0a930. The first interrupt and number of 16-bit banks are
 * resolved from the ordered mediatek,pmic-irqs pairs in the factory DT.
 */
static const struct mt6359p_irq_group mt6359p_groups[] = {
	{   0, 1, 0, 0x1418, 0x1424 },	/* BUCK */
	{  16, 2, 1, 0x1b14, 0x1b28 },	/* LDO */
	{  48, 1, 2, 0x0910, 0x091c },	/* PSC */
	{  64, 1, 3, 0x0528, 0x0534 },	/* RTC */
	{  80, 2, 4, 0x0c32, 0x0c4a },	/* BM */
	{ 112, 1, 5, 0x0f92, 0x0f9e },	/* HK */
	{ 128, 1, 7, 0x2328, 0x2334 },	/* AUD */
	{ 144, 1, 8, 0x0188, 0x0194 },	/* MISC */
};

struct mt6359p_irq_line {
	const struct mt6359p_irq_group *group;
	const char *name;
};

struct mt6359p {
	struct device *dev;
	struct regmap *map;
	struct irq_domain *domain;
	struct mutex irq_lock;
	struct mt6359p_rtc_bus rtc;
#ifdef CONFIG_MT635X_AUXADC
	struct mt6359p_auxadc_bus auxadc;
#endif
	void (*previous_power_off)(void);
	struct mt6359p_irq_line lines[MT6359P_IRQ_COUNT];
	int irq;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	spinlock_t wake_lock;
	struct notifier_block pm;
	struct mt6359p_wake wake;
#endif
};

struct mt6359p_rtc_bus *mt6359p_rtc_get_bus(struct device *pmic)
{
	struct mt6359p *chip;

	if (!pmic || !of_device_is_compatible(pmic->of_node,
					      "mediatek,mt6359-pmic"))
		return NULL;
	chip = dev_get_drvdata(pmic);
	return chip ? &chip->rtc : NULL;
}

bool mt6359p_irq_matches(struct device *pmic, int virq, unsigned int id,
			 const char *name)
{
	struct mt6359p *chip;
	struct irq_data *d;

	if (!pmic || virq <= 0 || !name ||
	    !of_device_is_compatible(pmic->of_node, "mediatek,mt6359-pmic"))
		return false;
	chip = dev_get_drvdata(pmic);
	d = irq_get_irq_data(virq);
	return chip && d && d->domain == chip->domain &&
	       id < ARRAY_SIZE(chip->lines) && irqd_to_hwirq(d) == id &&
	       chip->lines[id].name && !strcmp(chip->lines[id].name, name);
}

#ifdef CONFIG_MT635X_AUXADC
struct mt6359p_auxadc_bus *mt6359p_auxadc_get_bus(struct device *pmic)
{
	struct mt6359p *chip;

	if (!pmic || !of_device_is_compatible(pmic->of_node,
					      "mediatek,mt6359-pmic"))
		return NULL;
	chip = dev_get_drvdata(pmic);
	return chip ? &chip->auxadc : NULL;
}
#endif

#if defined(CONFIG_BL8000_GPU_POWER) && defined(CONFIG_MT6359P_BL8000_BATTERY)
/*
 * +8653bc..+86549c, thresholds for this board's R_FG=5, CAR_TUNE=98.
 * The battery owner verifies its board profile before this comparison.
 * No threshold value leaves this driver and the hardware is never armed.
 */
static u16 mt6359p_oc_compare_code(unsigned int ma)
{
	u64 units = (u64)ma * 50 * 1000;

	units = div_u64(units, 50);
	units = div_u64(units * 1000000, 980);
	units = div_u64(units, 610352);
	units = div_u64(units * 95, 100);
	return U16_MAX - units;
}

struct mt6359p_oc_config {
	unsigned int enables;
	unsigned int recover;
	unsigned int trip;
};

static int mt6359p_oc_config_read(struct mt6359p *chip,
				  struct mt6359p_oc_config *out)
{
	int ret;

	lockdep_assert_held(&chip->irq_lock);
	/* Image pmu_flags_table 0x5fb/0x5fc, 0x6d0 and 0x6cf. Read the
	 * enable register, never its SET/CLR aliases or the IRQ status.
	 */
	ret = regmap_read(chip->map, 0x0c32, &out->enables);
	if (ret)
		return ret;
	ret = regmap_read(chip->map, 0x0d8e, &out->recover);
	if (ret)
		return ret;
	ret = regmap_read(chip->map, 0x0d8c, &out->trip);
	if (ret)
		return ret;
	if (out->enables > U16_MAX || out->recover > U16_MAX ||
	    out->trip > U16_MAX ||
	    (out->enables == U16_MAX && out->recover == U16_MAX &&
	     out->trip == U16_MAX))
		return -EIO;
	out->enables &= BIT(2) | BIT(3);
	return 0;
}

int mt6359p_gpu_oc_state(struct device *pmic, struct mt6359p_auxadc_bus *bus,
			 struct bl_gpu_battery_state *out)
{
	struct mt6359p_oc_config first, second;
	struct mt6359p *chip;
	int ret;

	if (!pmic || !bus || !out || mt6359p_auxadc_get_bus(pmic) != bus)
		return -ENODEV;
	lockdep_assert_held(&bus->lock);
	chip = dev_get_drvdata(pmic);
	if (!chip || bus != &chip->auxadc || chip->map != bus->map ||
	    chip->lines[82].group != &mt6359p_groups[4] ||
	    chip->lines[83].group != &mt6359p_groups[4] ||
	    !chip->lines[82].name || !chip->lines[83].name ||
	    strcmp(chip->lines[82].name, "fg_cur_h") ||
	    strcmp(chip->lines[83].name, "fg_cur_l"))
		return -ENODEV;
	if (bus->suspended || !mutex_trylock(&chip->irq_lock))
		return -EBUSY;
	ret = mt6359p_oc_config_read(chip, &first);
	if (!ret)
		ret = mt6359p_oc_config_read(chip, &second);
	mutex_unlock(&chip->irq_lock);
	if (ret)
		return ret;
	if (first.enables != second.enables || first.recover != second.recover ||
	    first.trip != second.trip)
		return -EAGAIN;

	out->high_irq_enabled = first.enables & BIT(2);
	out->low_irq_enabled = first.enables & BIT(3);
	out->thresholds_match =
		first.recover == mt6359p_oc_compare_code(5950) &&
		first.trip == mt6359p_oc_compare_code(7000);
	return 0;
}
#endif

static const struct mfd_cell mt6359p_cells[] = {
	{ .name = "mt-pmic", .of_compatible = "mediatek,mt-pmic" },
	{ .name = "mt635x-auxadc", .of_compatible = "mediatek,mt6359-auxadc" },
	{ .name = "mt6359p-regulator",
	  .of_compatible = "mediatek,mt6359p-regulator" },
	{ .name = "mt6359-rtc", .of_compatible = "mediatek,mt6359-rtc" },
	{ .name = "mt6359p-misc", .of_compatible = "mediatek,mt6359p-misc" },
	{ .name = "mt635x-ot-debug",
	  .of_compatible = "mediatek,mt635x-ot-debug" },
	{ .name = "pmic-oc-debug", .of_compatible = "mediatek,pmic-oc-debug" },
	{ .name = "mtk_ts_pmic", .of_compatible = "mediatek,mtk_ts_pmic" },
};

/* pmic_ipi_config_interface, 0x84e298. Shift has already been applied. */
static int mt6359p_ipi_update(void *context, unsigned int reg,
			      unsigned int mask, unsigned int value)
{
	u32 msg[] = { MT6359P_IPI_CONFIG, reg, value, mask, 0 };
	u32 ack;
	int ret;

	ret = mt6877_sspm_send_compl(MT6359P_IPI_CHAN, msg,
				     ARRAY_SIZE(msg), &ack,
				     MT6359P_IPI_TIMEOUT_MS);
	if (ret)
		return ret;
	return ack ? -EIO : 0;
}

static int mt6359p_ipi_write(void *context, const void *buf, size_t count)
{
	const u8 *p = buf;

	if (count != 4)
		return -EINVAL;
	return mt6359p_ipi_update(context, get_unaligned_le16(p), 0xffff,
				   get_unaligned_le16(p + 2));
}

static int mt6359p_ipi_read(void *context, const void *reg, size_t reg_size,
			    void *val, size_t val_size)
{
	unsigned int tmp;
	int ret;

	if (reg_size != 2 || val_size != 2)
		return -EINVAL;
	ret = regmap_read(context, get_unaligned_le16(reg), &tmp);
	if (!ret)
		put_unaligned_le16(tmp, val);
	return ret;
}

static const struct regmap_bus mt6359p_ipi_bus = {
	.fast_io = true,
	.write = mt6359p_ipi_write,
	.read = mt6359p_ipi_read,
	.reg_update_bits = mt6359p_ipi_update,
};

static const struct regmap_config mt6359p_regmap = {
	.name = "pmic_ipi",
	.reg_bits = 16,
	.val_bits = 16,
	.reg_stride = 2,
	.max_register = 0xffff,
	.reg_format_endian = REGMAP_ENDIAN_LITTLE,
	.val_format_endian = REGMAP_ENDIAN_LITTLE,
	.use_single_rw = true,
};

static int mt6359p_parse_irqs(struct mt6359p *chip)
{
	struct device_node *np = chip->dev->of_node;
	const struct mt6359p_irq_group *g;
	u32 count, id, group;
	int i, names, ret;

	ret = of_property_read_u32(np, "mediatek,num-pmic-irqs", &count);
	if (ret || count != ARRAY_SIZE(chip->lines))
		return -EINVAL;
	names = of_property_count_strings(np, "interrupt-names");
	if (names <= 0 || names > count ||
	    of_property_count_u32_elems(np, "mediatek,pmic-irqs") != names * 2)
		return -EINVAL;

	for (i = 0; i < names; i++) {
		ret = of_property_read_u32_index(np, "mediatek,pmic-irqs",
						 i * 2, &id);
		if (ret || id >= count || chip->lines[id].group)
			return -EINVAL;
		ret = of_property_read_u32_index(np, "mediatek,pmic-irqs",
						 i * 2 + 1, &group);
		if (ret || group >= ARRAY_SIZE(mt6359p_groups))
			return -EINVAL;

		g = &mt6359p_groups[group];
		if (id < g->first || id >= g->first + g->banks * 16)
			return -EINVAL;
		chip->lines[id].group = g;
		ret = of_property_read_string_index(np, "interrupt-names", i,
						    &chip->lines[id].name);
		if (ret)
			return ret;
	}
	return 0;
}

static void mt6359p_irq_lock(struct irq_data *d)
{
	struct mt6359p *chip = irq_data_get_irq_chip_data(d);

	mutex_lock(&chip->irq_lock);
}

static void mt6359p_irq_unlock(struct irq_data *d)
{
	struct mt6359p *chip = irq_data_get_irq_chip_data(d);

	mutex_unlock(&chip->irq_lock);
}

static void mt6359p_irq_set(struct irq_data *d, bool on)
{
	struct mt6359p *chip = irq_data_get_irq_chip_data(d);
	unsigned int id = irqd_to_hwirq(d);
	const struct mt6359p_irq_group *g = chip->lines[id].group;
	unsigned int reg = g->enable + 6 * ((id - g->first) / 16);
	unsigned int mask = BIT(id % 16);
	int ret;

	/* The second LDO bank has no SET/CLR aliases. */
	if (reg == MT6359P_IRQ_LDO_EN1)
		ret = regmap_update_bits(chip->map, reg, mask, on ? mask : 0);
	else
		ret = regmap_write(chip->map, reg + (on ? 2 : 4), mask);

	if (ret)
		dev_err_ratelimited(chip->dev, "IRQ %u enable=%u failed: %d\n",
				    id, on, ret);
}

static void mt6359p_irq_enable(struct irq_data *d)
{
	mt6359p_irq_set(d, true);
}

static void mt6359p_irq_disable(struct irq_data *d)
{
	mt6359p_irq_set(d, false);
}

static int mt6359p_irq_set_type(struct irq_data *d, unsigned int type)
{
	/* A PMIC status bit has fixed hardware polarity. */
	return IRQ_SET_MASK_OK;
}

static struct irq_chip mt6359p_irq_chip = {
	.name = "mt6358-irq",
	.irq_bus_lock = mt6359p_irq_lock,
	.irq_bus_sync_unlock = mt6359p_irq_unlock,
	.irq_enable = mt6359p_irq_enable,
	.irq_disable = mt6359p_irq_disable,
	.irq_set_type = mt6359p_irq_set_type,
};

static int mt6359p_irq_map(struct irq_domain *domain, unsigned int virq,
			    irq_hw_number_t id)
{
	struct mt6359p *chip = domain->host_data;

	if (id >= ARRAY_SIZE(chip->lines) || !chip->lines[id].group)
		return -EINVAL;
	irq_set_chip_data(virq, chip);
	irq_set_chip_and_handler(virq, &mt6359p_irq_chip, handle_level_irq);
	irq_set_nested_thread(virq, true);
	irq_set_noprobe(virq);
	return 0;
}

static const struct irq_domain_ops mt6359p_irq_ops = {
	.map = mt6359p_irq_map,
	.xlate = irq_domain_xlate_twocell,
};

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/* One power controller on this board. All writers hold its wake_lock.
 * No lookup of a possibly disappearing device in the final idle path.
 */
static bool mt6359p_wake_gate;

bool mt6359p_wake_ready(void)
{
	return smp_load_acquire(&mt6359p_wake_gate);
}

static void mt6359p_wake_interrupt(struct mt6359p *chip)
{
	struct mt6359p_wake *w = &chip->wake;
	unsigned long flags;
	bool abort;

	spin_lock_irqsave(&chip->wake_lock, flags);
	w->interrupts++;
	abort = w->tracking && !w->resumed;
	if (w->tracking) {
		w->edges++;
		smp_store_release(&mt6359p_wake_gate, false);
	}
	spin_unlock_irqrestore(&chip->wake_lock, flags);

	/* Before suspend_device_irqs() the normal thread can consume a
	 * real edge. Keep the attempt cancelled even without wakeup_count.
	 * Once the EINT is armed its flow handler wakes the PM core first.
	 */
	if (abort && READ_ONCE(pm_wakeup_irq) != (unsigned int)chip->irq)
		pm_system_wakeup();
}

static void mt6359p_wake_line(struct mt6359p *chip, unsigned int id)
{
	struct mt6359p_wake *w = &chip->wake;
	unsigned long flags;

	spin_lock_irqsave(&chip->wake_lock, flags);
	if (id == MT6359P_PWR_PRESS || id == MT6359P_PWR_RELEASE)
		w->down = id == MT6359P_PWR_PRESS;
	if (w->tracking) {
		if (w->first == MT6359P_IRQ_COUNT)
			w->first = id;
		w->last = id;
		if (id == MT6359P_PWR_PRESS || id == MT6359P_PWR_RELEASE)
			w->psc |= BIT(id - MT6359P_PWR_PRESS);
		if (id == MT6359P_RTC_LINE)
			w->rtc |= MT6359P_RTC_BIT;
	}
	spin_unlock_irqrestore(&chip->wake_lock, flags);
}

static int mt6359p_pm_event(struct notifier_block *nb, unsigned long event,
			    void *unused)
{
	struct mt6359p *chip = container_of(nb, struct mt6359p, pm);
	struct mt6359p_wake *w = &chip->wake;
	unsigned long flags;

	if (event != PM_SUSPEND_PREPARE && event != PM_POST_SUSPEND)
		return NOTIFY_DONE;
	spin_lock_irqsave(&chip->wake_lock, flags);
	smp_store_release(&mt6359p_wake_gate, false);
	if (event == PM_SUSPEND_PREPARE) {
		/* freeze_processes() clears pm_abort_suspend after notifiers.
		 * Keep our own edge count until the whole attempt is over.
		 */
		*w = (struct mt6359p_wake) {
			.tracking = true, .cycle = w->cycle + 1,
			.interrupts = w->interrupts, .down = w->down,
			.first = MT6359P_IRQ_COUNT, .last = MT6359P_IRQ_COUNT,
			.check = -EINPROGRESS, .key_level = -1,
		};
		WRITE_ONCE(chip->rtc.alarm_checked, false);
	} else {
		if (w->check == -EINPROGRESS)
			w->check = -ECANCELED;
		w->tracking = false;
	}
	spin_unlock_irqrestore(&chip->wake_lock, flags);
	return NOTIFY_OK;
}

static bool mt6359p_line_enabled(struct mt6359p *chip, unsigned int id,
				 const char *name)
{
	unsigned int virq = irq_find_mapping(chip->domain, id);
	struct irq_data *d = virq ? irq_get_irq_data(virq) : NULL;

	return d && !irqd_irq_disabled(d) &&
	       mt6359p_irq_matches(chip->dev, virq, id, name);
}

/* Image +854a6c, field 0x89 at +1a1d984. LK +1de78..+1deb0
 * confirms active low. A level can prevent entry, never generate an
 * input event in place of the real press and release interrupts.
 */
static int mt6359p_power_released(struct mt6359p *chip)
{
	unsigned int value;
	unsigned long flags;
	int ret;

	ret = regmap_read(chip->rtc.map, MT6359P_KEY_STATUS, &value);
	if (ret)
		return ret;
	spin_lock_irqsave(&chip->wake_lock, flags);
	chip->wake.key_level = !!(value & MT6359P_PWRKEY_RELEASED);
	spin_unlock_irqrestore(&chip->wake_lock, flags);
	return value & MT6359P_PWRKEY_RELEASED ? 0 : -EBUSY;
}

static int mt6359p_check_bank(struct mt6359p *chip, unsigned int id,
			       unsigned int mask, unsigned int *enabled)
{
	const struct mt6359p_irq_group *g = chip->lines[id].group;
	unsigned int pending;
	int ret;

	/* Read the bank enable and W1C status through PWRAP. Neither
	 * acknowledges a bit. Never peek at the RTC's read-clear IRQ_STA.
	 */
	if (!g || g->first != id)
		return -EINVAL;
	ret = regmap_read(chip->rtc.map, g->enable, enabled);
	if (ret)
		return ret;
	if ((*enabled & mask) != mask)
		return -EIO;
	ret = regmap_read(chip->rtc.map, g->status, &pending);
	return ret ?: (pending & mask ? -EBUSY : 0);
}

static int mt6359p_check_routes(struct mt6359p *chip, unsigned int *psc,
				 unsigned int *rtc)
{
	struct irq_data *d = irq_get_irq_data(chip->irq);
	int ret;

	if (!device_may_wakeup(chip->dev) || !d ||
	    irqd_to_hwirq(d) != MT6359P_PARENT_EINT ||
	    irqd_get_trigger_type(d) != IRQ_TYPE_LEVEL_HIGH ||
	    !irqd_is_wakeup_set(d) || irqd_irq_disabled(d))
		return -ENXIO;
	if (!READ_ONCE(chip->rtc.registered) ||
	    !mt6359p_line_enabled(chip, MT6359P_PWR_PRESS, "pwrkey") ||
	    !mt6359p_line_enabled(chip, MT6359P_PWR_RELEASE, "pwrkey_r") ||
	    !mt6359p_line_enabled(chip, MT6359P_RTC_LINE, "rtc"))
		return -ENODEV;

	ret = mt6359p_check_bank(chip, MT6359P_PWR_PRESS,
				 MT6359P_PWR_BITS, psc);
	if (!ret)
		ret = mt6359p_check_bank(chip, MT6359P_RTC_LINE,
					 MT6359P_RTC_BIT, rtc);
	return ret;
}

static int mt6359p_suspend(struct device *dev)
{
	struct mt6359p *chip = dev_get_drvdata(dev);
	struct mt6359p_wake *w = &chip->wake;
	unsigned int psc = 0, rtc = 0;
	unsigned long flags;
	int ret;

	synchronize_irq(chip->irq);
	ret = mt6359p_check_routes(chip, &psc, &rtc);
	if (!ret)
		ret = mt6359p_power_released(chip);
	spin_lock_irqsave(&chip->wake_lock, flags);
	if (!ret && (!w->tracking || w->edges || w->down))
		ret = -EBUSY;
	w->psc_en = psc;
	w->rtc_en = rtc;
	w->check = ret;
	smp_store_release(&mt6359p_wake_gate, !ret);
	spin_unlock_irqrestore(&chip->wake_lock, flags);
	if (ret)
		dev_warn_ratelimited(dev, "wake routes not ready: %d\n", ret);
	return ret;
}

static int mt6359p_prepare(struct device *dev)
{
	struct mt6359p *chip = dev_get_drvdata(dev);
	unsigned long flags;
	int ret = 0;

	/* Reject a held key before input_dev_suspend() can release its
	 * software state. The later bank check protects the remaining gap.
	 */
	if (pm_suspend_target_state == PM_SUSPEND_ON)
		return 0;
	ret = mt6359p_power_released(chip);
	spin_lock_irqsave(&chip->wake_lock, flags);
	if (!ret && (!chip->wake.tracking || chip->wake.down || chip->wake.edges))
		ret = -EBUSY;
	if (ret)
		chip->wake.check = ret;
	spin_unlock_irqrestore(&chip->wake_lock, flags);
	return ret;
}

static int mt6359p_suspend_noirq(struct device *dev)
{
	struct mt6359p *chip = dev_get_drvdata(dev);
	struct irq_data *d = irq_get_irq_data(chip->irq);
	unsigned long flags;
	int ret = 0;

	/* Children completed their late checks. No IPI, register access,
	 * IRQ manipulation or sleeping lock belongs in this phase.
	 */
	spin_lock_irqsave(&chip->wake_lock, flags);
	if (!mt6359p_wake_ready() || !d || !irqd_is_wakeup_armed(d) ||
	    !READ_ONCE(chip->rtc.alarm_checked)) {
		ret = -EBUSY;
		chip->wake.check = ret;
		smp_store_release(&mt6359p_wake_gate, false);
	} else {
		chip->wake.noirq = true;
	}
	spin_unlock_irqrestore(&chip->wake_lock, flags);
	return ret;
}

static int mt6359p_resume(struct device *dev)
{
	struct mt6359p *chip = dev_get_drvdata(dev);
	unsigned long flags;

	spin_lock_irqsave(&chip->wake_lock, flags);
	smp_store_release(&mt6359p_wake_gate, false);
	chip->wake.resumed = true;
	spin_unlock_irqrestore(&chip->wake_lock, flags);
	/* Drain an EINT already dispatched by resume_device_irqs() before
	 * wakeup_reason's PM_POST_SUSPEND closes the child IRQ record.
	 */
	synchronize_irq(chip->irq);
	return 0;
}

static const struct dev_pm_ops mt6359p_pm = {
	.prepare = mt6359p_prepare,
	.suspend = mt6359p_suspend,
	.suspend_noirq = mt6359p_suspend_noirq,
	.resume = mt6359p_resume,
};

static ssize_t sleep_wake_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct mt6359p *chip = dev_get_drvdata(dev);
	struct mt6359p_wake w;
	struct irq_data *d = irq_get_irq_data(chip->irq);
	unsigned long flags;
	bool gate;

	spin_lock_irqsave(&chip->wake_lock, flags);
	w = chip->wake;
	gate = mt6359p_wake_ready();
	spin_unlock_irqrestore(&chip->wake_lock, flags);
	return scnprintf(buf, PAGE_SIZE,
			 "cycle=%u tracking=%u ready=%u check=%d noirq=%u resume=%u "
			 "parent_irq=%d eint=%d psc_en=%x rtc_en=%x down=%u "
			 "key_level=%d pwr_irq=%u release_irq=%u alarm_irq=%u "
			 "interrupts=%u edges=%u first=%d last=%d psc=%x rtc=%x io_error=%d\n",
			 w.cycle, w.tracking, gate, w.check, w.noirq, w.resumed,
			 chip->irq, d ? (int)irqd_to_hwirq(d) : -1,
			 w.psc_en, w.rtc_en, w.down, w.key_level,
			 irq_find_mapping(chip->domain, MT6359P_PWR_PRESS),
			 irq_find_mapping(chip->domain, MT6359P_PWR_RELEASE),
			 irq_find_mapping(chip->domain, MT6359P_RTC_LINE),
			 w.interrupts, w.edges,
			 w.first == MT6359P_IRQ_COUNT ? -1 : (int)w.first,
			 w.last == MT6359P_IRQ_COUNT ? -1 : (int)w.last,
			 w.psc, w.rtc, w.io_error);
}
static DEVICE_ATTR_RO(sleep_wake);

static struct attribute *mt6359p_wake_attrs[] = {
	&dev_attr_sleep_wake.attr,
	NULL,
};
static const struct attribute_group mt6359p_wake_group = {
	.attrs = mt6359p_wake_attrs,
};

static void mt6359p_drop_notifier(void *data)
{
	struct mt6359p *chip = data;

	unregister_pm_notifier(&chip->pm);
	smp_store_release(&mt6359p_wake_gate, false);
}
#endif

static int mt6359p_handle_bank(struct mt6359p *chip, unsigned int first,
				unsigned int reg)
{
	unsigned int status, id, bit, virq;
	const char *name;
	int ret;

	ret = regmap_read(chip->map, reg, &status);
	if (ret || !status)
		return ret;

	for (bit = 0; bit < 16; bit++) {
		id = first + bit;
		if (!(status & BIT(bit)) || id >= ARRAY_SIZE(chip->lines))
			continue;

		name = chip->lines[id].name;
		if (!name)
			continue;

		/* Preserve a second cable transition during the nested IRQ. */
		if (!strcmp(name, "chrdet_edge")) {
			ret = regmap_write(chip->map, reg, BIT(bit));
			if (ret)
				return ret;
			status &= ~BIT(bit);
		}
		virq = irq_find_mapping(chip->domain, id);
		if (virq) {
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
			mt6359p_wake_line(chip, id);
#endif
			log_threaded_irq_wakeup_reason(virq, chip->irq);
			handle_nested_irq(virq);
		}
	}
	return regmap_write(chip->map, reg, status);
}

static irqreturn_t mt6359p_irq_thread(int irq, void *data)
{
	struct mt6359p *chip = data;
	const struct mt6359p_irq_group *g;
	unsigned int top, i, bank;
	irqreturn_t handled = IRQ_NONE;
	int ret;

	pm_stay_awake(chip->dev);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	mt6359p_wake_interrupt(chip);
#endif
	ret = regmap_read(chip->map, MT6359P_IRQ_TOP, &top);
	if (ret)
		goto out;

	handled = IRQ_HANDLED;
	for (i = 0; i < ARRAY_SIZE(mt6359p_groups); i++) {
		g = &mt6359p_groups[i];
		if (!(top & BIT(g->top_bit)))
			continue;

		for (bank = 0; bank < g->banks; bank++) {
			ret = mt6359p_handle_bank(chip, g->first + 16 * bank,
						  g->status + 2 * bank);
			if (ret)
				goto out;
		}
	}
out:
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (ret) {
		unsigned long flags;

		spin_lock_irqsave(&chip->wake_lock, flags);
		if (chip->wake.tracking)
			chip->wake.io_error = ret;
		spin_unlock_irqrestore(&chip->wake_lock, flags);
	}
#endif
	if (ret)
		dev_err_ratelimited(chip->dev, "IRQ status failed: %d\n", ret);
	pm_relax(chip->dev);
	return handled;
}

static void mt6359p_domain_remove(void *data)
{
	struct mt6359p *chip = data;
	unsigned int i, virq;

	for (i = 0; i < ARRAY_SIZE(chip->lines); i++) {
		virq = irq_find_mapping(chip->domain, i);
		if (virq)
			irq_dispose_mapping(virq);
	}
	irq_domain_remove(chip->domain);
}

static void mt6359p_drop_wake(void *data)
{
	struct mt6359p *chip = data;

	disable_irq_wake(chip->irq);
}

static void mt6359p_wakeup_disable(void *data)
{
	device_init_wakeup(data, false);
}

static int mt6359p_irq_init(struct mt6359p *chip)
{
	const struct mt6359p_irq_group *g;
	unsigned int i, bank;
	int ret;

	mutex_init(&chip->irq_lock);
	ret = mt6359p_parse_irqs(chip);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(mt6359p_groups); i++) {
		g = &mt6359p_groups[i];
		for (bank = 0; bank < g->banks; bank++) {
			ret = regmap_write(chip->map, g->enable + 6 * bank, 0);
			if (ret)
				return ret;
		}
	}

	chip->domain = irq_domain_add_linear(chip->dev->of_node,
					     ARRAY_SIZE(chip->lines),
					     &mt6359p_irq_ops, chip);
	if (!chip->domain)
		return -ENOMEM;
	return devm_add_action_or_reset(chip->dev, mt6359p_domain_remove, chip);
}

static struct mt6359p *mt6359p_power_controller;

static void mt6359p_power_off(void)
{
	struct mt6359p *chip = mt6359p_power_controller;

	if (regmap_update_bits(chip->map, MT6359P_PWRHOLD, BIT(0), 0))
		dev_err(chip->dev, "cannot clear PWRHOLD\n");
}

static void mt6359p_drop_power_controller(void *data)
{
	struct mt6359p *chip = data;

	if (pm_power_off == mt6359p_power_off)
		pm_power_off = chip->previous_power_off;
	mt6359p_power_controller = NULL;
}

static int mt6359p_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6359p *chip;
	struct regmap *wrap;
	unsigned int id;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	if (!mt6877_sspm_ready())
		return -EPROBE_DEFER;
	wrap = dev_get_regmap(dev->parent, NULL);
	if (!wrap)
		return -EPROBE_DEFER;
	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->dev = dev;
	chip->map = wrap;
	chip->rtc.map = wrap;
	mutex_init(&chip->rtc.lock);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	spin_lock_init(&chip->wake_lock);
	chip->wake.first = MT6359P_IRQ_COUNT;
	chip->wake.last = MT6359P_IRQ_COUNT;
	chip->wake.check = -ENODATA;
	chip->wake.key_level = -1;
#endif
	chip->irq = platform_get_irq(pdev, 0);
	if (chip->irq <= 0)
		return chip->irq ?: -ENXIO;

	ret = regmap_read(wrap, MT6359P_HWCID, &id);
	if (ret)
		return ret;
	if ((id & 0xff00) != 0x5900)
		return -ENODEV;

	platform_set_drvdata(pdev, chip);
	ret = mt6359p_irq_init(chip);
	if (ret)
		return ret;

	chip->map = devm_regmap_init(dev, &mt6359p_ipi_bus, wrap,
				      &mt6359p_regmap);
	if (IS_ERR(chip->map))
		return PTR_ERR(chip->map);
#ifdef CONFIG_MT635X_AUXADC
	chip->auxadc.map = chip->map;
	mutex_init(&chip->auxadc.lock);
#endif
	/* The threaded handler holds this source across all nested IRQs.
	 * enable_irq_wake() only sets up the upstream EINT wake mask.
	 */
	ret = device_init_wakeup(dev, true);
	if (ret) {
		device_init_wakeup(dev, false);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, mt6359p_wakeup_disable, dev);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, chip->irq, NULL,
					mt6359p_irq_thread, IRQF_ONESHOT,
					mt6359p_irq_chip.name, chip);
	if (ret)
		return ret;

	ret = enable_irq_wake(chip->irq);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6359p_drop_wake, chip);
	if (ret)
		return ret;

	ret = mt6359p_init_settings(dev, chip->map);
	if (ret)
		return ret;

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	chip->pm.notifier_call = mt6359p_pm_event;
	ret = register_pm_notifier(&chip->pm);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6359p_drop_notifier, chip);
	if (ret)
		return ret;
	ret = devm_device_add_group(dev, &mt6359p_wake_group);
	if (ret)
		dev_warn(dev, "PMIC wake trace unavailable: %d\n", ret);
#endif

	/* Image +0xb85140 installs the PMIC after the earlier PSCI setup.
	 * arm_pm_restart remains owned by the architecture.
	 */
	if (mt6359p_power_controller)
		return -EBUSY;
	chip->previous_power_off = pm_power_off;
	mt6359p_power_controller = chip;
	pm_power_off = mt6359p_power_off;
	ret = devm_add_action_or_reset(dev, mt6359p_drop_power_controller, chip);
	if (ret)
		return ret;
	return devm_mfd_add_devices(dev, PLATFORM_DEVID_NONE, mt6359p_cells,
				    ARRAY_SIZE(mt6359p_cells), NULL, 0, NULL);
}

static const struct of_device_id mt6359p_of_match[] = {
	{ .compatible = "mediatek,mt6359-pmic" },
	{ }
};

static struct platform_driver mt6359p_driver = {
	.driver = {
		.name = "mt6359p-pmic",
		.of_match_table = mt6359p_of_match,
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
		.pm = &mt6359p_pm,
#endif
		.suppress_bind_attrs = true,
	},
	.probe = mt6359p_probe,
};

static int __init mt6359p_init(void)
{
	int ret;

	ret = mt6359p_register_keys();
	if (ret)
		return ret;
	return platform_driver_register(&mt6359p_driver);
}
fs_initcall(mt6359p_init);

MODULE_DESCRIPTION("MediaTek MT6359P PMIC core on MT6877");
MODULE_LICENSE("GPL v2");
