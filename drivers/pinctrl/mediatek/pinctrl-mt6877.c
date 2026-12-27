// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 Image +0x60e998..+0x611b70, tables +0x1955dc8..+0x195ae68.
 * One group per pin, with a sparse bitmap of valid mux functions.
 */
#include <linux/bitops.h>
#include <linux/gpio.h>
#include <linux/gpio/driver.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/pinctrl/pinconf.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include "../core.h"
#include "../pinconf.h"
#include "../pinctrl-utils.h"
#include "mtk-eint.h"
#include <linux/irq.h>

enum mt6877_field {
	MT6877_MODE = 0, MT6877_DIR, MT6877_DI, MT6877_DO, MT6877_SR,
	MT6877_SMT, MT6877_PD, MT6877_PU, MT6877_DRV = 12, MT6877_PUPD,
	MT6877_R0, MT6877_R1, MT6877_IES, MT6877_EH = 19,
};

struct mt6877_range {
	u16 first, last;
	u8 bank;
	u16 offset;
	u8 stride, bit, width, fixed;
};

struct mt6877_fields {
	const struct mt6877_range *ranges;
	unsigned int count;
};

struct mt6877_pin {
	const char *name;
	u8 functions;
	s16 eint_mode, eint;
	s8 enhanced_mode;
};

#include "mt6877-fields.h"

#define MT6877_NR_PINS	ARRAY_SIZE(mt6877_pins)
#define MT6877_BANKS	9
#define PUPD_R1R0	100
#define MODE_WE		BIT(3)

struct mt6877_ctrl {
	struct pinctrl_desc desc;
	struct pinctrl_pin_desc pins[MT6877_NR_PINS];
	const char *groups[MT6877_NR_PINS];
	struct gpio_chip gpio;
	struct mtk_eint eint;
	void __iomem *base[MT6877_BANKS];
	resource_size_t size[MT6877_BANKS];
	raw_spinlock_t lock;
};

struct pin_field {
	void __iomem *addr;
	unsigned int shift, mask;
};

/* +0x60ec9c. The shared fields use the first bit for all members.
 * Every MT6877 field is contained within a single 32-bit register.
 */
static int mtk_hw_pin_field_get(struct mt6877_ctrl *ctl, unsigned int pin,
				enum mt6877_field field, struct pin_field *f)
{
	const struct mt6877_fields *t = &mt6877_fields[field];
	unsigned int lo = 0, hi = t->count;

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;
		const struct mt6877_range *r = &t->ranges[mid];
		unsigned int bit, offset;

		if (pin < r->first) {
			hi = mid;
			continue;
		}
		if (pin > r->last) {
			lo = mid + 1;
			continue;
		}
		bit = r->bit;
		if (!r->fixed)
			bit += (pin - r->first) * r->width;
		offset = r->offset + (bit / 32) * r->stride;
		f->shift = bit % 32;
		if (r->bank >= MT6877_BANKS || f->shift + r->width > 32 ||
		    offset + 16 > ctl->size[r->bank])
			return -ERANGE;
		f->addr = ctl->base[r->bank] + offset;
		f->mask = BIT(r->width) - 1;
		return 0;
	}
	return -ENOTSUPP;
}

static int mtk_hw_get_value(struct mt6877_ctrl *ctl, unsigned int pin,
			    enum mt6877_field field)
{
	struct pin_field f;
	int ret = mtk_hw_pin_field_get(ctl, pin, field, &f);

	if (ret)
		return ret;
	return (readl(f.addr) >> f.shift) & f.mask;
}

/* +0x60eb98..+0x60ec98: SET at +4, CLR at +8. Mode has a single
 * masked write at +12, with the upper bit of its nibble set.
 */
static int mtk_hw_set_value(struct mt6877_ctrl *ctl, unsigned int pin,
			    enum mt6877_field field, unsigned int value)
{
	struct pin_field f;
	unsigned int reset;
	int ret = mtk_hw_pin_field_get(ctl, pin, field, &f);

	if (ret)
		return ret;
	if (value > f.mask)
		return -EINVAL;
	if (field == MT6877_MODE) {
		writel((value | MODE_WE) << f.shift, f.addr + 12);
		return 0;
	}
	reset = f.mask ^ value;
	if (value)
		writel(value << f.shift, f.addr + 4);
	if (reset)
		writel(reset << f.shift, f.addr + 8);
	return 0;
}

static int mt6877_mux(struct mt6877_ctrl *ctl, unsigned int pin, unsigned int mode)
{
	const struct mt6877_pin *p;
	unsigned long flags;
	int ret, drive;

	if (pin >= MT6877_NR_PINS || mode > 7)
		return -EINVAL;
	p = &mt6877_pins[pin];
	if (!(p->functions & BIT(mode)))
		return -EINVAL;
	raw_spin_lock_irqsave(&ctl->lock, flags);
	ret = mtk_hw_set_value(ctl, pin, MT6877_MODE, mode);
	if (!ret && p->enhanced_mode >= 0) {
		/* +0x60ef70..+0x60f00c. Preserve drive strength while
		 * selecting the enhanced path for the matching bus mux.
		 */
		drive = mtk_hw_get_value(ctl, pin, MT6877_EH);
		if (drive >= 0)
			ret = mtk_hw_set_value(ctl, pin, MT6877_EH,
					       (drive & ~1) | (p->enhanced_mode == mode));
		else
			ret = drive;
	}
	raw_spin_unlock_irqrestore(&ctl->lock, flags);
	return ret;
}

static int mt6877_pull(struct mt6877_ctrl *ctl, unsigned int pin, bool up, u32 arg)
{
	int ret;

	/* +0x60f644. The PU/PD banks and the PUPD/R0/R1 banks are disjoint. */
	if (arg <= 1) {
		ret = mtk_hw_set_value(ctl, pin, MT6877_PU, arg && up);
		if (!ret)
			return mtk_hw_set_value(ctl, pin, MT6877_PD, arg && !up);
		if (ret != -ENOTSUPP)
			return ret;
	}
	/* +0x60f574, branch table +0x19d1e18. 100..103 encode R1:R0. */
	if (arg >= PUPD_R1R0 && arg <= PUPD_R1R0 + 3)
		arg -= PUPD_R1R0;
	else if (arg)
		return -EINVAL;
	ret = mtk_hw_set_value(ctl, pin, MT6877_PUPD, !(up && arg));
	if (!ret)
		ret = mtk_hw_set_value(ctl, pin, MT6877_R0, arg & 1);
	if (!ret)
		ret = mtk_hw_set_value(ctl, pin, MT6877_R1, arg >> 1);
	return ret;
}

static int mt6877_pull_get(struct mt6877_ctrl *ctl, unsigned int pin,
			    enum pin_config_param param)
{
	int up = mtk_hw_get_value(ctl, pin, MT6877_PU);
	int down, r0, r1, value = 1;

	if (up == -ENOTSUPP) {
		down = mtk_hw_get_value(ctl, pin, MT6877_PUPD);
		r0 = mtk_hw_get_value(ctl, pin, MT6877_R0);
		r1 = mtk_hw_get_value(ctl, pin, MT6877_R1);
		if (down < 0 || r0 < 0 || r1 < 0)
			return -ENOTSUPP;
		value = PUPD_R1R0 + (r1 << 1) + r0;
		up = !down;
		if (value == PUPD_R1R0)
			up = down = 0;
	} else {
		down = mtk_hw_get_value(ctl, pin, MT6877_PD);
		if (up < 0 || down < 0 || (up && down))
			return -EINVAL;
	}
	if (param == PIN_CONFIG_BIAS_DISABLE)
		return (up || down) ? -EINVAL : 1;
	if (param == PIN_CONFIG_BIAS_PULL_UP)
		return up ? value : -EINVAL;
	return down ? value : -EINVAL;
}

/* +0x611484: the DT parser passes individual generic pinconf values. */
static int mt6877_config_set(struct pinctrl_dev *pctldev, unsigned int pin,
			      unsigned long *configs, unsigned int count)
{
	struct mt6877_ctrl *ctl = pinctrl_dev_get_drvdata(pctldev);
	int ret = 0;
	unsigned int i;

	for (i = 0; i < count; i++) {
		enum pin_config_param param = pinconf_to_config_param(configs[i]);
		u32 arg = pinconf_to_config_argument(configs[i]);

		switch (param) {
		case PIN_CONFIG_BIAS_DISABLE:
			ret = mt6877_pull(ctl, pin, false, 0);
			break;
		case PIN_CONFIG_BIAS_PULL_UP:
		case PIN_CONFIG_BIAS_PULL_DOWN:
			ret = mt6877_pull(ctl, pin, param == PIN_CONFIG_BIAS_PULL_UP, arg);
			break;
		case PIN_CONFIG_DRIVE_STRENGTH:
			ret = mtk_hw_set_value(ctl, pin, MT6877_DRV, arg);
			break;
		case PIN_CONFIG_INPUT_ENABLE:
			ret = mtk_hw_set_value(ctl, pin, MT6877_IES, !!arg);
			if (!ret)
				ret = mtk_hw_set_value(ctl, pin, MT6877_DIR, 0);
			break;
		case PIN_CONFIG_INPUT_SCHMITT:
		case PIN_CONFIG_INPUT_SCHMITT_ENABLE:
			ret = mtk_hw_set_value(ctl, pin, MT6877_DIR, !arg);
			if (!ret)
				ret = mtk_hw_set_value(ctl, pin, MT6877_SMT, !!arg);
			break;
		case PIN_CONFIG_OUTPUT_ENABLE:
			ret = mtk_hw_set_value(ctl, pin, MT6877_SMT, 0);
			if (ret == -ENOTSUPP)
				ret = mtk_hw_set_value(ctl, pin, MT6877_DIR, 1);
			break;
		case PIN_CONFIG_OUTPUT:
			ret = mtk_hw_set_value(ctl, pin, MT6877_DIR, 1);
			if (!ret)
				ret = mtk_hw_set_value(ctl, pin, MT6877_DO, !!arg);
			break;
		case PIN_CONFIG_SLEW_RATE:
			ret = mtk_hw_set_value(ctl, pin, MT6877_SR, !!arg);
			break;
		default:
			return -ENOTSUPP;
		}
		if (ret)
			return ret;
	}
	return 0;
}

static int mt6877_config_get(struct pinctrl_dev *pctldev, unsigned int pin,
			      unsigned long *config)
{
	struct mt6877_ctrl *ctl = pinctrl_dev_get_drvdata(pctldev);
	enum pin_config_param param = pinconf_to_config_param(*config);
	int v;

	switch (param) {
	case PIN_CONFIG_BIAS_DISABLE:
	case PIN_CONFIG_BIAS_PULL_UP:
	case PIN_CONFIG_BIAS_PULL_DOWN:
		v = mt6877_pull_get(ctl, pin, param);
		break;
	case PIN_CONFIG_INPUT_ENABLE:
		v = mtk_hw_get_value(ctl, pin, MT6877_IES);
		break;
	case PIN_CONFIG_INPUT_SCHMITT:
	case PIN_CONFIG_INPUT_SCHMITT_ENABLE:
		v = mtk_hw_get_value(ctl, pin, MT6877_SMT);
		break;
	case PIN_CONFIG_OUTPUT_ENABLE:
		v = mtk_hw_get_value(ctl, pin, MT6877_DIR);
		break;
	case PIN_CONFIG_OUTPUT:
		v = mtk_hw_get_value(ctl, pin, MT6877_DO);
		break;
	case PIN_CONFIG_DRIVE_STRENGTH:
		v = mtk_hw_get_value(ctl, pin, MT6877_DRV);
		break;
	case PIN_CONFIG_SLEW_RATE:
		v = mtk_hw_get_value(ctl, pin, MT6877_SR);
		break;
	default:
		return -ENOTSUPP;
	}
	if (v < 0)
		return v;
	*config = pinconf_to_config_packed(param, v);
	return 0;
}

/* Image +0x19d20c0. Function numbers are shared across groups. */
static const char * const function_names[] = {
	"func0", "func1", "func2", "func3", "func4", "func5", "func6", "func7",
};

static int mt6877_dt_node_to_map(struct pinctrl_dev *pctldev,
				 struct device_node *np, struct pinctrl_map **map,
				 unsigned int *num_maps)
{
	struct device_node *child;
	unsigned int reserved = 0, count, n, i;
	unsigned long *configs = NULL;
	int ret = 0;

	*map = NULL;
	*num_maps = 0;
	for_each_child_of_node(np, child) {
		ret = of_property_count_u32_elems(child, "pinmux");
		if (ret <= 0) {
			ret = ret ?: -EINVAL;
			goto fail;
		}
		n = ret;
		count = 0;
		ret = pinconf_generic_parse_dt_config(child, pctldev, &configs, &count);
		if (ret)
			goto fail;
		ret = pinctrl_utils_reserve_map(pctldev, map, &reserved,
					       num_maps, n * (count ? 2 : 1));
		if (ret)
			goto fail;
		for (i = 0; i < n; i++) {
			u32 value, pin, fn;

			ret = of_property_read_u32_index(child, "pinmux", i, &value);
			if (ret)
				goto fail;
			/* +0x610d40..+0x610e20 */
			pin = value >> 8;
			fn = value & 0xf;
			if (pin >= MT6877_NR_PINS || fn >= ARRAY_SIZE(function_names) ||
			    !(mt6877_pins[pin].functions & BIT(fn))) {
				ret = -EINVAL;
				goto fail;
			}
			ret = pinctrl_utils_add_map_mux(pctldev, map, &reserved, num_maps,
							mt6877_pins[pin].name, function_names[fn]);
			if (ret)
				goto fail;
			if (count) {
				ret = pinctrl_utils_add_map_configs(pctldev, map, &reserved,
						num_maps, mt6877_pins[pin].name, configs,
						count, PIN_MAP_TYPE_CONFIGS_GROUP);
				if (ret)
					goto fail;
			}
		}
		kfree(configs);
		configs = NULL;
	}
	return 0;
fail:
	of_node_put(child);
	kfree(configs);
	pinctrl_utils_free_map(pctldev, *map, *num_maps);
	*map = NULL;
	*num_maps = 0;
	return ret;
}

static int mt6877_groups_count(struct pinctrl_dev *dev)
{
	return MT6877_NR_PINS;
}

static const char *mt6877_group_name(struct pinctrl_dev *dev, unsigned int group)
{
	return mt6877_pins[group].name;
}

static int mt6877_group_pins(struct pinctrl_dev *dev, unsigned int group,
			      const unsigned int **pins, unsigned int *count)
{
	struct mt6877_ctrl *ctl = pinctrl_dev_get_drvdata(dev);

	*pins = &ctl->pins[group].number;
	*count = 1;
	return 0;
}

static int mt6877_function_count(struct pinctrl_dev *dev)
{
	return ARRAY_SIZE(function_names);
}

static const char *mt6877_function_name(struct pinctrl_dev *dev, unsigned int fn)
{
	return function_names[fn];
}

static int mt6877_function_groups(struct pinctrl_dev *dev, unsigned int fn,
				   const char * const **groups, unsigned int *count)
{
	struct mt6877_ctrl *ctl = pinctrl_dev_get_drvdata(dev);

	*groups = ctl->groups;
	*count = MT6877_NR_PINS;
	return 0;
}

static int mt6877_select(struct pinctrl_dev *dev, unsigned int fn, unsigned int pin)
{
	return mt6877_mux(pinctrl_dev_get_drvdata(dev), pin, fn);
}

static int mt6877_gpio_request(struct pinctrl_dev *dev,
				struct pinctrl_gpio_range *range, unsigned int pin)
{
	return mt6877_select(dev, 0, pin);
}

static int mt6877_gpio_direction(struct pinctrl_dev *dev,
				  struct pinctrl_gpio_range *range,
				  unsigned int pin, bool input)
{
	return mtk_hw_set_value(pinctrl_dev_get_drvdata(dev), pin, MT6877_DIR, !input);
}

static const struct pinctrl_ops mt6877_pctl_ops = {
	.get_groups_count = mt6877_groups_count,
	.get_group_name = mt6877_group_name,
	.get_group_pins = mt6877_group_pins,
	.dt_node_to_map = mt6877_dt_node_to_map,
	.dt_free_map = pinctrl_utils_free_map,
};

static const struct pinmux_ops mt6877_mux_ops = {
	.get_functions_count = mt6877_function_count,
	.get_function_name = mt6877_function_name,
	.get_function_groups = mt6877_function_groups,
	.set_mux = mt6877_select,
	.gpio_request_enable = mt6877_gpio_request,
	.gpio_set_direction = mt6877_gpio_direction,
};

static const struct pinconf_ops mt6877_conf_ops = {
	.is_generic = true,
	.pin_config_get = mt6877_config_get,
	.pin_config_group_get = mt6877_config_get,
	.pin_config_set = mt6877_config_set,
	.pin_config_group_set = mt6877_config_set,
};

static int mt6877_get_direction(struct gpio_chip *gc, unsigned int pin)
{
	int dir;

	if (!mt6877_pins[pin].functions)
		return 1;
	dir = mtk_hw_get_value(gpiochip_get_data(gc), pin, MT6877_DIR);
	return dir < 0 ? dir : !dir;
}

static int mt6877_gpio_input(struct gpio_chip *gc, unsigned int pin)
{
	return pinctrl_gpio_direction_input(gc->base + pin);
}

static int mt6877_gpio_output(struct gpio_chip *gc, unsigned int pin, int value)
{
	int ret;

	/* +0x611940: preload the output latch before changing direction. */
	ret = mtk_hw_set_value(gpiochip_get_data(gc), pin, MT6877_DO, !!value);
	return ret ?: pinctrl_gpio_direction_output(gc->base + pin);
}

static int mt6877_gpio_get(struct gpio_chip *gc, unsigned int pin)
{
	return mtk_hw_get_value(gpiochip_get_data(gc), pin, MT6877_DI);
}

static void mt6877_gpio_set(struct gpio_chip *gc, unsigned int pin, int value)
{
	mtk_hw_set_value(gpiochip_get_data(gc), pin, MT6877_DO, !!value);
}

static int mt6877_gpio_to_irq(struct gpio_chip *gc, unsigned int pin)
{
	struct mt6877_ctrl *ctl = gpiochip_get_data(gc);
	int hwirq = mt6877_pins[pin].eint;

	if (hwirq < 0 || !ctl->eint.domain)
		return -ENOTSUPP;
	return mtk_eint_find_irq(&ctl->eint, hwirq);
}

static int mt6877_gpio_config(struct gpio_chip *gc, unsigned int pin,
			       unsigned long config)
{
	struct mt6877_ctrl *ctl = gpiochip_get_data(gc);
	int hwirq = mt6877_pins[pin].eint;

	if (pinconf_to_config_param(config) != PIN_CONFIG_INPUT_DEBOUNCE ||
	    hwirq < 0 || !ctl->eint.domain)
		return -ENOTSUPP;
	return mtk_eint_set_debounce(&ctl->eint, hwirq,
				     pinconf_to_config_argument(config));
}

/* +0x60ffc0. The number of the EINT is not the index of the GPIO.
 * The 17 virtual EINT-only entries occupy 209..225.
 */
static int mt6877_find_pin(unsigned long hwirq)
{
	unsigned int i;

	if (hwirq >= mt6877_eint_hw.ap_num)
		return -EINVAL;
	if (mt6877_pins[hwirq].eint == hwirq)
		return hwirq;
	for (i = 0; i < MT6877_NR_PINS; i++)
		if (mt6877_pins[i].eint == hwirq)
			return i;
	return -EINVAL;
}

static int mt6877_eint_gpio(void *data, unsigned long hwirq,
			     unsigned int *num, struct gpio_chip **gc)
{
	struct mt6877_ctrl *ctl = data;
	int pin = mt6877_find_pin(hwirq);

	if (pin < 0)
		return pin;
	*num = pin;
	*gc = &ctl->gpio;
	return 0;
}

static int mt6877_eint_state(void *data, unsigned long hwirq)
{
	int pin = mt6877_find_pin(hwirq);

	return pin < 0 ? pin : mtk_hw_get_value(data, pin, MT6877_DI);
}

static int mt6877_eint_config(void *data, unsigned long hwirq)
{
	struct mt6877_ctrl *ctl = data;
	int ret, pin = mt6877_find_pin(hwirq);

	if (pin < 0)
		return pin;
	if (!mt6877_pins[pin].functions)
		return 0;
	/* +0x6101c0, +0x610290: EINT mux, input, Schmitt if supported. */
	ret = mt6877_mux(ctl, pin, mt6877_pins[pin].eint_mode);
	if (ret)
		return ret;
	ret = mtk_hw_set_value(ctl, pin, MT6877_DIR, 0);
	if (ret)
		return ret;
	ret = mtk_hw_set_value(ctl, pin, MT6877_SMT, 1);
	return ret == -ENOTSUPP ? 0 : ret;
}

static const struct mtk_eint_xt mt6877_xlate = {
	.get_gpio_n = mt6877_eint_gpio,
	.get_gpio_state = mt6877_eint_state,
	.set_gpio_as_eint = mt6877_eint_config,
};

static int mt6877_map(struct device *dev, const char *key, int index,
		       void __iomem **base, resource_size_t *size)
{
	struct device_node *np;
	struct resource r;
	int ret;

	np = of_parse_phandle(dev->of_node, key, index);
	if (!np)
		return -EINVAL;
	ret = of_address_to_resource(np, 0, &r);
	of_node_put(np);
	if (ret)
		return ret;
	*size = resource_size(&r);
	/* These ranges are shared with syscon and I2C. */
	*base = devm_ioremap(dev, r.start, *size);
	return *base ? 0 : -ENOMEM;
}

static void mt6877_eint_release(void *data)
{
	struct mt6877_ctrl *ctl = data;
	struct mtk_eint *eint = &ctl->eint;
	unsigned int i;

	irq_set_chained_handler_and_data(eint->irq, NULL, NULL);
	synchronize_irq(eint->irq);
	for (i = 0; i < eint->hw->ap_num; i++) {
		unsigned int virq = irq_find_mapping(eint->domain, i);

		if (virq)
			irq_dispose_mapping(virq);
	}
	irq_domain_remove(eint->domain);
	eint->domain = NULL;
}

static int mtk_paris_pinctrl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6877_ctrl *ctl;
	struct pinctrl_dev *pctldev;
	struct gpio_chip *gc;
	resource_size_t size;
	unsigned int i;
	int ret;

	ctl = devm_kzalloc(dev, sizeof(*ctl), GFP_KERNEL);
	if (!ctl)
		return -ENOMEM;
	platform_set_drvdata(pdev, ctl);
	raw_spin_lock_init(&ctl->lock);

	/* +0x610908..+0x6109d0. BL8000 supplies nine ordered phandles. */
	for (i = 0; i < MT6877_BANKS; i++) {
		ret = mt6877_map(dev, "reg_bases", i, &ctl->base[i], &ctl->size[i]);
		if (ret)
			return ret;
	}
	ret = mt6877_map(dev, "reg_base_eint", 0, &ctl->eint.base, &size);
	if (ret)
		return ret;
	if (size < 0x720)
		return -EINVAL;
	ctl->eint.irq = platform_get_irq(pdev, 0);
	if (ctl->eint.irq <= 0)
		return ctl->eint.irq ?: -ENXIO;
	ctl->eint.dev = dev;
	ctl->eint.hw = &mt6877_eint_hw;
	ctl->eint.pctl = ctl;
	ctl->eint.gpio_xlate = &mt6877_xlate;

	for (i = 0; i < MT6877_NR_PINS; i++) {
		ctl->pins[i].number = i;
		ctl->pins[i].name = mt6877_pins[i].name;
		ctl->groups[i] = mt6877_pins[i].name;
	}
	ctl->desc.name = dev_name(dev);
	ctl->desc.owner = THIS_MODULE;
	ctl->desc.pins = ctl->pins;
	ctl->desc.npins = MT6877_NR_PINS;
	ctl->desc.pctlops = &mt6877_pctl_ops;
	ctl->desc.pmxops = &mt6877_mux_ops;
	ctl->desc.confops = &mt6877_conf_ops;
	ret = devm_pinctrl_register_and_init(dev, &ctl->desc, ctl, &pctldev);
	if (ret)
		return ret;
	ret = pinctrl_enable(pctldev);
	if (ret)
		return ret;

	gc = &ctl->gpio;
	gc->parent = dev;
	gc->label = dev_name(dev);
	gc->owner = THIS_MODULE;
	gc->base = -1;
	gc->ngpio = MT6877_NR_PINS;
	gc->of_node = dev->of_node;
	gc->of_gpio_n_cells = 2;
	gc->request = gpiochip_generic_request;
	gc->free = gpiochip_generic_free;
	gc->get_direction = mt6877_get_direction;
	gc->direction_input = mt6877_gpio_input;
	gc->direction_output = mt6877_gpio_output;
	gc->get = mt6877_gpio_get;
	gc->set = mt6877_gpio_set;
	gc->to_irq = mt6877_gpio_to_irq;
	gc->set_config = mt6877_gpio_config;

	/* +0x610a5c and +0x610b18. An incomplete EINT is unusable by
	 * GPIO4/5, so avoid publishing it as a working GPIO supplier.
	 */
	ret = mtk_eint_do_init(&ctl->eint);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6877_eint_release, ctl);
	if (ret)
		return ret;
	return devm_gpiochip_add_data(dev, gc, ctl);
}

static int mt6877_eint_suspend(struct device *dev)
{
	struct mt6877_ctrl *ctl = dev_get_drvdata(dev);
	struct mtk_eint *eint = &ctl->eint;
	struct irq_data *parent;
	unsigned long flags;
	u32 usb = 0;
	bool ok;
	int ret;

	if (!IS_ENABLED(CONFIG_BL8000_SYSTEM_SLEEP))
		return mtk_eint_do_suspend(eint);

	/* factory.dts: GIC SPI 256, EINT 122 for both Power and RTC,
	 * EINT 4 for the PMU and 5 for TCPC. Verify the actual bank
	 * masks after .noirq writes. Reading MASK does not clear status.
	 */
	parent = irq_get_irq_data(eint->irq);
	if (!parent || irqd_to_hwirq(parent) != 256 + 32 ||
	    irqd_irq_disabled(parent) || eint->hw->ports < 4 ||
	    eint->hw->ap_num <= 122)
		return -ENODEV;
	if (IS_ENABLED(CONFIG_MFD_MT6360_PMU))
		usb |= BIT(4);
	if (IS_ENABLED(CONFIG_TCPC_MT6360))
		usb |= BIT(5);
	ret = mtk_eint_do_suspend(eint);
	if (ret)
		return ret;
	raw_spin_lock_irqsave(&eint->mask_lock, flags);
	ok = (eint->wake_mask[0] & usb) == usb &&
	     (eint->wake_mask[3] & BIT(26)) &&
	     !(readl(eint->base + eint->regs->mask) & usb) &&
	     !(readl(eint->base + eint->regs->mask + 12) & BIT(26));
	raw_spin_unlock_irqrestore(&eint->mask_lock, flags);
	if (!ok) {
		/* A failed .suspend_noirq has no paired .resume_noirq. */
		mtk_eint_do_resume(eint);
		return -EBUSY;
	}
	return 0;
}

static int mt6877_eint_resume(struct device *dev)
{
	struct mt6877_ctrl *ctl = dev_get_drvdata(dev);

	return mtk_eint_do_resume(&ctl->eint);
}

static const struct dev_pm_ops mt6877_pinctrl_pm = {
	.suspend_noirq = mt6877_eint_suspend,
	.resume_noirq = mt6877_eint_resume,
};

static const struct of_device_id mt6877_pinctrl_of_match[] = {
	{ .compatible = "mediatek,mt6877-pinctrl" },
	{}
};
static struct platform_driver mt6877_pinctrl_driver = {
	.probe = mtk_paris_pinctrl_probe,
	.driver = {
		.name = "mt6877-pinctrl",
		.of_match_table = mt6877_pinctrl_of_match,
		.pm = &mt6877_pinctrl_pm,
		.suppress_bind_attrs = true,
	},
};

static int __init mt6877_pinctrl_init(void)
{
	return platform_driver_register(&mt6877_pinctrl_driver);
}
arch_initcall(mt6877_pinctrl_init);
MODULE_LICENSE("GPL v2");
