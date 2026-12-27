/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6877_MD1_RAILS_H
#define MT6877_MD1_RAILS_H

/*
 * Restore exactly the selectors recorded by the PMIC drivers. No vote
 * to turn on a new regulator. A nonzero vote or a live user of the
 * overlapping VPU control prevents changing its setting.
 */
enum md1_supply {
	MD1_SRAM,
	MD1_MODEM,
	MD1_RF,
	MD1_SUPPLIES,
};

struct md1_rails {
	u8 old[MD1_SUPPLIES];
	u8 target[MD1_SUPPLIES];
	u8 changed;
};

struct md1_rail_access {
	struct platform_device *s3;
	struct platform_device *rf;
	struct mt6877_md_rail rail[MD1_SUPPLIES];
	unsigned int locked;
};

static const struct md1_selector {
	u16 reg;
	u8 mask, min, max;
	const char *name;
} md1_selectors[] = {
	/* +679640..+679660. SRAM first, then modem, both on USID 3. */
	[MD1_SRAM] = { 0x144f, 0xff, 48, 191, "3_VBUCK4" },
	[MD1_MODEM] = { 0x1449, 0xff, 48, 191, "3_VBUCK1" },
	/* +853c94. Field 0xaab at +1a2531c. */
	[MD1_RF] = { 0x14ac, 0x7f, 0, 127, "VPU" },
};

static int md1_lock_provider(const char *path, struct platform_device **out)
{
	struct device_node *np = of_find_node_by_path(path);
	struct platform_device *pdev;

	if (!np || !of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -ENODEV;
	if (!device_trylock(&pdev->dev)) {
		put_device(&pdev->dev);
		return -EBUSY;
	}
	if (!device_is_bound(&pdev->dev)) {
		device_unlock(&pdev->dev);
		put_device(&pdev->dev);
		return -ENODEV;
	}
	*out = pdev;
	return 0;
}

static void md1_unlock_provider(struct platform_device *pdev)
{
	if (pdev) {
		device_unlock(&pdev->dev);
		put_device(&pdev->dev);
	}
}

static void md1_unlock_rails(struct md1_rail_access *a)
{
	while (a->locked) {
		struct regulator_dev *r = a->rail[--a->locked].rdev;

		mutex_unlock(&r->mutex);
	}
	md1_unlock_provider(a->rf);
	md1_unlock_provider(a->s3);
}

static int md1_lock_rails(struct md1_rail_access *a)
{
	static const char s3[] = "/spmi@10027000/mt6315@3/mt6315_3_regulator";
	static const char rf[] = "/pwrap@10026000/mt6359-pmic/mt6359regulator";
	unsigned int i;
	int ret;

	ret = md1_lock_provider(s3, &a->s3);
	if (ret)
		return ret;
	ret = md1_lock_provider(rf, &a->rf);
	if (!ret)
		ret = mt6315_md1_rails(&a->s3->dev, &a->rail[MD1_SRAM],
				       &a->rail[MD1_MODEM]);
	if (!ret)
		ret = mt6359p_md1_vrf(&a->rf->dev, &a->rail[MD1_RF]);
	if (ret)
		goto fail;
	for (i = 0; i < MD1_SUPPLIES; i++) {
		const struct md1_selector *s = &md1_selectors[i];
		struct regulator_dev *r = a->rail[i].rdev;

		ret = -ENODEV;
		if (!r || !r->regmap || !r->desc ||
		    strcmp(r->desc->name, s->name) ||
		    r->desc->vsel_reg != s->reg || r->desc->vsel_mask != s->mask)
			goto fail;
		ret = -ERANGE;
		if (a->rail[i].boot < s->min || a->rail[i].boot > s->max)
			goto fail;
		ret = -EBUSY;
		if (!mutex_trylock(&r->mutex))
			goto fail;
		a->locked++;
	}
	return 0;
fail:
	md1_unlock_rails(a);
	return ret;
}

static int md1_read_selector(struct md1_rail_access *a, unsigned int id,
			     u8 *selector)
{
	const struct md1_selector *s = &md1_selectors[id];
	struct regulator_dev *r = a->rail[id].rdev;
	unsigned int raw;
	int ret;

	ret = regmap_read(r->regmap, s->reg, &raw);
	if (ret)
		return ret;
	if (raw == 0xffff)
		return -EIO;
	raw &= s->mask;
	if (raw < s->min || raw > s->max)
		return -ERANGE;
	*selector = raw;
	return 0;
}

static int md1_set_selector(struct md1_rail_access *a, unsigned int id,
			    u8 from, u8 to, bool restore)
{
	const struct md1_selector *s = &md1_selectors[id];
	struct regulator_dev *r = a->rail[id].rdev;
	u8 actual;
	int ret;

	ret = md1_read_selector(a, id, &actual);
	if (ret)
		return ret;
	if (actual == to)
		return 0;
	if (actual != from || r->use_count || r->open_count || r->exclusive)
		return -EBUSY;
	if (!restore) {
		ret = bl8000_md_start_permit(0);
		if (ret)
			return ret;
	}
	if (id == MD1_RF)
		ret = regmap_update_bits(r->regmap, s->reg, s->mask, to);
	else
		ret = regmap_write(r->regmap, s->reg, to);
	if (ret)
		return ret;
	ret = md1_read_selector(a, id, &actual);
	return ret ?: (actual == to ? 0 : -EIO);
}

/* The Image's off callback only logs. Return AP changes to the original
 * values on unwind, after PG_MD is confirmed off. A third value is
 * another owner's state and must never be overwritten.
 */
static int md1_restore_rails_locked(struct md1_rails *r,
				    struct md1_rail_access *a)
{
	int i, ret;

	for (i = MD1_SUPPLIES - 1; i >= 0; i--) {
		if (!(r->changed & BIT(i)))
			continue;
		if (r->target[i] != a->rail[i].boot)
			return -ESTALE;
		ret = md1_set_selector(a, i, r->target[i], r->old[i], true);
		if (ret)
			return ret;
		r->changed &= ~BIT(i);
	}
	return 0;
}

static int md1_pmic_setting_off(struct md1_rails *r)
{
	struct md1_rail_access a = {};
	int ret;

	if (!r->changed)
		return 0;
	ret = md1_lock_rails(&a);
	if (ret)
		return ret;
	ret = md1_restore_rails_locked(r, &a);
	md1_unlock_rails(&a);
	return ret;
}

static int md1_rails_prepare(struct md1_rails *r, bool apply)
{
	struct md1_rail_access a = {};
	unsigned int i;
	int ret;

	if (r->changed)
		return -EBUSY;
	ret = md1_lock_rails(&a);
	if (ret)
		return ret;
	/* Preflight every supplier before the first possible change. */
	for (i = 0; i < MD1_SUPPLIES; i++) {
		struct regulator_dev *dev = a.rail[i].rdev;

		r->target[i] = a.rail[i].boot;
		ret = md1_read_selector(&a, i, &r->old[i]);
		if (ret)
			goto out;
		if (r->target[i] != r->old[i] &&
		    (dev->use_count || dev->open_count || dev->exclusive)) {
			ret = -EBUSY;
			goto out;
		}
	}
	if (!apply)
		goto out;
	for (i = 0; i < MD1_SUPPLIES; i++) {
		ret = bl8000_md_start_permit(0);
		if (ret)
			goto undo;
		if (r->target[i] != r->old[i])
			r->changed |= BIT(i);
		ret = md1_set_selector(&a, i, r->old[i], r->target[i], false);
		if (ret)
			goto undo;
	}
	goto out;
undo:
	/* The caller retries cleanup if a write could not be verified. */
	md1_restore_rails_locked(r, &a);
out:
	md1_unlock_rails(&a);
	return ret;
}
#endif
