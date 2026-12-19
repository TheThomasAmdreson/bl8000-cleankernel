// SPDX-License-Identifier: GPL-2.0
/* MT6359P die sensor, Image +0xa534b8, +0xa5373c and +0xa53adc. */
#include <linux/iio/consumer.h>
#include <linux/iio/iio.h>
#include <linux/math64.h>
#include <linux/mfd/mt6359p-lbat.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/thermal.h>

#define MT6359P_THERM_TRIM	0x11e8
#define MT6359P_THERM_VTS	0x11ea
#define MT6359P_THERM_BASE	1681
#define MT6359P_THERM_CRIT_MC	150000

struct mt6359p_thermal {
	struct iio_channel *input;
	struct mutex lock;
	int divisor;
	int intercept;
	int previous;
	bool have_sample;
};

static int mt6359p_thermal_calibrate(struct mt6359p_thermal *sensor,
				     struct regmap *map)
{
	unsigned int trim, vts;
	int degree, slope, mv;
	int ret;

	ret = regmap_read(map, MT6359P_THERM_VTS, &vts);
	if (ret)
		return ret;
	ret = regmap_read(map, MT6359P_THERM_TRIM, &trim);
	if (ret)
		return ret;

	if (trim & BIT(14)) {
		vts &= GENMASK(12, 0);
		degree = (trim >> 8) & 0x3f;
		if (degree < 38 || degree > 60)
			degree = 53;
		slope = (trim & BIT(0)) ? (trim >> 1) & 0x3f : 0;
		if (!(trim & BIT(7)))
			slope = -slope;
	} else {
		/* Explicit uncalibrated part branch at +0xa53650. */
		vts = 1600;
		degree = 50;
		slope = 0;
	}

	/* The factory uses different slope factors in these two divisors. */
	mv = vts * MT6359P_ADC_REF_MV / 4096;
	sensor->divisor = slope - MT6359P_THERM_BASE;
	sensor->intercept = div_s64(-1000000LL * mv,
				    10 * slope - MT6359P_THERM_BASE);
	sensor->intercept += degree * 500;
	return 0;
}

static int mt6359p_thermal_get_temp(struct thermal_zone_device *zone, int *temp)
{
	struct mt6359p_thermal *sensor = zone->devdata;
	int mv, val, ret;

	mutex_lock(&sensor->lock);
	ret = iio_read_channel_processed(sensor->input, &mv);
	if (ret < 0)
		goto out;

	val = div_s64(1000000LL * mv, sensor->divisor) + sensor->intercept;
	if (val < -30000 || val > 100000)
		dev_warn_ratelimited(&zone->device,
				     "PMIC temperature sample %d mC\n", val);
	if (val < -50000 || val > MT6359P_THERM_CRIT_MC ||
	    (sensor->have_sample && abs(val - sensor->previous) > 30000)) {
		if (!sensor->have_sample) {
			ret = -ERANGE;
			goto out;
		}
		dev_warn_ratelimited(&zone->device,
				     "rejected %d mC, keeping %d mC\n",
				     val, sensor->previous);
	} else {
		sensor->previous = val;
		sensor->have_sample = true;
	}
	*temp = sensor->previous;
	ret = 0;
out:
	mutex_unlock(&sensor->lock);
	return ret;
}

static int mt6359p_thermal_get_crit(struct thermal_zone_device *zone, int *temp)
{
	*temp = MT6359P_THERM_CRIT_MC;
	return 0;
}

static struct thermal_zone_device_ops mt6359p_thermal_ops = {
	.get_temp = mt6359p_thermal_get_temp,
	.get_crit_temp = mt6359p_thermal_get_crit,
};

static void mt6359p_thermal_unregister(void *data)
{
	thermal_zone_device_unregister(data);
}

static int mt6359p_thermal_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6359p_auxadc_bus *bus;
	struct thermal_zone_device *zone;
	struct mt6359p_thermal *sensor;
	const struct iio_chan_spec *spec;
	int ret;

	if (!of_device_is_available(dev->of_node))
		return -ENODEV;
	bus = mt6359p_auxadc_get_bus(dev->parent);
	if (!bus)
		return -EPROBE_DEFER;
	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;
	mutex_init(&sensor->lock);
	sensor->input = devm_iio_channel_get(dev, "pmic_chip_temp");
	if (IS_ERR(sensor->input))
		return PTR_ERR(sensor->input);
	spec = sensor->input->channel;
	if (!spec || spec->type != IIO_VOLTAGE ||
	    spec->channel != MT6359P_ADC_CHIP_TEMP)
		return -EINVAL;
	ret = mt6359p_thermal_calibrate(sensor, bus->map);
	if (ret)
		return ret;

	/* No software trips or polling interval at boot (+0x64378). */
	zone = thermal_zone_device_register("mtktspmic", 0, 0, sensor,
					    &mt6359p_thermal_ops, NULL, 0, 0);
	if (IS_ERR(zone))
		return PTR_ERR(zone);
	return devm_add_action_or_reset(dev, mt6359p_thermal_unregister, zone);
}

static const struct of_device_id mt6359p_thermal_match[] = {
	{ .compatible = "mediatek,mtk_ts_pmic" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6359p_thermal_match);

static struct platform_driver mt6359p_thermal_driver = {
	.driver = {
		.name = "mtk_ts_pmic",
		.of_match_table = mt6359p_thermal_match,
		.suppress_bind_attrs = true,
	},
	.probe = mt6359p_thermal_probe,
};
builtin_platform_driver(mt6359p_thermal_driver);

MODULE_DESCRIPTION("MediaTek MT6359P die temperature");
MODULE_LICENSE("GPL v2");
