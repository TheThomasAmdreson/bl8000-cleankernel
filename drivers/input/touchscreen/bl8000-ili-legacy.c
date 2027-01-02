// SPDX-License-Identifier: GPL-2.0-only
/* Main BL8000 Ilitek panel, volatile AP43 firmware. */
#include <asm/unaligned.h>
#include <linux/capability.h>
#include <linux/bl8000-spi1.h>
#include <linux/regmap.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/soc/mediatek/bl8000-display.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/of_gpio.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/spi/spi.h>
#include "bl8000-ili-report.h"

#define ILI_HEADER 3
#define ILI_FIRMWARE "bl8000-ili.bin"
#define ILI_LEN (ILI_HEADER + BL8000_ILI_AP43_SIZE)

struct ili_panel {
	struct spi_device *spi;
	struct input_dev *input;
	unsigned int active;
	int reset, avdd;
	u8 *tx;
	u8 *rx;
	unsigned int frames, rejected, dark, errors, rate;
	unsigned long window;
	int last_error;
	bool paused, blocked;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	int irq, irq_gpio;
	bool sleeping, wait_lift, await_report, blanked_in_flight;
	unsigned int drained;
#endif
};

/* Exactly one supported client. Sysfs reports a probe error even if no
 * input device could be registered. Never run an ICE command from sysfs.
 */
static DEFINE_MUTEX(ili_probe_lock);
static DEFINE_MUTEX(ili_event_lock);
static struct ili_panel *ili_main;
static const char *ili_step = "waiting";
static int ili_error;
static u32 ili_pid;
static unsigned int ili_verified;
static bool ili_lit;
static unsigned int ili_epoch;

static void ili_release(struct ili_panel *p)
{
	unsigned int i;

	if (!p || !p->active)
		return;
	for (i = 0; i < BL8000_ILI_SLOTS; i++) {
		if (p->active & BIT(i)) {
			input_mt_slot(p->input, i);
			input_mt_report_slot_state(p->input, MT_TOOL_FINGER,
						   false);
		}
	}
	p->active = 0;
	input_mt_sync_frame(p->input);
	input_sync(p->input);
}

void bl8000_touch_screen(bool lit)
{
	mutex_lock(&ili_event_lock);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	/* A held contact must not trigger a fresh action when Power
	 * restores the panel. Keep draining and honour an all-up report.
	 * Mark even a transfer whose entire dark interval races one IRQ. */
	if (!lit && ili_main) {
		ili_main->blanked_in_flight = true;
		if (ili_main->active)
			ili_main->wait_lift = true;
	}
#endif
	if (ili_lit != lit)
		ili_epoch++;
	ili_lit = lit;
	if (!lit)
		ili_release(ili_main);
	mutex_unlock(&ili_event_lock);
}

static int ili_read_ap43(struct ili_panel *p)
{
	struct spi_transfer xfer = {
		.tx_buf = p->tx,
		.rx_buf = p->rx,
		.len = ILI_LEN,
	};
	int ret = spi_sync_transfer(p->spi, &xfer, 1);

	if (!ret && p->rx[1] != 0xa3)
		ret = -EPROTO;
	return ret;
}

static irqreturn_t ili_interrupt(int irq, void *arg)
{
	struct ili_panel *p = arg;
	struct bl8000_ili_frame frame;
	unsigned int i, epoch;
	bool allowed;
	int ret;

	/* Always drain the controller, including while the panel is dark.
	 * Do not block backlight callbacks while waiting for SPI/DMA.
	 */
	mutex_lock(&ili_event_lock);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (p->sleeping || p->blocked)
		goto out;
	/* IRQF_ONESHOT serialises transfers for this controller. */
	p->blanked_in_flight = !ili_lit;
#endif
	epoch = ili_epoch;
	allowed = p == ili_main && ili_lit && !p->paused && !p->blocked;
	mutex_unlock(&ili_event_lock);
	ret = ili_read_ap43(p);
	mutex_lock(&ili_event_lock);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (p->sleeping) {
		/* An SPI transfer can complete while suspend waits in
		 * disable_irq(). It consumed that report, so include its
		 * contact state in the same policy as the resume drain. */
		if (!ret)
			ret = bl8000_ili_decode_ap43(p->rx + ILI_HEADER,
						    BL8000_ILI_AP43_SIZE, 0, &frame);
		if (ret)
			p->wait_lift = true;
		else {
			p->drained++;
			p->wait_lift = !!frame.active;
		}
		goto out;
	}
#endif
	if (p != ili_main || p->blocked)
		goto out;
	if (time_after_eq(jiffies, p->window + HZ)) {
		p->window = jiffies;
		p->rate = 0;
	}
	if (++p->rate > 512)
		ret = -EOVERFLOW;
	if (!ret)
		ret = bl8000_ili_decode_ap43(p->rx + ILI_HEADER,
					    BL8000_ILI_AP43_SIZE,
					    p->active, &frame);
	if (ret) {
		ili_release(p);
		p->last_error = ret;
		p->rejected++;
		if (++p->errors >= 16 || ret == -EOVERFLOW) {
			p->blocked = true;
			disable_irq_nosync(irq);
			dev_err(&p->spi->dev, "AP43 IRQ stopped (%d)\n", ret);
		}
		goto out;
	}
	p->last_error = 0;
	p->errors = 0;
	p->frames++;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	p->await_report = false;
	if (p->wait_lift || p->blanked_in_flight || !ili_lit) {
		p->wait_lift = !!frame.active;
		p->dark++;
		goto out;
	}
#endif
	if (!allowed || !ili_lit || p->paused || epoch != ili_epoch) {
		p->dark++;
		goto out;
	}

	for (i = 0; i < BL8000_ILI_SLOTS; i++) {
		bool down = frame.active & BIT(i);

		if (!down && !(frame.released & BIT(i)))
			continue;
		input_mt_slot(p->input, i);
		input_mt_report_slot_state(p->input, MT_TOOL_FINGER, down);
		if (down) {
			input_report_abs(p->input, ABS_MT_POSITION_X,
					 frame.slot[i].x);
			input_report_abs(p->input, ABS_MT_POSITION_Y,
					 frame.slot[i].y);
		}
	}
	p->active = frame.active;
	input_mt_sync_frame(p->input);
	input_sync(p->input);
out:
	mutex_unlock(&ili_event_lock);
	return IRQ_HANDLED;
}

/* ICE addressing is little endian. Only the three volatile boot blocks
 * from the BL8000 factory image are supported.
 */
#define ILI_CHUNK 256

static int ili_ice(struct ili_panel *p, u32 addr, const u8 *data, size_t n)
{
	p->tx[0] = 0x82;
	p->tx[1] = 0x25;
	p->tx[2] = addr;
	p->tx[3] = addr >> 8;
	p->tx[4] = addr >> 16;
	if (n)
		memcpy(p->tx + 5, data, n);
	return spi_write(p->spi, p->tx, 5 + n);
}

static int ili_read(struct ili_panel *p, u32 addr, size_t n)
{
	struct spi_transfer x = {
		.tx_buf = p->tx, .rx_buf = p->rx, .len = n + 1,
	};
	int ret = ili_ice(p, addr, NULL, 0);

	if (ret)
		return ret;
	memset(p->tx, 0, n + 1);
	p->tx[0] = 0x83;
	return spi_sync_transfer(p->spi, &x, 1);
}

static const struct {
	u32 addr, offset, size, crc;
} blocks[] = {
	{ 0, 0, 0x14000, 0x2aee7bf0 },
	{ 0x20200, 0x14000, 0x2000, 0x18b40069 },
	{ 0x20000, 0x16000, 0x200, 0x01c8a21a },
};

static int ili_validate(const struct firmware *fw)
{
	unsigned int i;

	if (fw->size != 0x16200)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(blocks); i++) {
		const u8 *src = fw->data + blocks[i].offset;
		u32 len = blocks[i].size - 4;

		if (get_unaligned_be32(src + len) != blocks[i].crc ||
		    crc32_be(~0U, src, len) != blocks[i].crc)
			return -EBADMSG;
	}
	return 0;
}

static int ili_boot(struct ili_panel *p, const struct firmware *fw)
{
	unsigned int i, j;
	int ret;

	/* Preserve the tested sequence in 172e51f40, including the low
	 * GPIO25 and GPIO110 inherited from LK on this unit.
	 */
	ili_step = "power";
	gpio_set_value_cansleep(p->avdd, 1);
	msleep(10);
	gpio_set_value_cansleep(p->reset, 1);
	msleep(10);
	gpio_set_value_cansleep(p->reset, 0);
	msleep(5);
	gpio_set_value_cansleep(p->reset, 1);
	msleep(10);
	ili_step = "ice";
	ret = ili_ice(p, 0x181062, NULL, 0);
	if (ret)
		return ret;
	ili_step = "pid";
	ret = ili_read(p, 0x4009c, 4);
	if (ret)
		return ret;
	ili_pid = get_unaligned_le32(p->rx + 1);
	/* Only the complete PID verified in the 0.4.2 bench notes. */
	if (ili_pid != 0x78071c05)
		return -ENODEV;

	ili_step = "iram";
	for (i = 0; i < ARRAY_SIZE(blocks); i++) {
		for (j = 0; j < blocks[i].size; j += ILI_CHUNK) {
			u32 addr = blocks[i].addr + j;
			const u8 *src = fw->data + blocks[i].offset + j;

			ret = ili_ice(p, addr, src, ILI_CHUNK);
			if (ret)
				return ret;
			ret = ili_read(p, addr, ILI_CHUNK);
			if (ret)
				return ret;
			if (memcmp(p->rx + 1, src, ILI_CHUNK)) {
				dev_err(&p->spi->dev,
					"IRAM mismatch at %#x\n", addr);
				return -EIO;
			}
			ili_verified += ILI_CHUNK;
		}
	}
	ili_step = "reset";
	ret = ili_ice(p, 0x40050, (const u8[]){ 0x78, 0x98, 0, 0xa0 }, 4);
	if (ret)
		return ret;
	ret = ili_ice(p, 0x40050, (const u8[]){ 0x78, 0x98, 1, 0xa0 }, 4);
	msleep(50);
	memset(p->tx, 0, ILI_LEN);
	p->tx[0] = 0x83;
	return ret;
}

static void ili_off(void *arg)
{
	struct ili_panel *p = arg;

	gpio_set_value_cansleep(p->reset, 0);
	gpio_set_value_cansleep(p->avdd, 0);
}

/* devres unwinds IRQ, this reference, input and then power. */
static void ili_unpublish(void *arg)
{
	struct ili_panel *p = arg;

	mutex_lock(&ili_event_lock);
	if (ili_main == p) {
		ili_release(p);
		ili_epoch++;
		ili_main = NULL;
	}
	mutex_unlock(&ili_event_lock);
}

static bool ili_pin(struct device_node *np, const char *key, u32 pin)
{
	struct of_phandle_args spec;
	bool ok;

	if (of_property_count_u32_elems(np, key) != 3 ||
	    of_parse_phandle_with_args(np, key, "#gpio-cells", 0, &spec))
		return false;
	ok = spec.args_count == 2 && spec.args[0] == pin && !spec.args[1] &&
		of_device_is_compatible(spec.np, "mediatek,mt6877-pinctrl");
	of_node_put(spec.np);
	return ok;
}

static int ili_prepare(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct ili_panel *p;
	struct input_dev *in;
	const struct firmware *fw;
	struct device_node *np = dev->of_node, *expected;
	int ret, irq_gpio, irq;

	ili_step = "board";
	if (!of_machine_is_compatible("mediatek,MT6877") || !np ||
	    !of_device_is_compatible(np->parent, "mediatek,mt6765-spi") ||
	    spi->chip_select || spi->max_speed_hz != 10000000 || spi->mode)
		return -ENODEV;

	expected = of_find_node_by_path("/spi1@11010000/ilitek@0");
	ret = expected == np ? 0 : -ENODEV;
	of_node_put(expected);
	if (ret || !ili_pin(np, "touch,irq-gpio", 14) ||
	    !ili_pin(np, "touch,reset-gpio", 25) ||
	    !ili_pin(np, "touch,avdd-gpio", 110))
		return -ENODEV;
	ili_step = "alloc";
	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->spi = spi;
	p->tx = devm_kzalloc(dev, ILI_CHUNK + 5, GFP_KERNEL);
	p->rx = devm_kzalloc(dev, ILI_CHUNK + 5, GFP_KERNEL);
	in = devm_input_allocate_device(dev);
	if (!p->tx || !p->rx || !in)
		return -ENOMEM;
	p->input = in;
	ili_step = "gpio";
	p->avdd = of_get_named_gpio(np, "touch,avdd-gpio", 0);
	p->reset = of_get_named_gpio(np, "touch,reset-gpio", 0);
	irq_gpio = of_get_named_gpio(np, "touch,irq-gpio", 0);
	if (p->avdd < 0)
		return p->avdd;
	if (p->reset < 0)
		return p->reset;
	if (irq_gpio < 0)
		return irq_gpio;
	ili_step = "firmware";
	ret = request_firmware_direct(&fw, ILI_FIRMWARE, dev);
	if (ret)
		return ret;
	ret = ili_validate(fw);
	if (ret)
		goto put_fw;

	ili_step = "gpio-irq";
	ret = devm_gpio_request_one(dev, irq_gpio, GPIOF_IN, "ili-irq");
	if (ret)
		goto put_fw;
	irq = gpio_to_irq(irq_gpio);
	if (irq <= 0) {
		ret = irq ?: -ENXIO;
		goto put_fw;
	}
	ret = devm_gpio_request_one(dev, p->reset, GPIOF_OUT_INIT_LOW,
				    "ili-reset");
	if (ret)
		goto put_fw;
	ret = devm_gpio_request_one(dev, p->avdd, GPIOF_OUT_INIT_LOW,
				    "ili-avdd");
	if (ret)
		goto put_fw;
	ret = devm_add_action_or_reset(dev, ili_off, p);
	if (!ret)
		ret = ili_boot(p, fw);
put_fw:
	release_firmware(fw);
	if (ret)
		return ret;

	ili_step = "input";
	in->name = "BL8000 Ilitek main";
	in->phys = "bl8000-spi1/input0";
	in->id.bustype = BUS_SPI;
	input_set_abs_params(in, ABS_MT_POSITION_X, 0, 1079, 0, 0);
	input_set_abs_params(in, ABS_MT_POSITION_Y, 0, 2459, 0, 0);
	ret = input_mt_init_slots(in, BL8000_ILI_SLOTS, INPUT_MT_DIRECT);
	if (ret)
		return ret;
	ret = input_register_device(in);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, ili_unpublish, p);
	if (ret)
		return ret;
	ili_step = "irq";
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	p->irq = irq;
	p->irq_gpio = irq_gpio;
#endif
	p->window = jiffies;
	ret = devm_request_threaded_irq(dev, irq, NULL, ili_interrupt,
					IRQF_ONESHOT | IRQF_TRIGGER_FALLING,
					dev_name(dev), p);
	if (ret)
		return ret;
	mutex_lock(&ili_event_lock);
	ili_epoch++;
	ili_main = p;
	mutex_unlock(&ili_event_lock);
	ili_step = "running";
	dev_info(dev, "Ilitek PID %08x, IRAM verified %u bytes, IRQ %d\n",
		 ili_pid, ili_verified, irq);
	return 0;
}

static int ili_probe(struct spi_device *spi)
{
	int ret;

	mutex_lock(&ili_probe_lock);
	ili_verified = 0;
	ili_pid = 0;
	ret = ili_prepare(spi);
	ili_error = ret;
	if (ret && ret != -EPROBE_DEFER)
		dev_err(&spi->dev, "Ilitek %s failed (%d)\n", ili_step, ret);
	mutex_unlock(&ili_probe_lock);
	return ret;
}

static ssize_t state_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	struct ili_panel *p;
	const char *stage;
	ssize_t n;

	mutex_lock(&ili_probe_lock);
	mutex_lock(&ili_event_lock);
	p = ili_main;
	stage = !p ? (!strcmp(ili_step, "running") ? "detached" : ili_step) :
		p->blocked ? "irq-fault" :
		p->paused ? "paused" : "running";
	n = scnprintf(buf, PAGE_SIZE,
		      "running=%u step=%s error=%d lit=%u pid=%08x backend=spi1 iram=probe verified=%u frames=%u rejected=%u suppressed=%u contacts=%u blocked=%u epoch=%u\n",
		      p && !p->paused && !p->blocked, stage,
		      p ? p->last_error : ili_error, ili_lit, ili_pid,
		      ili_verified, p ? p->frames : 0, p ? p->rejected : 0,
		      p ? p->dark : 0, p ? hweight32(p->active) : 0,
		      p && p->blocked, ili_epoch);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (p && n > 0)
		n += scnprintf(buf + n - 1, PAGE_SIZE - n + 1,
			       " pm_hold=%u pm_pending=%u pm_lift=%u pm_drained=%u\n",
			       p->sleeping, p->await_report, p->wait_lift,
			       p->drained) - 1;
#endif
	mutex_unlock(&ili_event_lock);
	mutex_unlock(&ili_probe_lock);
	return n;
}

/* Pause report delivery only. No pin writes, reset or reload on resume. */
static ssize_t command_store(struct kobject *k, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	struct ili_panel *p;
	int ret = 0;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || memchr(buf, 0, count) ||
	    !(sysfs_streq(buf, "identify") || sysfs_streq(buf, "start") ||
	      sysfs_streq(buf, "stop")))
		return -EINVAL;
	mutex_lock(&ili_probe_lock);
	mutex_lock(&ili_event_lock);
	p = ili_main;
	if (!p)
		ret = ili_error ?: -ENODEV;
	else if (p->blocked)
		ret = -EIO;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	else if (p->sleeping)
		ret = -EBUSY;
#endif
	else if (sysfs_streq(buf, "stop")) {
		if (!p->paused)
			ili_epoch++;
		p->paused = true;
		ili_release(p);
	} else if (sysfs_streq(buf, "start")) {
		if (p->paused)
			ili_epoch++;
		p->paused = false;
	}
	mutex_unlock(&ili_event_lock);
	mutex_unlock(&ili_probe_lock);
	return ret ? ret : (ssize_t)count;
}

static struct kobj_attribute state_attr = __ATTR(state, 0400, state_show, NULL);
static struct kobj_attribute command_attr =
	__ATTR(command, 0200, NULL, command_store);
static struct attribute *ili_attrs[] = {
	&state_attr.attr, &command_attr.attr, NULL,
};
static const struct attribute_group ili_group = {
	.name = "bl8000_touch",
	.attrs = ili_attrs,
};

static const struct of_device_id ili_match[] = {
	{ .compatible = "tchip,ilitek" },
	{}
};
MODULE_DEVICE_TABLE(of, ili_match);

static struct spi_driver ili_driver = {
	.driver = {
		.name = "bl8000-ili",
		.of_match_table = ili_match,
	},
	.probe = ili_probe,
};
static int __init ili_init(void)
{
	int ret = spi_register_driver(&ili_driver);

	if (ret)
		return ret;
	ret = sysfs_create_group(kernel_kobj, &ili_group);
	if (ret)
		pr_warn("BL8000: Ilitek diagnostics unavailable (%d)\n", ret);
	return 0;
}
device_initcall(ili_init);

MODULE_FIRMWARE(ILI_FIRMWARE);

MODULE_LICENSE("GPL");

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/* This is the GPIO bank verified by the passive SPI1/DT inspector.
 * GPIO25 is shared with the panel. Read direction and output latch,
 * never assume that a high input proves retention of either supply.
 */
static int ili_retained_lines(struct ili_panel *p)
{
	static const struct {
		u16 reg;
		u32 mask, value;
	} pins[] = {
		{ 0x310, GENMASK(27, 24), 0 }, /* IRQ14 */
		{ 0x330, GENMASK(7, 4), 0 },   /* RESET25 */
		{ 0x3d0, GENMASK(27, 24), 0 }, /* AVDD110 */
		{ 0x000, BIT(14) | BIT(25), BIT(25) },
		{ 0x100, BIT(25), BIT(25) },
		{ 0x030, BIT(14), BIT(14) },
		{ 0x130, BIT(14), BIT(14) },
		{ 0x460, GENMASK(31, 24), 0x11000000 },
		{ 0x470, GENMASK(7, 0), 0x11 },
	};
	struct spi_controller *ctlr = p->spi->controller;
	struct regmap *map = bl8000_touch_gpio_map();
	unsigned int i, value;
	unsigned long flags;
	bool running;
	int ret;

	if (IS_ERR_OR_NULL(map) || ili_pid != 0x78071c05 ||
	    ili_verified != 0x16200 || p->irq <= 0 || p->tx[0] != 0x83 ||
	    !ctlr || !ctlr->queued)
		return -ENOLINK;
	/* The SPI parent may have failed its queue restart in device PM.
	 * Never submit a drain or enable a report IRQ against a stopped bus.
	 */
	spin_lock_irqsave(&ctlr->queue_lock, flags);
	running = ctlr->running;
	spin_unlock_irqrestore(&ctlr->queue_lock, flags);
	if (!running)
		return -ESHUTDOWN;
	for (i = 0; i < ARRAY_SIZE(pins); i++) {
		ret = regmap_read(map, pins[i].reg, &value);
		if (ret)
			return ret;
		if (value == U32_MAX || (value & pins[i].mask) != pins[i].value)
			return -ESTALE;
	}
	return 0;
}

/* This client is not a wake source. Stop new reports, release existing
 * slots, then drain the ONESHOT thread before spi_master_suspend().
 * A previously paused input client stays paused. A faulted IRQ keeps
 * its own disable depth and is never enabled by the PM path.
 */
int bl8000_touch_suspend(bool *active)
{
	struct ili_panel *p;
	int ret = 0;

	*active = false;
	mutex_lock(&ili_probe_lock);
	mutex_lock(&ili_event_lock);
	p = ili_main;
	if (!p || p->blocked)
		goto out;
	if (p->sleeping) {
		ret = -EBUSY;
		goto out;
	}
	ret = ili_retained_lines(p);
	if (ret)
		goto out;
	p->sleeping = true;
	if (p->active)
		p->wait_lift = true;
	ili_epoch++;
	ili_release(p);
	mutex_unlock(&ili_event_lock);
	disable_irq(p->irq);
	*active = true;
	mutex_unlock(&ili_probe_lock);
	return 0;
out:
	mutex_unlock(&ili_event_lock);
	mutex_unlock(&ili_probe_lock);
	return ret;
}

/* Falling-edge IRQs can leave a pre-wake report pending, with the line
 * still low. Consume only complete, acknowledged AP43 reports. Do not
 * convert a contact held across wake into a fresh press.
 */
static int ili_drain_sleep(struct ili_panel *p)
{
	struct bl8000_ili_frame frame;
	int i, ret;

	for (i = 0; i <= 4; i++) {
		ret = gpio_get_value_cansleep(p->irq_gpio);
		if (ret < 0)
			return ret;
		if (ret)
			return 0;
		if (i == 4)
			return -EBUSY;
		ret = ili_read_ap43(p);
		if (!ret)
			ret = bl8000_ili_decode_ap43(p->rx + ILI_HEADER,
						    BL8000_ILI_AP43_SIZE,
						    0, &frame);
		if (ret)
			return ret;
		p->drained++;
		p->wait_lift = !!frame.active;
		usleep_range(1000, 1500);
	}
	return -EBUSY;
}

int bl8000_touch_resume(bool retained)
{
	struct ili_panel *p;
	int ret;

	mutex_lock(&ili_probe_lock);
	p = ili_main;
	if (!p || !p->sleeping) {
		mutex_unlock(&ili_probe_lock);
		return -ENODEV;
	}
	/* All SPI devices have resumed. No event lock across SPI/DMA. */
	ret = retained ? ili_retained_lines(p) : -ENOLINK;
	if (!ret)
		ret = ili_drain_sleep(p);
	mutex_lock(&ili_event_lock);
	p->sleeping = false;
	ili_epoch++;
	if (ret) {
		p->last_error = ret;
		p->blocked = true;
	} else {
		p->rate = 0;
		p->window = jiffies;
		p->await_report = true;
	}
	mutex_unlock(&ili_event_lock);
	if (!ret)
		enable_irq(p->irq);
	mutex_unlock(&ili_probe_lock);
	return ret;
}
#endif
