// SPDX-License-Identifier: GPL-2.0-only
/* Main BL8000 Ilitek TDDI, factory AP mode only. No activity at boot. */
#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/gpio.h>
#include <linux/init.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/of_gpio.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "bl8000-ili-proto.h"

#define ILI_NAME	"BL8000 Ilitek main"
#define ILI_NODE	"/spi1@11010000/ilitek@0"
#define ILI_BAD_LIMIT	3
#define ILI_RATE_LIMIT	512

struct ili_panel {
	struct ili_session session;
	struct input_dev *input;
	int irq_pin, avdd_pin, irq;
	bool power_added, running, fault, shutting_down;
	bool iram_used;
	u32 confirmed_pid;
	unsigned int active, bad, streak, frames, rate, suppressed;
	unsigned long window;
	int error;
};

static struct ili_panel panel = {
	.session.step = "off", .irq_pin = -1, .avdd_pin = -1,
};
static DEFINE_MUTEX(control_lock);
static DEFINE_MUTEX(event_lock);
static unsigned int visible_epoch;
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
static DEFINE_MUTEX(iram_lock);
#endif
static bool visible;
static void fault_stop(struct work_struct *work);
static DECLARE_WORK(stop_work, fault_stop);

static void ili_emit(struct ili_panel *p, const struct bl8000_ili_frame *f)
{
	struct input_dev *dev = p->input;
	unsigned int i;

	for (i = 0; i < BL8000_ILI_SLOTS; i++) {
		if (!(f->active & BIT(i)))
			continue;
		input_mt_slot(dev, i);
		input_mt_report_slot_state(dev, MT_TOOL_FINGER, true);
		input_report_abs(dev, ABS_MT_POSITION_X, f->slot[i].x);
		input_report_abs(dev, ABS_MT_POSITION_Y, f->slot[i].y);
	}
	/* DROP_UNUSED releases holes and the last lift by slot number. */
	input_mt_sync_frame(dev);
	input_sync(dev);
	p->active = f->active;
}

static void ili_release(struct ili_panel *p)
{
	const struct bl8000_ili_frame empty = { 0 };

	if (p->active && p->input)
		ili_emit(p, &empty);
}

/* The backlight calls here before fading to black. In the IRAM profile
 * serialize blanking with the complete transaction, before touching PWM.
 * The loader never calls the backlight or takes its locks.
 */
void bl8000_touch_screen(bool lit)
{
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	mutex_lock(&iram_lock);
#endif
	mutex_lock(&event_lock);
	if (visible != lit)
		visible_epoch++;
	WRITE_ONCE(visible, lit);
	if (!lit)
		ili_release(&panel);
	mutex_unlock(&event_lock);
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	mutex_unlock(&iram_lock);
#endif
}

static irqreturn_t ili_irq(int irq, void *data)
{
	struct ili_panel *p = data;

	if (ili_command_irq(&p->session))
		return IRQ_HANDLED;
	/* Pair with publication of the input device in ili_open(). */
	return smp_load_acquire(&p->running) ? IRQ_WAKE_THREAD : IRQ_HANDLED;
}

static irqreturn_t ili_thread(int irq, void *data)
{
	struct ili_panel *p = data;
	struct bl8000_ili_frame frame;
	unsigned long now = jiffies;
	unsigned int epoch;
	bool allowed;
	int ret;

	/* Only the ONESHOT thread reads reports. Stop drains this IRQ before
	 * closing the bus. The input core tracks lifetimes via DROP_UNUSED.
	 * Decode absolute slot positions independent of screen blanking.
	 */
	mutex_lock(&event_lock);
	epoch = visible_epoch;
	allowed = visible;
	mutex_unlock(&event_lock);
	if (time_after_eq(now, p->window + HZ)) {
		p->window = now;
		p->rate = 0;
	}
	ret = ++p->rate > ILI_RATE_LIMIT ? -EOVERFLOW :
		ili_frame(&p->session, 0, &frame);
	mutex_lock(&event_lock);
	if (!p->running)
		goto out;
	if (ret) {
		ili_release(p);
		p->bad++;
		p->error = ret;
		if (++p->streak >= ILI_BAD_LIMIT ||
		    (ret != -EBADMSG && ret != -ERANGE && ret != -EOPNOTSUPP)) {
			p->fault = true;
			WRITE_ONCE(p->running, false);
			disable_irq_nosync(irq);
			schedule_work(&stop_work);
		}
	} else {
		p->frames++;
		p->streak = 0;
		p->error = 0;
		if (allowed && visible && visible_epoch == epoch)
			ili_emit(p, &frame);
		else
			p->suppressed++;
	}
out:
	mutex_unlock(&event_lock);
	return IRQ_HANDLED;
}

static int ili_register(struct ili_panel *p)
{
	struct input_dev *dev;
	int ret;

	dev = input_allocate_device();
	if (!dev)
		return -ENOMEM;
	dev->name = ILI_NAME;
	dev->phys = "bl8000-spi1/input0";
	dev->id.bustype = BUS_SPI;
	input_set_abs_params(dev, ABS_MT_POSITION_X, 0, 1079, 0, 0);
	input_set_abs_params(dev, ABS_MT_POSITION_Y, 0, 2459, 0, 0);
	ret = input_mt_init_slots(dev, BL8000_ILI_SLOTS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (!ret)
		ret = input_register_device(dev);
	if (ret)
		input_free_device(dev);
	else
		p->input = dev;
	return ret;
}

/* Validate GPIO numbering by the OF phandle in bl8000-touch-state.c.
 * Read the output latches as well as mux and direction. GPIO25 belongs
 * to the panel, so do not even request that descriptor.
 */
static int ili_lines(struct regmap *map, bool *powered)
{
	static const u16 regs[] = {
		0x310, 0x330, 0x3d0, 0x000, 0x100, 0x030, 0x130,
	};
	u32 r[ARRAY_SIZE(regs)];
	unsigned int i;
	int ret;

	if (!map)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		ret = regmap_read(map, regs[i], &r[i]);
		if (ret)
			return ret;
	}
	if ((r[0] & GENMASK(27, 24)) || (r[1] & GENMASK(7, 4)) ||
	    (r[2] & GENMASK(27, 24)) || (r[3] & BIT(14)) ||
	    !(r[3] & r[4] & BIT(25)) || !(r[5] & BIT(14)))
		return -ENOLINK;
	*powered = !!(r[6] & BIT(14));
	return 0;
}

static int ili_claim(struct ili_panel *p, bool identify)
{
	struct device_node *np;
	int avdd, line, irq, ret;

	np = of_find_node_by_path(ILI_NODE);
	if (!np)
		return -ENODEV;
	line = of_get_named_gpio(np, "touch,irq-gpio", 0);
	avdd = of_get_named_gpio(np, "touch,avdd-gpio", 0);
	of_node_put(np);
	if (!gpio_is_valid(line) || !gpio_is_valid(avdd) || line == avdd)
		return -ENODEV;
	ret = gpio_request(avdd, "bl8000-ili-avdd");
	if (ret)
		return ret;
	p->avdd_pin = avdd;
	if (identify)
		return 0;
	ret = gpio_request_one(line, GPIOF_IN, "bl8000-ili-irq");
	if (ret)
		return ret;
	p->irq_pin = line;
	irq = gpio_to_irq(line);
	if (irq <= 0)
		return irq ?: -ENXIO;
	ret = request_threaded_irq(irq, ili_irq, ili_thread,
				   IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
				   "bl8000-ili", p);
	if (!ret)
		p->irq = irq;
	return ret;
}

static int ili_power(struct ili_panel *p)
{
	struct regmap *map = bl8000_touch_gpio_map();
	bool powered;
	int ret;

	ret = ili_lines(map, &powered);
	if (ret)
		return ret;
	if (!powered) {
		/* +c8d318..38c. Restore only the output we raised. */
		p->power_added = true;
		ret = gpio_direction_output(p->avdd_pin, 1);
		if (ret)
			return ret;
		usleep_range(5000, 5500);
		gpio_set_value(p->avdd_pin, 1);
	}
	usleep_range(10000, 11000);
	ret = ili_lines(map, &powered);
	return ret ?: (powered ? 0 : -EIO);
}

/* All start/stop paths take control_lock. Never hold event_lock across
 * free_irq() or input_unregister_device(). A queued fault is rechecked.
 */
static int ili_close(struct ili_panel *p)
{
	unsigned int val;
	int ret = 0;

	mutex_lock(&event_lock);
	WRITE_ONCE(p->running, false);
	ili_release(p);
	mutex_unlock(&event_lock);
	if (p->irq) {
		free_irq(p->irq, p);
		p->irq = 0;
	}
	if (p->input) {
		input_unregister_device(p->input);
		p->input = NULL;
	}
	if (p->irq_pin >= 0) {
		gpio_free(p->irq_pin);
		p->irq_pin = -1;
	}
	if (p->session.bus) {
		bl8000_spi1_close(p->session.bus);
		p->session.bus = NULL;
	}
	if (p->power_added) {
		gpio_set_value(p->avdd_pin, 0);
		ret = regmap_read(bl8000_touch_gpio_map(), 0x130, &val);
		if (ret || (val & BIT(14))) {
			p->session.step = "power-release";
			return ret ?: -EIO;
		}
		p->power_added = false;
	}
	if (p->avdd_pin >= 0) {
		gpio_free(p->avdd_pin);
		p->avdd_pin = -1;
	}
	return ret;
}

static void fault_stop(struct work_struct *work)
{
	int ret;

	mutex_lock(&control_lock);
	if (panel.fault && panel.session.bus) {
		panel.session.step = "report";
		ret = ili_close(&panel);
		if (ret)
			panel.error = ret;
	}
	mutex_unlock(&control_lock);
}

#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
static bool ili_iram_ready(void)
{
	bool powered = false;

	return READ_ONCE(visible) && !bl8000_display_ready() &&
	       !ili_lines(bl8000_touch_gpio_map(), &powered) && powered;
}

#include "bl8000-ili-iram.h"
#endif

static int ili_open(struct ili_panel *p, bool identify, u32 load_pid)
{
	struct ili_session *s = &p->session;
	struct bl8000_spi1 *bus;
	bool powered;
	int ret;

	if (p->session.bus || p->avdd_pin >= 0)
		return -EBUSY;
	p->frames = p->bad = p->streak = p->suppressed = 0;
	p->rate = 0;
	p->fault = false;
	s->step = "display";
	s->core = s->pid = 0;
	s->header = s->ack = s->format = 0;
	if (!READ_ONCE(visible) || bl8000_display_ready())
		return -ENOLINK;
	s->step = "lines";
	ret = ili_lines(bl8000_touch_gpio_map(), &powered);
	if (ret)
		return ret;
	s->step = "spi1";
	bus = bl8000_spi1_open();
	if (IS_ERR(bus))
		return PTR_ERR(bus);
	s->bus = bus;
	init_completion(&s->ready);
	atomic_set(&s->pending, 0);
	s->step = "gpio-irq";
	ret = ili_claim(p, identify);
	if (ret)
		return ret;
	s->step = "avdd";
	ret = ili_power(p);
	if (ret)
		return ret;
	if (identify)
		return ili_identify(s);
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	if (load_pid) {
		mutex_lock(&iram_lock);
		ret = ili_iram_ready() ? ili_load(s, load_pid, &p->iram_used) :
					-ENOLINK;
		mutex_unlock(&iram_lock);
	} else
#endif
		ret = ili_verify_profile(s);
	if (ret)
		return ret;
	s->step = "input";
	if (!READ_ONCE(visible))
		return -ENOLINK;
	ret = ili_register(p);
	if (ret)
		return ret;
	mutex_lock(&event_lock);
	s->step = "running";
	visible_epoch++;
	p->window = jiffies;
	p->error = 0;
	/* Publish all session fields before allowing report IRQs. */
	smp_store_release(&p->running, true);
	mutex_unlock(&event_lock);
	return 0;
}

static ssize_t state_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	struct ili_panel *p = &panel;
	struct ili_session *s = &p->session;
	ssize_t n;
	u32 bound = 0;

#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	bound = ili_bound_pid();
#endif

	mutex_lock(&control_lock);
	mutex_lock(&event_lock);
	n = scnprintf(buf, PAGE_SIZE,
		      "running=%u step=%s error=%d lit=%u avdd_added=%u pid=%08x core=%08x format=%02x ack=%02x header=%02x frames=%u rejected=%u dark=%u contacts=%u iram=%s bound=%08x used=%u blocked=%u epoch=%u\n",
		      p->running, s->step, p->error, visible, p->power_added,
		      s->pid, s->core, s->format, READ_ONCE(s->ack),
		      READ_ONCE(s->header), p->frames, p->bad, p->suppressed,
		      hweight32(p->active), bound ? "manual" : "off", bound,
		      p->iram_used, s->uncertain, visible_epoch);
	mutex_unlock(&event_lock);
	mutex_unlock(&control_lock);
	return n;
}

static ssize_t command_store(struct kobject *k, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	struct ili_panel *p = &panel;
	bool identify = sysfs_streq(buf, "identify");
	u32 load_pid = 0;
	int ret = 0, cleanup;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (memchr(buf, 0, count))
		return -EINVAL;
#ifdef CONFIG_TOUCHSCREEN_BL8000_ILI_IRAM
	if (count >= 5 && !memcmp(buf, "load ", 5)) {
		if ((count != 13 && !(count == 14 && buf[13] == '\n')) ||
		    strspn(buf + 5, "0123456789abcdef") != 8 ||
		    kstrtou32(buf + 5, 16, &load_pid) || !load_pid)
			return -EINVAL;
		if (load_pid != ili_bound_pid() || !ili_family(load_pid))
			return -ENODEV;
	}
#endif
	if (!load_pid && !identify && !sysfs_streq(buf, "start") &&
	    !sysfs_streq(buf, "stop"))
		return -EINVAL;
	mutex_lock(&control_lock);
	if (p->shutting_down) {
		ret = -ESHUTDOWN;
	} else if (sysfs_streq(buf, "stop")) {
		p->confirmed_pid = 0;
		ret = ili_close(p);
		if (!ret && !p->session.uncertain)
			p->session.step = "off";
		if (ret || !p->session.uncertain)
			p->error = ret;
	} else if (p->session.bus || p->avdd_pin >= 0) {
		ret = -EBUSY;
	} else if (p->iram_used) {
		ret = -EALREADY;
	} else if (p->session.uncertain) {
		ret = -EIO;
	} else if (load_pid && p->confirmed_pid != load_pid) {
		ret = -EPERM;
	} else {
		p->confirmed_pid = 0;
		ret = ili_open(p, identify, load_pid);
		if (ret || identify) {
			cleanup = ili_close(p);
			if (cleanup)
				ret = cleanup;
			if (identify && !ret)
				p->confirmed_pid = p->session.pid;
			p->error = ret;
		}
	}
	mutex_unlock(&control_lock);
	return ret ? ret : (ssize_t)count;
}

static struct kobj_attribute state_attr = __ATTR(state, 0400, state_show, NULL);
static struct kobj_attribute command_attr =
	__ATTR(command, 0200, NULL, command_store);

static struct attribute *ili_attrs[] = {
	&state_attr.attr, &command_attr.attr, NULL,
};

static struct attribute_group ili_group = {
	.name = "bl8000_touch",
	.attrs = ili_attrs,
};

static int ili_shutdown(struct notifier_block *nb, unsigned long mode,
			void *arg)
{
	mutex_lock(&control_lock);
	panel.shutting_down = true;
	ili_close(&panel);
	mutex_unlock(&control_lock);
	return NOTIFY_DONE;
}

static struct notifier_block ili_reboot = {
	.notifier_call = ili_shutdown,
};

static int __init bl8000_ili_init(void)
{
	int ret;

	ret = register_reboot_notifier(&ili_reboot);
	if (ret)
		return ret;
	ret = sysfs_create_group(kernel_kobj, &ili_group);
	if (ret)
		unregister_reboot_notifier(&ili_reboot);
	return ret;
}
late_initcall(bl8000_ili_init);

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/* The optional manual transport owns SPI1 directly. Its open DMA/ICE
 * session is not managed by spi_master_suspend(). Never suspend through
 * such a transaction or restart a volatile download on wake.
 */
int bl8000_touch_suspend(bool *active)
{
	int ret = 0;

	*active = false;
	if (!mutex_trylock(&control_lock))
		return -EBUSY;
	if (panel.running || panel.session.bus || panel.avdd_pin >= 0 ||
	    panel.shutting_down)
		ret = -EBUSY;
	mutex_unlock(&control_lock);
	return ret;
}
#endif
