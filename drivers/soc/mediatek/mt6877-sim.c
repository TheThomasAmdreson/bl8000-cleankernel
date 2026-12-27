// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 MD1 SIM wiring and read-only diagnostics. Keep the static
 * modem-facing description separate from electrical observations.
 * No CCCI registration or access to cards here.
 */
#include <linux/capability.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_gpio.h>
#include <linux/of_platform.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/mt6877-sim.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>

#define SIM_MAP			"/gpio_usage_mapping"
#define SIM_PIO			"/pinctrl"
#define SIM_PMIC		"/pwrap@10026000/mt6359-pmic"
#define SIM_GPIO_BANK		"/gpio@10005000"
#define SIM_HOTPLUG		"GPIO_SIM1_HOT_PLUG"
#define SIM_HOTPLUG_PIN		176
#define SIM_NAME_MAX		64
#define SIM_GPIO_DIR		0x050
#define SIM_GPIO_MODE		0x460

/* These negative values are from the firmware interface, not errno. */
#define SIM_RPC_PARAM		(-2)
#define SIM_RPC_GPIO_FAIL	(-5)
#define SIM_QUERY_NAME		(-11)
#define SIM_QUERY_TYPE		(-12)
#define SIM_QUERY_NULL		(-13)

struct sim_pin {
	const char *name;
	unsigned int md_pin;
};

/* DT overlay fragment 34. Names occur together in md1rom at file
 * offsets +0x1905124 and +0x1905254..+0x19052a4 in md1img.img.
 */
static const struct sim_pin sim_pins[] = {
	{ "GPIO_SIM2_SIO", 170 },
	{ "GPIO_SIM2_SCLK", 171 },
	{ "GPIO_SIM2_SRST", 172 },
	{ "GPIO_SIM1_SRST", 173 },
	{ "GPIO_SIM1_SCLK", 174 },
	{ "GPIO_SIM1_SIO", 175 },
	{ SIM_HOTPLUG, SIM_HOTPLUG_PIN },
};

static const char * const sim_names[] = {
	"MD1_SIM1_HOT_PLUG_EINT",
	"MD1_SIM2_HOT_PLUG_EINT",
};

static struct {
	int error;
	int attr[ARRAY_SIZE(sim_names)][MT6877_SIM_EINT_COUNT];
} sim_board __ro_after_init = { .error = -EPROBE_DEFER };

static bool sim_compatible(struct device_node *np, const char *compat)
{
	return np && of_device_is_available(np) &&
	       of_device_is_compatible(np, compat);
}

static bool sim_mmio(struct device_node *np, resource_size_t address)
{
	struct resource res;

	return np && !of_address_to_resource(np, 0, &res) &&
	       res.start == address && resource_size(&res) == 0x1000;
}

static bool sim_pin_matches(struct device_node *map, struct device_node *pio,
			    const struct sim_pin *pin)
{
	struct of_phandle_args line;
	bool ok;

	if (of_property_count_u32_elems(map, pin->name) != 3 ||
	    of_parse_phandle_with_args(map, pin->name, "#gpio-cells", 0,
					&line))
		return false;
	ok = line.np == pio && line.args_count == 2 &&
	     line.args[0] == pin->md_pin && !line.args[1];
	of_node_put(line.np);
	return ok;
}

static bool sim_gpio_bank(struct device_node *bank, struct device_node *pio)
{
	struct device_node *first;
	bool ok;

	if (!sim_compatible(pio, "mediatek,mt6877-pinctrl") ||
	    !sim_compatible(bank, "mediatek,gpio") ||
	    !of_device_is_compatible(bank, "syscon") ||
	    !sim_mmio(bank, 0x10005000))
		return false;
	first = of_parse_phandle(pio, "reg_bases", 0);
	ok = first == bank;
	of_node_put(first);
	return ok;
}

static int __init sim_check_pins(void)
{
	struct device_node *map = of_find_node_by_path(SIM_MAP);
	struct device_node *pio = of_find_node_by_path(SIM_PIO);
	struct device_node *bank = of_find_node_by_path(SIM_GPIO_BANK);
	const char *init = "gpio_init_default";
	unsigned int i;
	u32 id, mode;
	int ret = -EINVAL;

	if (!sim_compatible(map, "mediatek,gpio_usage_mapping") ||
	    !sim_gpio_bank(bank, pio) ||
	    of_find_property(map, "GPIO_SIM2_HOT_PLUG", NULL) ||
	    of_property_count_u32_elems(bank, init) != 209 * 7)
		goto out;
	for (i = 0; i < ARRAY_SIZE(sim_pins); i++) {
		const struct sim_pin *pin = &sim_pins[i];
		unsigned int index = 7 * pin->md_pin;

		/* LK +0x21bc..+0x2296 reads seven cells per pin. */
		if (!sim_pin_matches(map, pio, pin) ||
		    of_property_read_u32_index(bank, init, index, &id) ||
		    of_property_read_u32_index(bank, init, index + 1, &mode) ||
		    id != pin->md_pin || mode != 1)
			goto out;
	}
	ret = 0;
out:
	of_node_put(bank);
	of_node_put(pio);
	of_node_put(map);
	return ret;
}

/* get_dtsi_eint_node, Image +0x913ce4..+0x9140b0. The board overlay
 * populates only the first socket. Both names exist in the base DT.
 * Treat the MD pair as data, never as a GIC interrupt specifier.
 */
static int __init sim_cache_eint(void)
{
	static const struct {
		const char *name;
		u32 first, second;
	} properties[] = {
		{ "interrupts", 0, IRQ_TYPE_LEVEL_LOW },
		{ "debounce", 0, 100000 },
		{ "sockettype", 0, 0 },
		{ "dedicated", 0, 0 },
		{ "src_pin", 0, 1 },
	};
	struct device_node *one = of_find_node_by_path("/md1_sim1_hot_plug_eint");
	struct device_node *two = of_find_node_by_path("/md1_sim2_hot_plug_eint");
	int *attr = sim_board.attr[0];
	u32 cells[ARRAY_SIZE(properties)][2];
	int ret = -EINVAL;
	unsigned int i;

	if (!sim_compatible(one, "mediatek,md1_sim1_hot_plug_eint-eint") ||
	    !two || of_find_property(two, "compatible", NULL) ||
	    of_find_property(two, "interrupts-extended", NULL) ||
	    of_find_property(one, "interrupts-extended", NULL))
		goto out;
	for (i = 0; i < ARRAY_SIZE(properties); i++) {
		const char *key = properties[i].name;

		if (of_find_property(two, key, NULL) ||
		    of_property_count_u32_elems(one, key) != 2 ||
		    of_property_read_u32_array(one, key, cells[i], 2) ||
		    cells[i][0] != properties[i].first ||
		    cells[i][1] != properties[i].second)
			goto out;
	}
	attr[MT6877_SIM_EINT_NUMBER] = cells[0][0];
	attr[MT6877_SIM_EINT_DEBOUNCE_MS] = cells[1][1] / 1000;
	attr[MT6877_SIM_EINT_POLARITY] = !!(cells[0][1] & 5);
	attr[MT6877_SIM_EINT_SENSITIVITY] = !!(cells[0][1] & 3);
	attr[MT6877_SIM_EINT_SOCKET] = cells[2][1];
	attr[MT6877_SIM_EINT_DEDICATED] = cells[3][1];
	attr[MT6877_SIM_EINT_SOURCE] = cells[4][1];
	for (i = 0; i < MT6877_SIM_EINT_COUNT; i++)
		sim_board.attr[1][i] = SIM_QUERY_TYPE;
	ret = 0;
out:
	of_node_put(two);
	of_node_put(one);
	return ret;
}

/* Length comes from the enclosing wire packet. Allow zero padding,
 * but not an ambiguous prefix or a second name after an embedded NUL.
 */
static bool sim_name_equal(const char *name, unsigned int len, const char *key)
{
	size_t n = strlen(key);

	return len >= n && !memcmp(name, key, n) &&
	       !memchr_inv(name + n, 0, len - n);
}

int mt6877_sim_eint_attr(const char *name, unsigned int len,
			  unsigned int type, int *value)
{
	unsigned int i;
	int v;

	if (!name || !value)
		return SIM_QUERY_NULL;
	if (type >= MT6877_SIM_EINT_COUNT)
		return SIM_QUERY_TYPE;
	if (!len || len > SIM_NAME_MAX)
		return SIM_RPC_PARAM;
	if (smp_load_acquire(&sim_board.error))
		return SIM_QUERY_NAME;
	for (i = 0; i < ARRAY_SIZE(sim_names); i++) {
		if (!sim_name_equal(name, len, sim_names[i]))
			continue;
		v = sim_board.attr[i][type];
		/* +0x91413c..+0x914280: a negative entry is not returned
		 * as a successful value, even with a matching node name.
		 */
		if (v < 0)
			break;
		*value = v;
		return 0;
	}
	return SIM_QUERY_NAME;
}

int mt6877_sim_gpio(const char *name, unsigned int len, int *gpio)
{
	unsigned int i;

	if (!name || !gpio || !len || len > SIM_NAME_MAX)
		return SIM_RPC_PARAM;
	if (smp_load_acquire(&sim_board.error))
		return SIM_RPC_GPIO_FAIL;
	for (i = 0; i < ARRAY_SIZE(sim_pins); i++) {
		if (!sim_name_equal(name, len, sim_pins[i].name))
			continue;
		*gpio = sim_pins[i].md_pin;
		return 0;
	}
	return SIM_RPC_GPIO_FAIL;
}

/* MT6877 mode table +0x1957cb8 and direction table +0x1957ed4.
 * Only the board's modem hot-plug mode is admitted. Never request
 * this GPIO: gpio_request_enable would change its mux.
 */
static int sim_input_mode(struct regmap *map)
{
	unsigned int mode, dir;
	int ret;

	ret = regmap_read(map, SIM_GPIO_MODE, &mode);
	if (ret)
		return ret;
	ret = regmap_read(map, SIM_GPIO_DIR, &dir);
	if (ret)
		return ret;
	return (mode & 0xf) == 1 && !(dir & BIT(16)) ? 0 : -ENOLINK;
}

static int sim_sample_pin(struct device *dev, struct device_node *mapping,
			   struct device_node *bank, int *level)
{
	struct gpio_desc *desc;
	struct gpio_chip *chip;
	struct regmap *map;
	enum of_gpio_flags flags = 0;
	int gpio, value, ret;

	if (!dev->driver || !device_is_registered(dev) ||
	    !sim_gpio_bank(bank, dev->of_node) ||
	    !sim_compatible(mapping, "mediatek,gpio_usage_mapping"))
		return -ENODEV;
	gpio = of_get_named_gpio_flags(mapping, SIM_HOTPLUG, 0, &flags);
	if (gpio < 0)
		return gpio;
	desc = gpio_to_desc(gpio);
	chip = desc ? gpiod_to_chip(desc) : NULL;
	if (!chip || flags || chip->parent != dev ||
	    chip->of_node != dev->of_node || !chip->get ||
	    chip->ngpio <= SIM_HOTPLUG_PIN ||
	    chip->base + SIM_HOTPLUG_PIN != gpio)
		return -ENODEV;
	map = syscon_node_to_regmap(bank);
	if (IS_ERR(map))
		return PTR_ERR(map);
	ret = sim_input_mode(map);
	if (ret)
		return ret;
	value = gpiod_get_raw_value_cansleep(desc);
	if (value < 0)
		return value;
	ret = sim_input_mode(map);
	if (!ret)
		*level = value;
	return ret;
}

static int sim_hotplug(int *level)
{
	struct device_node *pio = of_find_node_by_path(SIM_PIO);
	struct device_node *mapping = of_find_node_by_path(SIM_MAP);
	struct device_node *bank = of_find_node_by_path(SIM_GPIO_BANK);
	struct platform_device *pdev;
	int ret = -ENODEV;

	pdev = pio ? of_find_device_by_node(pio) : NULL;
	if (pdev) {
		ret = -EBUSY;
		if (device_trylock(&pdev->dev)) {
			ret = sim_sample_pin(&pdev->dev, mapping, bank, level);
			device_unlock(&pdev->dev);
		}
		put_device(&pdev->dev);
	}
	of_node_put(bank);
	of_node_put(mapping);
	of_node_put(pio);
	return ret;
}

int mt6877_sim_hotplug_raw(int *level)
{
	int ret = smp_load_acquire(&sim_board.error);

	if (!level)
		return -EINVAL;
	if (ret)
		return ret;
	if (!mutex_trylock(&system_transition_mutex))
		return -EBUSY;
	ret = sim_hotplug(level);
	mutex_unlock(&system_transition_mutex);
	return ret;
}

struct sim_supply {
	const char *node;
	const char *name;
	u16 enable, status, selector;
};

/* Factory regulator rows 10 and 40, +0x1d11458 and +0x1d15aa8.
 * The requested enable and the DA state can legitimately differ.
 */
static const struct sim_supply supplies[] = {
	{ "ldo_vsim1", "vsim1", 0x1cd0, 0x1cd4, 0x1fa2 },
	{ "ldo_vsim2", "vsim2", 0x1ce2, 0x1ce6, 0x1fa6 },
};

struct sim_reading {
	int enabled, on, set_uv, error;
};

static bool sim_supply_matches(struct device_node *regs,
			       const struct sim_supply *supply)
{
	struct device_node *node = of_get_child_by_name(regs, supply->node);
	const char *name;
	u32 lo, hi;
	bool ok;

	ok = node && of_device_is_available(node) &&
	     !of_property_read_string(node, "regulator-name", &name) &&
	     !strcmp(name, supply->name) &&
	     !of_property_read_u32(node, "regulator-min-microvolt", &lo) &&
	     !of_property_read_u32(node, "regulator-max-microvolt", &hi) &&
	     lo == 1700000 && hi == 3100000;
	of_node_put(node);
	return ok;
}

static int sim_supply_read(struct regmap *map, const struct sim_supply *rail,
			    struct sim_reading *out)
{
	/* Sparse selector tables +0x1961ce0 and +0x1962308. */
	static const int uv[16] = {
		[3] = 1700000, [4] = 1800000, [8] = 2700000,
		[11] = 3000000, [12] = 3100000,
	};
	unsigned int en, status, selector, i;
	int ret, first = -1;

	/* Reject a visible transition instead of combining samples. This
	 * is not a hardware latch and cannot rule out a shorter change.
	 */
	for (i = 0; i < 2; i++) {
		int sample;

		ret = regmap_read(map, rail->enable, &en);
		if (!ret)
			ret = regmap_read(map, rail->status, &status);
		if (!ret)
			ret = regmap_read(map, rail->selector, &selector);
		if (ret)
			return ret;
		if (en == 0xffff || status == 0xffff || selector == 0xffff)
			return -EIO;
		sample = (en & 1) | ((status & 1) << 1) | (selector & 0xf00);
		if (i && first != sample)
			return -EAGAIN;
		first = sample;
	}
	out->enabled = first & 1;
	out->on = (first >> 1) & 1;
	out->set_uv = uv[first >> 8] ?: -1;
	return 0;
}

static int sim_pmic_read(struct device *dev, struct sim_reading *out)
{
	struct device_node *np = dev->of_node;
	struct device_node *regs;
	struct regmap *map;
	unsigned int i, hw;
	int ret;

	if (!dev->driver || !device_is_registered(dev) ||
	    !sim_compatible(np, "mediatek,mt6359-pmic") ||
	    !sim_compatible(np->parent, "mediatek,mt6877-pwrap") ||
	    !sim_mmio(np->parent, 0x10026000))
		return -ENODEV;
	map = dev_get_regmap(dev, "pmic_ipi");
	if (!map)
		return -ENODEV;
	ret = regmap_read(map, 0x0008, &hw);
	if (ret || (hw & 0xff00) != 0x5900)
		return ret ?: -ENODEV;
	regs = of_get_child_by_name(np, "mt6359regulator");
	if (!sim_compatible(regs, "mediatek,mt6359p-regulator")) {
		of_node_put(regs);
		return -ENODEV;
	}
	for (i = 0; i < ARRAY_SIZE(supplies); i++)
		out[i].error = sim_supply_matches(regs, &supplies[i]) ?
			sim_supply_read(map, &supplies[i], &out[i]) : -ENODEV;
	of_node_put(regs);
	return 0;
}

static int sim_supplies(struct sim_reading *out)
{
	struct device_node *np = of_find_node_by_path(SIM_PMIC);
	struct platform_device *pdev;
	int ret = -ENODEV;

	pdev = np ? of_find_device_by_node(np) : NULL;
	if (pdev) {
		ret = -EBUSY;
		if (device_trylock(&pdev->dev)) {
			ret = sim_pmic_read(&pdev->dev, out);
			device_unlock(&pdev->dev);
		}
		put_device(&pdev->dev);
	}
	of_node_put(np);
	return ret;
}

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	struct sim_reading rail[ARRAY_SIZE(supplies)];
	int board, raw = -1, pin, ret;
	unsigned int i;
	ssize_t n;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	for (i = 0; i < ARRAY_SIZE(rail); i++)
		rail[i] = (struct sim_reading) {
			.enabled = -1, .on = -1, .set_uv = -1, .error = -ENODATA,
		};
	board = smp_load_acquire(&sim_board.error);
	ret = board;
	if (!ret) {
		ret = -EBUSY;
		if (mutex_trylock(&system_transition_mutex)) {
			pin = sim_hotplug(&raw);
			ret = sim_supplies(rail);
			mutex_unlock(&system_transition_mutex);
		} else {
			pin = -EBUSY;
		}
	} else {
		pin = board;
	}
	n = scnprintf(buf, PAGE_SIZE,
		      "board=%u board_error=%d sim1_eint=%d sim2_eint=%d "
		      "hotplug_raw=%d hotplug_error=%d "
		      "sim1_present=unknown sim2_present=unknown",
		      !board, board, board ? -1 : 1, board ? -1 : 0,
		      raw, pin);
	for (i = 0; i < ARRAY_SIZE(rail); i++)
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       " vsim%u_enable=%d vsim%u_on=%d vsim%u_set_uv=%d vsim%u_error=%d",
			       i + 1, rail[i].enabled, i + 1, rail[i].on,
			       i + 1, rail[i].set_uv, i + 1, ret ?: rail[i].error);
	n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
	return n;
}

static struct kobj_attribute sim_state = __ATTR(state, 0400, state_show, NULL);
static struct attribute *sim_attrs[] = {
	&sim_state.attr,
	NULL,
};
static const struct attribute_group sim_group = {
	.name = "bl8000_sim",
	.attrs = sim_attrs,
};

static int __init mt6877_sim_init(void)
{
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	ret = sim_check_pins();
	if (!ret)
		ret = sim_cache_eint();
	/* No pin or PMIC I/O at startup. Failed validation remains visible
	 * through the same diagnostic endpoint, with active reads blocked.
	 */
	smp_store_release(&sim_board.error, ret);
	if (ret)
		pr_warn("BL8000 SIM wiring rejected (%d)\n", ret);
	return sysfs_create_group(kernel_kobj, &sim_group);
}
subsys_initcall(mt6877_sim_init);

MODULE_DESCRIPTION("BL8000 read-only MD1 SIM wiring and rail observations");
MODULE_LICENSE("GPL v2");
