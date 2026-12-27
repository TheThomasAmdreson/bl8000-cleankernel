// SPDX-License-Identifier: GPL-2.0+
/*
 * Mediatek Watchdog Driver
 *
 * Copyright (C) 2014 Matthias Brugger
 *
 * Matthias Brugger <matthias.bgg@gmail.com>
 *
 * Based on sunxi_wdt.c
 */

#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/types.h>
#include <linux/watchdog.h>
#include <linux/delay.h>
#include <linux/soc/mediatek/mt6877-wdt.h>
#ifdef MT6877_SLEEP_WDT
#include <linux/alarmtimer.h>
#include <linux/rtc.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>
#endif

#define WDT_MAX_TIMEOUT		31
#define WDT_MIN_TIMEOUT		1
#define WDT_LENGTH_TIMEOUT(n)	((n) << 5)

#define WDT_LENGTH		0x04
#define WDT_LENGTH_KEY		0x8

#define WDT_RST			0x08
#define WDT_RST_RELOAD		0x1971

#define WDT_MODE		0x00
#define WDT_MODE_EN		(1 << 0)
#define WDT_MODE_EXT_POL_LOW	(0 << 1)
#define WDT_MODE_EXT_POL_HIGH	(1 << 1)
#define WDT_MODE_EXRST_EN	(1 << 2)
#define WDT_MODE_IRQ_EN		(1 << 3)
#define WDT_MODE_AUTO_START	(1 << 4)
#define WDT_MODE_DUAL_EN	(1 << 6)
#define WDT_MODE_KEY		0x22000000

#define WDT_SWRST		0x14
#define WDT_SWRST_KEY		0x1209
#define WDT_LATCH_CTL2		0x48
#define MT6877_DFD_KEY		0x95060000U

#define DRV_NAME		"mtk-wdt"
#define DRV_VERSION		"1.0"

static bool nowayout = WATCHDOG_NOWAYOUT;
static unsigned int timeout;

struct mtk_wdt_dev {
	struct watchdog_device wdt_dev;
	void __iomem *wdt_base;
	bool mt6877;
#ifdef MT6877_SLEEP_WDT
	struct alarm sleep_alarm;
	bool guard, fired, reloaded;
	bool inherited, heartbeat;
#endif
};

static int mtk_wdt_restart(struct watchdog_device *wdt_dev,
			   unsigned long action, void *data)
{
	struct mtk_wdt_dev *mtk_wdt = watchdog_get_drvdata(wdt_dev);
	void __iomem *wdt_base;

	wdt_base = mtk_wdt->wdt_base;

	while (1) {
		writel(WDT_SWRST_KEY, wdt_base + WDT_SWRST);
		mdelay(5);
	}

	return 0;
}

static int mtk_wdt_ping(struct watchdog_device *wdt_dev)
{
	struct mtk_wdt_dev *mtk_wdt = watchdog_get_drvdata(wdt_dev);
	void __iomem *wdt_base = mtk_wdt->wdt_base;

	iowrite32(WDT_RST_RELOAD, wdt_base + WDT_RST);
#ifdef MT6877_SLEEP_WDT
	/* The initial set_timeout ping precedes inherited=true. A boot
	 * worker must actually have run, including with a command-line
	 * override of watchdog.handle_boot_enabled. Opening a sysfs
	 * attribute never reaches this callback.
	 */
	if (READ_ONCE(mtk_wdt->inherited) && !watchdog_active(wdt_dev))
		WRITE_ONCE(mtk_wdt->heartbeat, true);
#endif

	return 0;
}

static int mtk_wdt_set_timeout(struct watchdog_device *wdt_dev,
				unsigned int timeout)
{
	struct mtk_wdt_dev *mtk_wdt = watchdog_get_drvdata(wdt_dev);
	void __iomem *wdt_base = mtk_wdt->wdt_base;
	u32 reg;

	wdt_dev->timeout = timeout;

	/*
	 * One bit is the value of 512 ticks
	 * The clock has 32 KHz
	 */
	reg = WDT_LENGTH_TIMEOUT(timeout << 6) | WDT_LENGTH_KEY;
	iowrite32(reg, wdt_base + WDT_LENGTH);

	mtk_wdt_ping(wdt_dev);

	return 0;
}

static int mtk_wdt_stop(struct watchdog_device *wdt_dev)
{
	struct mtk_wdt_dev *mtk_wdt = watchdog_get_drvdata(wdt_dev);
	void __iomem *wdt_base = mtk_wdt->wdt_base;
	u32 reg;

	reg = readl(wdt_base + WDT_MODE);
	reg &= ~WDT_MODE_EN;
	reg |= WDT_MODE_KEY;
	iowrite32(reg, wdt_base + WDT_MODE);
	if (mtk_wdt->mt6877)
		clear_bit(WDOG_HW_RUNNING, &wdt_dev->status);

	return 0;
}

static int mtk_wdt_start(struct watchdog_device *wdt_dev)
{
	u32 reg;
	struct mtk_wdt_dev *mtk_wdt = watchdog_get_drvdata(wdt_dev);
	void __iomem *wdt_base = mtk_wdt->wdt_base;
	int ret;

	ret = mtk_wdt_set_timeout(wdt_dev, wdt_dev->timeout);
	if (ret < 0)
		return ret;

	reg = ioread32(wdt_base + WDT_MODE);
	/* +0xc00a0..+0xc00cc preserves the LK interrupt and dual bits. */
	if (!mtk_wdt->mt6877)
		reg &= ~(WDT_MODE_IRQ_EN | WDT_MODE_DUAL_EN);
	reg |= (WDT_MODE_EN | WDT_MODE_KEY);
	iowrite32(reg, wdt_base + WDT_MODE);
	if (mtk_wdt->mt6877)
		set_bit(WDOG_HW_RUNNING, &wdt_dev->status);

	return 0;
}

static const struct watchdog_info mtk_wdt_info = {
	.identity	= DRV_NAME,
	.options	= WDIOF_SETTIMEOUT |
			  WDIOF_KEEPALIVEPING |
			  WDIOF_MAGICCLOSE,
};

static const struct watchdog_ops mtk_wdt_ops = {
	.owner		= THIS_MODULE,
	.start		= mtk_wdt_start,
	.stop		= mtk_wdt_stop,
	.ping		= mtk_wdt_ping,
	.set_timeout	= mtk_wdt_set_timeout,
	.restart	= mtk_wdt_restart,
};

#ifdef MT6877_SLEEP_WDT
/* The factory WDK notifier reloads at +0x9ce51c..+0x9ce528, but
 * does not prove that firmware pauses the counter in sleep. Keep
 * MODE and LENGTH intact. Use the nominal 15 s WDK interval as an
 * upper bound on the requested sleep of an inherited 31 s watchdog.
 */
#define MT6877_WDT_GUARD_S	15
#define MT6877_WDT_LEFT		0x514
#define MT6877_WDT_LOW_S	4

static u64 mt6877_sleep_limit = U64_MAX;

u64 mt6877_wdt_sleep_deadline(void)
{
	return READ_ONCE(mt6877_sleep_limit);
}

static enum alarmtimer_restart mt6877_wdt_alarm(struct alarm *alarm,
						ktime_t now)
{
	struct mtk_wdt_dev *wdt = container_of(alarm, struct mtk_wdt_dev,
					      sleep_alarm);

	WRITE_ONCE(wdt->fired, true);
	pm_system_wakeup();
	return ALARMTIMER_NORESTART;
}

static bool mt6877_wdt_enabled(struct mtk_wdt_dev *wdt)
{
	return !!(readl(wdt->wdt_base + WDT_MODE) & WDT_MODE_EN);
}

static bool mt6877_wdt_boot_owner(struct mtk_wdt_dev *wdt)
{
	struct watchdog_device *wdd = &wdt->wdt_dev;

	return IS_ENABLED(CONFIG_WATCHDOG_HANDLE_BOOT_ENABLED) &&
	       READ_ONCE(wdt->inherited) && READ_ONCE(wdt->heartbeat) &&
	       watchdog_hw_running(wdd) && !watchdog_active(wdd) &&
	       wdd->timeout == WDT_MAX_TIMEOUT;
}

/* All prepare callbacks precede alarmtimer_suspend(). With userspace
 * frozen we can distinguish the inherited timer from /dev/watchdog.
 * An error from prepare does not get a matching complete callback.
 */
static int mt6877_wdt_prepare(struct device *dev)
{
	struct mtk_wdt_dev *wdt = dev_get_drvdata(dev);
	struct rtc_device *rtc;
	u64 due;

	if (!wdt->mt6877 || pm_suspend_target_state == PM_SUSPEND_ON)
		return 0;
	if (wdt->guard)
		return -EBUSY;
	if (!mt6877_wdt_enabled(wdt)) {
		WRITE_ONCE(mt6877_sleep_limit, 0);
		return 0;
	}
	if (!mt6877_wdt_boot_owner(wdt))
		return -EBUSY;
	rtc = alarmtimer_get_rtcdev();
	if (!rtc || !device_may_wakeup(rtc->dev.parent))
		return -ENODEV;

	mtk_wdt_ping(&wdt->wdt_dev);
	due = ktime_get_boot_ns() + MT6877_WDT_GUARD_S * NSEC_PER_SEC;
	wdt->guard = true;
	wdt->reloaded = false;
	WRITE_ONCE(wdt->fired, false);
	WRITE_ONCE(mt6877_sleep_limit, due);
	alarm_start(&wdt->sleep_alarm, ns_to_ktime(due));
	return 0;
}

static int mt6877_wdt_suspend_noirq(struct device *dev)
{
	struct mtk_wdt_dev *wdt = dev_get_drvdata(dev);
	u64 now, due;
	u32 left;

	if (!wdt->mt6877)
		return 0;
	if (mt6877_wdt_enabled(wdt) != wdt->guard)
		return -ESTALE;
	if (!wdt->guard)
		return 0;
	due = mt6877_wdt_sleep_deadline();
	now = ktime_get_boot_ns();
	if (READ_ONCE(wdt->fired) || !mt6877_wdt_boot_owner(wdt) ||
	    due == U64_MAX || now >= due)
		return -EBUSY;
	/* Keep the stock low-count reserve plus RTC second rounding and
	 * its one-second wake adjustment. Never trust an invalid counter.
	 */
	left = readl(wdt->wdt_base + MT6877_WDT_LEFT) >> 15;
	if (left > WDT_MAX_TIMEOUT || left <= MT6877_WDT_LOW_S + 2 ||
	    (left - MT6877_WDT_LOW_S - 2) * (u64)NSEC_PER_SEC <= due - now)
		return -ETIME;
	return 0;
}

static int mt6877_wdt_resume_noirq(struct device *dev)
{
	struct mtk_wdt_dev *wdt = dev_get_drvdata(dev);

	if (wdt->mt6877 && wdt->guard && mt6877_wdt_boot_owner(wdt) &&
	    mt6877_wdt_enabled(wdt)) {
		mtk_wdt_ping(&wdt->wdt_dev);
		wdt->reloaded = true;
	}
	return 0;
}

static void mt6877_wdt_complete(struct device *dev)
{
	struct mtk_wdt_dev *wdt = dev_get_drvdata(dev);

	if (!wdt->mt6877)
		return;
	if (wdt->guard) {
		alarm_cancel(&wdt->sleep_alarm);
		/* Also balance prepare after a later callback aborted entry. */
		if (!wdt->reloaded && mt6877_wdt_boot_owner(wdt) &&
		    mt6877_wdt_enabled(wdt))
			mtk_wdt_ping(&wdt->wdt_dev);
		wdt->guard = false;
	}
	WRITE_ONCE(mt6877_sleep_limit, U64_MAX);
}
#endif

/*
 * BL8000 Image +0xbfcd4..+0xbfe68. The watchdog core takes over an
 * already running hardware timer. An inactive MODE.EN is left alone.
 */
static int mt6877_wdt_handoff(struct platform_device *pdev,
			       struct mtk_wdt_dev *mtk_wdt, resource_size_t size)
{
	struct watchdog_device *wdd = &mtk_wdt->wdt_dev;
	void __iomem *base = mtk_wdt->wdt_base;
	u32 current_latch, dfd;

	if (size >= WDT_LATCH_CTL2 + sizeof(u32) &&
	    !of_property_read_u32(pdev->dev.of_node, "mediatek,rg_dfd_timeout", &dfd)) {
		current_latch = readl(base + WDT_LATCH_CTL2);
		writel((current_latch & 0xfff00000) | MT6877_DFD_KEY |
		       (dfd & 0x1ffff), base + WDT_LATCH_CTL2);
	}
	if (readl(base + WDT_MODE) & WDT_MODE_EN) {
		set_bit(WDOG_HW_RUNNING, &wdd->status);
		mtk_wdt_set_timeout(wdd, wdd->timeout);
#ifdef MT6877_SLEEP_WDT
		WRITE_ONCE(mtk_wdt->inherited, true);
#endif
	}
	watchdog_stop_on_reboot(wdd);
	return devm_watchdog_register_device(&pdev->dev, wdd);
}

static int mtk_wdt_probe(struct platform_device *pdev)
{
	struct mtk_wdt_dev *mtk_wdt;
	struct resource *res;
	int err;

	mtk_wdt = devm_kzalloc(&pdev->dev, sizeof(*mtk_wdt), GFP_KERNEL);
	if (!mtk_wdt)
		return -ENOMEM;

	platform_set_drvdata(pdev, mtk_wdt);

	mtk_wdt->mt6877 = of_device_is_compatible(pdev->dev.of_node,
						  "mediatek,mt6877-wdt");
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < WDT_SWRST + sizeof(u32))
		return -EINVAL;
	mtk_wdt->wdt_base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(mtk_wdt->wdt_base))
		return PTR_ERR(mtk_wdt->wdt_base);

	mtk_wdt->wdt_dev.info = &mtk_wdt_info;
	mtk_wdt->wdt_dev.ops = &mtk_wdt_ops;
	mtk_wdt->wdt_dev.timeout = WDT_MAX_TIMEOUT;
	/* +0xbfc84 and +0xbfc9c store 31000 in max_hw_heartbeat_ms. */
	if (mtk_wdt->mt6877)
		mtk_wdt->wdt_dev.max_hw_heartbeat_ms = WDT_MAX_TIMEOUT * 1000;
	else
		mtk_wdt->wdt_dev.max_timeout = WDT_MAX_TIMEOUT;
	mtk_wdt->wdt_dev.min_timeout = WDT_MIN_TIMEOUT;
	mtk_wdt->wdt_dev.parent = &pdev->dev;

	watchdog_init_timeout(&mtk_wdt->wdt_dev, timeout, &pdev->dev);
	watchdog_set_nowayout(&mtk_wdt->wdt_dev, nowayout);
	watchdog_set_restart_priority(&mtk_wdt->wdt_dev, 128);

	watchdog_set_drvdata(&mtk_wdt->wdt_dev, mtk_wdt);

	if (mtk_wdt->mt6877) {
#ifdef MT6877_SLEEP_WDT
		if (resource_size(res) < MT6877_WDT_LEFT + sizeof(u32))
			return -EINVAL;
		alarm_init(&mtk_wdt->sleep_alarm, ALARM_BOOTTIME,
			   mt6877_wdt_alarm);
#endif
		err = mt6877_wdt_handoff(pdev, mtk_wdt, resource_size(res));
	} else {
		mtk_wdt_stop(&mtk_wdt->wdt_dev);
		err = watchdog_register_device(&mtk_wdt->wdt_dev);
	}
	if (unlikely(err))
		return err;

	dev_info(&pdev->dev, "Watchdog registered (timeout=%d sec, nowayout=%d)\n",
			mtk_wdt->wdt_dev.timeout, nowayout);

	return 0;
}

static void mtk_wdt_shutdown(struct platform_device *pdev)
{
	struct mtk_wdt_dev *mtk_wdt = platform_get_drvdata(pdev);

	if (!mtk_wdt->mt6877 && watchdog_active(&mtk_wdt->wdt_dev))
		mtk_wdt_stop(&mtk_wdt->wdt_dev);
}

static int mtk_wdt_remove(struct platform_device *pdev)
{
	struct mtk_wdt_dev *mtk_wdt = platform_get_drvdata(pdev);

	if (!mtk_wdt->mt6877)
		watchdog_unregister_device(&mtk_wdt->wdt_dev);

	return 0;
}

#ifdef CONFIG_PM_SLEEP
static int mtk_wdt_suspend(struct device *dev)
{
	struct mtk_wdt_dev *mtk_wdt = dev_get_drvdata(dev);

	if (!mtk_wdt->mt6877 && watchdog_active(&mtk_wdt->wdt_dev))
		mtk_wdt_stop(&mtk_wdt->wdt_dev);

	return 0;
}

static int mtk_wdt_resume(struct device *dev)
{
	struct mtk_wdt_dev *mtk_wdt = dev_get_drvdata(dev);

	if (!mtk_wdt->mt6877 && watchdog_active(&mtk_wdt->wdt_dev)) {
		mtk_wdt_start(&mtk_wdt->wdt_dev);
		mtk_wdt_ping(&mtk_wdt->wdt_dev);
	}

	return 0;
}
#endif

static const struct of_device_id mtk_wdt_dt_ids[] = {
	{ .compatible = "mediatek,mt6589-wdt" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mtk_wdt_dt_ids);

static const struct dev_pm_ops mtk_wdt_pm_ops = {
#ifdef MT6877_SLEEP_WDT
	.prepare = mt6877_wdt_prepare,
	.complete = mt6877_wdt_complete,
	.suspend_noirq = mt6877_wdt_suspend_noirq,
	.resume_noirq = mt6877_wdt_resume_noirq,
#endif
	SET_SYSTEM_SLEEP_PM_OPS(mtk_wdt_suspend,
				mtk_wdt_resume)
};

static struct platform_driver mtk_wdt_driver = {
	.probe		= mtk_wdt_probe,
	.remove		= mtk_wdt_remove,
	.shutdown	= mtk_wdt_shutdown,
	.driver		= {
		.name		= DRV_NAME,
		.pm		= &mtk_wdt_pm_ops,
		.of_match_table	= mtk_wdt_dt_ids,
	},
};

module_platform_driver(mtk_wdt_driver);

module_param(timeout, uint, 0);
MODULE_PARM_DESC(timeout, "Watchdog heartbeat in seconds");

module_param(nowayout, bool, 0);
MODULE_PARM_DESC(nowayout, "Watchdog cannot be stopped once started (default="
			__MODULE_STRING(WATCHDOG_NOWAYOUT) ")");

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Matthias Brugger <matthias.bgg@gmail.com>");
MODULE_DESCRIPTION("Mediatek WatchDog Timer Driver");
MODULE_VERSION(DRV_VERSION);
