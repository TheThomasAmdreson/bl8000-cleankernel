// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 MT6359P AUXADC. Use the PMIC IPI write path and PWRAP reads.
 * Register and channel tables: Image +0x1ab1048 and +0x1e9d940.
 */
#include <linux/delay.h>
#include <linux/iio/iio.h>
#include <linux/iio/driver.h>
#include <linux/iio/machine.h>
#include <linux/limits.h>
#include <linux/math64.h>
#include <linux/mfd/mt6359p-lbat.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>

#define MT6359P_ADC_READY	BIT(15)
#define MT6359P_ADC_TIMEOUTS	11
#define MT6359P_ADC_POLLS	162
#define MT6359P_ADC_MAX_AVG	256	/* HPOFS_CAL in the factory DT */
#define MT6359P_ADC_RESET_KEY	0x0fb4
#define MT6359P_ADC_RESET	0x0f90

struct mt6359p_auxadc_hw {
	const char *label;
	const char *consumer;
	u16 request;
	u16 result;
	u8 bit;
	u8 resolution;
};

#define MT6359P_CHAN(_name, _req, _bit, _out, _bits) \
	{ #_name, "AUXADC_" #_name, _req, _out, _bit, _bits }

static const struct mt6359p_auxadc_hw mt6359p_channels[] = {
	[0]  = MT6359P_CHAN(BATADC,     0x1108,  0, 0x1088, 15),
	[2]  = MT6359P_CHAN(VCDT,       0x1108,  2, 0x108c, 12),
	[3]  = MT6359P_CHAN(BAT_TEMP,   0x1108,  3, 0x108e, 12),
	[5]  = MT6359P_CHAN(CHIP_TEMP,  0x1108,  4, 0x1090, 12),
	[6]  = MT6359P_CHAN(VCORE_TEMP, 0x110a,  8, 0x10c4, 12),
	[7]  = MT6359P_CHAN(VPROC_TEMP, 0x110a,  9, 0x10c6, 12),
	[8]  = MT6359P_CHAN(VGPU_TEMP,  0x110a, 10, 0x10c8, 12),
	[9]  = MT6359P_CHAN(ACCDET,     0x1108,  5, 0x1092, 12),
	[10] = MT6359P_CHAN(VDCXO,      0x1108,  6, 0x1094, 12),
	[11] = MT6359P_CHAN(TSX_TEMP,   0x1108,  7, 0x1096, 15),
	[12] = MT6359P_CHAN(HPOFS_CAL,  0x1108,  9, 0x109a, 15),
	[13] = MT6359P_CHAN(DCXO_TEMP,  0x1108, 10, 0x109c, 15),
	[14] = MT6359P_CHAN(VBIF,       0x1108, 11, 0x109e, 12),
};

struct mt6359p_auxadc_config {
	u8 numerator;
	u8 denominator;
	u16 average;
};

struct mt6359p_auxadc {
	struct device *dev;
	struct mt6359p_auxadc_bus *bus;
	struct mt6359p_auxadc_config config[ARRAY_SIZE(mt6359p_channels)];
	struct iio_chan_spec channels[ARRAY_SIZE(mt6359p_channels)];
	struct iio_map maps[ARRAY_SIZE(mt6359p_channels) + 1];
	unsigned int timeouts;
};

/*
 * The timeout sequence at +0x1ab1174 pulses bits 0 and 3 together.
 * wk_auxadc_reset (+0x85932c) pulses them separately for BAT_TEMP.
 */
static int mt6359p_adc_reset(struct mt6359p_auxadc *adc, bool bat_temp)
{
	struct regmap *map = adc->bus->map;
	unsigned int mask = bat_temp ? BIT(0) : BIT(0) | BIT(3);
	int ret, clear, lock_ret;

	lockdep_assert_held(&adc->bus->lock);
	ret = regmap_update_bits(map, MT6359P_ADC_RESET_KEY, 0xffff, 0x6359);
	if (!ret) {
		ret = regmap_update_bits(map, MT6359P_ADC_RESET, mask, mask);
		clear = regmap_update_bits(map, MT6359P_ADC_RESET, mask, 0);
		ret = ret ?: clear;
	}
	if (!ret && bat_temp) {
		ret = regmap_update_bits(map, MT6359P_ADC_RESET, BIT(3), BIT(3));
		clear = regmap_update_bits(map, MT6359P_ADC_RESET, BIT(3), 0);
		ret = ret ?: clear;
	}
	lock_ret = regmap_update_bits(map, MT6359P_ADC_RESET_KEY, 0xffff, 0);
	if (ret || lock_ret)
		return ret ? ret : lock_ret;
	ret = regmap_update_bits(map, 0x1108, BIT(7), BIT(7));
	if (ret)
		return ret;
	return regmap_update_bits(map, 0x110a, BIT(6), BIT(6));
}

static int mt6359p_adc_convert(struct mt6359p_auxadc *adc, unsigned int id,
			       unsigned int *raw, bool recover)
{
	const struct mt6359p_auxadc_hw *hw = &mt6359p_channels[id];
	unsigned int val, i;
	int ret;

	lockdep_assert_held(&adc->bus->lock);
	ret = regmap_write(adc->bus->map, hw->request, BIT(hw->bit));
	if (ret)
		return ret;
	udelay(10 * adc->config[id].average);
	for (i = 0; i < MT6359P_ADC_POLLS; i++) {
		ret = regmap_read(adc->bus->map, hw->result, &val);
		if (ret)
			return ret;
		if (val & MT6359P_ADC_READY) {
			if (recover)
				adc->timeouts = 0;
			*raw = val & (BIT(hw->resolution) - 1);
			return 0;
		}
		usleep_range(100, 200);
	}

	if (recover && ++adc->timeouts == MT6359P_ADC_TIMEOUTS) {
		ret = mt6359p_adc_reset(adc, false);
		if (ret)
			dev_err(adc->dev, "AUXADC reset failed: %d\n", ret);
	}
	return -ETIMEDOUT;
}

static int mt6359p_adc_sample(struct mt6359p_auxadc *adc, unsigned int id,
			      unsigned int *raw)
{
	return mt6359p_adc_convert(adc, id, raw, true);
}

static int mt6359p_adc_mv(struct mt6359p_auxadc *adc, unsigned int id,
			  unsigned int raw)
{
	const struct mt6359p_auxadc_config *cfg = &adc->config[id];
	u64 mv = (u64)raw * cfg->numerator * MT6359P_ADC_REF_MV;

	return div_u64(mv, cfg->denominator) >> mt6359p_channels[id].resolution;
}

#ifdef CONFIG_MT6359P_BL8000_BATTERY
/*
 * Explicit battery snapshot only. Do not mutate the IIO timeout counter,
 * use the BAT_TEMP recovery filter or reset a shared converter here.
 */
int mt6359p_battery_adc_mv(struct mt6359p_auxadc *adc, unsigned int id, int *mv)
{
	unsigned int raw;
	int ret;

	lockdep_assert_held(&adc->bus->lock);
	if (adc->bus->suspended)
		return -EBUSY;
	if (id != MT6359P_ADC_BATADC && id != MT6359P_ADC_BAT_TEMP &&
	    id != MT6359P_ADC_VBIF)
		return -EINVAL;
	ret = mt6359p_adc_convert(adc, id, &raw, false);
	if (ret)
		return ret;
	if (!raw || raw == BIT(mt6359p_channels[id].resolution) - 1)
		return -ERANGE;
	*mv = mt6359p_adc_mv(adc, id, raw);
	return *mv ? 0 : -ERANGE;
}

static int mt6359p_adc_add_battery(struct mt6359p_auxadc *adc)
{
	const struct mt6359p_auxadc_config *v, *t, *b;

	v = &adc->config[MT6359P_ADC_BATADC];
	t = &adc->config[MT6359P_ADC_BAT_TEMP];
	b = &adc->config[MT6359P_ADC_VBIF];
	if (v->numerator != 7 || v->denominator != 2 || v->average != 128 ||
	    t->numerator != 5 || t->denominator != 2 || t->average != 8 ||
	    b->numerator != 5 || b->denominator != 2 || b->average != 8)
		return -EINVAL;
	return mt6359p_battery_register(adc->dev, adc, adc->bus);
}
#endif

/*
 * auxadc_bat_temp_cali (+0x859224) only filters processed samples.
 * The final result at +0x859f04 uses five BAT_TEMP conversions after
 * reset. Each is preceded by one BATADC conversion. The earlier series
 * in wk_bat_temp_dbg only contributes to a diagnostic print.
 */
static int mt6359p_adc_bat_temp(struct mt6359p_auxadc *adc, int mv)
{
	struct mt6359p_auxadc_bus *bus = adc->bus;
	int ret, i, min_mv = INT_MAX, max_mv = 0, sum = 0;
	unsigned int raw;

	if (!bus->bat_temp_mv ||
	    (mv >= 200 && abs(mv - bus->bat_temp_mv) <= 100))
		goto done;
	if (!adc->config[MT6359P_ADC_BATADC].average)
		return -ENODEV;

	bus->bat_temp_mv = 0;
	ret = mt6359p_adc_reset(adc, true);
	if (ret)
		return ret;
	for (i = 0; i < 5; i++) {
		ret = mt6359p_adc_sample(adc, MT6359P_ADC_BATADC, &raw);
		if (ret)
			return ret;
		ret = mt6359p_adc_sample(adc, MT6359P_ADC_BAT_TEMP, &raw);
		if (ret)
			return ret;
		mv = mt6359p_adc_mv(adc, MT6359P_ADC_BAT_TEMP, raw);
		min_mv = min(min_mv, mv);
		max_mv = max(max_mv, mv);
		sum += mv;
	}
	mv = (sum - min_mv - max_mv) / 3;
done:
	bus->bat_temp_mv = mv;
	return mv;
}

static int mt6359p_adc_read(struct iio_dev *indio,
			     const struct iio_chan_spec *chan,
			     int *val, int *val2, long mask)
{
	struct mt6359p_auxadc *adc = iio_priv(indio);
	struct mt6359p_auxadc_bus *bus = adc->bus;
	unsigned int raw;
	int ret, mv;

	if (mask != IIO_CHAN_INFO_RAW && mask != IIO_CHAN_INFO_PROCESSED)
		return -EINVAL;

	mutex_lock(&bus->lock);
	if (bus->suspended) {
		mutex_unlock(&bus->lock);
		return -EBUSY;
	}
	pm_stay_awake(adc->dev);
	ret = mt6359p_adc_sample(adc, chan->channel, &raw);
	if (ret)
		goto out;

	if (mask == IIO_CHAN_INFO_RAW) {
		*val = raw;
	} else {
		mv = mt6359p_adc_mv(adc, chan->channel, raw);
		if (chan->channel == MT6359P_ADC_BAT_TEMP) {
			mv = mt6359p_adc_bat_temp(adc, mv);
			if (mv < 0) {
				ret = mv;
				goto out;
			}
		}
		*val = mv;
	}
	ret = IIO_VAL_INT;
out:
	pm_relax(adc->dev);
	mutex_unlock(&bus->lock);
	return ret;
}

static int mt6359p_adc_xlate(struct iio_dev *indio,
			      const struct of_phandle_args *spec)
{
	unsigned int i;

	if (spec->args_count != 1)
		return -EINVAL;
	for (i = 0; i < indio->num_channels; i++)
		if (indio->channels[i].channel == spec->args[0])
			return i;
	return -EINVAL;
}

static const struct iio_info mt6359p_adc_info = {
	.read_raw = mt6359p_adc_read,
	.of_xlate = mt6359p_adc_xlate,
};

static int mt6359p_adc_channel(struct mt6359p_auxadc *adc,
				struct device_node *np, unsigned int index)
{
	const struct mt6359p_auxadc_hw *hw;
	struct mt6359p_auxadc_config *cfg;
	struct iio_chan_spec *chan;
	u32 id, ratio[2] = { 1, 1 }, average = 8;
	int ret;

	ret = of_property_read_u32(np, "channel", &id);
	if (ret)
		return ret;
	if (id >= ARRAY_SIZE(mt6359p_channels) || !mt6359p_channels[id].label)
		return -EINVAL;
	cfg = &adc->config[id];
	if (cfg->average)
		return -EINVAL;

	if (of_find_property(np, "resistance-ratio", NULL)) {
		ret = of_property_read_u32_array(np, "resistance-ratio",
						 ratio, 2);
		if (ret)
			return ret;
	}
	if (of_find_property(np, "avg-num", NULL)) {
		ret = of_property_read_u32(np, "avg-num", &average);
		if (ret)
			return ret;
	}
	if (!ratio[0] || !ratio[1] || ratio[0] > U8_MAX || ratio[1] > U8_MAX ||
	    !average || average > MT6359P_ADC_MAX_AVG)
		return -EINVAL;

	cfg->numerator = ratio[0];
	cfg->denominator = ratio[1];
	cfg->average = average;
	hw = &mt6359p_channels[id];
	chan = &adc->channels[index];
	chan->type = IIO_VOLTAGE;
	chan->indexed = 1;
	chan->channel = id;
	chan->address = index;
	chan->datasheet_name = hw->label;
	chan->extend_name = hw->label;
	chan->info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				   BIT(IIO_CHAN_INFO_PROCESSED);
	adc->maps[index].adc_channel_label = hw->label;
	adc->maps[index].consumer_dev_name = "mt635x-auxadc";
	adc->maps[index].consumer_channel = hw->consumer;
	return 0;
}

static void mt6359p_adc_unmap(void *data)
{
	iio_map_array_unregister(data);
}

static void mt6359p_adc_drop_wake(void *data)
{
	device_init_wakeup(data, false);
}

static int mt6359p_adc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6359p_auxadc *adc;
	struct device_node *child;
	struct iio_dev *indio;
	unsigned int i = 0;
	int ret, vbif;

	if (!of_device_is_available(dev->of_node))
		return -ENODEV;
	indio = devm_iio_device_alloc(dev, sizeof(*adc));
	if (!indio)
		return -ENOMEM;
	adc = iio_priv(indio);
	adc->dev = dev;
	adc->bus = mt6359p_auxadc_get_bus(dev->parent);
	if (!adc->bus)
		return -EPROBE_DEFER;

	for_each_available_child_of_node(dev->of_node, child) {
		if (i >= ARRAY_SIZE(adc->channels)) {
			of_node_put(child);
			return -EINVAL;
		}
		ret = mt6359p_adc_channel(adc, child, i);
		if (ret) {
			of_node_put(child);
			return ret;
		}
		i++;
	}
	if (!i)
		return -ENODEV;

	indio->name = "mt635x-auxadc";
	indio->dev.parent = dev;
	indio->dev.of_node = dev->of_node;
	indio->modes = INDIO_DIRECT_MODE;
	indio->channels = adc->channels;
	indio->num_channels = i;
	indio->info = &mt6359p_adc_info;
	platform_set_drvdata(pdev, indio);

	ret = device_init_wakeup(dev, true);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6359p_adc_drop_wake, dev);
	if (ret)
		return ret;

	/* pmic_auxadc_chip_init, +0x859990. Flags 0x9c2 and 0x8c2. */
	mutex_lock(&adc->bus->lock);
	ret = regmap_update_bits(adc->bus->map, MT6359P_AUXADC_CTRL,
				 MT6359P_AUXADC_SLEEP, 0);
	if (!ret)
		ret = regmap_update_bits(adc->bus->map, 0x11a0,
					 GENMASK(10, 8), 6 << 8);
	mutex_unlock(&adc->bus->lock);
	if (ret)
		return ret;

	ret = devm_iio_device_register(dev, indio);
	if (ret)
		return ret;
	ret = iio_map_array_register(indio, adc->maps);
	if (ret) {
		iio_map_array_unregister(indio);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, mt6359p_adc_unmap, indio);
	if (ret)
		return ret;

	for (i = 0; i < indio->num_channels; i++) {
		if (adc->channels[i].channel != MT6359P_ADC_VBIF)
			continue;

		ret = mt6359p_adc_read(indio, &adc->channels[i], &vbif, NULL,
				       IIO_CHAN_INFO_PROCESSED);
		if (ret < 0)
			dev_warn(dev, "initial VBIF conversion failed: %d\n", ret);
		else
			dev_dbg(dev, "VBIF %d mV\n", vbif);
		break;
	}
#ifdef CONFIG_MT6359P_BL8000_BATTERY
	/* The optional meter must never take down the PMIC IIO provider. */
	ret = mt6359p_adc_add_battery(adc);
	if (ret)
		dev_warn(dev, "battery sampler unavailable: %d\n", ret);
#endif
	return 0;
}

static const struct of_device_id mt6359p_adc_match[] = {
	{ .compatible = "mediatek,mt6359-auxadc" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6359p_adc_match);

static struct platform_driver mt6359p_adc_driver = {
	.driver = {
		.name = "mt635x-auxadc",
		.of_match_table = mt6359p_adc_match,
		.suppress_bind_attrs = true,
	},
	.probe = mt6359p_adc_probe,
};

static int __init mt6359p_adc_init(void)
{
	return platform_driver_register(&mt6359p_adc_driver);
}
fs_initcall(mt6359p_adc_init);

MODULE_DESCRIPTION("MediaTek MT6359P auxiliary ADC");
MODULE_LICENSE("GPL v2");
