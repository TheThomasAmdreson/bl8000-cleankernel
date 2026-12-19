// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 keypad controller, Blackview BL8000.
 * Factory Image offsets and board wiring: Documentation/bl8000/keypad.rst.
 */

#include <linux/clk.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/string.h>

#define KPD_MEM(n)		(0x04 + 4 * (n))
#define KPD_DEBOUNCE		0x18
#define KPD_DEBOUNCE_MASK	0x3fff
#define KPD_WORDS		5
#define KPD_KEYS		72
#define KPD_WAKE_MS		500

struct mt6877_kpd {
	void __iomem *base;
	struct input_dev *input;
	struct wakeup_source *wake;
	struct tasklet_struct scan;
	int irq;
	bool wake_enabled;
	u16 state[KPD_WORDS];
	u32 keymap[KPD_KEYS];
};

/* Image +0xc87acc, +0xc87f90. BL8000 uses the non-extended matrix. */
static int mt6877_kpd_keymap(struct mt6877_kpd *kpd, struct device_node *np)
{
	const char *map = "mediatek,kpd-hw-init-map";
	unsigned int i;
	u32 count, extended;
	int ret;

	ret = of_property_read_u32(np, "mediatek,kpd-use-extend-type",
				   &extended);
	if (ret)
		return ret;
	if (extended)
		return -EINVAL;

	ret = of_property_read_u32(np, "mediatek,kpd-hw-map-num", &count);
	if (ret)
		return ret;
	if (count != KPD_KEYS ||
	    of_property_count_u32_elems(np, map) != KPD_KEYS)
		return -EINVAL;
	ret = of_property_read_u32_array(np, map, kpd->keymap, KPD_KEYS);
	if (ret)
		return ret;

	for (i = 0; i < KPD_KEYS; i++) {
		u32 code = kpd->keymap[i];

		/* Skip column 8. Power and F1 have separate input devices. */
		if (i % 9 == 8 ||
		    (code != KEY_VOLUMEUP && code != KEY_VOLUMEDOWN)) {
			kpd->keymap[i] = KEY_RESERVED;
			continue;
		}
		if (test_bit(code, kpd->input->keybit))
			return -EINVAL;
		input_set_capability(kpd->input, EV_KEY, code);
	}

	if (!test_bit(KEY_VOLUMEUP, kpd->input->keybit) ||
	    !test_bit(KEY_VOLUMEDOWN, kpd->input->keybit))
		return -EINVAL;
	return 0;
}

/* Image +0xc88370 and +0xc88aa0. Snapshot all five words before reporting. */
static void mt6877_kpd_scan(unsigned long data)
{
	struct mt6877_kpd *kpd = (struct mt6877_kpd *)data;
	u16 state[KPD_WORDS];
	unsigned int i, bit;

	for (i = 0; i < KPD_WORDS; i++)
		state[i] = readw(kpd->base + KPD_MEM(i));
	__pm_wakeup_event(kpd->wake, KPD_WAKE_MS);

	for (i = 0; i < KPD_WORDS; i++) {
		u16 changed = state[i] ^ kpd->state[i];

		if (!changed)
			continue;
		for (bit = 0; bit < 16; bit++) {
			unsigned int scan = i * 16 + bit;
			u16 mask = BIT(bit);
			u32 code;

			if (scan >= KPD_KEYS || !(changed & mask))
				continue;
			code = kpd->keymap[scan];
			if (code == KEY_RESERVED)
				continue;
			input_report_key(kpd->input, code, !(state[i] & mask));
			input_sync(kpd->input);
		}
	}
	memcpy(kpd->state, state, sizeof(state));
	enable_irq(kpd->irq);
}

static irqreturn_t mt6877_kpd_irq(int irq, void *data)
{
	struct mt6877_kpd *kpd = data;

	disable_irq_nosync(irq);
	tasklet_schedule(&kpd->scan);
	return IRQ_HANDLED;
}

static void mt6877_kpd_stop(void *data)
{
	struct mt6877_kpd *kpd = data;

	if (kpd->wake_enabled)
		disable_irq_wake(kpd->irq);
	/* Keep the IRQ masked even if a scan finishes during detach. */
	disable_irq(kpd->irq);
	tasklet_kill(&kpd->scan);
	wakeup_source_unregister(kpd->wake);
}

static void mt6877_kpd_clk_disable(void *data)
{
	clk_disable_unprepare(data);
}

static int mt6877_kpd_probe(struct platform_device *pdev)
{
	/* Image +0x1e224a8, copied by kpd_init_keymap_state. */
	static const u16 released[KPD_WORDS] = {
		0xffff, 0xffff, 0xffff, 0xffff, 0x00ff
	};
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct mt6877_kpd *kpd;
	struct pinctrl *pins;
	struct resource *res;
	const char *name;
	struct clk *clk;
	u32 debounce;
	int ret;

	if (!np || !of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;

	kpd = devm_kzalloc(dev, sizeof(*kpd), GFP_KERNEL);
	if (!kpd)
		return -ENOMEM;
	kpd->input = devm_input_allocate_device(dev);
	if (!kpd->input)
		return -ENOMEM;
	kpd->input->name = "mt6877-kpd";
	kpd->input->id.bustype = BUS_HOST;
	kpd->input->id.vendor = 0x2454;
	kpd->input->id.product = 0x6500;
	kpd->input->id.version = 0x0010;

	ret = mt6877_kpd_keymap(kpd, np);
	if (ret) {
		dev_err(dev, "invalid volume key map (%d)\n", ret);
		return ret;
	}
	ret = of_property_read_u32(np, "mediatek,kpd-key-debounce", &debounce);
	if (ret)
		return ret;
	memcpy(kpd->state, released, sizeof(released));

	/* Image +0xc87d30 asks for kpd-clk. The BL8000 DT calls it kpd. */
	name = of_property_match_string(np, "clock-names", "kpd-clk") >= 0 ?
		"kpd-clk" : "kpd";
	clk = devm_clk_get(dev, name);
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	ret = clk_prepare_enable(clk);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6877_kpd_clk_disable, clk);
	if (ret)
		return ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < KPD_DEBOUNCE + sizeof(u16))
		return -EINVAL;
	kpd->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(kpd->base))
		return PTR_ERR(kpd->base);
	kpd->irq = platform_get_irq(pdev, 0);
	if (kpd->irq < 0)
		return kpd->irq;
	if (!kpd->irq)
		return -EINVAL;
	pins = devm_pinctrl_get_select_default(dev);
	if (IS_ERR(pins))
		return PTR_ERR(pins);

	ret = input_register_device(kpd->input);
	if (ret)
		return ret;
	kpd->wake = wakeup_source_register(NULL, "kpd wakelock");
	if (IS_ENABLED(CONFIG_PM_SLEEP) && !kpd->wake)
		return -ENOMEM;
	tasklet_init(&kpd->scan, mt6877_kpd_scan, (unsigned long)kpd);

	/* Image +0xc88dcc. The DT value is a hardware count. */
	writew_relaxed(debounce & KPD_DEBOUNCE_MASK, kpd->base + KPD_DEBOUNCE);
	mb();
	ret = devm_request_irq(dev, kpd->irq, mt6877_kpd_irq, 0,
			       kpd->input->name, kpd);
	if (ret) {
		wakeup_source_unregister(kpd->wake);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, mt6877_kpd_stop, kpd);
	if (ret)
		return ret;
	ret = enable_irq_wake(kpd->irq);
	if (ret)
		dev_warn(dev, "cannot enable keypad IRQ wake (%d)\n", ret);
	else
		kpd->wake_enabled = true;
	return 0;
}

static const struct of_device_id mt6877_kpd_of_match[] = {
	{ .compatible = "mediatek,kp" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6877_kpd_of_match);

static struct platform_driver mt6877_kpd_driver = {
	.driver = {
		.name = "mt6877-kpd",
		.of_match_table = mt6877_kpd_of_match,
	},
	.probe = mt6877_kpd_probe,
};
module_platform_driver(mt6877_kpd_driver);

MODULE_DESCRIPTION("MediaTek MT6877 keypad volume keys for Blackview BL8000");
MODULE_LICENSE("GPL");
