// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 EMI memory protection. Image +0x7facec..+0x7fb118,
 * +0x7fb408..+0x7fc27c, +0x1bdf33c, +0x1be13ec and +0x1beaf50.
 * Only the AP and the fixed factory shared-memory policies are exposed.
 */
#include <linux/arm-smccc.h>
#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/soc/mediatek/mt6877-emi.h>
#include <linux/soc/mediatek/mt6877-mcupm.h>
#include <linux/soc/mediatek/mt6877-sspm.h>

#define EMI_MPU_SMC		0xc200050b
#define EMI_REGION_AP		31
#define EMI_DOMAIN_CNT		16
#define EMI_DOMAIN_GROUP	8
#define EMI_ALIGN		16
#define EMI_LOCK		BIT(31)
#define EMI_REGION_SSPM		5
#define EMI_REGION_SCP		7
#define EMI_REGION_WLAN		18
#define EMI_REGION_MCUPM	19
#define EMI_REGION_CONN		27

struct emi_policy {
	const char *compatible;
	u32 region;
	u32 domain;
	u32 size;
};

static const struct emi_policy scp = {
	"mediatek,reserve-memory-scp_share", EMI_REGION_SCP, 3, 0x320000,
};
static const struct emi_policy sspm = {
	"mediatek,reserve-memory-sspm_share", EMI_REGION_SSPM, 8, 0x510000,
};
static const struct emi_policy mcupm = {
	"mediatek,reserve-memory-mcupm_share", EMI_REGION_MCUPM, 14, 0x610000,
};

/* Factory table, validated before the locked AP policy can be issued. */
static const u32 ap_apc[EMI_DOMAIN_CNT] = {
	0, 5, 5, 5, 2, 0, 6, 5, 0, 0, 5, 0, 0, 0, 5, 5,
};
static const u32 emi_dump[] = { 0x1f0, 0x1f8, 0x1fc };
static const u32 emi_clear[] = {
	0x160, 0xffffffff, 16, 0x200, 3, 16, 0x1f0, BIT(31), 1,
};
static const u32 emi_clear_md[] = { 0x1fc, BIT(31), 1 };

struct mt6877_emimpu {
	struct device *dev;
	void __iomem *cen;
	u64 start;
	u64 end;
	bool ap_installed;
	u32 ap_ack; /* confirmed groups of the single AP initialization */
#ifdef CONFIG_MTK_BL8000_WLAN
	u32 wlan_ack;
#endif
};

static DEFINE_MUTEX(emi_lock);
static struct mt6877_emimpu *emi;
static bool shares_due;
static bool ap_due;
static unsigned long attempted;

static bool emi_matches(struct device_node *np, const char *name,
			const u32 *values, unsigned int count)
{
	u32 data[EMI_DOMAIN_CNT];

	return count <= ARRAY_SIZE(data) &&
		of_property_count_u32_elems(np, name) == count &&
		!of_property_read_u32_array(np, name, data, count) &&
		!memcmp(data, values, count * sizeof(*values));
}

static int emi_set_region(u32 region, u64 first, u64 last, const u32 *apc)
{
	struct arm_smccc_res res;
	u32 ack = 0;
	int group, d;

	lockdep_assert_held(&emi_lock);
	if (!emi)
		return -EPROBE_DEFER;
	if (first < emi->start || last < first || last > emi->end ||
	    !IS_ALIGNED(first, SZ_64K) || !IS_ALIGNED(last + 1, SZ_64K) ||
	    (last >> EMI_ALIGN) > GENMASK(23, 0))
		return -ERANGE;

	/* Two groups, high to low. The lock flag belongs to group 0 only. */
	for (group = EMI_DOMAIN_CNT / EMI_DOMAIN_GROUP - 1; group >= 0; group--) {
		u32 permissions = 0;

		for (d = 0; d < EMI_DOMAIN_GROUP; d++)
			permissions |= (apc[group * EMI_DOMAIN_GROUP + d] & 7)
					<< (d * 3);
		if (!group && (region == EMI_REGION_AP ||
			       region == EMI_REGION_WLAN))
			permissions |= EMI_LOCK;
		arm_smccc_smc(EMI_MPU_SMC, 0,
			      (region << 24) | (first >> EMI_ALIGN),
			      (group << 24) | (last >> EMI_ALIGN),
			      permissions, 0, 0, 0, &res);
#ifdef CONFIG_MTK_BL8000_WLAN
		/* BL31 records the lock request separately from the readable
		 * permission bits. Keep proof of both responses for this boot. */
		if (region == EMI_REGION_WLAN) {
			if (res.a0)
				return -EIO;
			emi->wlan_ack |= BIT(group);
		}
#endif
		/* Observe the two existing AP commands independently. An explicit
		 * zero result is necessary but does not prove lock state. */
		if (region == EMI_REGION_AP && !res.a0 &&
		    (group || (permissions & EMI_LOCK)))
			ack |= BIT(group);
		if ((s32)res.a0 < 0) {
			dev_err(emi->dev, "firmware refused EMI region %u group %d\n",
				region, group);
			return -EIO;
		}
	}
	if (region == EMI_REGION_AP)
		emi->ap_ack = ack;
	return 0;
}

static int emi_protect_share_locked(const struct emi_policy *policy,
			     phys_addr_t expect, size_t size)
{
	struct reserved_mem *rmem;
	struct device_node *np;
	u32 apc[EMI_DOMAIN_CNT];
	int i;

	lockdep_assert_held(&emi_lock);
	np = of_find_compatible_node(NULL, NULL, policy->compatible);
	if (!np || !of_device_is_available(np) ||
	    !of_property_read_bool(np, "no-map")) {
		of_node_put(np);
		return -ENODEV;
	}
	rmem = of_reserved_mem_lookup(np);
	of_node_put(np);
	if (!rmem || !rmem->base || rmem->size != policy->size ||
	    (size && (rmem->base != expect || rmem->size != size)))
		return -EINVAL;
	for (i = 0; i < EMI_DOMAIN_CNT; i++)
		apc[i] = 5;
	apc[0] = 0;
	apc[policy->domain] = 0;
	return emi_set_region(policy->region, rmem->base,
			      rmem->base + rmem->size - 1, apc);
}

int mt6877_emi_protect_scp(phys_addr_t start, size_t size)
{
	int ret;

	if (!size || !start)
		return -EINVAL;
	mutex_lock(&emi_lock);
	ret = emi_protect_share_locked(&scp, start, size);
	mutex_unlock(&emi_lock);
	return ret;
}

#ifdef CONFIG_MTK_BL8000_CONNINFRA
/* conninfra.ko +0x11784..0x11810. No caller-selectable domains.
 * Accept only the complete, dedicated no-map CONNSYS reservation.
 * A WLAN DMA allocation is a different pool.
 */
int mt6877_emi_protect_conn(phys_addr_t start, size_t size)
{
	static const u32 apc[EMI_DOMAIN_CNT] = {
		0, 5, 0, 0, 5, 5, 5, 5,
		5, 5, 5, 5, 5, 5, 5, 5,
	};
	struct device_node *consumer, *np;
	struct reserved_mem *mem;
	int ret = -EINVAL;

	if (size != 0x780000 || !IS_ALIGNED(start, SZ_1M) ||
	    start < 0x50000000ULL || start > 0x90000000ULL - size)
		return -ERANGE;
	consumer = of_find_node_by_path("/consys@18000000");
	if (!consumer || !of_device_is_available(consumer) ||
	    !of_device_is_compatible(consumer, "mediatek,mt6877-consys"))
		goto put;
	np = of_parse_phandle(consumer, "memory-region", 0);
	if (np && of_device_is_available(np) &&
	    of_device_is_compatible(np, "mediatek,consys-reserve-memory") &&
	    of_property_read_bool(np, "no-map") &&
	    !of_property_read_bool(np, "reusable")) {
		mem = of_reserved_mem_lookup(np);
		if (mem && mem->base == start && mem->size == size) {
			mutex_lock(&emi_lock);
			ret = emi_set_region(EMI_REGION_CONN, start, start + size - 1, apc);
			mutex_unlock(&emi_lock);
		}
	}
	of_node_put(np);
put:
	of_node_put(consumer);
	return ret;
}
#endif

#if defined(CONFIG_MTK_NET_CCMNI) || defined(CONFIG_MTK_BL8000_WLAN)
/*
 * Image emimpu_ctrl_show +7fc304..+7fc41c. READ is subcommand 2.
 * Do not expose a monitor call, a dump or a setter to device drivers.
 * A successful LK load alone is insufficient to prove the current policy.
 */
struct emi_observed {
	u32 sa, ea, apc[2];
};

static u32 emi_read(unsigned int field, unsigned int id, unsigned int group)
{
	struct arm_smccc_res result;

	arm_smccc_smc(EMI_MPU_SMC, 2, field, id, group, 0, 0, 0, &result);
	return (u32)result.a0;
}

static void emi_read_rule(unsigned int id, struct emi_observed *v)
{
	v->sa = emi_read(0, id, 0);
	v->ea = emi_read(1, id, 0);
	v->apc[0] = emi_read(2, id, 0);
	v->apc[1] = emi_read(2, id, 1);
}

#endif

#ifdef CONFIG_MTK_BL8000_WLAN
#include "mt6877-wlan-emi.h"
#endif

#ifdef CONFIG_MTK_NET_CCMNI
/* This only classifies a rejected read. Image +7fc330..+7fc390 uses
 * DRAM-relative SA/EA; SET takes a different address representation.
 * Never use an apparent absolute match to change the accepted origin.
 */
static bool emi_md_absolute(const struct mt6877_md_emi_bank *bank,
			    const struct emi_observed *v)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bank->rules); i++) {
		const struct mt6877_md_emi_rule *r = &bank->rules[i];
		unsigned int id = i < 7 ? 10 + i : 22;

		if (r->id != id || v[id].sa != (r->first >> EMI_ALIGN) ||
		    v[id].ea != (r->last >> EMI_ALIGN))
			return false;
	}
	return true;
}

/* A constant return for every register and group cannot attest the
 * active policy. A set bit 31 alone is NOT a signed firmware errno.
 */
static bool emi_md_flat(const struct emi_observed *v)
{
	unsigned int i;
	u32 word = v[0].sa;

	for (i = 0; i <= EMI_REGION_AP; i++)
		if (v[i].sa != word || v[i].ea != word ||
		    v[i].apc[0] != word || v[i].apc[1] != word)
			return false;
	return true;
}

static int emi_md_policy(const struct mt6877_md_emi_bank *bank,
			 const struct emi_observed *v, const char **reason)
{
	const struct emi_observed *ap = &v[EMI_REGION_AP];
	const struct mt6877_md_emi_rule *r;
	u64 limit = (u64)bank->base + SZ_512M;
	const u32 fields = GENMASK(23, 0);
	const u32 all = GENMASK(ARRAY_SIZE(bank->rules) - 1, 0);
	u32 expected[2] = {}, seen = 0, missing_lock = 0;
	unsigned int i, id;
	bool ap_locked;

	lockdep_assert_held(&emi_lock);
	if (emi_md_flat(v)) {
		*reason = ap->sa ? "emi-read-invalid" : "emi-read-empty";
		return -EACCES;
	}
	if (ap->sa == (emi->start >> EMI_ALIGN) &&
	    ap->ea == (emi->end >> EMI_ALIGN)) {
		*reason = emi_md_absolute(bank, v) ? "emi-ap-views" :
						    "emi-ap-origin";
		return -EACCES;
	}
	if (ap->sa) {
		*reason = "emi-ap-start";
		return -EACCES;
	}
	if (ap->ea != ((emi->end - emi->start) >> EMI_ALIGN)) {
		*reason = "emi-ap-end";
		return -EACCES;
	}

	/* READ consumes eight 3-bit fields in each group, +7fc3ec..+7fc418.
	 * Check the entire permission payload and the reserved bits. A
	 * lock which is not independently visible still vetoes DMA below.
	 */
	for (i = 0; i < EMI_DOMAIN_CNT; i++)
		expected[i / 8] |= ap_apc[i] << (3 * (i % 8));
	if ((ap->apc[0] & fields) == expected[1] &&
	    (ap->apc[1] & fields) == expected[0] && expected[0] != expected[1]) {
		*reason = "emi-ap-order";
		return -EACCES;
	}
	if ((ap->apc[0] & GENMASK(30, 24)) || (ap->apc[1] & ~fields)) {
		*reason = "emi-ap-format";
		return -EACCES;
	}
	if (((ap->apc[0] >> 3) & 7) != 5 || ap_apc[1] != 5) {
		*reason = "emi-ap-d1";
		return -EACCES;
	}
	if ((ap->apc[0] & fields) != expected[0]) {
		*reason = "emi-ap-low";
		return -EACCES;
	}
	if (ap->apc[1] != expected[1]) {
		*reason = "emi-ap-high";
		return -EACCES;
	}
	ap_locked = !!(ap->apc[0] & EMI_LOCK);
	if (emi_md_absolute(bank, v)) {
		*reason = "emi-md-origin";
		return -EACCES;
	}

	for (id = 0; id < EMI_REGION_AP; id++) {
		u64 first, last;
		u32 d1;

		*reason = "emi-range";
		if (v[id].sa > v[id].ea || v[id].ea > ap->ea)
			return -ERANGE;
		first = emi->start + ((u64)v[id].sa << EMI_ALIGN);
		last = emi->start + ((u64)v[id].ea << EMI_ALIGN) + SZ_64K - 1;
		if (first >= limit || last < bank->base)
			continue;

		/* No lower rule may grant domain 1 access to a returned page
		 * or DPM. Never rely on priority between overlapping rules.
		 */
		*reason = "emi-permission";
		if ((v[id].apc[0] & GENMASK(30, 24)) ||
		    (v[id].apc[1] & ~fields))
			return -EBADMSG;
		d1 = (v[id].apc[0] >> 3) & 7;
		*reason = "emi-owner";
		if (id >= 10 && id <= 16)
			i = id - 10;
		else if (id == 22)
			i = 7;
		else if (d1 == 5)
			continue;
		else
			return -EACCES;
		r = &bank->rules[i];
		if (r->id != id || r->first != first || r->last != last ||
		    first < bank->base || last >= limit)
			return -ERANGE;
		*reason = "emi-md-d1";
		if ((d1 != 0 && d1 != 4) || d1 != ((r->apc[0] >> 3) & 7))
			return -EACCES;
		*reason = "emi-permission";
		if (!(r->apc[0] & EMI_LOCK) || (r->apc[0] & GENMASK(30, 24)) ||
		    (v[id].apc[0] & fields) != (r->apc[0] & fields) ||
		    v[id].apc[1] != r->apc[1])
			return -EACCES;
		if (!(v[id].apc[0] & EMI_LOCK))
			missing_lock |= BIT(i);
		seen |= BIT(i);
	}
	if (seen != all) {
		*reason = "emi-coverage";
		return -ENODATA;
	}

	/* Defer just the lock verdict so a lack of visible lock bits
	 * cannot hide a different D1, wrong owner or incomplete coverage.
	 * No request, cached LK word or prior SET status substitutes for
	 * observing all nine locks in the two matching READ snapshots.
	 */
	if (!ap_locked || missing_lock) {
		/* Stock BL31 +caf4 stores a private flag and +cb50 strips
		 * it from APC. Matching this shape is not proof that this
		 * boot accepted all LK locks. No call is made to test them.
		 */
		if (!ap_locked && missing_lock == all && emi->ap_ack == GENMASK(1, 0)) {
			/* Every readable permission matched. This is a missing
			 * attestation capability, not a domain permission fault.
			 * No address or grant is issued here. The separate LK
			 * owner can classify a verified EEA session explicitly.
			 */
			*reason = "emi-swlock-shape";
			return -EOPNOTSUPP;
		}
		if (!ap_locked && missing_lock == all)
			*reason = "emi-lock-unseen";
		else if (!ap_locked)
			*reason = missing_lock ? "emi-lock-mixed" : "emi-ap-lock";
		else
			*reason = missing_lock == all ? "emi-md-lock" : "emi-lock";
		return -EACCES;
	}
	if (emi->ap_ack != GENMASK(1, 0)) {
		*reason = "emi-ap-ack";
		return -EACCES;
	}
	*reason = "ok";
	return 0;
}

/* Process context only. Check both full snapshots while the other
 * board EMI clients are excluded. Neither read path changes any APC.
 */
int mt6877_emi_verify_md(const struct mt6877_md_emi_bank *bank, const char **reason)
{
	struct emi_observed snapshot[EMI_REGION_AP + 1], again;
	unsigned int i;
	int ret = -ENODEV;

	if (!reason || !bank)
		return -EINVAL;
	*reason = "emi-unready";
	if (in_interrupt() || irqs_disabled() || in_atomic())
		return -EWOULDBLOCK;
	mutex_lock(&emi_lock);
	if (!emi || !emi->ap_installed)
		goto out;
	if (bank->base < emi->start || !IS_ALIGNED(bank->base, SZ_32M) ||
	    (u64)bank->base + SZ_512M - 1 > min_t(u64, emi->end, U32_MAX)) {
		*reason = "emi-range";
		ret = -ERANGE;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(snapshot); i++)
		emi_read_rule(i, &snapshot[i]);
	for (i = 0; i < ARRAY_SIZE(snapshot); i++) {
		emi_read_rule(i, &again);
		if (memcmp(&again, &snapshot[i], sizeof(again))) {
			*reason = "emi-changed";
			ret = -EAGAIN;
			goto out;
		}
	}
	ret = emi_md_policy(bank, snapshot, reason);
out:
	mutex_unlock(&emi_lock);
	return ret;
}
#endif

/* Device registration and the service handshakes may complete after the
 * factory late_initcall boundary. Serialize all three events. Never repeat
 * partially accepted firmware commands just because another client binds.
 */
static int emi_apply_due_locked(void)
{
	int cpu = 0, sys = 0, ap = 0;

	lockdep_assert_held(&emi_lock);
	if (!emi || !shares_due)
		return 0;
	if (IS_ENABLED(CONFIG_MTK_TINYSYS_MCUPM_SUPPORT) &&
	    !(attempted & BIT(EMI_REGION_MCUPM)) && mt6877_mcupm_service_ready()) {
		attempted |= BIT(EMI_REGION_MCUPM);
		cpu = emi_protect_share_locked(&mcupm, 0, 0);
	}
	if (IS_ENABLED(CONFIG_MTK_TINYSYS_SSPM_SUPPORT) &&
	    !(attempted & BIT(EMI_REGION_SSPM)) && mt6877_sspm_service_ready()) {
		attempted |= BIT(EMI_REGION_SSPM);
		sys = emi_protect_share_locked(&sspm, 0, 0);
	}
	if (ap_due && !(attempted & BIT(EMI_REGION_AP))) {
		attempted |= BIT(EMI_REGION_AP);
		ap = emi_set_region(EMI_REGION_AP, emi->start, emi->end, ap_apc);
		emi->ap_installed = !ap;
	}
	if (cpu || sys || ap)
		dev_err(emi->dev, "EMI setup: MCUPM %d SSPM %d AP %d\n",
			cpu, sys, ap);
	return cpu ?: sys ?: ap;
}

static int emi_apply_due(void)
{
	int ret;

	mutex_lock(&emi_lock);
	ret = emi_apply_due_locked();
	mutex_unlock(&emi_lock);
	return ret;
}

void mt6877_emi_mcupm_ready(void)
{
	emi_apply_due();
}

void mt6877_emi_sspm_ready(void)
{
	emi_apply_due();
}

static void emi_ack(void __iomem *base, const u32 *tuples, int words)
{
	unsigned int i, j;

	for (i = 0; i < words; i += 3)
		for (j = 0; j < tuples[i + 2]; j++)
			writel(tuples[i + 1], base + tuples[i] + 4 * j);
}

/* Both dump and clear operations use the phandle's EMICEN window. */
static irqreturn_t emimpu_violation_irq(int irq, void *arg)
{
	struct mt6877_emimpu *mpu = arg;
	u32 status[ARRAY_SIZE(emi_dump)];
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(status); i++)
		status[i] = readl(mpu->cen + emi_dump[i]);
#ifdef CONFIG_MTK_BL8000_WLAN
	emi_wlan_observe_fault(status);
#endif
	if (status[0] || status[1] || status[2])
		dev_err_ratelimited(mpu->dev, "EMI violation %08x %08x %08x\n",
				    status[0], status[1], status[2]);
	emi_ack(mpu->cen, emi_clear, ARRAY_SIZE(emi_clear));
	emi_ack(mpu->cen, emi_clear_md, ARRAY_SIZE(emi_clear_md));
	return IRQ_HANDLED;
}

static int emimpu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node, *cen;
	struct resource res;
	struct mt6877_emimpu *mpu;
	u32 domains, regions, align, ap;
	int irq, ret;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	if (of_property_read_u32(np, "domain_cnt", &domains) ||
	    of_property_read_u32(np, "region_cnt", &regions) ||
	    of_property_read_u32(np, "addr_align", &align) ||
	    of_property_read_u32(np, "ap_region", &ap) ||
	    domains != EMI_DOMAIN_CNT || regions != 32 || align != EMI_ALIGN ||
	    ap != EMI_REGION_AP ||
	    !emi_matches(np, "ap_apc", ap_apc, ARRAY_SIZE(ap_apc)) ||
	    !emi_matches(np, "dump", emi_dump, ARRAY_SIZE(emi_dump)) ||
	    !emi_matches(np, "clear", emi_clear, ARRAY_SIZE(emi_clear)) ||
	    !emi_matches(np, "clear_md", emi_clear_md, ARRAY_SIZE(emi_clear_md)))
		return -EINVAL;

	mpu = devm_kzalloc(dev, sizeof(*mpu), GFP_KERNEL);
	if (!mpu)
		return -ENOMEM;
	mpu->dev = dev;
	if (of_property_read_u64(np, "dram_start", &mpu->start) ||
	    of_property_read_u64(np, "dram_end", &mpu->end) ||
	    mpu->start != 0x40000000 || mpu->end < mpu->start ||
	    !IS_ALIGNED(mpu->end + 1, SZ_64K) || (mpu->end >> 40))
		return -EINVAL;

	cen = of_parse_phandle(np, "mediatek,emi-reg", 0);
	if (!cen)
		return -ENODEV;
	ret = of_address_to_resource(cen, 0, &res);
	of_node_put(cen);
	if (ret || res.start != 0x10219000 || resource_size(&res) < 0x240)
		return -EINVAL;
	mpu->cen = devm_ioremap(dev, res.start, resource_size(&res));
	if (!mpu->cen)
		return -ENOMEM;
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	ret = devm_request_irq(dev, irq, emimpu_violation_irq, 0, "emimpu", mpu);
	if (ret)
		return ret;
	mutex_lock(&emi_lock);
	if (emi)
		ret = -EBUSY;
	else {
		emi = mpu;
		emi_apply_due_locked();
	}
	mutex_unlock(&emi_lock);
	return ret;
}

static const struct of_device_id emimpu_of_ids[] = {
	{ .compatible = "mediatek,mt6877-emimpu" },
	{ }
};

static struct platform_driver emimpu_driver = {
	.probe = emimpu_probe,
	.driver = {
		.name = "mt6877-emimpu",
		.of_match_table = emimpu_of_ids,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(emimpu_driver);

static int __init emi_init_shares(void)
{
	int ret;

	mutex_lock(&emi_lock);
	shares_due = true;
	ret = emi_apply_due_locked();
	mutex_unlock(&emi_lock);
	return ret;
}
late_initcall(emi_init_shares);

static int __init emimpu_ap_region_init(void)
{
	int ret;

	mutex_lock(&emi_lock);
	ap_due = true;
	ret = emi_apply_due_locked();
	mutex_unlock(&emi_lock);
	return ret;
}
late_initcall_sync(emimpu_ap_region_init);
