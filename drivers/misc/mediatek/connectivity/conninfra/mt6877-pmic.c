// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 MediaTek Inc.
 * BL8000, conninfra.ko +0x10900..0x10e38, +0x11694..0x11780.
 * MT6359P PMIC helpers in Image +0x863ce0, +0x8643e0, +0x864438,
 * +0x864750, +0x864908 and +0x864978. Only the Wi-Fi user is present.
 */
#include <linux/delay.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>

#include "mt6877.h"

struct cn_supply {
	const char *name;
	const char *node;
	u32 id;
	int low, high, uv;
	u16 selector, op;
	u8 rc;
};

static const struct cn_supply supplies[CN_NR_RAILS] = {
	[CN_V18] = { "vcn18", "ldo_vcn18", 0x120,
		1800000, 1800000, 1800000, 0, 0x1c34, GENMASK(7, 4) },
	[CN_V13] = { "vcn13", "ldo_vcn13", 0x122,
		900000, 1300000, 1300000, 0x202e, 0x1c22, GENMASK(7, 4) },
	[CN_WF1] = { "vcn33_1_wifi", "ldo_vcn33_1_wifi", 0x124,
		2800000, 3500000, 3300000, 0x1f98, 0x1be8, BIT(6) | BIT(5) },
	[CN_WF2] = { "vcn33_2_wifi", "ldo_vcn33_2_wifi", 0x12c,
		2800000, 3500000, 3300000, 0x1f9c, 0x1c0e, BIT(6) },
	[CN_VFE] = { "vfe28", "ldo_vfe28", 0x121,
		2800000, 2800000, 2800000, 0, 0x1b8e, 0 },
};

static int cn_supply_get(struct mt6877_conn *c, struct device_node *regs,
			 enum mt6877_supply id)
{
	const struct cn_supply *s = &supplies[id];
	struct device_node *np, *ref;
	struct regulator *reg;
	struct regmap *map;
	char prop[32];
	unsigned int lo, hi, sel, mask;
	const char *name;
	int ret = -ENODEV;

	snprintf(prop, sizeof(prop), "%s-supply", s->name);
	np = of_get_child_by_name(regs, s->node);
	ref = of_parse_phandle(c->dev->of_node, prop, 0);
	if (!np || !of_device_is_available(np) || np->phandle != s->id ||
	    of_property_read_string(np, "regulator-name", &name) ||
	    strcmp(name, s->name) ||
	    of_property_read_u32(np, "regulator-min-microvolt", &lo) ||
	    of_property_read_u32(np, "regulator-max-microvolt", &hi) ||
	    lo != s->low || hi != s->high ||
	    (of_find_property(c->dev->of_node, prop, NULL) && ref != np))
		goto out;
	/* No *-supply entries on the factory board. The optional get
	 * resolves the constraint name and cannot supply a dummy rail.
	 */
	reg = devm_regulator_get_optional(c->dev, s->name);
	if (IS_ERR(reg)) {
		ret = PTR_ERR(reg);
		if (ret == -ENODEV)
			ret = -EPROBE_DEFER;
		goto out;
	}
	map = regulator_get_regmap(reg);
	if (IS_ERR_OR_NULL(map)) {
		ret = map ? PTR_ERR(map) : -EPROBE_DEFER;
		goto out;
	}
	ret = -EXDEV;
	if (c->map && map != c->map)
		goto out;
	if (s->selector) {
		ret = regulator_get_hardware_vsel_register(reg, &sel, &mask);
		if (ret)
			goto out;
		if (sel != s->selector || mask != 0xf00) {
			ret = -EXDEV;
			goto out;
		}
	} else {
		ret = regulator_get_voltage(reg);
		if (ret != s->uv) {
			if (ret >= 0)
				ret = -ERANGE;
			goto out;
		}
	}
	c->map = map;
	c->rail[id].reg = reg;
	ret = 0;
out:
	of_node_put(ref);
	of_node_put(np);
	return ret;
}

/* The OC notifier runs with the regulator mutex held. Never re-enter the
 * provider or reset live DMA here. The consumer must quiesce before off.
 */
static int cn_oc(struct notifier_block *nb, unsigned long event, void *data)
{
	struct mt6877_conn *c = container_of(nb, struct mt6877_conn,
					    overcurrent);

	if (event & REGULATOR_EVENT_OVER_CURRENT) {
		mt6877_conn_overcurrent(c);
		dev_err_ratelimited(c->dev, "VCN13 over-current\n");
	}
	return NOTIFY_OK;
}

int mt6877_conn_pmic_probe(struct mt6877_conn *c)
{
	struct device_node *wrap, *pmic, *regs;
	struct device *provider, *parent;
	struct platform_device *pdev;
	struct resource res;
	struct regmap *raw;
	unsigned int i, val;
	int ret = -ENODEV;

	wrap = of_find_node_by_path("/pwrap@10026000");
	pmic = of_find_node_by_path("/pwrap@10026000/mt6359-pmic");
	regs = of_find_node_by_path("/pwrap@10026000/mt6359-pmic/mt6359regulator");
	if (!wrap || !pmic || !regs || pmic->parent != wrap ||
	    regs->parent != pmic || !of_device_is_available(wrap) ||
	    !of_device_is_available(pmic) || !of_device_is_available(regs) ||
	    !of_device_is_compatible(wrap, "mediatek,mt6877-pwrap") ||
	    !of_device_is_compatible(pmic, "mediatek,mt6359-pmic") ||
	    !of_device_is_compatible(regs, "mediatek,mt6359p-regulator") ||
	    of_address_to_resource(wrap, 0, &res) ||
	    res.start != 0x10026000 || resource_size(&res) != 0x1000)
		goto out;
	pdev = of_find_device_by_node(regs);
	ret = -EPROBE_DEFER;
	if (!pdev)
		goto out;
	device_lock(&pdev->dev);
	if (!device_is_bound(&pdev->dev))
		goto put;
	for (i = 0; i < CN_NR_RAILS; i++) {
		ret = cn_supply_get(c, regs, i);
		if (ret)
			goto put;
	}
	provider = regmap_get_device(c->map);
	ret = -EXDEV;
	if (!provider || provider != pdev->dev.parent || provider->of_node != pmic ||
	    dev_get_regmap(provider, "pmic_ipi") != c->map ||
	    regmap_get_val_bytes(c->map) != 2 ||
	    regmap_get_reg_stride(c->map) != 2)
		goto put;
	parent = provider->parent;
	if (!parent || parent->of_node != wrap)
		goto put;
	raw = dev_get_regmap(parent, NULL);
	if (!raw) {
		ret = -EPROBE_DEFER;
		goto put;
	}
	if (regmap_get_device(raw) != parent || regmap_get_val_bytes(raw) != 2 ||
	    regmap_get_reg_stride(raw) != 2)
		goto put;
	ret = regmap_read(raw, 0x0008, &val);
	if (ret)
		goto put;
	if ((val & 0xff00) != 0x5900 ||
	    !device_link_add(c->dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		ret = -ENODEV;
		goto put;
	}
	c->overcurrent.notifier_call = cn_oc;
	ret = devm_regulator_register_notifier(c->rail[CN_V13].reg,
					       &c->overcurrent);
put:
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
out:
	of_node_put(regs);
	of_node_put(pmic);
	of_node_put(wrap);
	return ret;
}

static int cn_checked(struct mt6877_conn *c, u16 reg, u16 mask, u16 val)
{
	unsigned int readback;
	int ret;

	ret = regmap_update_bits(c->map, reg, mask, val & mask);
	if (ret)
		return ret;
	ret = regmap_read(c->map, reg, &readback);
	if (ret)
		return ret;
	return ((readback ^ val) & mask) ? -EIO : 0;
}

static int cn_read_mask(struct mt6877_conn *c, u16 reg, u16 mask, u16 *val)
{
	unsigned int v;
	int ret;

	ret = regmap_read(c->map, reg, &v);
	if (!ret)
		*val = v & mask;
	return ret;
}

/* For SRCLKEN0 only, OP_MODE is bit 10 of OP_EN - 4. RC users
 * 4..7 and co-antenna user 8 do not own a mode bit. OP_CFG is +6.
 * Only bit 1 of OP_EN - 6 is the software LP flag. Never touch the
 * neighbouring BT output enables or change an active shared selector.
 */
static int cn_claim(struct mt6877_conn *c, enum mt6877_supply id)
{
	const struct cn_supply *s = &supplies[id];
	struct cn_rail *r = &c->rail[id];
	u16 op = s->op;
	unsigned int n, bit;
	int ret;

	if (r->claimed)
		return -EBUSY;
	r->mask = id == CN_VFE ? BIT(8) : c->rc ? s->rc : BIT(0);
	ret = cn_read_mask(c, op, r->mask, &r->en);
	if (ret)
		return ret;
	ret = cn_read_mask(c, op + 6, r->mask, &r->cfg);
	if (ret)
		return ret;
	if (id == CN_VFE) {
		if (r->en && r->cfg)
			return -EBUSY;
	} else {
		if (!c->rc) {
			ret = cn_read_mask(c, op - 4, BIT(10), &r->mode);
			if (ret)
				return ret;
		}
		ret = cn_read_mask(c, op - 6, BIT(1), &r->lp);
		if (ret)
			return ret;
	}
	r->claimed = true;
	if (id != CN_VFE && !c->rc) {
		ret = cn_checked(c, op - 4, BIT(10), BIT(10));
		if (ret)
			return ret;
	}
	/* Preserve the descending order in +0x10ab0..0x10b8c.
	 * The shared 3.3 V helpers re-check the same vote twice.
	 */
	for (bit = BIT(8); bit; bit >>= 1) {
		if (!(r->mask & bit))
			continue;
		for (n = 0; n < (id == CN_WF1 || id == CN_WF2 ? 2 : 1); n++) {
			ret = cn_checked(c, op, bit, bit);
			if (!ret)
				ret = cn_checked(c, op + 6, bit,
						 id <= CN_V13 && !c->rc ? bit : 0);
			if (ret)
				return ret;
		}
	}
	if (id == CN_VFE)
		return 0;

	ret = cn_checked(c, op - 6, BIT(1), 0);
	if (ret)
		return ret;
	if (s->selector) {
		ret = regulator_set_voltage(r->reg, s->uv, s->uv);
		if (ret)
			return ret;
	}
	ret = regulator_get_voltage(r->reg);
	if (ret != s->uv)
		return ret < 0 ? ret : -ERANGE;
	/* The RC sequencer, not the Wi-Fi software enable bit, owns
	 * VCN33_x in this mode. The regulator API still owns the VSEL.
	 */
	if (id >= CN_WF1 && c->rc)
		return 0;
	ret = regulator_enable(r->reg);
	if (ret)
		return ret;
	r->enabled = true;
	ret = regulator_is_enabled(r->reg);
	return ret < 0 ? ret : ret ? 0 : -EIO;
}

/* Keep the selected voltage, as in the factory off path. A failed
 * disable keeps the reference and the parent rails for a later retry.
 */
static int cn_release(struct mt6877_conn *c, enum mt6877_supply id)
{
	struct cn_rail *r = &c->rail[id];
	u16 op = supplies[id].op;
	int ret;

	if (!r->claimed)
		return 0;
	if (r->enabled) {
		ret = regulator_disable(r->reg);
		if (ret)
			return ret;
		r->enabled = false;
	}
	/* An IPI timeout can leave an unacknowledged enable. Do not
	 * fabricate a matching regulator reference, drop its upstream
	 * supplies, or report an unverified shutdown as complete.
	 */
	if (id != CN_VFE) {
		ret = regulator_is_enabled(r->reg);
		if (ret)
			return ret < 0 ? ret : -EBUSY;
	}
	ret = cn_checked(c, op, r->mask, r->en);
	if (!ret)
		ret = cn_checked(c, op + 6, r->mask, r->cfg);
	if (!ret && id != CN_VFE)
		ret = cn_checked(c, op - 6, BIT(1), r->lp);
	if (!ret && id != CN_VFE && !c->rc)
		ret = cn_checked(c, op - 4, BIT(10), r->mode);
	if (!ret)
		r->claimed = false;
	return ret;
}

int mt6877_conn_common_on(struct mt6877_conn *c)
{
	unsigned int i, v;
	int ret;

	/* Refuse an inherited active software output. In particular
	 * _BT and _WIFI are separate providers with a shared voltage.
	 */
	for (i = 0; i < CN_VFE; i++) {
		ret = regulator_is_enabled(c->rail[i].reg);
		if (ret)
			return ret < 0 ? ret : -EBUSY;
		if (i < CN_WF1)
			continue;
		ret = regmap_read(c->map, supplies[i].op - 6, &v);
		if (ret)
			return ret;
		if (v & BIT(0))
			return -EBUSY;
	}
	ret = cn_claim(c, CN_V18);
	return ret ? ret : cn_claim(c, CN_V13);
}

int mt6877_conn_common_lp(struct mt6877_conn *c)
{
	int ret;

	if (!c->rc)
		return 0;
	ret = cn_checked(c, supplies[CN_V18].op - 6, BIT(1), BIT(1));
	return ret ? ret :
		cn_checked(c, supplies[CN_V13].op - 6, BIT(1), BIT(1));
}

int mt6877_conn_wifi_on(struct mt6877_conn *c)
{
	int ret = cn_claim(c, CN_WF1);

	return ret ? ret : cn_claim(c, CN_WF2);
}

int mt6877_conn_vfe(struct mt6877_conn *c, bool on)
{
	int ret;

	if (!on)
		return cn_release(c, CN_VFE);
	if (c->rail[CN_VFE].claimed)
		return -EALREADY;
	ret = cn_claim(c, CN_VFE);
	if (ret && cn_release(c, CN_VFE))
		c->fault = true;
	return ret;
}

int mt6877_conn_wifi_off(struct mt6877_conn *c)
{
	int ret;

	ret = cn_release(c, CN_VFE);
	if (!ret)
		ret = cn_release(c, CN_WF1);
	return ret ? ret : cn_release(c, CN_WF2);
}

int mt6877_conn_common_off(struct mt6877_conn *c)
{
	int ret;

	if (!c->rail[CN_V13].claimed && !c->rail[CN_V18].claimed)
		return 0;
	msleep(1);
	ret = cn_release(c, CN_V13);
	return ret ? ret : cn_release(c, CN_V18);
}
