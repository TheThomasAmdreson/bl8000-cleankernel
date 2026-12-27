// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 MT6359P battery snapshot. Sampling follows an explicit "sample"
 * request or a supervised power session. No FG reset or capacity estimate.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mfd/mt6359p-lbat.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#ifdef CONFIG_BL8000_GPU_POWER
#include <linux/soc/mediatek/mt6877-gpu.h>
#endif
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/sysfs.h>

#ifdef CONFIG_BL8000_POWER
#include "bl8000-power-internal.h"
#endif
#ifdef CONFIG_BL8000_GAUGE_SOC
#include <linux/mfd/mt6359p-rtc.h>
#include <linux/power/bl8000-gauge.h>
#endif

#define MT6359P_FG_CTRL		0x0d0a
#define MT6359P_FG_REQ		BIT(0)
#define MT6359P_FG_CLEAR	BIT(3)
#define MT6359P_FG_RESET	GENMASK(11, 8)
#define MT6359P_FG_READY	BIT(15)
#define MT6359P_FG_BUSY		(MT6359P_FG_REQ | MT6359P_FG_CLEAR | \
				 MT6359P_FG_RESET | MT6359P_FG_READY)
#define MT6359P_FG_OUT		0x0d8a
#define MT6359P_FG_POLLS	1001
#define MT6359P_CACHE_NS	NSEC_PER_SEC

/* BL8000 /battery, checked before creating the supply. */
#define BL8000_CAR_TUNE		98
#define BL8000_R_FG		5
#define BL8000_COM_METER	75
#define BL8000_COM_R_FG		0

struct mt6359p_reading {
	int voltage_uv;
	int current_ua;
	int temp_decic;
	int vbif_mv;
	int ntc_mv;
	unsigned int fg_raw;
	int voltage_err;
	int current_err;
	int temp_err;
	int vbif_err;
	int ntc_err;
};

struct mt6359p_battery {
	struct mt6359p_auxadc *adc;
	struct mt6359p_auxadc_bus *bus;
	struct device_attribute sample;
	struct attribute *attrs[2];
	struct attribute_group group;
	struct mutex lock;
	struct mt6359p_reading last;
	u64 started;
	bool sampled;
	bool latch_fault;
};

/* fgauge_read_current +0x851dd8, battery_get_property +0xd37af8. */
static int mt6359p_current_ua(unsigned int raw)
{
	unsigned int magnitude = raw & BIT(15) ? 0xffff - raw : raw;
	int decima;

	/* The factory uses one's complement and truncates before tuning.
	 * R_FG_VALUE * 10 is 50, so the intermediate shunt correction is 1.
	 */
	decima = div_u64((u64)magnitude * 610352, 100000);
	decima = decima * (BL8000_CAR_TUNE * 10) / 1000;

	return decima * (raw & BIT(15) ? -100 : 100);
}

/* Fg_Temperature_Table +0x1e77394, BattThermistorConverTemp +0xd3839c. */
static int mt6359p_ntc_decic(int ohm, int *out)
{
	static const struct {
		int c;
		int ohm;
	} table[] = {
		{ -40, 195652 }, { -35, 148171 }, { -30, 113347 },
		{ -25,  87559 }, { -20,  68237 }, { -15,  53650 },
		{ -10,  42506 }, {  -5,  33892 }, {   0,  27219 },
		{   5,  22021 }, {  10,  17926 }, {  15,  14674 },
		{  20,  12081 }, {  25,  10000 }, {  30,   8315 },
		{  35,   6948 }, {  40,   5834 }, {  45,   4917 },
		{  50,   4161 }, {  55,   3535 }, {  60,   3014 },
	};
	unsigned int i;

	/* Do not turn a short or an open circuit into an endpoint. */
	if (ohm > table[0].ohm || ohm < table[ARRAY_SIZE(table) - 1].ohm)
		return -ERANGE;
	for (i = 1; i < ARRAY_SIZE(table); i++) {
		int hi = table[i - 1].ohm;
		int lo = table[i].ohm;

		if (ohm < lo)
			continue;
		*out = ((ohm - lo) * table[i - 1].c +
			(hi - ohm) * table[i].c) * 10 / (hi - lo);
		return 0;
	}
	return -ERANGE;
}

/* force_get_tbat_internal +0xd3892c, BattVoltToTemp +0xd38750. */
static int mt6359p_battery_temp(int vbif, int ntc, int ua, int *out)
{
	int correction, reference, corrected, ohm;

	if (vbif < 2500 || vbif > 3000 || ntc < 200 || ntc >= vbif)
		return -ERANGE;

	correction = (ua / 1000) * (BL8000_COM_METER + BL8000_COM_R_FG * 10);
	reference = vbif - correction / 10000;
	corrected = ntc - correction / 10000;
	if (reference < 2500 || reference > 3000 || corrected <= 0)
		return -ERANGE;
	/* Both voltages receive the same correction before subtraction. */
	ohm = 24000 * corrected / (vbif - ntc);
	return mt6359p_ntc_decic(ohm, out);
}

static int mt6359p_fg_wait(struct regmap *map, bool ready)
{
	u64 start = ktime_get_boot_ns();
	unsigned int val, i;
	int ret;

	for (i = 0; i < MT6359P_FG_POLLS; i++) {
		ret = regmap_read(map, MT6359P_FG_CTRL, &val);
		if (ret)
			return ret;
		if (!!(val & MT6359P_FG_READY) == ready)
			return 0;
		if (ktime_get_boot_ns() - start >= 20 * NSEC_PER_MSEC)
			break;
		usleep_range(50, 100);
	}
	return -ETIMEDOUT;
}

/*
 * Image +0x851d0c..+0x851dd0. The PMIC regmap sends masked requests
 * to SSPM. Never write a whole control word, reset bits or IRQ status.
 * Once the first request has been attempted, always try to release it.
 */
static int mt6359p_fg_latched(struct mt6359p_battery *bat, unsigned int *raw,
			      u32 *counts)
{
	struct regmap *map = bat->bus->map;
	unsigned int ctrl, value = ~0U;
	int ret, cleanup, err;

	lockdep_assert_held(&bat->bus->lock);
	ret = regmap_read(map, MT6359P_FG_CTRL, &ctrl);
	if (ret)
		return ret;
	if (ctrl & MT6359P_FG_BUSY)
		return -EBUSY;

	ret = regmap_update_bits(map, MT6359P_FG_CTRL,
				 MT6359P_FG_REQ, MT6359P_FG_REQ);
	if (!ret)
		ret = mt6359p_fg_wait(map, true);
	if (!ret)
		ret = regmap_read(map, MT6359P_FG_OUT, &value);
	if (!ret && counts) {
		/* Image +850ab8, +84f914. Same FG latch as current, so
		 * rollover cannot combine the two halves of different reads.
		 */
		static const u16 offsets[] = { 0xd16, 0xd18, 0xd38, 0xd3a };
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(offsets); i++) {
			ret = regmap_read(map, offsets[i], &counts[i]);
			if (ret || counts[i] > 0xffff) {
				ret = ret ?: -EIO;
				break;
			}
		}
	}

	cleanup = regmap_update_bits(map, MT6359P_FG_CTRL,
				     MT6359P_FG_CLEAR, MT6359P_FG_CLEAR);
	err = regmap_update_bits(map, MT6359P_FG_CTRL, MT6359P_FG_REQ, 0);
	cleanup = cleanup ?: err;
	if (!cleanup)
		cleanup = mt6359p_fg_wait(map, false);
	err = regmap_update_bits(map, MT6359P_FG_CTRL, MT6359P_FG_CLEAR, 0);
	cleanup = cleanup ?: err;
	if (!cleanup) {
		cleanup = regmap_read(map, MT6359P_FG_CTRL, &ctrl);
		if (!cleanup && (ctrl & MT6359P_FG_BUSY))
			cleanup = -EIO;
	}
	if (cleanup) {
		/* Fail closed. A lost acknowledgment is ambiguous. */
		bat->latch_fault = true;
		return cleanup;
	}
	if (ret)
		return ret;
	if (value > 0xffff)
		return -EIO;
	*raw = value;
	return 0;
}

static int mt6359p_fg_read(struct mt6359p_battery *bat, unsigned int *raw)
{
	return mt6359p_fg_latched(bat, raw, NULL);
}

static void mt6359p_measure(struct mt6359p_battery *bat)
{
	struct mt6359p_reading *r = &bat->last;
	int mv;

	memset(r, 0, sizeof(*r));
	r->voltage_err = mt6359p_battery_adc_mv(bat->adc,
						MT6359P_ADC_BATADC, &mv);
	if (!r->voltage_err)
		r->voltage_uv = mv * 1000;
	else if (r->voltage_err != -ERANGE) {
		r->vbif_err = r->voltage_err;
		goto adc_failed;
	}
	r->vbif_err = mt6359p_battery_adc_mv(bat->adc,
					     MT6359P_ADC_VBIF, &r->vbif_mv);
	if (r->vbif_err && r->vbif_err != -ERANGE)
		goto adc_failed;
	r->ntc_err = mt6359p_battery_adc_mv(bat->adc, MT6359P_ADC_BAT_TEMP,
					    &r->ntc_mv);
	if (r->ntc_err && r->ntc_err != -ERANGE)
		goto adc_failed;

	r->current_err = mt6359p_fg_read(bat, &r->fg_raw);
	if (!r->current_err)
		r->current_ua = mt6359p_current_ua(r->fg_raw);
	r->temp_err = r->vbif_err ?: r->ntc_err ?: r->current_err;
	if (!r->temp_err)
		r->temp_err = mt6359p_battery_temp(r->vbif_mv, r->ntc_mv,
						   r->current_ua,
						   &r->temp_decic);
	return;

adc_failed:
	/* No more measurement requests after a converter transport error. */
	r->ntc_err = r->ntc_err ?: r->vbif_err;
	r->current_err = r->ntc_err;
	r->temp_err = r->ntc_err;
}

static bool mt6359p_fresh(struct mt6359p_battery *bat)
{
	return bat->sampled && ktime_get_boot_ns() - bat->started <
			       MT6359P_CACHE_NS;
}

static int mt6359p_refresh(struct device *dev, struct mt6359p_battery *bat)
{
	struct mt6359p_auxadc_bus *bus = bat->bus;

	lockdep_assert_held(&bat->lock);
	if (mt6359p_fresh(bat))
		return 0;
	if (bat->latch_fault)
		return -EIO;
	if (!mutex_trylock(&bus->lock))
		return -EBUSY;
	if (bus->suspended) {
		mutex_unlock(&bus->lock);
		return -EBUSY;
	}
	pm_stay_awake(dev);
	bat->started = ktime_get_boot_ns();
	mt6359p_measure(bat);
	bat->sampled = true;
	pm_relax(dev);
	mutex_unlock(&bus->lock);
	if (bat->latch_fault)
		dev_err(dev, "FG latch release failed, battery sampler disabled\n");
	return mt6359p_fresh(bat) ? 0 : -ETIMEDOUT;
}

static const char *mt6359p_value(char *buf, int val, int error)
{
	if (error)
		return "na";
	scnprintf(buf, 16, "%d", val);
	return buf;
}

static ssize_t sample_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct mt6359p_battery *bat = container_of(attr, struct mt6359p_battery,
						  sample);
	struct mt6359p_reading *r = &bat->last;
	char s[6][16];
	ssize_t ret;

	mutex_lock(&bat->lock);
	ret = mt6359p_refresh(dev, bat);
	if (ret)
		goto out;
	ret = scnprintf(buf, PAGE_SIZE,
			"voltage_uv=%s current_ua=%s temp_decic=%s",
			mt6359p_value(s[0], r->voltage_uv, r->voltage_err),
			mt6359p_value(s[1], r->current_ua, r->current_err),
			mt6359p_value(s[2], r->temp_decic, r->temp_err));
	ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			 " vbif_mv=%s ntc_mv=%s fg_raw=%s",
			 mt6359p_value(s[3], r->vbif_mv, r->vbif_err),
			 mt6359p_value(s[4], r->ntc_mv, r->ntc_err),
			 mt6359p_value(s[5], r->fg_raw, r->current_err));
	ret += scnprintf(buf + ret, PAGE_SIZE - ret,
			 " voltage_err=%d current_err=%d temp_err=%d\n",
			 r->voltage_err, r->current_err, r->temp_err);
out:
	mutex_unlock(&bat->lock);
	return ret;
}

/* power_supply uevents and readers can inspect only the last fresh sample. */
static int mt6359p_battery_property(struct power_supply *psy,
				    enum power_supply_property prop,
				    union power_supply_propval *val)
{
	struct mt6359p_battery *bat = power_supply_get_drvdata(psy);
	struct mt6359p_reading *r = &bat->last;
	int ret = -ENODATA;

	mutex_lock(&bat->lock);
	if (!mt6359p_fresh(bat))
		goto out;
	switch (prop) {
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (!r->voltage_err) {
			val->intval = r->voltage_uv;
			ret = 0;
		}
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		if (!r->current_err) {
			val->intval = r->current_ua;
			ret = 0;
		}
		break;
	case POWER_SUPPLY_PROP_TEMP:
		if (!r->temp_err) {
			val->intval = r->temp_decic;
			ret = 0;
		}
		break;
	default:
		ret = -EINVAL;
	}
out:
	mutex_unlock(&bat->lock);
	return ret;
}

static enum power_supply_property mt6359p_battery_props[] = {
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
};

static const struct power_supply_desc mt6359p_desc = {
	.name = "mt6359p-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = mt6359p_battery_props,
	.num_properties = ARRAY_SIZE(mt6359p_battery_props),
	.get_property = mt6359p_battery_property,
	.no_thermal = true,
};

static bool mt6359p_matches(struct device_node *np, const char *name, u32 want)
{
	u32 value;

	return of_property_count_u32_elems(np, name) == 1 &&
	       !of_property_read_u32(np, name, &value) && value == want;
}

static bool mt6359p_factory_profile(void)
{
	struct device_node *np;
	bool ok;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return false;
	np = of_find_node_by_path("/mt6359_gauge");
	ok = of_device_is_available(np) &&
	     of_device_is_compatible(np, "mediatek,mt6359_gauge");
	of_node_put(np);
	if (!ok)
		return false;
	np = of_find_node_by_path("/battery");
	ok = of_device_is_available(np) &&
	     of_device_is_compatible(np, "mediatek,bat_gm30") &&
	     mt6359p_matches(np, "CAR_TUNE_VALUE", BL8000_CAR_TUNE) &&
	     mt6359p_matches(np, "R_FG_VALUE", BL8000_R_FG) &&
	     mt6359p_matches(np, "COM_FG_METER_RESISTANCE", BL8000_COM_METER) &&
	     mt6359p_matches(np, "COM_R_FG_VALUE", BL8000_COM_R_FG) &&
	     !of_find_property(np, "NO_BAT_TEMP_COMPENSATE", NULL) &&
	     !of_find_property(np, "RBAT_TYPE", NULL) &&
	     !of_find_property(np, "RBAT_PULL_UP_R", NULL) &&
	     !of_find_property(np, "rbat_temperature_table_num", NULL) &&
	     !of_find_property(np, "rbat_battery_temperature", NULL);
	of_node_put(np);
	return ok;
}

int mt6359p_battery_register(struct device *dev, struct mt6359p_auxadc *adc,
			     struct mt6359p_auxadc_bus *bus)
{
	struct power_supply_config cfg = {};
	struct mt6359p_battery *bat;
	struct power_supply *psy;
	int ret;

	if (!mt6359p_factory_profile())
		return -ENODEV;
	bat = devm_kzalloc(dev, sizeof(*bat), GFP_KERNEL);
	if (!bat)
		return -ENOMEM;
	bat->bus = bus;
	bat->adc = adc;
	mutex_init(&bat->lock);
	sysfs_attr_init(&bat->sample.attr);
	bat->sample.attr.name = "sample";
	bat->sample.attr.mode = 0400;
	bat->sample.show = sample_show;
	bat->attrs[0] = &bat->sample.attr;
	bat->group.attrs = bat->attrs;
	ret = devm_device_add_group(dev, &bat->group);
	if (ret)
		return ret;
	cfg.drv_data = bat;
	psy = devm_power_supply_register_no_ws(dev, &mt6359p_desc, &cfg);
	if (IS_ERR(psy)) {
		devm_device_remove_group(dev, &bat->group);
		return PTR_ERR(psy);
	}
	return 0;
}

MODULE_DESCRIPTION("Blackview BL8000 on-demand MT6359P battery measurements");
MODULE_LICENSE("GPL v2");

#ifdef CONFIG_BL8000_GAUGE_SOC
/* A read-only view of the NAFG block, never an interrupt or a request
 * to arm or rearm it. Image field IDs 0x910..0x91d. Do not read any
 * intervening IRQ or ACK register as part of a block transfer.
 */
static int bl8000_nag_pair(struct regmap *map, u16 *snapshot)
{
	static const u16 regs[] = {
		0x11be, 0x11c0, 0x11c2, 0x11c4, 0x11c6,
		0x11c8, 0x11ca, 0x11cc, 0x11ce, 0x11d2,
	};
	unsigned int pass, i, val;
	int ret;

	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < ARRAY_SIZE(regs); i++) {
			ret = regmap_read(map, regs[i], &val);
			if (ret)
				return ret;
			if (!i && (!(val & BIT(0)) || !(val & BIT(10)) ||
				   val == 0xffff))
				return -ENODATA;
			if (pass && val != snapshot[i])
				return -EAGAIN;
			snapshot[i] = val;
		}
	}
	return snapshot[9] & BIT(15) ? 0 : -ENODATA;
}

/* RTC alarm registers share a latch with spare fields. Read the exact
 * two upper bytes from the factory table, under the RTC owner's lock.
 * No ACK, reset, alarm write or write trigger is issued here.
 */
static int bl8000_fg_hints(struct device *dev, struct mt6359p_battery *bat,
			   struct bl8000_fg_raw *out)
{
	struct mt6359p_rtc_bus *rtc = mt6359p_rtc_get_bus(dev->parent);
	struct regmap *map = bat->bus->map;
	unsigned int a, b;
	int ret;

	if (!rtc || !rtc->map)
		return -ENODEV;
	if (!mutex_trylock(&rtc->lock))
		return -EBUSY;
	ret = regmap_read(rtc->map, MT6359P_RTC_BASE + 0x24, &a);
	if (!ret)
		ret = regmap_read(rtc->map, MT6359P_RTC_BASE + 0x2a, &b);
	mutex_unlock(&rtc->lock);
	if (ret)
		return ret;
	out->rtc0 = (a >> 8) & 0xff;
	out->rtc_ui = (b >> 8) & 0xff;
	ret = regmap_read(map, 0x008, &a);
	if (!ret)
		ret = regmap_read(map, 0xd9a, &b);
	if (ret)
		return ret;
	out->chip = a;
	out->con0 = b;
	/* Read the boot and ZCV latches without clearing their ready bits. */
	ret = regmap_read(map, 0x10aa, &a);
	if (!ret)
		ret = regmap_read(map, 0x10b6, &b);
	if (ret)
		return ret;
	out->pon = a;
	out->zcv = b;
	ret = regmap_read(map, 0xd14, &a);
	if (ret)
		return ret;
	out->initialized = a & BIT(0);
	/* Optional. An inactive NAFG engine does not invalidate FGADC. */
	out->nag_error = bl8000_nag_pair(map, out->nag);
	return 0;
}

/* Caller owns the provider and its battery mutex. No independent reads
 * of a half-updated ADC cache, and no new SOC operation on uevents.
 */
static int bl8000_fg_capture_locked(struct device *dev,
				    struct mt6359p_battery *bat,
				    struct bl8000_fg_raw *out)
{
	struct mt6359p_reading *r = &bat->last;
	struct mt6359p_auxadc_bus *bus = bat->bus;
	u32 counts[4], raw;
	int ret;

	lockdep_assert_held(&bat->lock);
	if (bat->latch_fault)
		return -EIO;
	ret = mt6359p_refresh(dev, bat);
	if (ret)
		return ret;
	ret = r->voltage_err ?: r->current_err ?: r->temp_err;
	if (ret)
		return ret;
	if (!mutex_trylock(&bus->lock))
		return -EBUSY;
	if (bus->suspended) {
		mutex_unlock(&bus->lock);
		return -EBUSY;
	}
	pm_stay_awake(dev);
	ret = mt6359p_fg_latched(bat, &raw, counts);
	if (!ret)
		ret = bl8000_fg_hints(dev, bat, out);
	pm_relax(dev);
	mutex_unlock(&bus->lock);
	if (ret)
		return ret;
	if (!mt6359p_fresh(bat))
		return -ESTALE;
	out->uv = r->voltage_uv;
	out->ua = mt6359p_current_ua(raw);
	out->decic = r->temp_decic;
	out->car = counts[0] | (counts[1] << 16);
	out->ticks = counts[2] | ((counts[3] & 0x3fff) << 16);
	out->at_ns = bat->started;
	return 0;
}

int bl8000_fg_capture(struct bl8000_fg_raw *out)
{
	struct power_supply *psy;
	struct mt6359p_battery *bat;
	struct device *dev;
	int ret = -ENODEV;

	if (!out)
		return -EINVAL;
	psy = power_supply_get_by_name(mt6359p_desc.name);
	if (!psy)
		return ret;
	dev = psy->dev.parent;
	if (!dev || psy->desc != &mt6359p_desc)
		goto put;
	ret = -EBUSY;
	if (!device_trylock(dev))
		goto put;
	if (!dev->driver || !device_is_registered(&psy->dev)) {
		ret = -ENODEV;
		goto unlock;
	}
	bat = power_supply_get_drvdata(psy);
	if (!bat || !mutex_trylock(&bat->lock))
		goto unlock;
	ret = bl8000_fg_capture_locked(dev, bat, out);
	mutex_unlock(&bat->lock);
unlock:
	device_unlock(dev);
put:
	power_supply_put(psy);
	return ret;
}
#endif

#ifdef CONFIG_BL8000_POWER
/* Keep the provider alive while it may be servicing an ADC conversion.
 * Never combine three reads of independently refreshed supply attributes.
 */
int bl8000_battery_snapshot(struct bl8000_battery_reading *out)
{
	struct power_supply *psy = power_supply_get_by_name(mt6359p_desc.name);
	struct mt6359p_battery *bat;
	struct mt6359p_reading *r;
	struct device *dev;
	int ret = -ENODEV;

	if (!psy)
		return ret;
	dev = psy->dev.parent;
	if (!dev || psy->desc != &mt6359p_desc)
		goto put;
	ret = -EBUSY;
	if (!device_trylock(dev))
		goto put;
	if (!dev->driver || !device_is_registered(&psy->dev)) {
		ret = -ENODEV;
		goto unlock;
	}
	bat = power_supply_get_drvdata(psy);
	if (!bat || !mutex_trylock(&bat->lock))
		goto unlock;
	if (bat->latch_fault) {
		ret = -EIO;
		goto end;
	}
	ret = mt6359p_refresh(dev, bat);
	if (ret)
		goto end;
	r = &bat->last;
	ret = r->voltage_err ?: r->current_err ?: r->temp_err;
	if (!ret) {
		out->uv = r->voltage_uv;
		out->ua = r->current_ua;
		out->decic = r->temp_decic;
		out->time_ns = bat->started;
	}
end:
	mutex_unlock(&bat->lock);
unlock:
	device_unlock(dev);
put:
	power_supply_put(psy);
	return ret;
}
#endif

#ifdef CONFIG_BL8000_GPU_POWER
/*
 * Explicit read of the GPU budget diagnostic only. Same lifetime and
 * lock order as bl8000_battery_snapshot(). No AUXADC conversion, latch
 * operation, PMIC writes, power_supply notifications or value export.
 */
int bl8000_gpu_battery_state(struct bl_gpu_battery_state *out)
{
	struct power_supply *psy;
	struct mt6359p_battery *bat;
	struct device *dev;
	int ret = -ENODEV;

	if (!out)
		return -EINVAL;
	out->cache_error = -ENODATA;
	psy = power_supply_get_by_name(mt6359p_desc.name);
	if (!psy)
		return ret;
	dev = psy->dev.parent;
	if (!dev || !dev->parent || psy->desc != &mt6359p_desc ||
	    !of_device_is_compatible(dev->of_node, "mediatek,mt6359-auxadc"))
		goto put;
	ret = -EBUSY;
	if (!device_trylock(dev))
		goto put;
	if (!dev->driver || !device_is_registered(&psy->dev)) {
		ret = -ENODEV;
		goto unlock;
	}
	bat = power_supply_get_drvdata(psy);
	if (!bat || !mutex_trylock(&bat->lock))
		goto unlock;
	if (bat->latch_fault) {
		ret = -EIO;
		goto unlock_battery;
	}
	if (!mutex_trylock(&bat->bus->lock))
		goto unlock_battery;
	ret = mt6359p_gpu_oc_state(dev->parent, bat->bus, out);
	mutex_unlock(&bat->bus->lock);
	if (bat->sampled) {
		if (!mt6359p_fresh(bat))
			out->cache_error = -ESTALE;
		else
			out->cache_error = bat->last.voltage_err ?:
					   bat->last.current_err ?: bat->last.temp_err;
	}
unlock_battery:
	mutex_unlock(&bat->lock);
unlock:
	device_unlock(dev);
put:
	power_supply_put(psy);
	return ret;
}
#endif
