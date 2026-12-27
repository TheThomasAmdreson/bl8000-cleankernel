// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 MT6359P RTC. The RTC banks use the wrapper's 16-bit register
 * map directly, including the calendar write trigger shared with MFD.
 */
#include <linux/alarmtimer.h>
#include <linux/capability.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/interrupt.h>
#include <linux/mfd/mt6359p-rtc.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/rtc.h>
#include <linux/sched/clock.h>
#include <linux/soc/mediatek/mt6877-wdt.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <asm/unaligned.h>

#define MT_RTC_IRQ_STA		0x0a
#define MT_RTC_IRQ_EN		0x0c
#define MT_RTC_AL_MASK		0x10
#define MT_RTC_TC_SEC		0x12
#define MT_RTC_AL_SEC		0x20
#define MT_RTC_PDN1		0x34
#define MT_RTC_PDN2		0x36
#define MT_RTC_SPAR0		0x38
#define MT_RTC_SPAR1		0x3a

#define MT_RTC_IRQ_AL		BIT(0)
#define MT_RTC_IRQ_ONESHOT	BIT(2)
#define MT_RTC_IRQ_LP		BIT(3)
#define MT_RTC_AL_MASK_DOW	BIT(4)
#define MT_RTC_PDN1_ALARM	BIT(7)
#define MT_RTC_PDN1_KPOC	BIT(14)
#define MT_RTC_PDN2_PENDING	BIT(4)
#define MT_RTC_PDN2_LOGO	BIT(15)
#define MT_RTC_BBPU_ACK		0x4301
#define MT_RTC_BBPU_RESET	0x4309
#define MT_RTC_YEAR_OFFSET	68
#define MT_RTC_MAX_YEAR		195
#define MT_RTC_POWEROFF_ALARM	_IOW('p', 0x15, struct rtc_time)

enum mt_rtc_field {
	MT_SEC, MT_MIN, MT_HOUR, MT_MDAY, MT_WDAY, MT_MON, MT_YEAR, MT_FIELDS,
};

struct mt_rtc_mask {
	u16 reg;
	u16 mask;
	u8 shift;
};

/* Image +0x1a8aa00 and +0x1a8aa54. Weekday is masked on alarm writes. */
static const struct mt_rtc_mask mt_power_fields[MT_FIELDS] = {
	[MT_SEC]  = { MT_RTC_SPAR0, 0x003f, 0 },
	[MT_MIN]  = { MT_RTC_SPAR1, 0x003f, 0 },
	[MT_HOUR] = { MT_RTC_SPAR1, 0x07c0, 6 },
	[MT_MDAY] = { MT_RTC_SPAR1, 0xf800, 11 },
	[MT_MON]  = { MT_RTC_PDN2, 0x000f, 0 },
	[MT_YEAR] = { MT_RTC_PDN2, 0x7f00, 8 },
};

static const u16 mt_time_masks[MT_FIELDS] = {
	0x3f, 0x3f, 0x1f, 0x1f, 0x07, 0x0f, 0x7f
};

struct mt6359p_rtc {
	struct device *dev;
	struct mt6359p_rtc_bus *bus;
	struct rtc_device *rtc;
	u32 base;
	int irq;
	bool charging_boot;
	bool advance_alarm;
	bool suspending;
	bool reboot_waiting;
	struct notifier_block pm;
	struct completion resumed;
	struct work_struct reboot;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	struct {
		u32 cycle, fired, alarms, low_power;
		unsigned int enabled, mask;
		time64_t now, target;
		u64 guard_ns;
		int result, irq_error;
		bool verified;
	} sleep;
#endif
};

static int mt_rtc_commit(struct mt6359p_rtc *rtc)
{
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	/* A write after validation invalidates the late alarm snapshot. */
	WRITE_ONCE(rtc->bus->alarm_checked, false);
#endif
	return mt6359p_rtc_trigger(rtc->bus, rtc->base);
}

static int mt_rtc_update(struct mt6359p_rtc *rtc, u16 offset, u16 mask, u16 val)
{
	return regmap_update_bits(rtc->bus->map, rtc->base + offset, mask, val);
}

static int mt_rtc_decode(const u16 *regs, struct rtc_time *tm)
{
	tm->tm_sec = regs[MT_SEC] & mt_time_masks[MT_SEC];
	tm->tm_min = regs[MT_MIN] & mt_time_masks[MT_MIN];
	tm->tm_hour = regs[MT_HOUR] & mt_time_masks[MT_HOUR];
	tm->tm_mday = regs[MT_MDAY] & mt_time_masks[MT_MDAY];
	tm->tm_mon = (regs[MT_MON] & mt_time_masks[MT_MON]) - 1;
	tm->tm_year = (regs[MT_YEAR] & mt_time_masks[MT_YEAR]) + MT_RTC_YEAR_OFFSET;
	if (rtc_valid_tm(tm))
		return -EINVAL;

	/* The factory read path computes the weekday from the civil date. */
	rtc_time64_to_tm(rtc_tm_to_time64(tm), tm);
	return 0;
}

static int mt_rtc_encode(struct rtc_time *tm, u16 *regs)
{
	struct rtc_time date;

	if (tm->tm_year > MT_RTC_MAX_YEAR || rtc_valid_tm(tm))
		return -EINVAL;

	rtc_time64_to_tm(rtc_tm_to_time64(tm), &date);
	regs[MT_SEC] = date.tm_sec;
	regs[MT_MIN] = date.tm_min;
	regs[MT_HOUR] = date.tm_hour;
	regs[MT_MDAY] = date.tm_mday;
	regs[MT_WDAY] = date.tm_wday;
	regs[MT_MON] = date.tm_mon + 1;
	regs[MT_YEAR] = date.tm_year - MT_RTC_YEAR_OFFSET;
	return 0;
}

static int mt_rtc_read_locked(struct mt6359p_rtc *rtc, struct rtc_time *tm)
{
	u16 regs[MT_FIELDS];
	unsigned int second;
	u64 start = sched_clock();
	int ret;

	do {
		ret = regmap_bulk_read(rtc->bus->map, rtc->base + MT_RTC_TC_SEC,
				       regs, ARRAY_SIZE(regs));
		if (ret)
			return ret;
		ret = regmap_read(rtc->bus->map, rtc->base + MT_RTC_TC_SEC,
				  &second);
		if (ret)
			return ret;
		if ((second & 0x3f) >= (regs[MT_SEC] & 0x3f))
			return mt_rtc_decode(regs, tm);
	} while (sched_clock() - start <= MT6359P_RTC_TIMEOUT_NS);
	return -ETIMEDOUT;
}

static int mt_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	struct mt6359p_rtc *rtc = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&rtc->bus->lock);
	ret = mt_rtc_read_locked(rtc, tm);
	mutex_unlock(&rtc->bus->lock);
	return ret;
}

static int mt_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct mt6359p_rtc *rtc = dev_get_drvdata(dev);
	u16 regs[MT_FIELDS];
	int ret;

	ret = mt_rtc_encode(tm, regs);
	if (ret)
		return ret;
	mutex_lock(&rtc->bus->lock);
	ret = regmap_bulk_write(rtc->bus->map, rtc->base + MT_RTC_TC_SEC,
				regs, ARRAY_SIZE(regs));
	if (!ret)
		ret = mt_rtc_commit(rtc);
	mutex_unlock(&rtc->bus->lock);
	return ret;
}

static int mt_rtc_read_alarm(struct device *dev, struct rtc_wkalrm *alarm)
{
	struct mt6359p_rtc *rtc = dev_get_drvdata(dev);
	u16 regs[MT_FIELDS];
	unsigned int enabled, pdn;
	int ret;

	mutex_lock(&rtc->bus->lock);
	ret = regmap_read(rtc->bus->map, rtc->base + MT_RTC_IRQ_EN, &enabled);
	if (!ret)
		ret = regmap_read(rtc->bus->map, rtc->base + MT_RTC_PDN2, &pdn);
	if (!ret)
		ret = regmap_bulk_read(rtc->bus->map, rtc->base + MT_RTC_AL_SEC,
				       regs, ARRAY_SIZE(regs));
	mutex_unlock(&rtc->bus->lock);
	if (ret)
		return ret;
	alarm->enabled = !!(enabled & MT_RTC_IRQ_AL);
	alarm->pending = !!(pdn & MT_RTC_PDN2_PENDING);
	return mt_rtc_decode(regs, &alarm->time);
}

static int mt_rtc_alarm_irq_locked(struct mt6359p_rtc *rtc, bool enabled)
{
	u16 mask = MT_RTC_IRQ_AL;
	int ret;

	if (enabled)
		mask |= MT_RTC_IRQ_ONESHOT;
	ret = mt_rtc_update(rtc, MT_RTC_IRQ_EN, mask, enabled ? mask : 0);
	return ret ? ret : mt_rtc_commit(rtc);
}

static int mt_rtc_alarm_irq_enable(struct device *dev, unsigned int enabled)
{
	struct mt6359p_rtc *rtc = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&rtc->bus->lock);
	ret = mt_rtc_alarm_irq_locked(rtc, enabled);
	mutex_unlock(&rtc->bus->lock);
	return ret;
}

static int mt_rtc_program_alarm(struct mt6359p_rtc *rtc, const u16 *regs)
{
	unsigned int i;
	int ret;

	for (i = 0; i < MT_FIELDS; i++) {
		if (i == MT_WDAY)
			continue;
		ret = mt_rtc_update(rtc, MT_RTC_AL_SEC + 2 * i,
				    mt_time_masks[i], regs[i]);
		if (ret)
			return ret;
	}
	ret = regmap_write(rtc->bus->map, rtc->base + MT_RTC_AL_MASK,
			   MT_RTC_AL_MASK_DOW);
	if (ret)
		return ret;
	ret = mt_rtc_commit(rtc);
	return ret ? ret : mt_rtc_alarm_irq_locked(rtc, true);
}

static int mt_rtc_write_power_time(struct mt6359p_rtc *rtc, const u16 *regs)
{
	const struct mt_rtc_mask *f;
	unsigned int i;
	int ret;

	for (i = 0; i < MT_FIELDS; i++) {
		f = &mt_power_fields[i];
		if (!f->mask)
			continue;
		ret = mt_rtc_update(rtc, f->reg, f->mask, regs[i] << f->shift);
		if (ret)
			return ret;
		ret = mt_rtc_commit(rtc);
		if (ret)
			return ret;
	}
	return 0;
}

static int mt_rtc_power_alarm(struct mt6359p_rtc *rtc, struct rtc_time *now,
			      struct rtc_time *target)
{
	const struct mt_rtc_mask *f;
	unsigned int val, i;
	u16 regs[MT_FIELDS] = {};
	int ret;

	ret = regmap_read(rtc->bus->map, rtc->base + MT_RTC_PDN1, &val);
	if (ret)
		return ret;
	if (!(val & MT_RTC_PDN1_ALARM))
		return -ENOENT;
	ret = mt_rtc_read_locked(rtc, now);
	if (ret)
		return ret;

	for (i = 0; i < MT_FIELDS; i++) {
		f = &mt_power_fields[i];
		if (!f->mask)
			continue;
		ret = regmap_read(rtc->bus->map, rtc->base + f->reg, &val);
		if (ret)
			return ret;
		regs[i] = (val & f->mask) >> f->shift;
	}
	return mt_rtc_decode(regs, target);
}

static int mt_rtc_set_power_alarm(struct mt6359p_rtc *rtc, u8 mode,
				  const u16 *regs)
{
	bool enable = mode != 4;
	bool logo = mode == 3 || mode == 5;
	int ret;

	ret = mt_rtc_write_power_time(rtc, regs);
	if (ret)
		return ret;
	ret = mt_rtc_update(rtc, MT_RTC_PDN1, MT_RTC_PDN1_ALARM,
			    enable ? MT_RTC_PDN1_ALARM : 0);
	if (ret)
		return ret;
	ret = mt_rtc_update(rtc, MT_RTC_PDN2, MT_RTC_PDN2_LOGO,
			    logo ? MT_RTC_PDN2_LOGO : 0);
	if (ret)
		return ret;
	ret = mt_rtc_commit(rtc);
	if (!ret)
		rtc->advance_alarm = mode == 5;
	return ret;
}

static int mt_rtc_set_alarm(struct device *dev, struct rtc_wkalrm *alarm)
{
	struct mt6359p_rtc *rtc = dev_get_drvdata(dev);
	struct rtc_time tm = alarm->time;
	unsigned int val;
	u16 regs[MT_FIELDS];
	int ret;

	if (alarm->enabled > 5)
		return -EINVAL;
	if (alarm->enabled) {
		if (tm.tm_year > MT_RTC_MAX_YEAR || rtc_valid_tm(&tm))
			return -EINVAL;
		/* Normal wake alarm, +0xcc6658..+0xcc66b4. */
		if (alarm->enabled == 1)
			rtc_time64_to_tm(rtc_tm_to_time64(&tm) + 1, &tm);
		ret = mt_rtc_encode(&tm, regs);
		if (ret)
			return ret;
	}

	mutex_lock(&rtc->bus->lock);
	if (alarm->enabled >= 2) {
		ret = mt_rtc_set_power_alarm(rtc, alarm->enabled, regs);
		if (ret)
			goto out;
	}

	ret = mt_rtc_update(rtc, MT_RTC_IRQ_EN, MT_RTC_IRQ_AL, 0);
	if (ret)
		goto out;
	ret = mt_rtc_update(rtc, MT_RTC_PDN2, MT_RTC_PDN2_PENDING, 0);
	if (ret)
		goto out;
	ret = mt_rtc_commit(rtc);
	if (ret)
		goto out;
	ret = regmap_read(rtc->bus->map, rtc->base + MT_RTC_IRQ_STA, &val);
	if (!ret && alarm->enabled)
		ret = mt_rtc_program_alarm(rtc, regs);
out:
	mutex_unlock(&rtc->bus->lock);
	return ret;
}

/* Factory command 0x40247015 carries exactly one struct rtc_time. */
static int mt_rtc_ioctl(struct device *dev, unsigned int command,
			unsigned long arg)
{
	struct rtc_wkalrm alarm = {};
	struct rtc_time now;
	int ret;

	if (command != MT_RTC_POWEROFF_ALARM)
		return -ENOIOCTLCMD;
	if (!capable(CAP_WAKE_ALARM) && !capable(CAP_SYS_TIME))
		return -EPERM;
	if (copy_from_user(&alarm.time, (void __user *)arg, sizeof(alarm.time)))
		return -EFAULT;
	if (alarm.time.tm_year > MT_RTC_MAX_YEAR || rtc_valid_tm(&alarm.time))
		return -EINVAL;
	ret = mt_rtc_read_time(dev, &now);
	if (ret)
		return ret;
	alarm.enabled = rtc_tm_to_time64(&alarm.time) > rtc_tm_to_time64(&now) ?
			3 : 4;
	return mt_rtc_set_alarm(dev, &alarm);
}

static const struct rtc_class_ops mt6359p_rtc_ops = {
	.ioctl = mt_rtc_ioctl,
	.read_time = mt_rtc_read_time,
	.set_time = mt_rtc_set_time,
	.read_alarm = mt_rtc_read_alarm,
	.set_alarm = mt_rtc_set_alarm,
	.alarm_irq_enable = mt_rtc_alarm_irq_enable,
};

static bool mt_rtc_charging_boot(struct device_node *np)
{
	struct device_node *chosen;
	const u8 *tag;
	bool charging = false;
	int len;
	u32 mode;

	chosen = of_parse_phandle(np, "bootmode", 0);
	if (!chosen)
		return false;
	tag = of_get_property(chosen, "atag,boot", &len);
	if (tag && len >= 3 * sizeof(u32)) {
		mode = get_unaligned_le32(tag + 8);
		charging = (mode | 1) == 9;
	}
	of_node_put(chosen);
	return charging;
}

static int mt_rtc_pm_event(struct notifier_block *nb, unsigned long event,
			    void *data)
{
	struct mt6359p_rtc *rtc = container_of(nb, struct mt6359p_rtc, pm);

	mutex_lock(&rtc->bus->lock);
	rtc->suspending = event == PM_SUSPEND_PREPARE;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	WRITE_ONCE(rtc->bus->alarm_checked, false);
	if (rtc->suspending) {
		rtc->sleep.cycle++;
		rtc->sleep.result = -EINPROGRESS;
		rtc->sleep.irq_error = 0;
		rtc->sleep.verified = false;
		rtc->sleep.enabled = 0;
		rtc->sleep.mask = 0;
		rtc->sleep.fired = 0;
		rtc->sleep.now = 0;
		rtc->sleep.target = 0;
		rtc->sleep.guard_ns = 0;
	} else if (rtc->sleep.result == -EINPROGRESS) {
		rtc->sleep.result = -ECANCELED;
	}
#endif
	if (!rtc->suspending && rtc->reboot_waiting) {
		rtc->reboot_waiting = false;
		complete(&rtc->resumed);
	}
	mutex_unlock(&rtc->bus->lock);
	return NOTIFY_OK;
}

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/*
 * Check the live compare registers, not just RTC core's cached
 * rtc_wkalrm. The core owns the timer queue and restores an earlier
 * user alarm when the temporary alarmtimer entry is removed.
 *
 * Do not let a temporary wake alarm overwrite an unqueued direct
 * power-on alarm. Check before any device's .suspend and repeat
 * after alarmtimer_suspend(), under the normal RTC lock order.
 */
static int mt_rtc_verify_locked(struct mt6359p_rtc *rtc, bool late)
{
	struct timerqueue_node *next;
	struct rtc_time now, target, expected;
	time64_t delta, offset;
	u64 due = late ? mt6877_wdt_sleep_deadline() : 0;
	u64 boot;
	u16 regs[MT_FIELDS];
	unsigned int en, mask;
	int ret;

	lockdep_assert_held(&rtc->rtc->ops_lock);
	lockdep_assert_held(&rtc->bus->lock);
	if (due == U64_MAX || !rtc->suspending || rtc->reboot_waiting)
		return -EBUSY;
	if (due && alarmtimer_get_rtcdev() != rtc->rtc)
		return -ENODEV;
	rtc->sleep.guard_ns = due;
	rtc->sleep.target = 0;
	rtc->sleep.now = 0;
	rtc->sleep.mask = 0;
	ret = regmap_read(rtc->bus->map, rtc->base + MT_RTC_IRQ_EN, &en);
	if (ret)
		return ret;
	rtc->sleep.enabled = en;
	next = timerqueue_getnext(&rtc->rtc->timerqueue);
	if (!(en & MT_RTC_IRQ_AL))
		return next || due ? -ENXIO : 0;
	if (!device_may_wakeup(rtc->dev) || !(en & MT_RTC_IRQ_ONESHOT))
		return -EACCES;
	if (!next)
		return -EBUSY;
	ret = regmap_read(rtc->bus->map, rtc->base + MT_RTC_AL_MASK, &mask);
	if (ret)
		return ret;
	rtc->sleep.mask = mask;
	if (mask != MT_RTC_AL_MASK_DOW)
		return -EPROTO;
	ret = regmap_bulk_read(rtc->bus->map, rtc->base + MT_RTC_AL_SEC,
			       regs, ARRAY_SIZE(regs));
	if (!ret)
		ret = mt_rtc_decode(regs, &target);
	if (!ret)
		ret = mt_rtc_read_locked(rtc, &now);
	if (ret)
		return ret;
	rtc->sleep.now = rtc_tm_to_time64(&now);
	rtc->sleep.target = rtc_tm_to_time64(&target);
	delta = rtc->sleep.target - rtc->sleep.now;
	if (delta <= 0)
		return -ETIME;
	expected = rtc_ktime_to_tm(next->expires);
	offset = rtc->sleep.target - rtc_tm_to_time64(&expected);
	/* Existing alarms are imported exactly at registration. Ordinary
	 * set_alarm adds one second (+cc6658), preserving factory behavior.
	 */
	if (offset != 0 && offset != 1)
		return -ESTALE;
	if (!due)
		return 0;
	boot = ktime_get_boot_ns();
	if (boot >= due)
		return -ETIME;
	/* rtc_ktime_to_tm rounds up, then the MT6359P adds one second.
	 * An earlier user alarm may legitimately win over the guard.
	 */
	if ((u64)delta > 1 + DIV_ROUND_UP_ULL(due - boot, NSEC_PER_SEC))
		return -ERANGE;
	return 0;
}

static int mt_rtc_sleep_check(struct device *dev, bool late)
{
	struct mt6359p_rtc *rtc = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&rtc->rtc->ops_lock);
	mutex_lock(&rtc->bus->lock);
	ret = mt_rtc_verify_locked(rtc, late);
	if (late || ret)
		rtc->sleep.result = ret;
	rtc->sleep.verified = late && !ret;
	WRITE_ONCE(rtc->bus->alarm_checked, rtc->sleep.verified);
	mutex_unlock(&rtc->bus->lock);
	mutex_unlock(&rtc->rtc->ops_lock);
	if (ret)
		dev_warn_ratelimited(dev, "wake alarm %s failed: %d\n",
				     late ? "readback" : "prepare", ret);
	return ret;
}

static int mt_rtc_sleep_prepare(struct device *dev)
{
	if (pm_suspend_target_state == PM_SUSPEND_ON)
		return 0;
	return mt_rtc_sleep_check(dev, false);
}

static int mt_rtc_suspend_late(struct device *dev)
{
	return mt_rtc_sleep_check(dev, true);
}

static const struct dev_pm_ops mt_rtc_sleep_ops = {
	.prepare = mt_rtc_sleep_prepare,
	.suspend_late = mt_rtc_suspend_late,
};

static ssize_t sleep_alarm_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct mt6359p_rtc *rtc = dev_get_drvdata(dev);
	ssize_t len;

	mutex_lock(&rtc->bus->lock);
	len = scnprintf(buf, PAGE_SIZE,
			"cycle=%u check=%d verified=%u en=%x mask=%x "
			"now_s=%lld target_s=%lld guard_ns=%llu fired=%u "
			"alarms=%u low_power=%u irq_error=%d\n",
			rtc->sleep.cycle, rtc->sleep.result, rtc->sleep.verified,
			rtc->sleep.enabled, rtc->sleep.mask, rtc->sleep.now,
			rtc->sleep.target, rtc->sleep.guard_ns, rtc->sleep.fired,
			rtc->sleep.alarms, rtc->sleep.low_power,
			rtc->sleep.irq_error);
	mutex_unlock(&rtc->bus->lock);
	return len;
}
static DEVICE_ATTR_RO(sleep_alarm);

static struct attribute *mt_rtc_sleep_attrs[] = {
	&dev_attr_sleep_alarm.attr,
	NULL,
};
static const struct attribute_group mt_rtc_sleep_group = {
	.attrs = mt_rtc_sleep_attrs,
};
#endif

static void mt_rtc_reboot(struct work_struct *work)
{
	struct mt6359p_rtc *rtc = container_of(work, struct mt6359p_rtc, reboot);
	int ret;

	if (!wait_for_completion_timeout(&rtc->resumed, 30 * HZ)) {
		dev_err(rtc->dev, "RTC charging-boot alarm resume timed out\n");
		goto abandon;
	}

	mutex_lock(&rtc->bus->lock);
	ret = mt_rtc_update(rtc, MT_RTC_PDN1, MT_RTC_PDN1_KPOC,
			    MT_RTC_PDN1_KPOC);
	if (!ret)
		ret = mt_rtc_commit(rtc);
	mutex_unlock(&rtc->bus->lock);

	if (!ret)
		kernel_restart("kpoc");
	else
		dev_err(rtc->dev, "cannot mark RTC charging boot: %d\n", ret);
abandon:
	pm_relax(rtc->dev);
	enable_irq(rtc->irq);
}

static void mt_rtc_schedule_reboot(struct mt6359p_rtc *rtc)
{
	pm_stay_awake(rtc->dev);
	disable_irq_nosync(rtc->irq);
	reinit_completion(&rtc->resumed);
	rtc->reboot_waiting = rtc->suspending;
	if (!rtc->reboot_waiting)
		complete(&rtc->resumed);
	schedule_work_on(cpumask_first(cpu_online_mask), &rtc->reboot);
}

static int mt_rtc_ack_alarm(struct mt6359p_rtc *rtc)
{
	int ret;

	ret = regmap_write(rtc->bus->map, rtc->base + MT6359P_RTC_BBPU,
			   MT_RTC_BBPU_ACK);
	if (!ret)
		ret = mt_rtc_commit(rtc);
	if (ret)
		return ret;

	ret = regmap_write(rtc->bus->map, rtc->base + MT6359P_RTC_BBPU,
			   MT_RTC_BBPU_RESET);
	return ret ? ret : mt_rtc_commit(rtc);
}

static int mt_rtc_check_power_alarm(struct mt6359p_rtc *rtc)
{
	struct rtc_time now, target;
	time64_t t, alarm;
	u16 regs[MT_FIELDS];
	int ret;

	ret = mt_rtc_power_alarm(rtc, &now, &target);
	if (ret == -ENOENT)
		return 0;
	if (ret)
		return ret;

	t = rtc_tm_to_time64(&now);
	alarm = rtc_tm_to_time64(&target);
	if (t < alarm - 1) {
		rtc_time64_to_tm(alarm - 1, &target);
		ret = mt_rtc_encode(&target, regs);
		return ret ? ret : mt_rtc_program_alarm(rtc, regs);
	}
	if (t > alarm + 4)
		return 0;
	if (rtc->charging_boot) {
		mt_rtc_schedule_reboot(rtc);
		return 0;
	}

	ret = mt_rtc_update(rtc, MT_RTC_PDN1, MT_RTC_PDN1_ALARM, 0);
	if (ret)
		return ret;
	ret = mt_rtc_update(rtc, MT_RTC_PDN2, MT_RTC_PDN2_PENDING,
			    MT_RTC_PDN2_PENDING);
	return ret ? ret : mt_rtc_commit(rtc);
}

static irqreturn_t mt_rtc_irq(int irq, void *data)
{
	struct mt6359p_rtc *rtc = data;
	unsigned int status;
	int ret;

	mutex_lock(&rtc->bus->lock);
	ret = regmap_read(rtc->bus->map, rtc->base + MT_RTC_IRQ_STA, &status);
	if (ret) {
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
		if (rtc->suspending)
			rtc->sleep.irq_error = ret;
#endif
		mutex_unlock(&rtc->bus->lock);
		dev_err_ratelimited(rtc->dev, "RTC IRQ read failed: %d\n", ret);
		return IRQ_NONE;
	}
	if (status & MT_RTC_IRQ_AL) {
		ret = mt_rtc_ack_alarm(rtc);
		if (!ret)
			ret = mt_rtc_check_power_alarm(rtc);
	}
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (status & MT_RTC_IRQ_AL) {
		rtc->sleep.alarms++;
		if (rtc->suspending)
			rtc->sleep.fired++;
	}
	if (status & MT_RTC_IRQ_LP)
		rtc->sleep.low_power++;
	if (ret && rtc->suspending)
		rtc->sleep.irq_error = ret;
#endif
	mutex_unlock(&rtc->bus->lock);

	if (ret)
		dev_err_ratelimited(rtc->dev, "RTC alarm failed: %d\n", ret);
	if (status & MT_RTC_IRQ_AL)
		rtc_update_irq(rtc->rtc, 1, RTC_IRQF | RTC_AF);
	else if (status & MT_RTC_IRQ_LP)
		dev_warn_ratelimited(rtc->dev, "RTC low-power IRQ, check 32 kHz clock\n");
	else
		return IRQ_NONE;
	return IRQ_HANDLED;
}

static void mt6359p_rtc_shutdown(struct platform_device *pdev)
{
	struct mt6359p_rtc *rtc = platform_get_drvdata(pdev);
	struct rtc_time now, target;
	time64_t now_s, alarm_s;
	u16 regs[MT_FIELDS];
	int ret = 0;

	mutex_lock(&rtc->bus->lock);
	if (!rtc->advance_alarm)
		goto out;
	ret = mt_rtc_power_alarm(rtc, &now, &target);
	if (ret)
		goto out;

	now_s = rtc_tm_to_time64(&now);
	alarm_s = rtc_tm_to_time64(&target);
	if (alarm_s <= now_s)
		goto out;
	/* +0xcc710c..+0xcc7154 applies -60 s or now +15 s in mode 5. */
	alarm_s = alarm_s - 60 > now_s ? alarm_s - 60 : now_s + 15;
	rtc_time64_to_tm(alarm_s, &target);
	ret = mt_rtc_encode(&target, regs);
	if (!ret)
		ret = mt_rtc_write_power_time(rtc, regs);
	if (!ret)
		ret = mt_rtc_program_alarm(rtc, regs);
out:
	mutex_unlock(&rtc->bus->lock);
	if (ret && ret != -ENOENT)
		dev_err(rtc->dev, "RTC shutdown alarm failed: %d\n", ret);
}

static void mt_rtc_cleanup(void *data)
{
	struct mt6359p_rtc *rtc = data;

	WRITE_ONCE(rtc->bus->registered, false);
	WRITE_ONCE(rtc->bus->alarm_checked, false);
	disable_irq(rtc->irq);
	unregister_pm_notifier(&rtc->pm);
	cancel_work_sync(&rtc->reboot);
	device_init_wakeup(rtc->dev, false);
}

static int mt6359p_rtc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6359p_rtc *rtc;
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	rtc = devm_kzalloc(dev, sizeof(*rtc), GFP_KERNEL);
	if (!rtc)
		return -ENOMEM;
	rtc->dev = dev;
	rtc->bus = mt6359p_rtc_get_bus(dev->parent);
	if (!rtc->bus)
		return -EPROBE_DEFER;
	ret = of_property_read_u32(dev->of_node, "base", &rtc->base);
	if (ret)
		return ret;
	if (rtc->base != MT6359P_RTC_BASE)
		return -EINVAL;
	if (of_property_read_bool(dev->of_node, "apply-lpsd-solution"))
		return -EOPNOTSUPP;

	rtc->irq = platform_get_irq_byname(pdev, "rtc");
	if (rtc->irq < 0)
		return rtc->irq;
	if (!mt6359p_irq_matches(dev->parent, rtc->irq, 64, "rtc"))
		return -EINVAL;
	rtc->rtc = devm_rtc_allocate_device(dev);
	if (IS_ERR(rtc->rtc))
		return PTR_ERR(rtc->rtc);
	rtc->rtc->ops = &mt6359p_rtc_ops;
	rtc->rtc->range_min = 0;
	rtc->rtc->range_max = mktime64(2095, 12, 31, 23, 59, 59);
	rtc->charging_boot = mt_rtc_charging_boot(dev->of_node);
	init_completion(&rtc->resumed);
	INIT_WORK(&rtc->reboot, mt_rtc_reboot);
	rtc->pm.notifier_call = mt_rtc_pm_event;
	platform_set_drvdata(pdev, rtc);

	ret = device_init_wakeup(dev, true);
	if (ret)
		return ret;
	ret = register_pm_notifier(&rtc->pm);
	if (ret)
		goto drop_wake;
	ret = devm_request_threaded_irq(dev, rtc->irq, NULL, mt_rtc_irq,
					IRQF_ONESHOT | IRQF_TRIGGER_HIGH,
					"mt6358-rtc", rtc);
	if (ret)
		goto drop_notifier;
	ret = devm_add_action_or_reset(dev, mt_rtc_cleanup, rtc);
	if (ret)
		return ret;

	mutex_lock(&rtc->bus->lock);
	ret = mt_rtc_update(rtc, MT_RTC_IRQ_EN, MT_RTC_IRQ_LP, MT_RTC_IRQ_LP);
	if (!ret)
		ret = mt_rtc_commit(rtc);
	mutex_unlock(&rtc->bus->lock);
	if (ret)
		return ret;
	ret = rtc_register_device(rtc->rtc);
	if (ret)
		return ret;
	WRITE_ONCE(rtc->bus->registered, true);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	rtc->sleep.result = -ENODATA;
	ret = devm_device_add_group(dev, &mt_rtc_sleep_group);
	if (ret)
		dev_warn(dev, "alarm trace unavailable: %d\n", ret);
#endif
	return 0;

drop_notifier:
	unregister_pm_notifier(&rtc->pm);
drop_wake:
	device_init_wakeup(dev, false);
	return ret;
}

static const struct of_device_id mt6359p_rtc_match[] = {
	{ .compatible = "mediatek,mt6359-rtc" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6359p_rtc_match);

static struct platform_driver mt6359p_rtc_driver = {
	.probe = mt6359p_rtc_probe,
	.shutdown = mt6359p_rtc_shutdown,
	.driver = {
		.name = "mt6359-rtc",
		.of_match_table = mt6359p_rtc_match,
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
		.pm = &mt_rtc_sleep_ops,
#endif
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt6359p_rtc_driver);

MODULE_DESCRIPTION("Blackview BL8000 MediaTek MT6359P RTC");
MODULE_LICENSE("GPL v2");
