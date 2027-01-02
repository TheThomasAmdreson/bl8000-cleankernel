// SPDX-License-Identifier: GPL-2.0-only
/* MT6877 SPM power clocks. The BL8000 DT exposes SCPSYS as a clock provider. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/of_address.h>
#include <linux/sched/clock.h>
#include <linux/soc/mediatek/mt6877-md-power.h>
#ifdef CONFIG_MTK_ECCCI_DRIVER
#include <linux/soc/mediatek/mt6877-md.h>
#endif
#include <linux/spinlock.h>

#include "clk-mt6877.h"

#define PWR_RST_B	BIT(0)
#define PWR_ISO		BIT(1)
#define PWR_ON		BIT(2)
#define PWR_ON_2ND	BIT(3)
#define PWR_CLK_DIS	BIT(4)
#define SRAM_CKISO	BIT(5)
#define SRAM_ISOINT_B	BIT(6)
#define SRAM_PDN	BIT(8)
#define SRAM_SLEEP_B	BIT(9)
#define SRAM_PDN_ACK	BIT(12)
#define SRAM_SLEEP_ACK	BIT(13)
#define MD_EXT_BUCK_ISO	0xee8
#define EXT_BUCK_ISO	0xeec

enum mt6877_prot_bank {
	PROT_INFRA,
	PROT_INFRA_1,
	PROT_INFRA_2,
	PROT_MM,
	PROT_MD,
};

static const struct {
	u16 set;
	u16 clear;
	u16 ack;
} mt6877_prot_regs[] = {
	[PROT_INFRA]   = { 0x2a0, 0x2a4, 0x228 },
	[PROT_INFRA_1] = { 0x2a8, 0x2ac, 0x258 },
	[PROT_INFRA_2] = { 0x714, 0x718, 0x724 },
	[PROT_MM]      = { 0x2d4, 0x2d8, 0x2ec },
	[PROT_MD]      = { 0xb84, 0xb88, 0xb90 },
};

struct mt6877_protect {
	enum mt6877_prot_bank bank;
	u32 mask;
};

/*
 * Each 160-byte factory list has two groups of ten pointers. At most
 * four retained clocks and one temporary clock are populated on MT6877.
 */
struct mt6877_stage {
	const char *keep[4];
	const char *temporary;
};

struct mt6877_pg_desc {
	const char *name;
	const char *parent;
	u8 id;
	u16 ctrl;
	struct mt6877_power_status status;
	struct mt6877_stage pre;
	struct mt6877_stage post;
	struct mt6877_protect protect[4];
	u8 release[4];
	u8 nsteps;
};

#include "clk-mt6877-md1-state.h"
#include "clk-mt6877-domains.h"

enum mt6877_resource {
	SPM,
	INFRACFG,
	INFRA,
	INFRA_PDN,
	APU_VCORE,
	APU_CONN1,
	APU_CONN2,
	NR_RESOURCES,
};

struct mt6877_scpsys {
	struct device *dev;
	void __iomem *base[NR_RESOURCES];
	spinlock_t lock;
};

struct mt6877_refs {
	struct clk *keep[4];
	struct clk *temporary;
};

struct mt6877_pg {
	struct clk_hw hw;
	const struct mt6877_pg_desc *desc;
	struct mt6877_scpsys *scpsys;
	struct mt6877_refs pre;
	struct mt6877_refs post;
	int failure;
#ifdef CONFIG_MTK_ECCCI_DRIVER
	u32 md_off_sequence;
	bool md_off_complete;
#endif
};

#define to_mt6877_pg(_hw) container_of(_hw, struct mt6877_pg, hw)

#ifdef CONFIG_MTK_ECCCI_DRIVER
static struct clk_hw *md1_hw;

static void mt6877_md1_drop_hw(void *data)
{
	if (READ_ONCE(md1_hw) == data)
		WRITE_ONCE(md1_hw, NULL);
}

/* CCF unprepare is void. A failed protection handshake deliberately
 * leaves the domain and references pinned. Tell the caller about that
 * before it touches the source clock or any of the three selectors.
 */
int mt6877_md1_pg_read(struct clk *clk, u32 owned_off,
		       struct mt6877_md1_pg_sample *sample)
{
	struct clk_hw *hw = READ_ONCE(md1_hw);
	struct mt6877_md1_observation r = {};
	struct mt6877_pg *pg;
	void __iomem *spm, *infra;
	unsigned long flags;
	int ret;

	if (!sample)
		return -EINVAL;
	*sample = (struct mt6877_md1_pg_sample){
		.label = "provider", .proof = "provider",
	};
	if (!clk || !hw || __clk_get_hw(clk) != hw)
		return -ENODEV;
	pg = to_mt6877_pg(hw);
	spm = pg->scpsys->base[SPM];
	infra = pg->scpsys->base[INFRACFG];
	spin_lock_irqsave(&pg->scpsys->lock, flags);
	ret = READ_ONCE(pg->failure);
	if (ret)
		goto out;
	r.sequence = pg->md_off_sequence;
	r.completed = pg->md_off_complete;
	r.primary = readl(spm + pg->desc->status.status);
	r.secondary = readl(spm + pg->desc->status.status_2nd);
	r.control = readl(spm + pg->desc->ctrl);
	r.iso = readl(spm + MD_EXT_BUCK_ISO);
	if (owned_off && r.completed && r.sequence == owned_off &&
	    !(r.primary & BIT(0)) && !(r.control & PWR_ON)) {
		r.infra_ack = readl(infra + mt6877_prot_regs[PROT_INFRA].ack);
		r.md_ack = readl(infra + mt6877_prot_regs[PROT_MD].ack);
	}
	ret = mt6877_md1_decode(&r, owned_off, sample);
out:
	spin_unlock_irqrestore(&pg->scpsys->lock, flags);
	return ret;
}
#endif

static inline void pg_write(void __iomem *addr, u32 value)
{
	writel_relaxed(value, addr);
	mb();	/* dsb sy after each store in the MTCMOS sequences */
}

static inline void pg_update(void __iomem *addr, u32 mask, bool set)
{
	u32 value = readl_relaxed(addr);

	pg_write(addr, set ? value | mask : value & ~mask);
}

/*
 * Both thresholds in ram_console_update (+64206c) must be exceeded.
 * On failure report the affected registers and stop the transition instead
 * of invoking the Image's platform-specific dump and BRK.
 */
static int pg_wait(struct mt6877_pg *pg, void __iomem *first,
		   void __iomem *second, u32 mask, bool set)
{
	struct mt6877_scpsys *sc = pg->scpsys;
	void __iomem *spm = sc->base[SPM];
	u32 expected = set ? mask : 0;
	u64 start = sched_clock();
	u32 value, other, count = 0;

	for (;;) {
		value = readl_relaxed(first);
		other = value;
		if ((value & mask) == expected) {
			if (!second)
				return 0;
			other = readl_relaxed(second);
			if ((other & mask) == expected)
				return 0;
		}

		if (++count == 5001)
			dev_warn(sc->dev, "%s waiting for %#x, got %#x/%#x\n",
				 pg->desc->name, expected, value, other);

		if (count > 5000 && sched_clock() - start > 5ULL * NSEC_PER_SEC)
			break;
		cpu_relax();
	}
	if (second)
		other = readl_relaxed(second);
	dev_err(sc->dev, "%s timeout, mask %#x expected %#x, got %#x/%#x\n",
		pg->desc->name, mask, expected, value, other);
	dev_err(sc->dev, "SPM %#x/%#x MFG %#x/%#x APU %#x INFRA_PDN %#x\n",
		readl_relaxed(spm + 0xef0), readl_relaxed(spm + 0xef4),
		readl_relaxed(spm + 0xef8), readl_relaxed(spm + 0xefc),
		readl_relaxed(spm + 0x178),
		readl_relaxed(sc->base[INFRA_PDN] + 0x21c));
	return -ETIMEDOUT;
}

static int mt6877_pg_is_prepared(struct clk_hw *hw)
{
	struct mt6877_pg *pg = to_mt6877_pg(hw);
	const struct mt6877_power_status *s = &pg->desc->status;
	void __iomem *base = pg->scpsys->base[SPM];
	u32 first, second;

	first = readl_relaxed(base + s->status);
	second = readl_relaxed(base + s->status_2nd);
	return (first & s->mask) && (second & s->mask);
}

static int mt6877_md_power(struct mt6877_pg *pg, bool on)
{
	void __iomem *spm = pg->scpsys->base[SPM];
	void __iomem *ctrl = spm + pg->desc->ctrl;
	void __iomem *iso = spm + MD_EXT_BUCK_ISO;
	int ret;

	if (on) {
		pg_update(iso, BIT(0), false);
		pg_update(iso, BIT(1), false);
		pg_update(ctrl, PWR_RST_B, true);
		pg_update(ctrl, PWR_ON, true);
		/* MD1 waits only for PWR_STATUS, unlike sys_get_state_op. */
		return pg_wait(pg, spm + 0xef0, NULL, BIT(0), true);
	}

	pg_update(ctrl, PWR_ON, false);
	ret = pg_wait(pg, spm + 0xef0, NULL, BIT(0), false);
	if (ret)
		return ret;
	pg_update(iso, BIT(0), true);
	pg_update(iso, BIT(1), true);
	pg_update(ctrl, PWR_RST_B, false);
	return 0;
}

static int mt6877_apu_power(struct mt6877_pg *pg, bool on)
{
	struct mt6877_scpsys *sc = pg->scpsys;
	void __iomem *spm = sc->base[SPM];
	void __iomem *ctrl = spm + pg->desc->ctrl;
	int ret;

	if (!on) {
		pg_update(ctrl, BIT(0), false);
		return 0;
	}

	if (!sc->base[APU_VCORE] || !sc->base[APU_CONN1] ||
	    !sc->base[APU_CONN2])
		return -ENODEV;

	pg_update(spm + EXT_BUCK_ISO, BIT(2), false);
	pg_update(spm + EXT_BUCK_ISO, BIT(5), false);
	pg_update(ctrl, BIT(0), true);
	ret = pg_wait(pg, spm + 0x178, NULL, BIT(5), true);
	if (ret)
		return ret;

	pg_write(sc->base[APU_VCORE] + 8, 0x0f);
	pg_write(sc->base[APU_CONN1] + 8, 0x37);
	pg_write(sc->base[APU_CONN2] + 8, 0x7fffe);
	return 0;
}

static int mt6877_pg_power(struct mt6877_pg *pg, bool on)
{
	const struct mt6877_pg_desc *d = pg->desc;
	const struct mt6877_power_status *s = &d->status;
	void __iomem *spm = pg->scpsys->base[SPM];
	void __iomem *ctrl = spm + d->ctrl;
	bool adsp = d->id == CLK_PG_ADSP_DORMANT;
	int ret;

	if (d->id == CLK_PG_MD)
		return mt6877_md_power(pg, on);
	if (d->id == CLK_PG_APU)
		return mt6877_apu_power(pg, on);

	if (on) {
		if (adsp)
			pg_update(spm + EXT_BUCK_ISO, BIT(0), false);
		pg_update(ctrl, PWR_ON, true);
		pg_update(ctrl, PWR_ON_2ND, true);
		ret = pg_wait(pg, spm + s->status, spm + s->status_2nd,
			      s->mask, true);
		if (ret)
			return ret;
		pg_update(ctrl, PWR_CLK_DIS, false);
		pg_update(ctrl, PWR_ISO, false);
		pg_update(ctrl, PWR_RST_B, true);
		if (adsp) {
			udelay(1);
			pg_update(ctrl, SRAM_ISOINT_B, true);
			udelay(1);
			pg_update(ctrl, SRAM_CKISO, false);
		}
		return 0;
	}

	if (adsp) {
		pg_update(ctrl, SRAM_CKISO, true);
		pg_update(ctrl, SRAM_ISOINT_B, false);
		udelay(1);
	}
	pg_update(ctrl, PWR_ISO, true);
	pg_update(ctrl, PWR_CLK_DIS, true);
	pg_update(ctrl, PWR_RST_B, false);
	pg_update(ctrl, PWR_ON, false);
	pg_update(ctrl, PWR_ON_2ND, false);
	ret = pg_wait(pg, spm + s->status, spm + s->status_2nd,
		      s->mask, false);
	if (!ret && adsp)
		pg_update(spm + EXT_BUCK_ISO, BIT(0), true);
	return ret;
}

static int mt6877_pg_sram(struct mt6877_pg *pg, bool on)
{
	void __iomem *ctrl = pg->scpsys->base[SPM] + pg->desc->ctrl;

	switch (pg->desc->id) {
	case CLK_PG_MD:
	case CLK_PG_CONN:
	case CLK_PG_APU:
	case CLK_PG_CSI:
		return 0;
	case CLK_PG_ADSP_DORMANT:
		pg_update(ctrl, SRAM_SLEEP_B, on);
		return pg_wait(pg, ctrl, NULL, SRAM_SLEEP_ACK, on);
	default:
		pg_update(ctrl, SRAM_PDN, !on);
		return pg_wait(pg, ctrl, NULL, SRAM_PDN_ACK, !on);
	}
}

static int mt6877_pg_bus(struct mt6877_pg *pg, bool on)
{
	const struct mt6877_pg_desc *d = pg->desc;
	void __iomem *infra = pg->scpsys->base[INFRACFG];
	const struct mt6877_protect *p;
	unsigned int i;
	int ret;

	if (on) {
		ret = mt6877_pg_sram(pg, true);
		if (ret)
			return ret;
		/* DISP and CAM do not release in reverse assertion order. */
		for (i = 0; i < d->nsteps; i++) {
			p = &d->protect[d->release[i]];
			pg_write(infra + mt6877_prot_regs[p->bank].clear,
				 p->mask);
		}
		return 0;
	}

	for (i = 0; i < d->nsteps; i++) {
		p = &d->protect[i];
		pg_write(infra + mt6877_prot_regs[p->bank].set, p->mask);
		ret = pg_wait(pg, infra + mt6877_prot_regs[p->bank].ack,
			      NULL, p->mask, true);
		if (ret)
			return ret;
	}
	return mt6877_pg_sram(pg, false);
}

/*
 * CCF holds its recursive prepare lock across both stages. Take the
 * IRQ-safe hardware lock only for the MMIO part, never across clk_prepare().
 */
static int mt6877_transition(struct mt6877_pg *pg, bool power, bool on)
{
	struct mt6877_scpsys *sc = pg->scpsys;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&sc->lock, flags);
#ifdef CONFIG_MTK_ECCCI_DRIVER
	if (pg->desc->id == CLK_PG_MD)
		pg->md_off_complete = false;
#endif
	if (power && !on)
		ret = mt6877_check_swcg(sc->dev, pg->desc->id);
	if (!ret)
		ret = power ? mt6877_pg_power(pg, on) : mt6877_pg_bus(pg, on);
#ifdef CONFIG_MTK_ECCCI_DRIVER
	/* Only unprepare reaches this point after the two bus ACKs.
	 * No new receipt on a skipped, partial, or failed transition. */
	if (pg->desc->id == CLK_PG_MD && !ret && power && !on) {
		pg->md_off_sequence = mt6877_md1_next_off(pg->md_off_sequence);
		pg->md_off_complete = true;
	}
#endif
	spin_unlock_irqrestore(&sc->lock, flags);
	if (ret && pg->desc->id == CLK_PG_DISP)
		dev_err(sc->dev, "PG_DISP %s %s failed (%d)\n",
			power ? "power" : "bus/SRAM", on ? "on" : "off", ret);
	return ret;
}

static int pg_take_ref(struct mt6877_pg *pg, const char *name, struct clk **ref)
{
	struct clk *clk;
	int ret;

	if (!name || *ref)
		return 0;

	clk = __clk_lookup(name);
	if (!clk) {
		dev_warn(pg->scpsys->dev, "%s cannot find %s\n",
			 pg->desc->name, name);
		return -ENOENT;
	}

	ret = clk_prepare_enable(clk);
	if (!ret)
		*ref = clk;
	return ret;
}

static void pg_drop_ref(struct clk **ref)
{
	if (*ref) {
		clk_disable_unprepare(*ref);
		*ref = NULL;
	}
}

static int pg_take_stage(struct mt6877_pg *pg,
			 const struct mt6877_stage *stage,
			 struct mt6877_refs *refs, bool temporary_only)
{
	unsigned int i;
	int ret;

	if (!temporary_only) {
		for (i = 0; i < ARRAY_SIZE(stage->keep) && stage->keep[i]; i++) {
			ret = pg_take_ref(pg, stage->keep[i], &refs->keep[i]);
			/* The Image ends this list at the first missing name. */
			if (ret == -ENOENT)
				break;
			if (ret)
				return ret;
		}
	}
	ret = pg_take_ref(pg, stage->temporary, &refs->temporary);
	return ret == -ENOENT ? 0 : ret;
}

static void pg_drop_stage(struct mt6877_refs *refs)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(refs->keep); i++)
		pg_drop_ref(&refs->keep[i]);
	pg_drop_ref(&refs->temporary);
}

/*
 * Image +64252c/+64ace8 use BRK on a stuck transition / active SWCG.
 * Keep the last safe resources and reject further transitions instead.
 * CCF has no error return from unprepare and drops the parent reference
 * even after a failure. Pin that parent before CCF unwinds. If a parent
 * cannot be prepared, inhibit its own power-off and walk up the PG tree.
 */
static int mt6877_pg_fault(struct mt6877_pg *pg, int err)
{
	struct clk_hw *parent;

	dev_err(pg->scpsys->dev, "%s transition stopped (%d)\n",
		pg->desc->name, err);
	while (!pg->failure) {
		pg->failure = err;
		parent = clk_hw_get_parent(&pg->hw);
		if (!parent || !clk_prepare(parent->clk))
			break;
		/* Every named PG parent belongs to this provider. */
		pg = to_mt6877_pg(parent);
	}
	return err;
}

static int mt6877_pg_prepare(struct clk_hw *hw)
{
	struct mt6877_pg *pg = to_mt6877_pg(hw);
	const struct mt6877_pg_desc *d = pg->desc;
	bool on;
	int ret;

	if (pg->failure)
		return pg->failure;
#ifdef CONFIG_MTK_ECCCI_DRIVER
	if (d->id == CLK_PG_MD) {
		ret = bl8000_md_start_permit(0);
		if (ret)
			return ret;
	}
#endif

	on = mt6877_pg_is_prepared(hw);
	ret = pg_take_stage(pg, &d->pre, &pg->pre, false);
	if (ret) {
		if (on)
			return mt6877_pg_fault(pg, ret);
		pg_drop_stage(&pg->pre);
		return ret;
	}
	if (!on) {
		ret = mt6877_transition(pg, true, true);
		if (ret)
			return mt6877_pg_fault(pg, ret);
	}

	ret = pg_take_stage(pg, &d->post, &pg->post, false);
	if (ret)
		return mt6877_pg_fault(pg, ret);
	if (!on) {
		ret = mt6877_transition(pg, false, true);
		if (ret)
			return mt6877_pg_fault(pg, ret);
	}

	pg_drop_ref(&pg->post.temporary);
	pg_drop_ref(&pg->pre.temporary);
	return 0;
}

static void mt6877_pg_unprepare(struct clk_hw *hw)
{
	struct mt6877_pg *pg = to_mt6877_pg(hw);
	const struct mt6877_pg_desc *d = pg->desc;
	bool on;
	int ret;

	if (pg->failure)
		return;

	on = mt6877_pg_is_prepared(hw);
	ret = pg_take_stage(pg, &d->pre, &pg->pre, true);
	if (ret)
		goto failed;
	ret = pg_take_stage(pg, &d->post, &pg->post, true);
	if (ret)
		goto failed;

	if (on) {
		ret = mt6877_transition(pg, false, false);
		if (ret)
			goto failed;
	}

	/*
	 * A domain left on by the bootloader may reach unprepare_unused
	 * without any retained references. Only undo our own acquisitions.
	 */
	pg_drop_stage(&pg->post);
	if (on) {
		ret = mt6877_transition(pg, true, false);
		if (ret)
			goto failed;
	}
	pg_drop_stage(&pg->pre);
	return;

failed:
	mt6877_pg_fault(pg, ret);
}

static const struct clk_ops mt6877_pg_ops = {
	.prepare = mt6877_pg_prepare,
	.unprepare = mt6877_pg_unprepare,
	.is_prepared = mt6877_pg_is_prepared,
};

/*
 * These ranges overlap syscon providers. Match of_iomap() in the factory
 * probe without claiming exclusive ownership of the physical resource.
 */
static void __iomem *mt6877_map(struct device *dev, struct device_node *np,
				unsigned int index)
{
	struct resource res;

	if (!np || of_address_to_resource(np, index, &res))
		return NULL;
	return devm_ioremap(dev, res.start, resource_size(&res));
}

static int mt6877_scpsys_probe(struct platform_device *pdev)
{
	static const char * const apu_nodes[] = {
		"mediatek,mt6877-apu_vcore",
		"mediatek,mt6877-apu_conn1",
		"mediatek,mt6877-apu_conn2",
	};
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *data;
	struct mt6877_scpsys *sc;
	struct mt6877_pg *pg;
	struct device_node *np;
	unsigned int i;
	int ret;

	sc = devm_kzalloc(dev, sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	sc->dev = dev;
	spin_lock_init(&sc->lock);
	for (i = SPM; i <= INFRA_PDN; i++) {
		sc->base[i] = mt6877_map(dev, dev->of_node, i);
		if (!sc->base[i])
			return -ENODEV;
	}

	for (i = 0; i < ARRAY_SIZE(apu_nodes); i++) {
		np = of_find_compatible_node(NULL, NULL, apu_nodes[i]);
		sc->base[APU_VCORE + i] = mt6877_map(dev, np, 0);
		of_node_put(np);
		if (!sc->base[APU_VCORE + i]) {
			dev_warn(dev, "APU mapping unavailable: %s\n",
				 apu_nodes[i]);
			break;
		}
	}

	data = mt6877_alloc_clks(dev, CLK_PG_NR_CLK);
	pg = devm_kcalloc(dev, ARRAY_SIZE(mt6877_domains), sizeof(*pg),
			  GFP_KERNEL);
	if (!data || !pg)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(mt6877_domains); i++) {
		const struct mt6877_pg_desc *d = &mt6877_domains[i];
		struct clk_init_data init = {
			.name = d->name,
			.ops = &mt6877_pg_ops,
			.parent_names = d->parent ? &d->parent : NULL,
			.num_parents = d->parent ? 1 : 0,
		};

		pg[i].scpsys = sc;
		pg[i].desc = d;
#ifdef CONFIG_MTK_ECCCI_DRIVER
		/* Preserve the inherited domain for the explicit first
		 * handoff. A passive probe must not cycle it at late init.
		 */
		if (d->id == CLK_PG_MD)
			init.flags |= CLK_IGNORE_UNUSED;
#endif
		ret = mt6877_add_clk(dev, data, d->id, &pg[i].hw, &init);
		if (ret)
			return ret;
	}
#ifdef CONFIG_MTK_ECCCI_DRIVER
	WRITE_ONCE(md1_hw, data->hws[CLK_PG_MD]);
	ret = devm_add_action_or_reset(dev, mt6877_md1_drop_hw,
				       data->hws[CLK_PG_MD]);
	if (ret)
		return ret;
#endif
	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

static const struct of_device_id mt6877_scpsys_match[] = {
	{ .compatible = "mediatek,mt6877-scpsys" },
	{ }
};

static struct platform_driver mt6877_scpsys_driver = {
	.probe = mt6877_scpsys_probe,
	.driver = {
		.name = "clk-mt6877-scpsys",
		.of_match_table = mt6877_scpsys_match,
		.suppress_bind_attrs = true,
	},
};

static int __init clk_mt6877_scpsys_init(void)
{
	return platform_driver_register(&mt6877_scpsys_driver);
}
arch_initcall_sync(clk_mt6877_scpsys_init);
