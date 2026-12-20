// SPDX-License-Identifier: GPL-2.0-only
/* Passive BL8000 board inspection. No SPI, GPIO, IRQ or pinctrl requests. */
#include <linux/bl8000-spi1.h>
#include <linux/cache.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mfd/syscon.h>
#include <linux/of_address.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "bl8000-scanout.h"

static struct regmap *touch_gpio __ro_after_init;
static const char *touch_stage __ro_after_init = "board";

struct regmap *bl8000_touch_gpio_map(void)
{
	return touch_gpio;
}

static bool __init exact_cell(struct device_node *np, const char *key, u32 want)
{
	u32 v;

	return of_property_count_u32_elems(np, key) == 1 &&
	       !of_property_read_u32(np, key, &v) && v == want;
}

static bool __init matching_node(struct device_node *np, const char *name)
{
	return np && of_device_is_available(np) &&
	       of_device_is_compatible(np, name);
}

static bool __init match_range(struct device_node *np, phys_addr_t base,
			       unsigned int size)
{
	struct resource res;

	return !of_address_to_resource(np, 0, &res) &&
	       resource_type(&res) == IORESOURCE_MEM &&
	       res.start == base && resource_size(&res) == size;
}

/* Compare the provider and its local line index, not a Linux GPIO number. */
static bool __init check_pin(struct device_node *np, const char *property,
			     struct device_node *pio, u32 pin)
{
	struct of_phandle_args spec;
	bool valid;

	if (of_property_count_u32_elems(np, property) != 3 ||
	    of_parse_phandle_with_args(np, property, "#gpio-cells", 0, &spec))
		return false;
	valid = spec.np == pio && spec.args_count == 2 &&
		spec.args[0] == pin && !spec.args[1];
	of_node_put(spec.np);
	return valid;
}

struct touch_state {
	const char *name;
	u32 mux;
};

/* factory.dts:2529-2574,7276-7281. Validate names, links and pinmux cells.
 * Only read the descriptions. In particular, never select GPIO CS low.
 */
static bool __init check_states(struct device_node *touch,
				struct device_node *pio)
{
	static const struct touch_state states[] __initconst = {
		{ "state_gpio_cs_low", 0xb700 },
		{ "state_spi_cs_high", 0xb701 },
		{ "state_spi_cs", 0xb701 },
		{ "state_spi_clk", 0xb601 },
		{ "state_irq_gpio", 0x0e00 },
	};
	unsigned int i;

	if (of_property_count_strings(touch, "pinctrl-names") != 5 ||
	    of_find_property(touch, "pinctrl-5", NULL))
		return false;
	for (i = 0; i < ARRAY_SIZE(states); i++) {
		struct device_node *state, *pins;
		const char *name;
		char prop[20];
		bool valid;

		if (of_property_read_string_index(touch, "pinctrl-names", i,
						  &name) ||
		    strcmp(name, states[i].name))
			return false;
		snprintf(prop, sizeof(prop), "pinctrl-%u", i);
		if (of_property_count_u32_elems(touch, prop) != 1)
			return false;
		state = of_parse_phandle(touch, prop, 0);
		if (!state)
			return false;
		pins = of_get_child_by_name(state, "pins_cmd_dat");
		valid = state->parent == pio && of_node_name_eq(state, name) &&
			of_device_is_available(state) && pins &&
			of_device_is_available(pins) &&
			of_get_child_count(state) == 1 &&
			exact_cell(pins, "pinmux", states[i].mux);
		if (valid && i == 0)
			valid = exact_cell(pins, "slew-rate", 1) &&
				of_property_read_bool(pins, "bias-disable") &&
				of_property_read_bool(pins, "output-low");
		if (valid && i == 1)
			valid = of_property_read_bool(pins, "input-enable") &&
				of_property_read_bool(pins, "bias-pull-up");
		if (valid && i == 4)
			valid = exact_cell(pins, "slew-rate", 0) &&
				of_property_read_bool(pins, "bias-disable");
		of_node_put(pins);
		of_node_put(state);
		if (!valid)
			return false;
	}
	return true;
}

static void __init inspect_touch_tree(void)
{
	struct device_node *spi, *tp, *pio, *gpio, *hct, *bank;
	struct regmap *map;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return;
	spi = of_find_node_by_path("/spi1@11010000");
	tp = of_find_node_by_path("/spi1@11010000/ilitek@0");
	pio = of_find_node_by_path("/pinctrl");
	gpio = of_find_node_by_path("/gpio@10005000");
	hct = of_find_node_by_path("/hct_device");

	touch_stage = "spi1";
	if (!matching_node(spi, "mediatek,mt6765-spi") ||
	    !match_range(spi, 0x11010000, 0x100) ||
	    !exact_cell(spi, "mediatek,pad-select", 0) ||
	    !exact_cell(spi, "#address-cells", 1) ||
	    !exact_cell(spi, "#size-cells", 0))
		goto out;
	touch_stage = "child";
	if (!matching_node(tp, "tchip,ilitek") || tp->parent != spi ||
	    !exact_cell(tp, "reg", 0) ||
	    !exact_cell(tp, "spi-max-frequency", 10000000))
		goto out;
	touch_stage = "pio";
	if (!matching_node(pio, "mediatek,mt6877-pinctrl") ||
	    !of_property_read_bool(pio, "gpio-controller") ||
	    !exact_cell(pio, "#gpio-cells", 2) ||
	    !matching_node(gpio, "mediatek,gpio") ||
	    !of_device_is_compatible(gpio, "syscon") ||
	    !match_range(gpio, 0x10005000, SZ_4K) ||
	    of_property_read_bool(gpio, "big-endian") ||
	    (of_find_property(gpio, "reg-io-width", NULL) &&
	     !exact_cell(gpio, "reg-io-width", 4)) ||
	    of_find_property(gpio, "clocks", NULL) ||
	    of_find_property(gpio, "hwlocks", NULL))
		goto out;
	bank = of_parse_phandle(pio, "reg_bases", 0);
	if (bank != gpio) {
		of_node_put(bank);
		goto out;
	}
	of_node_put(bank);

	touch_stage = "lines";
	if (!check_pin(tp, "touch,irq-gpio", pio, 14) ||
	    !check_pin(tp, "touch,reset-gpio", pio, 25) ||
	    !check_pin(tp, "touch,avdd-gpio", pio, 110) ||
	    !matching_node(hct, "mediatek,hct_devices") ||
	    !check_pin(hct, "gpio-tp-master", pio, 25))
		goto out;
	touch_stage = "pinctrl";
	if (!check_states(tp, pio))
		goto out;

	touch_stage = "regmap";
	map = syscon_node_to_regmap(gpio);
	if (!IS_ERR_OR_NULL(map))
		touch_gpio = map;
out:
	of_node_put(hct);
	of_node_put(gpio);
	of_node_put(pio);
	of_node_put(tp);
	of_node_put(spi);
}

/* Image +1957cb8/+1957ed4/+1957f60/+1957fec. One read per word.
 * The three control lines report mode/dir/do/di. For GPIO182..185,
 * report mux only, never sample SPI data. No arbitrary register offsets.
 */
static ssize_t touch_show(struct kobject *kobj, struct kobj_attribute *attr,
			  char *buf)
{
	static const u16 offsets[] = {
		0x310, 0x330, 0x3d0, 0x460, 0x470,
		0x000, 0x100, 0x200, 0x030, 0x130, 0x230,
	};
	unsigned int r[ARRAY_SIZE(offsets)];
	unsigned int i;

	(void)kobj;
	(void)attr;
	if (!touch_gpio)
		return scnprintf(buf, PAGE_SIZE,
				 "dt=%s sample=none stage=%s\n",
				 !strcmp(touch_stage, "regmap") ? "ok" :
				 "reject", touch_stage);
	for (i = 0; i < ARRAY_SIZE(offsets); i++)
		if (regmap_read(touch_gpio, offsets[i], &r[i]))
			return scnprintf(buf, PAGE_SIZE,
					 "dt=ok sample=none stage=read\n");

	return scnprintf(buf, PAGE_SIZE,
			 "dt=ok bus=spi1 cs=0 max_hz=10000000 sample=gpio irq14=%x/%u/%u/%u reset25=%x/%u/%u/%u avdd110=%x/%u/%u/%u spi_mux=%x/%x/%x/%x\n",
			 (r[0] >> 24) & 15, (r[5] >> 14) & 1,
			 (r[6] >> 14) & 1, (r[7] >> 14) & 1,
			 (r[1] >> 4) & 15, (r[5] >> 25) & 1,
			 (r[6] >> 25) & 1, (r[7] >> 25) & 1,
			 (r[2] >> 24) & 15, (r[8] >> 14) & 1,
			 (r[9] >> 14) & 1, (r[10] >> 14) & 1,
			 (r[3] >> 24) & 15, r[3] >> 28,
			 r[4] & 15, (r[4] >> 4) & 15);
}

static struct kobj_attribute touch_attr = __ATTR(touch, 0400, touch_show, NULL);

void __init bl8000_touch_status_init(struct kobject *dir)
{
	if (!dir)
		return;
	inspect_touch_tree();
	if (sysfs_create_file(dir, &touch_attr.attr))
		pr_warn("BL8000: touch status unavailable\n");
}
