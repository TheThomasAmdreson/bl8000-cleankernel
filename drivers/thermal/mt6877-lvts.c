// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 MT6877 LVTS, AP and MCU domains. See Documentation/bl8000/thermal.rst
 * for Image offsets, calibration fields and differences from the factory ABI.
 */
#include <linux/clk.h>
#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/soc/mediatek/mt6877-devinfo.h>
#include <linux/soc/mediatek/mt6877-lpm.h>
#include <linux/soc/mediatek/mt6877-mcupm.h>
#include <linux/soc/mediatek/mt6877-sspm.h>
#include <linux/thermal.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#include "mt6877-cooling.h"

#define LVTS_AP				0
#define LVTS_MCU			1
#define LVTS_DOMAINS			2
#define LVTS_CONTROLLERS		5
#define LVTS_SENSORS			15
#define LVTS_POINTS			4
#define LVTS_MCU_OFFSET			0x26d000
#define LVTS_INTST			0xf04
#define LVTS_DOMAIN_SIZE		(LVTS_INTST + 4)

#define LVTS_MONCTL0			0x00
#define LVTS_MONCTL1			0x04
#define LVTS_MONCTL2			0x08
#define LVTS_MONINT			0x0c
#define LVTS_MONINTSTS			0x10
#define LVTS_MSRCTL0			0x38
#define LVTS_MSRCTL1			0x3c
#define LVTS_TSSEL			0x40
#define LVTS_CALSCALE			0x48
#define LVTS_ID				0x4c
#define LVTS_CONFIG			0x50
#define LVTS_EDATA(n)			(0x54 + 4 * (n))
#define LVTS_MSR(n)			(0x90 + 4 * (n))
#define LVTS_RDATA0			0xb0
#define LVTS_PROTCTL			0xc0
#define LVTS_PROTTC			0xcc
#define LVTS_CLKEN			0xe4

#define LVTS_CMD_WRITE			0xc1030000
#define LVTS_CMD_READ			0xc1020000
#define LVTS_CMD_RESET			0xc103ffff
#define LVTS_CMD_ID			0xc502fc55
#define LVTS_DEVICE_ACCESS		BIT(24)
#define LVTS_DEVICE_SENSING		BIT(25)
#define LVTS_MSR_BUSY			(BIT(10) | BIT(7) | BIT(0))
#define LVTS_MSR_PAUSE			0x10e
#define LVTS_STAGE_3			BIT(31)
#define LVTS_IMMEDIATE_3		BIT(27)
#define LVTS_PROT_SELECT		GENMASK(19, 16)

#define LVTS_COEFF			250460
#define LVTS_GOLDEN_STEP		500
#define LVTS_SHIFT			14
#define LVTS_RC_RATIO_MAX		1061
#define LVTS_POLL_MS			40
#define LVTS_CRIT_MC			120000

#define LVTS_MCU_CHAN			0
#define LVTS_SSPM_CHAN			4
#define LVTS_IPI_CALIBRATE		6
#define LVTS_IPI_SHUTDOWN		0x17
#define LVTS_IPI_TIMEOUT_MS		2000

struct lvts_controller {
	u8 first;
	u8 count;
	u8 dominator;
	u8 domain;
	u16 offset;
	u8 irq_bit;
	u16 period;
	u16 group_interval;
	u16 filter_interval;
	u16 sensor_interval;
};

/* lvts_tscpu_g_tc, Image +0x1df7ad4. Sensor IDs are consecutive per TC. */
static const struct lvts_controller lvts_tcs[LVTS_CONTROLLERS] = {
	{  0, 2, 1, LVTS_MCU, 0x000, 1, 1,  1, 1, 1 },
	{  2, 4, 2, LVTS_MCU, 0x100, 2, 1, 12, 1, 1 },
	{  6, 4, 0, LVTS_AP,  0x000, 1, 1, 12, 1, 1 },
	{ 10, 2, 1, LVTS_AP,  0x100, 2, 1, 12, 1, 1 },
	{ 12, 3, 2, LVTS_AP,  0x200, 3, 1, 12, 1, 1 },
};

/* num_trip at 0x1df36e4 is 4. Only the first trip programs PROTTC. */
static const int lvts_trips[] = { 113500, 95000, 85000, 65000 };
static const char * const lvts_bindings[] = {
	"mtktscpu-sysrst", "cpu00", "cpu03", "cpu_adaptive_0"
};

struct mt6877_lvts {
	struct device *dev;
	struct clk *clk;
	void __iomem *domain[LVTS_DOMAINS];
	void __iomem *infra;
	int irq[LVTS_DOMAINS];
	struct mutex lock;
	spinlock_t irq_lock;
	struct notifier_block cpu_pm_nb;
	cpumask_t idle_cpus;
	struct thermal_zone_device *zone;
	struct thermal_zone_params zone_params;
	struct work_struct trip_work;
	bool shutdown_pending;
#ifdef CONFIG_BL8000_GPU_POWER
	bool gpu_sysrst_bound;
#endif
	bool active;
	bool clock_on;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	unsigned int wake_domains;
#endif
	u32 golden;
	u32 count_r[LVTS_SENSORS];
	u32 count_rc[LVTS_CONTROLLERS];
	u32 edata[LVTS_SENSORS];
	u32 threshold;
};

static void __iomem *lvts_base(struct mt6877_lvts *lvts, unsigned int id)
{
	const struct lvts_controller *tc = &lvts_tcs[id];

	return lvts->domain[tc->domain] + tc->offset;
}

/* The factory MMIO helper follows stores with DSB SY. */
static void lvts_write(u32 val, void __iomem *addr)
{
	writel(val, addr);
	mb();
}

static void lvts_command(void __iomem *base, u32 command)
{
	lvts_write(command, base + LVTS_CONFIG);
	udelay(3);
}

static int lvts_temp(struct mt6877_lvts *lvts, u32 raw)
{
	s64 scaled = -(s64)LVTS_COEFF * raw;

	return (int)(scaled >> LVTS_SHIFT) + LVTS_COEFF +
	       (int)lvts->golden * LVTS_GOLDEN_STEP;
}

/* High bytes of the three count-R words form one 24-bit RC value. */
static u32 lvts_pack_rc(const u32 *r)
{
	return ((r[0] >> 8) & 0xff0000) | ((r[1] >> 16) & 0xff00) |
	       (r[2] >> 24);
}

static int lvts_calibration(struct mt6877_lvts *lvts)
{
	static const u8 indices[] = {
		116, 117, 118, 119, 190, 191, 192, 193, 194, 195,
		196, 197, 198, 199, 200, 201, 205, 206, 207
	};
	u32 data[ARRAY_SIZE(indices)], present = 0;
	u64 numerator;
	unsigned int i;

	/* Never feed the provider's out-of-range sentinel to the hardware. */
	if (!devinfo_ready())
		return -EPROBE_DEFER;
	if (devinfo_get_size() <= indices[ARRAY_SIZE(indices) - 1])
		return -ENODATA;

	for (i = 0; i < ARRAY_SIZE(indices); i++) {
		data[i] = get_devinfo_with_index(indices[i]);
		present |= data[i];
	}

	if (!present) {
		/* Explicit blank-sample branch at +0xa4f0cc, not missing DT. */
		dev_warn(lvts->dev, "blank LVTS trim, using factory defaults\n");
		lvts->golden = 50;
		for (i = 0; i < LVTS_SENSORS; i++)
			lvts->count_r[i] = 35000;
		for (i = 0; i < LVTS_CONTROLLERS; i++)
			lvts->count_rc[i] = 2750;
	} else {
		lvts->golden = data[0] >> 24;
		for (i = 0; i < LVTS_SENSORS; i++)
			lvts->count_r[i] = data[i + 1] & 0xffffff;
		for (i = 0; i < 3; i++)
			lvts->count_rc[i] = data[16 + i] & 0xffffff;
		lvts->count_rc[3] = lvts_pack_rc(&data[1]);
		lvts->count_rc[4] = lvts_pack_rc(&data[4]);
	}

	if (!lvts->golden || lvts->golden == 0xff)
		return -ENODATA;
	for (i = 0; i < LVTS_SENSORS; i++)
		if (!lvts->count_r[i] || lvts->count_r[i] == 0xffffff)
			return -ENODATA;
	for (i = 0; i < LVTS_CONTROLLERS; i++)
		if (!lvts->count_rc[i] || lvts->count_rc[i] == 0xffffff)
			return -ENODATA;

	/* Inverse of lvts_raw_to_temp for the hottest hardware trip. */
	numerator = LVTS_COEFF + lvts->golden * LVTS_GOLDEN_STEP;
	if (numerator <= lvts_trips[0])
		return -ERANGE;
	numerator = (numerator - lvts_trips[0]) << LVTS_SHIFT;
	lvts->threshold = div_u64(numerator, LVTS_COEFF);
	if (!lvts->threshold || lvts->threshold > 0xffff)
		return -ERANGE;
	return 0;
}

static void lvts_reset(struct mt6877_lvts *lvts)
{
	void __iomem *infra = lvts->infra;

	lvts_write(readl(infra + 0x120) | BIT(0), infra + 0x120);
	lvts_write(readl(infra + 0x124) | BIT(0), infra + 0x124);
	lvts_write(readl(infra + 0x730) | BIT(12), infra + 0x730);
	lvts_write(readl(infra + 0x734) | BIT(12), infra + 0x734);
}

static int lvts_identify(struct mt6877_lvts *lvts)
{
	void __iomem *base;
	unsigned int id, val;

	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		base = lvts_base(lvts, id);
		lvts_write(1, base + LVTS_CLKEN);
		lvts_command(base, LVTS_CMD_RESET);
		lvts_command(base, LVTS_CMD_ID);
		val = readl(base + LVTS_ID) & 0xff;
		if (val != 0x81 + id) {
			dev_err(lvts->dev, "controller %u has ID %#x\n", id, val);
			return -ENODEV;
		}
	}
	return 0;
}

static void lvts_enable_devices(struct mt6877_lvts *lvts)
{
	static const u16 commands[] = {
		0x0300, 0x07a6, 0x0500, 0x0420, 0x0a8c, 0x0cfc, 0x098d, 0x08f1
	};
	unsigned int id, i;

	for (id = 0; id < LVTS_CONTROLLERS; id++)
		for (i = 0; i < ARRAY_SIZE(commands); i++)
			lvts_command(lvts_base(lvts, id),
				     LVTS_CMD_WRITE | commands[i]);
}

static int lvts_wait_device(void __iomem *base, u32 busy)
{
	unsigned int i;

	for (i = 0; i < 100; i++) {
		if (!(readl(base + LVTS_CONFIG) & busy))
			return 0;
		if (i != 99)
			udelay(2);
	}
	return -ETIMEDOUT;
}

static int lvts_measure_rc(void __iomem *base, unsigned int point, u32 *rc)
{
	int ret;

	lvts_command(base, LVTS_CMD_WRITE | 0x0d00 | point);
	lvts_command(base, LVTS_CMD_WRITE | 0x06b8);
	lvts_command(base, LVTS_CMD_WRITE | 0x0500);
	lvts_command(base, LVTS_CMD_WRITE | 0x0420);
	lvts_command(base, LVTS_CMD_WRITE | 0x0302);
	udelay(50);

	ret = lvts_wait_device(base, LVTS_DEVICE_SENSING);
	if (ret)
		return ret;
	lvts_write(LVTS_CMD_READ, base + LVTS_CONFIG);
	udelay(5);
	ret = lvts_wait_device(base, LVTS_DEVICE_ACCESS);
	if (ret)
		return ret;
	*rc = readl(base + LVTS_RDATA0) & 0xffffff;
	lvts_command(base, LVTS_CMD_WRITE | 0x0d10 | point);
	return 0;
}

static int lvts_measure_all(struct mt6877_lvts *lvts, bool resume)
{
	const struct lvts_controller *tc;
	void __iomem *base;
	unsigned int id, point, sensor;
	u32 rc, ref;
	u64 ratio, value;
	int ret;

	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		tc = &lvts_tcs[id];
		base = lvts_base(lvts, id);
		ref = lvts->count_rc[id];
		lvts_command(base, LVTS_CMD_WRITE | 0x0e00);
		for (point = 0; point < tc->count; point++) {
			ret = lvts_measure_rc(base, point, &rc);
			if (ret) {
				dev_err(lvts->dev, "TC%u.%u RC timeout\n", id,
					point);
				return ret;
			}
			/* The resume path repeats the commands, retaining the
			 * original correction factors from the boot measurement.
			 */
			if (resume)
				continue;
			sensor = tc->first + point;
			if (rc) {
				ratio = div_u64((u64)max(rc, ref) * 1000,
						min(rc, ref));
				if (ratio > LVTS_RC_RATIO_MAX)
					rc = ref;
			} else {
				rc = ref;
			}

			value = ((u64)lvts->count_r[sensor] * rc) >> LVTS_SHIFT;
			if (!value || value > U32_MAX)
				return -ERANGE;
			lvts->edata[sensor] = value;
		}
	}
	return 0;
}

static void lvts_sensing(struct mt6877_lvts *lvts, bool enable)
{
	unsigned int id;
	u32 mask;

	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		mask = BIT(9) | (BIT(lvts_tcs[id].count) - 1);
		lvts_write(enable ? mask : 0, lvts_base(lvts, id) + LVTS_MONCTL0);
	}
}

static void lvts_configure(struct mt6877_lvts *lvts)
{
	const struct lvts_controller *tc;
	void __iomem *base;
	unsigned int id, i;
	u32 val;

	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		tc = &lvts_tcs[id];
		base = lvts_base(lvts, id);
		for (i = 0; i < tc->count; i++)
			lvts_write(lvts->edata[tc->first + i],
				   base + LVTS_EDATA(i));
	}

	lvts_sensing(lvts, false);
	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		tc = &lvts_tcs[id];
		base = lvts_base(lvts, id);

		lvts_write(0x13121110, base + LVTS_TSSEL);
		lvts_write(0x300, base + LVTS_CALSCALE);
		lvts_command(base, LVTS_CMD_WRITE | 0x06b8);

		val = tc->period << 20 | tc->group_interval;
		lvts_write(val, base + LVTS_MONCTL1);
		val = tc->filter_interval << 16 | tc->sensor_interval;
		lvts_write(val, base + LVTS_MONCTL2);
		lvts_write(0, base + LVTS_MSRCTL0);
		udelay(1);
	}
	lvts_sensing(lvts, true);
}

static int lvts_read_samples(struct mt6877_lvts *lvts,
			     struct mt6877_sample *sample)
{
	const struct lvts_controller *tc;
	unsigned int id, point, raw, sensor;
	int temp;
	bool ready = true;

#ifdef CONFIG_BL8000_GPU_POWER
	sample->limit.epoch = mt6877_gpu_epoch();
	sample->limit.at_ns = ktime_get_boot_ns();
	sample->limit.outside = false;
	sample->limit.bound = READ_ONCE(lvts->gpu_sysrst_bound) &&
			      lvts->clock_on && lvts->active;
	sample->limit.shutdown = READ_ONCE(lvts->shutdown_pending);
#endif
	sample->cpu = INT_MIN;
	sample->gpu = INT_MIN;
	sample->hottest = INT_MIN;
	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		tc = &lvts_tcs[id];
		for (point = 0; point < tc->count; point++) {
			raw = readl(lvts_base(lvts, id) + LVTS_MSR(point));
			raw &= 0xffff;
			if (!raw) {
				ready = false;
				continue;
			}
			temp = lvts_temp(lvts, raw);
#ifdef CONFIG_BL8000_GPU_POWER
			/* Image +a2f908..+a2f940 checks every sensor. Keep
			 * even an outlier in the maximum for CPU and sysrst.
			 */
			if (temp <= -30000 || temp >= 130000)
				sample->limit.outside = true;
#endif
			/* tscpu_get_curr_temp +0xa52474. */
			sensor = tc->first + point;
			if (sensor < 6)
				sample->cpu = max(sample->cpu, temp);
			else if (sensor < 8)
				sample->gpu = max(sample->gpu, temp);
			sample->hottest = max(sample->hottest, temp);
		}
	}
	return ready ? 0 : -EAGAIN;
}

static int lvts_read_max(struct mt6877_lvts *lvts, int *temp)
{
	struct mt6877_sample sample;
	int ret = lvts_read_samples(lvts, &sample);

	if (!ret)
		*temp = sample.hottest;
	return ret;
}

#ifdef CONFIG_MTK_MT6877_CPU_COOLING
int mt6877_lvts_sample(struct mt6877_lvts *lvts, struct mt6877_sample *sample)
{
	int ret;

	mutex_lock(&lvts->lock);
	ret = lvts->active ? lvts_read_samples(lvts, sample) : -EAGAIN;
	mutex_unlock(&lvts->lock);
	return ret;
}
#endif

/* read_all_tc_temperature at +0xa2f840 waits for all 15 results. */
static int lvts_wait_samples(struct mt6877_lvts *lvts)
{
	unsigned int i;
	int temp;

	for (i = 0; i < 20; i++) {
		if (!lvts_read_max(lvts, &temp))
			return 0;
		mdelay(2);
	}
	return -ETIMEDOUT;
}

static void lvts_protect(struct mt6877_lvts *lvts)
{
	unsigned int id;
	void __iomem *base;
	u32 old, select;

	/*
	 * +0xa50e78..+0xa50f40. Both call sites of get_wd_api resolve
	 * to the unavailable implementation. No invented TOPRGU writes.
	 */
	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		base = lvts_base(lvts, id);
		readl(base + LVTS_MONINT);
		lvts_write(0, base + LVTS_MONINT);
		old = readl(base + LVTS_PROTCTL) & ~LVTS_PROT_SELECT;
		select = lvts_tcs[id].dominator << 18 | BIT(17);
		lvts_write(old | select, base + LVTS_PROTCTL);
		lvts_write(lvts->threshold, base + LVTS_PROTTC);
		/* The binary reuses the masked PROTCTL value in w22. */
		lvts_write(old | LVTS_STAGE_3, base + LVTS_MONINT);
	}
}

/* Re-read the sensors in process context. IRQ status alone is not a
 * temperature measurement and must not trigger the shutdown callback.
 */
static void lvts_trip_work(struct work_struct *work)
{
	struct mt6877_lvts *lvts = container_of(work, struct mt6877_lvts,
						trip_work);
	struct thermal_zone_device *zone = READ_ONCE(lvts->zone);

	if (zone)
		thermal_zone_device_update(zone, THERMAL_TRIP_VIOLATED);
}

/* Each of the two parent IRQs examines both active-low summary registers. */
static irqreturn_t lvts_irq(int irq, void *data)
{
	struct mt6877_lvts *lvts = data;
	const struct lvts_controller *tc;
	unsigned long flags;
	unsigned int id;
	u32 summary[LVTS_DOMAINS], status[LVTS_CONTROLLERS] = {};
	void __iomem *base;

	spin_lock_irqsave(&lvts->irq_lock, flags);
	summary[LVTS_AP] = readl(lvts->domain[LVTS_AP] + LVTS_INTST);
	summary[LVTS_MCU] = readl(lvts->domain[LVTS_MCU] + LVTS_INTST);
	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		tc = &lvts_tcs[id];
		if (summary[tc->domain] & BIT(tc->irq_bit))
			continue;
		base = lvts_base(lvts, id);
		status[id] = readl(base + LVTS_MONINTSTS);
		lvts_write(status[id], base + LVTS_MONINTSTS);
		if ((status[id] & LVTS_STAGE_3) && lvts->zone) {
#ifdef CONFIG_BL8000_GPU_POWER
			mt6877_gpu_invalidate(BL_TH_CRITICAL);
#endif
			schedule_work(&lvts->trip_work);
		}
	}
	spin_unlock_irqrestore(&lvts->irq_lock, flags);

	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		if (status[id] & LVTS_STAGE_3)
			dev_emerg_ratelimited(lvts->dev,
					      "TC%u stage 3 thermal protection, status %#x\n",
					      id, status[id]);
		else if (status[id] & LVTS_IMMEDIATE_3)
			dev_warn_ratelimited(lvts->dev,
					     "TC%u immediate sample, status %#x\n",
					     id, status[id]);
		else if (status[id])
			dev_dbg_ratelimited(lvts->dev, "TC%u status %#x\n",
					    id, status[id]);
	}
	return IRQ_HANDLED;
}

static int lvts_zone_temp(struct thermal_zone_device *tz, int *temp)
{
	struct mt6877_lvts *lvts = tz->devdata;
	int ret;

	mutex_lock(&lvts->lock);
	ret = lvts->active ? lvts_read_max(lvts, temp) : -EAGAIN;
	mutex_unlock(&lvts->lock);
	if (ret)
		return ret;

	if (*temp < 20000)
		tz->polling_delay = LVTS_POLL_MS * 4;
	else if (*temp < 40000)
		tz->polling_delay = LVTS_POLL_MS * 3;
	else
		tz->polling_delay = LVTS_POLL_MS;
	return 0;
}

static int lvts_trip_type(struct thermal_zone_device *tz, int trip,
			  enum thermal_trip_type *type)
{
	if ((unsigned int)trip >= ARRAY_SIZE(lvts_trips))
		return -EINVAL;
	/* Initial g_THERMAL_TRIP is zero-filled, i.e. THERMAL_TRIP_ACTIVE. */
	*type = THERMAL_TRIP_ACTIVE;
	return 0;
}

static int lvts_trip_temp(struct thermal_zone_device *tz, int trip, int *temp)
{
	if ((unsigned int)trip >= ARRAY_SIZE(lvts_trips))
		return -EINVAL;
	*temp = lvts_trips[trip];
	return 0;
}

static int lvts_crit_temp(struct thermal_zone_device *tz, int *temp)
{
	*temp = LVTS_CRIT_MC;
	return 0;
}

static int lvts_bind(struct thermal_zone_device *tz,
		     struct thermal_cooling_device *cdev)
{
	struct mt6877_lvts *lvts = tz->devdata;
	unsigned long flags;
	unsigned int trip;

	for (trip = 0; trip < ARRAY_SIZE(lvts_bindings); trip++) {
		if (strcmp(cdev->type, lvts_bindings[trip]))
			continue;
		/* +0xa303c8/+0xa303e8 reprogram the same hardware trip.
		 * The second temperature is only used for diagnostics.
		 */
		if (trip <= 1) {
			spin_lock_irqsave(&lvts->irq_lock, flags);
			if (lvts->active)
				lvts_protect(lvts);
			spin_unlock_irqrestore(&lvts->irq_lock, flags);
		}
		return thermal_zone_bind_cooling_device(tz, trip, cdev,
							THERMAL_NO_LIMIT,
							THERMAL_NO_LIMIT,
							THERMAL_WEIGHT_DEFAULT);
	}
	return 0;
}

static int lvts_unbind(struct thermal_zone_device *tz,
		       struct thermal_cooling_device *cdev)
{
	unsigned int trip;

	for (trip = 0; trip < ARRAY_SIZE(lvts_bindings); trip++)
		if (!strcmp(cdev->type, lvts_bindings[trip]))
			return thermal_zone_unbind_cooling_device(tz, trip, cdev);
	return 0;
}

static struct thermal_zone_device_ops lvts_zone_ops = {
	.bind = lvts_bind,
	.unbind = lvts_unbind,
	.get_temp = lvts_zone_temp,
	.get_trip_type = lvts_trip_type,
	.get_trip_temp = lvts_trip_temp,
	.get_crit_temp = lvts_crit_temp,
};

/* A successful transaction and a zero firmware result are both required. */
static int lvts_send(bool mcu, u32 command, u32 argument)
{
	u32 msg[] = { command, argument, 0, 0 };
	u32 ack;
	int ret;

	if (mcu)
		ret = mt6877_mcupm_send_compl(LVTS_MCU_CHAN, msg,
					       ARRAY_SIZE(msg), &ack,
					       LVTS_IPI_TIMEOUT_MS);
	else
		ret = mt6877_sspm_send_compl(LVTS_SSPM_CHAN, msg,
					      ARRAY_SIZE(msg), &ack,
					      LVTS_IPI_TIMEOUT_MS);
	if (ret)
		return ret;
	return ack ? -EREMOTEIO : 0;
}

static void lvts_send_calibration(struct mt6877_lvts *lvts)
{
	int ret;

	ret = lvts_send(true, LVTS_IPI_CALIBRATE, lvts->golden);
	if (ret)
		dev_err(lvts->dev, "MCUPM calibration IPI failed: %d\n", ret);
	ret = lvts_send(false, LVTS_IPI_CALIBRATE, lvts->golden);
	if (ret)
		dev_err(lvts->dev, "SSPM calibration IPI failed: %d\n", ret);
}

static void mt6877_lvts_shutdown(struct platform_device *pdev)
{
	int ret = lvts_send(true, LVTS_IPI_SHUTDOWN, 1);

	if (ret)
		dev_err(&pdev->dev, "MCUPM shutdown IPI failed: %d\n", ret);
}

static int lvts_wait_idle(struct mt6877_lvts *lvts)
{
	unsigned int attempt, id;

	for (attempt = 0; attempt < 50; attempt++) {
		for (id = 0; id < LVTS_CONTROLLERS; id++)
			if (readl(lvts_base(lvts, id) + LVTS_MSRCTL1) &
			    LVTS_MSR_BUSY)
				break;
		if (id == LVTS_CONTROLLERS)
			return 0;
		udelay(2);
	}
	return -EBUSY;
}

/* +0xa505b8 and +0xa50364. A pause on any TC requires releasing all
 * five after the bounded wait, including when the wait times out.
 */
static void lvts_release_paused(struct mt6877_lvts *lvts)
{
	unsigned int id;
	void __iomem *ctrl;

	for (id = 0; id < LVTS_CONTROLLERS; id++)
		if (readl(lvts_base(lvts, id) + LVTS_MSRCTL1) &
		    LVTS_MSR_PAUSE)
			break;
	if (id == LVTS_CONTROLLERS)
		return;

	lvts_wait_idle(lvts);
	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		ctrl = lvts_base(lvts, id) + LVTS_MSRCTL1;
		lvts_write(readl(ctrl) & ~LVTS_MSR_PAUSE, ctrl);
	}
}

/* +0xa4c524. The first CPU leaving a completely idle system releases
 * sensing. A cancelled entry must not leave a stale bit in the mask.
 */
static int lvts_cpu_pm_notify(struct notifier_block *nb, unsigned long event,
			      void *unused)
{
	struct mt6877_lvts *lvts = container_of(nb, struct mt6877_lvts,
						cpu_pm_nb);
	unsigned int cpu = smp_processor_id();
	unsigned long flags;

	spin_lock_irqsave(&lvts->irq_lock, flags);
	switch (event) {
	case CPU_PM_ENTER:
		cpumask_set_cpu(cpu, &lvts->idle_cpus);
		break;
	case CPU_PM_EXIT:
		if (lvts->active && cpumask_equal(&lvts->idle_cpus,
						 cpu_online_mask))
			lvts_release_paused(lvts);
		/* fall through */
	case CPU_PM_ENTER_FAILED:
		cpumask_clear_cpu(cpu, &lvts->idle_cpus);
		break;
	}
	spin_unlock_irqrestore(&lvts->irq_lock, flags);
	return NOTIFY_OK;
}

static void lvts_unregister_cpu_pm(void *data)
{
	struct mt6877_lvts *lvts = data;

	cpu_pm_unregister_notifier(&lvts->cpu_pm_nb);
}

/* The process-context callers hold lock across the clock transition.
 * Serialise PM notifications too before the MMIO windows lose power.
 */
static void lvts_set_active(struct mt6877_lvts *lvts, bool active)
{
	unsigned long flags;

	spin_lock_irqsave(&lvts->irq_lock, flags);
	lvts->active = active;
	spin_unlock_irqrestore(&lvts->irq_lock, flags);
}

static void lvts_stop_clock(struct mt6877_lvts *lvts)
{
	void __iomem *base;
	unsigned int id;

	for (id = 0; id < LVTS_CONTROLLERS; id++) {
		base = lvts_base(lvts, id);
		lvts_command(base, LVTS_CMD_RESET);
		lvts_write(0, base + LVTS_CLKEN);
	}
	clk_disable_unprepare(lvts->clk);
	lvts->clock_on = false;
}

static void lvts_release(void *data)
{
	struct mt6877_lvts *lvts = data;

	if (!lvts->clock_on)
		return;
	lvts_sensing(lvts, false);
	if (lvts_wait_idle(lvts))
		dev_warn(lvts->dev, "LVTS still busy at removal\n");
	lvts_stop_clock(lvts);
}

static int lvts_start(struct mt6877_lvts *lvts, bool resume)
{
	int ret;

	ret = clk_prepare_enable(lvts->clk);
	if (ret)
		return ret;
	lvts_reset(lvts);
	ret = lvts_identify(lvts);
	if (ret) {
		/* Do not write trim or protection settings to an unknown TC. */
		clk_disable_unprepare(lvts->clk);
		return ret;
	}

	lvts->clock_on = true;
	lvts_enable_devices(lvts);
	ret = lvts_measure_all(lvts, resume);
	if (ret)
		goto fail;
	lvts_configure(lvts);
	ret = lvts_wait_samples(lvts);
	if (ret) {
		dev_err(lvts->dev, "not all LVTS sensing points are ready\n");
		goto fail;
	}
	return 0;

fail:
	lvts_release(lvts);
	return ret;
}

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
static bool lvts_sleep_ready;

bool mt6877_lvts_sleep_ready(void)
{
	return READ_ONCE(lvts_sleep_ready);
}

/* An LK scanout owner can keep the multimedia domain running. In
 * that case leave LVTS clocks, sensing and protection intact. Do not
 * substitute the final power-off IPI (+a4f3b4) for a sleep command.
 */
static int lvts_sleep_check(struct mt6877_lvts *lvts)
{
	unsigned int i;
	int ret, t;

	if (!lvts->active || !lvts->clock_on || lvts->shutdown_pending)
		return -EBUSY;
	ret = lvts_read_max(lvts, &t);
	if (ret)
		return ret;
	if (t >= lvts_trips[ARRAY_SIZE(lvts_trips) - 1])
		return -EBUSY;
	for (i = 0; i < LVTS_CONTROLLERS; i++) {
		void __iomem *base = lvts_base(lvts, i);
		u32 enabled = readl(base + LVTS_MONINT);
		u32 limit = readl(base + LVTS_PROTTC);

		if (enabled == U32_MAX || !(enabled & LVTS_STAGE_3) ||
		    (limit & 0xffff) != lvts->threshold)
			return -EIO;
	}
	return 0;
}

static int lvts_drop_wakes(struct mt6877_lvts *lvts)
{
	int ret;

	while (lvts->wake_domains) {
		ret = disable_irq_wake(lvts->irq[lvts->wake_domains - 1]);
		if (ret)
			return ret;
		lvts->wake_domains--;
	}
	return 0;
}
#endif

static int __maybe_unused mt6877_lvts_suspend(struct device *dev)
{
	struct mt6877_lvts *lvts = dev_get_drvdata(dev);
	unsigned int i;
	int ret = 0;

	mutex_lock(&lvts->lock);
#ifdef CONFIG_BL8000_GPU_POWER
	mt6877_gpu_invalidate(BL_TH_SLEEP);
#endif
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	WRITE_ONCE(lvts_sleep_ready, false);
	if (pm_suspend_target_state == PM_SUSPEND_TO_IDLE) {
		ret = lvts_drop_wakes(lvts);
		if (!ret)
			ret = lvts_sleep_check(lvts);
		if (ret)
			goto out;
		if (!bl8000_display_power_collapse_ready()) {
			for (i = 0; i < LVTS_DOMAINS; i++) {
				ret = enable_irq_wake(lvts->irq[i]);
				if (ret) {
					lvts_drop_wakes(lvts);
					goto out;
				}
				lvts->wake_domains++;
			}
			WRITE_ONCE(lvts_sleep_ready, true);
			goto out;
		}
	}
#endif
	if (!lvts->active)
		goto out;

	lvts_set_active(lvts, false);
	for (i = 0; i < LVTS_DOMAINS; i++)
		disable_irq(lvts->irq[i]);
	lvts_sensing(lvts, false);
	ret = lvts_wait_idle(lvts);
	if (ret) {
		lvts_sensing(lvts, true);
		lvts_set_active(lvts, true);
		for (i = 0; i < LVTS_DOMAINS; i++)
			enable_irq(lvts->irq[i]);
		goto out;
	}
	lvts_stop_clock(lvts);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	WRITE_ONCE(lvts_sleep_ready, true);
#endif
out:
	mutex_unlock(&lvts->lock);
	return ret;
}

static int __maybe_unused mt6877_lvts_resume(struct device *dev)
{
	struct mt6877_lvts *lvts = dev_get_drvdata(dev);
	unsigned int i;
	int ret = 0;

	mutex_lock(&lvts->lock);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	WRITE_ONCE(lvts_sleep_ready, false);
	if (lvts->wake_domains) {
		ret = lvts_drop_wakes(lvts);
		if (!ret)
			ret = lvts_sleep_check(lvts);
		if (ret)
			schedule_work(&lvts->trip_work);
		goto out;
	}
#endif
	if (lvts->active)
		goto out;
	ret = lvts_start(lvts, true);
	if (ret)
		goto out;
	lvts_protect(lvts);
	lvts_set_active(lvts, true);
	for (i = 0; i < LVTS_DOMAINS; i++)
		enable_irq(lvts->irq[i]);
out:
	mutex_unlock(&lvts->lock);
	return ret;
}

static const struct dev_pm_ops mt6877_lvts_pm = {
	SET_SYSTEM_SLEEP_PM_OPS(mt6877_lvts_suspend, mt6877_lvts_resume)
};

static int lvts_aux_resource(const char *compatible, struct resource *res)
{
	struct device_node *np;
	int ret;

	np = of_find_compatible_node(NULL, NULL, compatible);
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, res);
	of_node_put(np);
	return ret;
}

static int lvts_resources(struct platform_device *pdev, struct mt6877_lvts *lvts)
{
	struct device *dev = &pdev->dev;
	struct resource *res, aux;
	unsigned int i;
	int ret;

	for (i = 0; i < LVTS_DOMAINS; i++) {
		lvts->irq[i] = platform_get_irq(pdev, i);
		if (lvts->irq[i] < 0)
			return lvts->irq[i];
	}
	if (lvts->irq[LVTS_AP] == lvts->irq[LVTS_MCU])
		return -EINVAL;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < LVTS_MCU_OFFSET + LVTS_DOMAIN_SIZE)
		return -EINVAL;
	/*
	 * The firmware describes one large span covering other peripherals.
	 * Map just the two LVTS windows, without reserving the intervening IO.
	 */
	lvts->domain[LVTS_AP] = devm_ioremap(dev, res->start, LVTS_DOMAIN_SIZE);
	lvts->domain[LVTS_MCU] = devm_ioremap(dev, res->start + LVTS_MCU_OFFSET,
					       LVTS_DOMAIN_SIZE);
	if (!lvts->domain[LVTS_AP] || !lvts->domain[LVTS_MCU])
		return -ENOMEM;

	/* get_io_reg_base also obtains AUXADC and APMIXEDSYS resources.
	 * Neither is programmed by the MT6877 LVTS startup sequence.
	 */
	ret = lvts_aux_resource("mediatek,mt6768-auxadc", &aux);
	if (ret)
		return ret;
	ret = lvts_aux_resource("mediatek,mt6877-apmixedsys", &aux);
	if (ret)
		return ret;
	ret = lvts_aux_resource("mediatek,infracfg_ao", &aux);
	if (ret)
		return ret;
	if (resource_size(&aux) < 0x738)
		return -EINVAL;
	lvts->infra = devm_ioremap(dev, aux.start, 0x738);
	if (!lvts->infra)
		return -ENOMEM;
	lvts->clk = devm_clk_get(dev, "therm-main");
	return PTR_ERR_OR_ZERO(lvts->clk);
}

static void lvts_unregister_zone(void *data)
{
	struct mt6877_lvts *lvts = data;
	struct thermal_zone_device *zone;
	unsigned long flags;

	spin_lock_irqsave(&lvts->irq_lock, flags);
	zone = lvts->zone;
	WRITE_ONCE(lvts->zone, NULL);
	spin_unlock_irqrestore(&lvts->irq_lock, flags);
	cancel_work_sync(&lvts->trip_work);
	thermal_zone_device_unregister(zone);
}

static int lvts_sysrst_max(struct thermal_cooling_device *cdev,
			    unsigned long *state)
{
	*state = 1;
	return 0;
}

static int lvts_sysrst_get(struct thermal_cooling_device *cdev,
			    unsigned long *state)
{
	struct mt6877_lvts *lvts = cdev->devdata;

	*state = READ_ONCE(lvts->shutdown_pending);
	return 0;
}

static int lvts_sysrst_set(struct thermal_cooling_device *cdev,
			    unsigned long state)
{
	struct mt6877_lvts *lvts = cdev->devdata;
	int temp, ret = 0;

	if (state > 1)
		return -EINVAL;
	if (!state)
		return 0;

	mutex_lock(&lvts->lock);
	if (lvts->shutdown_pending)
		goto out;
	if (!lvts->active || READ_ONCE(lvts->zone->temperature) < lvts_trips[0]) {
		ret = -EAGAIN;
		goto out;
	}
	ret = lvts_read_max(lvts, &temp);
	if (ret)
		goto out;
	if (temp < lvts_trips[0]) {
		ret = -EAGAIN;
		goto out;
	}
	/* sysrst_cpu_set_cur_state +0x721d4 ends with BRK +0x72250.
	 * Use the kernel thermal core's asynchronous poweroff path instead.
	 */
	WRITE_ONCE(lvts->shutdown_pending, true);
#ifdef CONFIG_BL8000_GPU_POWER
	mt6877_gpu_invalidate(BL_TH_CRITICAL);
#endif
	dev_emerg(lvts->dev, "LVTS temperature %d mC, shutting down\n", temp);
	orderly_poweroff(true);
out:
	mutex_unlock(&lvts->lock);
	return ret;
}

static const struct thermal_cooling_device_ops lvts_sysrst_ops = {
	.get_max_state = lvts_sysrst_max,
	.get_cur_state = lvts_sysrst_get,
	.set_cur_state = lvts_sysrst_set,
};

static void lvts_unregister_sysrst(void *data)
{
	thermal_cooling_device_unregister(data);
}

static int mt6877_lvts_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_lvts *lvts;
	const struct lvts_controller *tc;
	struct thermal_zone_device *zone;
	struct thermal_cooling_device *sysrst;
	unsigned long flags;
	unsigned int i;
	int ret;

	/* "mediatek,therm_ctrl" is shared by several incompatible chips. */
	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	for (i = 0; i < LVTS_CONTROLLERS; i++) {
		tc = &lvts_tcs[i];
		if (!tc->count || tc->count > LVTS_POINTS ||
		    tc->first + tc->count > LVTS_SENSORS ||
		    tc->dominator >= tc->count || tc->domain >= LVTS_DOMAINS ||
		    tc->offset + LVTS_CLKEN + 4 > LVTS_DOMAIN_SIZE)
			return -EINVAL;
	}
	if (!mt6877_sspm_ready() || !mt6877_mcupm_transport_ready())
		return -EPROBE_DEFER;

	lvts = devm_kzalloc(dev, sizeof(*lvts), GFP_KERNEL);
	if (!lvts)
		return -ENOMEM;
	lvts->dev = dev;
	mutex_init(&lvts->lock);
	spin_lock_init(&lvts->irq_lock);
	INIT_WORK(&lvts->trip_work, lvts_trip_work);
	platform_set_drvdata(pdev, lvts);

	ret = lvts_calibration(lvts);
	if (ret) {
		dev_err(dev, "LVTS calibration not available: %d\n", ret);
		return ret;
	}
	ret = lvts_resources(pdev, lvts);
	if (ret)
		return ret;
	ret = lvts_start(lvts, false);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, lvts_release, lvts);
	if (ret)
		return ret;
	for (i = 0; i < LVTS_DOMAINS; i++) {
		ret = devm_request_irq(dev, lvts->irq[i], lvts_irq, 0,
				       "mtk-thermal", lvts);
		if (ret)
			return ret;
	}

	/* Do not delay hardware protection while waiting for firmware ACKs. */
	lvts_protect(lvts);
	lvts->active = true;
	lvts->cpu_pm_nb.notifier_call = lvts_cpu_pm_notify;
	ret = cpu_pm_register_notifier(&lvts->cpu_pm_nb);
	if (!ret)
		ret = devm_add_action_or_reset(dev, lvts_unregister_cpu_pm, lvts);
	if (ret)
		dev_warn(dev, "LVTS CPU PM notifier unavailable (%d)\n", ret);
	lvts_send_calibration(lvts);
	/* All four trips expect one binary state per binding, even if a
	 * different default governor was selected for the other zones.
	 */
	strlcpy(lvts->zone_params.governor_name, "backward_compatible",
		sizeof(lvts->zone_params.governor_name));
	zone = thermal_zone_device_register("mtktscpu", ARRAY_SIZE(lvts_trips),
					    0, lvts, &lvts_zone_ops,
					    &lvts->zone_params, 0, LVTS_POLL_MS);
	if (IS_ERR(zone))
		return PTR_ERR(zone);
	spin_lock_irqsave(&lvts->irq_lock, flags);
	WRITE_ONCE(lvts->zone, zone);
	spin_unlock_irqrestore(&lvts->irq_lock, flags);
	ret = devm_add_action_or_reset(dev, lvts_unregister_zone, lvts);
	if (ret)
		return ret;

	sysrst = thermal_cooling_device_register(lvts_bindings[0], lvts,
						 &lvts_sysrst_ops);
	ret = PTR_ERR_OR_ZERO(sysrst);
	/* bind_cdev() logs binding errors but still returns a valid cdev. */
	if (!ret && !get_thermal_instance(zone, sysrst, 0)) {
		thermal_cooling_device_unregister(sysrst);
		ret = -ENODEV;
	}
	if (!ret)
		ret = devm_add_action_or_reset(dev, lvts_unregister_sysrst, sysrst);
	if (ret)
		dev_err(dev, "LVTS shutdown cooler unavailable (%d)\n", ret);
#ifdef CONFIG_BL8000_GPU_POWER
	WRITE_ONCE(lvts->gpu_sysrst_bound, !ret);
#endif
#ifdef CONFIG_MTK_MT6877_CPU_COOLING
	ret = mt6877_cooling_init(dev, zone, lvts_bindings, lvts_trips);
	if (ret)
		dev_err(dev, "CPU power limits unavailable (%d)\n", ret);
#endif
	return 0;
}

static const struct of_device_id mt6877_lvts_match[] = {
	{ .compatible = "mediatek,therm_ctrl" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_lvts_match);

static struct platform_driver mt6877_lvts_driver = {
	.driver = {
		.name = "mt6877-lvts",
		.of_match_table = mt6877_lvts_match,
		.pm = &mt6877_lvts_pm,
		.suppress_bind_attrs = true,
	},
	.probe = mt6877_lvts_probe,
	.shutdown = mt6877_lvts_shutdown,
};
module_platform_driver(mt6877_lvts_driver);

MODULE_DESCRIPTION("MediaTek MT6877 LVTS temperature and hardware protection");
MODULE_LICENSE("GPL v2");
