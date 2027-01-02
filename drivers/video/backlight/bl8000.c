// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 main panel. Adopt LK's DISP_PWM in place. The panel power
 * sequence, the pin controller and the rear display have other owners.
 * See Documentation/bl8000/backlight.rst for the two binary layouts.
 */
#include <linux/backlight.h>
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/bl8000-display.h>

/* vendor.Image +0x195b4a8 -> +0x195b748. */
#define DISP_PWM_EN		0x00
#define DISP_PWM_COMMIT		0x0c
#define DISP_PWM_CON0		0x18
#define DISP_PWM_CON1		0x1c
#define DISP_PWM_CLKDIV		GENMASK(25, 16)
#define DISP_PWM_PERIOD		GENMASK(11, 0)
#define DISP_PWM_HIGH		GENMASK(28, 16)
#define LK_PERIOD		1023U
#define BL_MAX			255U

struct bl8000_pwm {
	void __iomem *base;
	struct regmap *gpio;
	struct clk *main;
	struct clk *mm;
	struct clk *parent;
	unsigned long rate;
	u32 divider;
	bool blanked;
	bool lit;
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	bool sleeping, pm_failed;
	u32 pm_con0, pm_con1, pm_en;
	u32 dark_con1, dark_en;
	int pm_level;
#endif
};

/* The DT also describes other LED interfaces with the same label. */
static bool bl8000_main_output(struct device_node *pwm)
{
	struct device_node *leds, *led;
	struct of_phandle_args spec;
	const char *label;
	bool valid = false;
	u32 max;

	leds = of_find_compatible_node(NULL, NULL, "mediatek,disp-pwm-leds");
	if (!leds)
		return false;
	led = of_get_child_by_name(leds, "backlight");
	if (!led || !of_device_is_available(leds) ||
	    !of_device_is_available(led))
		goto out;
	if (of_property_read_string(led, "label", &label) ||
	    strcmp(label, "lcd-backlight") ||
	    of_property_read_u32(led, "max-brightness", &max) ||
	    max != BL_MAX || of_property_read_bool(led, "active-low"))
		goto out;
	if (of_parse_phandle_with_args(led, "pwms", "#pwm-cells", 0, &spec))
		goto out;
	valid = spec.np == pwm && spec.args_count == 2 &&
		!spec.args[0] && spec.args[1] == 0x99d9;
	of_node_put(spec.np);
out:
	of_node_put(led);
	of_node_put(leds);
	return valid;
}

static struct regmap *bl8000_gpio_map(void)
{
	struct regmap *map = ERR_PTR(-ENODEV);
	struct device_node *np;
	struct resource res;

	np = of_find_compatible_node(NULL, NULL, "mediatek,gpio");
	if (!np)
		return map;
	if (of_device_is_available(np) &&
	    !of_address_to_resource(np, 0, &res) &&
	    res.start == 0x10005000 && resource_size(&res) == SZ_4K)
		map = syscon_node_to_regmap(np);
	of_node_put(np);
	return map;
}

/*
 * Do not request GPIO38 as a GPIO: doing so would disconnect DISP_PWM.
 * GPIO109 (LK's lcm_led_en) is also avdd-gpios in the panel nodes.
 * Check its output latch without touching it, even at brightness zero.
 * Fields from mt6877-fields.h, mode/dir/do.
 */
static int bl8000_check_pins(struct bl8000_pwm *bl)
{
	u32 val;
	int ret;

	ret = regmap_read(bl->gpio, 0x340, &val);
	if (ret || FIELD_GET(GENMASK(27, 24), val) != 1)
		return ret ?: -ENODEV;
	ret = regmap_read(bl->gpio, 0x3d0, &val);
	if (ret || FIELD_GET(GENMASK(23, 20), val))
		return ret ?: -ENODEV;
	ret = regmap_read(bl->gpio, 0x030, &val);
	if (ret || !(val & BIT(13)))
		return ret ?: -ENODEV;
	ret = regmap_read(bl->gpio, 0x130, &val);
	if (ret || !(val & BIT(13)))
		return ret ?: -ENODEV;
	return 0;
}

static bool bl8000_clocked(struct bl8000_pwm *bl)
{
	return __clk_is_enabled(bl->mm) && __clk_is_enabled(bl->main) &&
	       clk_is_match(clk_get_parent(bl->mm), bl->parent) &&
	       clk_get_rate(bl->main) == bl->rate;
}

/* Reject an uninitialised, reparented or reconfigured channel. */
static int bl8000_read_pwm(struct bl8000_pwm *bl, u32 *en, u32 *con1)
{
	u32 con0;
	int ret;

	ret = bl8000_check_pins(bl);
	if (ret)
		return ret;
	if (!bl8000_clocked(bl))
		return -EIO;
	con0 = readl(bl->base + DISP_PWM_CON0);
	*con1 = readl(bl->base + DISP_PWM_CON1);
	*en = readl(bl->base + DISP_PWM_EN);
	if (con0 == U32_MAX || *con1 == U32_MAX || *en == U32_MAX ||
	    FIELD_GET(DISP_PWM_CLKDIV, con0) != bl->divider ||
	    FIELD_GET(DISP_PWM_PERIOD, *con1) != LK_PERIOD ||
	    FIELD_GET(DISP_PWM_HIGH, *con1) > LK_PERIOD ||
	    (readl(bl->base + DISP_PWM_COMMIT) & BIT(0)))
		return -EIO;
	return 0;
}

/* LK +0x190e0..+0x19100, including the two endpoints. */
static u32 bl8000_width(unsigned int level)
{
	if (!level)
		return 0;
	return level == BL_MAX ? LK_PERIOD : (level << 2) + 2;
}

static int bl8000_level(struct bl8000_pwm *bl)
{
	u32 en, con1, width;
	int ret;

	ret = bl8000_read_pwm(bl, &en, &con1);
	if (ret)
		return ret;
	if (!(en & BIT(0)))
		return 0;
	width = FIELD_GET(DISP_PWM_HIGH, con1);
	/* A nonzero duty must never be reported as a successful blank. */
	return width ? max(width >> 2, 1U) : 0;
}

static int bl8000_get_brightness(struct backlight_device *bd)
{
	int level;

	mutex_lock(&bd->update_lock);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	{
		struct bl8000_pwm *bl = bl_get_data(bd);

		level = READ_ONCE(bl->sleeping) || READ_ONCE(bl->pm_failed) ?
			-EHOSTDOWN : bl8000_level(bl);
	}
#else
	level = bl8000_level(bl_get_data(bd));
#endif
	mutex_unlock(&bd->update_lock);
	return level;
}

static int bl8000_program_width(struct bl8000_pwm *bl, u32 width)
{
	u32 en, con1, commit;
	bool enable = !!width;
	int ret;

	if (width > LK_PERIOD)
		return -EINVAL;
	ret = bl8000_read_pwm(bl, &en, &con1);
	if (ret)
		return ret;
	if (!!(en & BIT(0)) == enable &&
	    FIELD_GET(DISP_PWM_HIGH, con1) == width)
		return 0;

	/* Keep LK's divider, period and unrelated fields. Commit 0->1->0. */
	commit = readl(bl->base + DISP_PWM_COMMIT) & ~BIT(0);
	writel(commit, bl->base + DISP_PWM_COMMIT);
	con1 = (con1 & ~DISP_PWM_HIGH) | FIELD_PREP(DISP_PWM_HIGH, width);
	writel(con1, bl->base + DISP_PWM_CON1);
	if (!!(en & BIT(0)) != enable)
		writel(enable ? en | BIT(0) : en & ~BIT(0),
		       bl->base + DISP_PWM_EN);
	writel(commit | BIT(0), bl->base + DISP_PWM_COMMIT);
	writel(commit, bl->base + DISP_PWM_COMMIT);
	ret = bl8000_read_pwm(bl, &en, &con1);
	if (ret)
		return ret;
	if (!!(en & BIT(0)) != enable ||
	    FIELD_GET(DISP_PWM_HIGH, con1) != width)
		return -EIO;
	return 0;
}

static int bl8000_pwm_set(struct bl8000_pwm *bl, unsigned int level)
{
	if (level > BL_MAX)
		return -EINVAL;
	return bl8000_program_width(bl, bl8000_width(level));
}

static int bl8000_fade(struct bl8000_pwm *bl, int from, int to)
{
	int i, steps = min(16, abs(to - from));
	int ret;

	if (!steps)
		return bl8000_pwm_set(bl, to);
	for (i = 1; i <= steps; i++) {
		ret = bl8000_pwm_set(bl, from + (to - from) * i / steps);
		if (ret)
			return ret;
		if (i != steps)
			usleep_range(10000, 11500);
	}
	return 0;
}

/* The backlight core holds update_lock for this entire transaction.
 * A failed transfer must never be followed by an automatic relight.
 */
static int bl8000_apply_level(struct backlight_device *bd)
{
	struct bl8000_pwm *bl = bl_get_data(bd);
	int level = bd->props.brightness;
	int actual, ret;

	if (level < 0 || level > (int)BL_MAX)
		return -EINVAL;
	actual = bl8000_level(bl);
	if (actual < 0)
		return actual;
	if (bd->props.power != FB_BLANK_UNBLANK) {
		ret = bl8000_fade(bl, actual, 0);
		if (ret)
			return ret;
		ret = bl8000_dsi_screen(false);
		if (!ret)
			bl->blanked = true;
		else if (bl8000_dsi_screen_off_safe())
			/* The panel rejected Sleep In before any packet left.
			 * It is still awake; restore the user's requested light.
			 */
			bl8000_fade(bl, 0, level);
		return ret;
	}
	if (bl->blanked || (!actual && level)) {
		if (actual)
			return -EIO;
		ret = bl8000_dsi_screen(true);
		if (ret)
			return ret;
		bl->blanked = false;
		ret = bl8000_fade(bl, 0, level);
		if (ret)
			bl8000_pwm_set(bl, 0);
		return ret;
	}
	return bl8000_pwm_set(bl, level);
}

/* Backlight callbacks hold update_lock before this lock. Refresh never
 * takes update_lock or the backlight core's ops_lock. Both orders reach
 * link_lock only after the entire fade has been excluded.
 */
static DEFINE_MUTEX(light_lock);
static struct bl8000_pwm *main_pwm;

int bl8000_light_begin(void)
{
	int ret = -ENODEV;

	if (!mutex_trylock(&light_lock))
		return -EBUSY;
	if (main_pwm) {
		ret = !main_pwm->lit || main_pwm->blanked ? 0 :
			bl8000_level(main_pwm);
		if (ret > 0)
			return 0;
		if (!ret)
			ret = -EAGAIN;
	}
	mutex_unlock(&light_lock);
	return ret;
}

void bl8000_light_end(void)
{
	mutex_unlock(&light_lock);
}

static int bl8000_update_status(struct backlight_device *bd)
{
	struct bl8000_pwm *bl = bl_get_data(bd);
	int ret;

	mutex_lock(&light_lock);
#ifdef CONFIG_BL8000_SYSTEM_SLEEP
	if (bl->sleeping || bl->pm_failed) {
		mutex_unlock(&light_lock);
		return -EHOSTDOWN;
	}
#endif
#if defined(CONFIG_TOUCHSCREEN_BL8000_ILI) || \
	defined(CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY)
	if (bd->props.power != FB_BLANK_UNBLANK || !bd->props.brightness)
		bl8000_touch_screen(false);
#endif
	ret = bl8000_apply_level(bd);
	bl->lit = !ret && bd->props.power == FB_BLANK_UNBLANK &&
		  bd->props.brightness > 0;
#if defined(CONFIG_TOUCHSCREEN_BL8000_ILI) || \
	defined(CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY)
	bl8000_touch_screen(bl->lit);
#endif
	mutex_unlock(&light_lock);
	return ret;
}

/* fbcon's automatic unblank must not undo an explicit screen-off. */
static int bl8000_check_fb(struct backlight_device *bd, struct fb_info *info)
{
	return 0;
}

static const struct backlight_ops bl8000_ops = {
	.update_status = bl8000_update_status,
	.get_brightness = bl8000_get_brightness,
	.check_fb = bl8000_check_fb,
};

static void bl8000_put_clocks(void *data)
{
	struct bl8000_pwm *bl = data;

	mutex_lock(&light_lock);
	if (main_pwm == bl)
		main_pwm = NULL;
	mutex_unlock(&light_lock);
	clk_disable_unprepare(bl->mm);
	clk_disable_unprepare(bl->main);
}

static int bl8000_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = BL_MAX,
		.power = FB_BLANK_UNBLANK,
	};
	struct backlight_device *bd;
	struct bl8000_pwm *bl;
	struct resource *res;
	u32 con0;
	int ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!of_machine_is_compatible("mediatek,MT6877") || !np ||
	    !of_device_is_compatible(np, "mediatek,mt6877-disp-pwm") ||
	    !of_device_is_available(np) ||
	    !res || res->start != 0x1100e000 || resource_size(res) != SZ_4K ||
	    !bl8000_main_output(np))
		return -ENODEV;
	ret = bl8000_display_ready();
	if (ret)
		return ret;

	bl = devm_kzalloc(dev, sizeof(*bl), GFP_KERNEL);
	if (!bl)
		return -ENOMEM;
	bl->base = devm_ioremap_resource(dev, res);
	if (IS_ERR(bl->base))
		return PTR_ERR(bl->base);
	bl->gpio = bl8000_gpio_map();
	if (IS_ERR(bl->gpio))
		return PTR_ERR(bl->gpio);
	bl->main = devm_clk_get(dev, "main");
	if (IS_ERR(bl->main))
		return PTR_ERR(bl->main);
	bl->mm = devm_clk_get(dev, "mm");
	if (IS_ERR(bl->mm))
		return PTR_ERR(bl->mm);

	bl->parent = clk_get_parent(bl->mm);
	bl->rate = clk_get_rate(bl->main);
	if (!bl->parent || !bl->rate || bl->rate != clk_get_rate(bl->mm) ||
	    strcmp(__clk_get_name(bl->main), "ifrao_disp_pwm") ||
	    strcmp(__clk_get_name(bl->mm), "disp_pwm_sel") ||
	    !bl8000_clocked(bl))
		return -ENODEV;
	con0 = readl(bl->base + DISP_PWM_CON0);
	bl->divider = FIELD_GET(DISP_PWM_CLKDIV, con0);
	ret = bl8000_level(bl);
	if (ret < 0) {
		dev_warn(dev, "cannot adopt LK display PWM (%d)\n", ret);
		return ret;
	}
	props.brightness = ret;

	/* Take CCF references only for a valid, already clocked LK channel. */
	ret = clk_prepare_enable(bl->main);
	if (ret)
		return ret;
	ret = clk_prepare_enable(bl->mm);
	if (ret) {
		clk_disable_unprepare(bl->main);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, bl8000_put_clocks, bl);
	if (ret)
		return ret;

	bl->lit = props.brightness > 0;
	bd = devm_backlight_device_register(dev, "bl8000", dev, bl,
					    &bl8000_ops, &props);
	if (IS_ERR(bd))
		return PTR_ERR(bd);
	mutex_lock(&light_lock);
	main_pwm = bl;
#if defined(CONFIG_TOUCHSCREEN_BL8000_ILI) || \
	defined(CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY)
	bl8000_touch_screen(bl->lit);
#endif
	mutex_unlock(&light_lock);
	dev_info(dev, "LK PWM %s %lu Hz, divisor %u, level %d/255\n",
		 __clk_get_name(bl->parent), bl->rate, bl->divider + 1,
		 props.brightness);
	return 0;
}

static const struct of_device_id bl8000_matches[] = {
	{ .compatible = "mediatek,mt6877-disp-pwm" },
	{ }
};

static struct platform_driver bl8000_driver = {
	.probe = bl8000_probe,
	.driver = {
		.name = "bl8000-backlight",
		.of_match_table = bl8000_matches,
		.suppress_bind_attrs = true,
	},
};

/* Register after the display link is published. There may be no more
 * successful probes to wake a driver deferred at device_initcall time.
 */
int __init bl8000_backlight_register(void)
{
	return platform_driver_register(&bl8000_driver);
}

#ifdef CONFIG_BL8000_SYSTEM_SLEEP
/* A system blank is temporary. Keep the user's brightness, bl_power and
 * DCS state unchanged. LK's actual 10-bit duty may not be a canonical
 * value in our 8-bit brightness conversion.
 */
static int bl8000_restore_pwm(struct bl8000_pwm *bl)
{
	u32 en, con1, width = FIELD_GET(DISP_PWM_HIGH, bl->pm_con1);
	int ret;

	lockdep_assert_held(&light_lock);
	ret = bl8000_read_pwm(bl, &en, &con1);
	if (ret)
		return ret;
	if (readl(bl->base + DISP_PWM_CON0) != bl->pm_con0 ||
	    (en & ~BIT(0)) != (bl->pm_en & ~BIT(0)) ||
	    (con1 & ~DISP_PWM_HIGH) != (bl->pm_con1 & ~DISP_PWM_HIGH))
		return -ESTALE;
	if (bl->pm_level) {
		ret = bl8000_level(bl);
		if (ret < 0)
			return ret;
		ret = bl8000_fade(bl, ret, bl->pm_level);
		if (!ret && width != bl8000_width(bl->pm_level))
			ret = bl8000_program_width(bl, width);
		if (ret) {
			/* A partially completed fade-in must not leave PWM
			 * driving a duty which userspace cannot turn off.
			 */
			int blank = bl8000_pwm_set(bl, 0);

			if (blank)
				pr_err("BL8000: PWM restore %d, blank %d\n",
				       ret, blank);
			return ret;
		}
		ret = bl8000_read_pwm(bl, &en, &con1);
		if (ret)
			return ret;
	}
	return en == bl->pm_en && con1 == bl->pm_con1 ? 0 : -EIO;
}

int bl8000_light_suspend(unsigned int *level)
{
	struct bl8000_pwm *bl;
	int ret = -ENODEV;

	mutex_lock(&light_lock);
	bl = main_pwm;
	if (!bl)
		goto out;
	if (bl->sleeping || bl->pm_failed) {
		ret = -EBUSY;
		goto out;
	}
	ret = bl8000_read_pwm(bl, &bl->pm_en, &bl->pm_con1);
	if (ret)
		goto out;
	bl->pm_con0 = readl(bl->base + DISP_PWM_CON0);
	ret = bl8000_level(bl);
	if (ret < 0)
		goto out;
	if (!!ret != bl->lit || (bl->blanked && ret)) {
		ret = -ESTALE;
		goto out;
	}
	bl->pm_level = ret;
	*level = ret;
	WRITE_ONCE(bl->sleeping, true);
	bl->lit = false;
	ret = bl->pm_level ? bl8000_fade(bl, bl->pm_level, 0) : 0;
	if (!ret)
		ret = bl8000_read_pwm(bl, &bl->dark_en, &bl->dark_con1);
	if (!ret && (bl->dark_en & BIT(0)) &&
	    FIELD_GET(DISP_PWM_HIGH, bl->dark_con1))
		ret = -EIO;
	if (ret) {
		/* No system sleep has taken place. Undo a partial fade only
		 * if the channel and its clock have kept their configuration.
		 */
		int undo = bl8000_restore_pwm(bl);

		bl->lit = !undo && bl->pm_level > 0;
		WRITE_ONCE(bl->pm_failed, !!undo);
		WRITE_ONCE(bl->sleeping, false);
		if (undo) {
#if defined(CONFIG_TOUCHSCREEN_BL8000_ILI) || \
	defined(CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY)
			bl8000_touch_screen(false);
#endif
			pr_err("BL8000: PWM blank failed %d, rollback %d\n",
			       ret, undo);
			ret = undo;
		}
	}
out:
	mutex_unlock(&light_lock);
	return ret;
}

int bl8000_light_resume(bool retained)
{
	struct bl8000_pwm *bl;
	u32 en, con1;
	int ret = -ENODEV;

	mutex_lock(&light_lock);
	bl = main_pwm;
	if (!bl)
		goto out;
	if (!bl->sleeping) {
		ret = -EINVAL;
		goto out;
	}
	/* Never write a remembered duty into a reset or reparented PWM. */
	ret = retained ? bl8000_read_pwm(bl, &en, &con1) : -ENOLINK;
	if (!ret && (en != bl->dark_en || con1 != bl->dark_con1))
		ret = -ESTALE;
	if (!ret)
		ret = bl8000_restore_pwm(bl);
	bl->lit = !ret && bl->pm_level > 0;
	WRITE_ONCE(bl->pm_failed, !!ret);
	WRITE_ONCE(bl->sleeping, false);
#if defined(CONFIG_TOUCHSCREEN_BL8000_ILI) || \
	defined(CONFIG_TOUCHSCREEN_BL8000_ILI_LEGACY)
	bl8000_touch_screen(bl->lit);
#endif
out:
	mutex_unlock(&light_lock);
	return ret;
}
#endif
