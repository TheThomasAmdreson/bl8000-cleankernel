// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 DCM at late init, BL8000 Image +0x1be47f8.
 * LK performs the hardware setup. INIT_DCM_TYPE_BY_K is zero here.
 * See Documentation/bl8000/dcm.rst for the two distinct paths.
 */
#define pr_fmt(fmt) "mt6877-dcm: " fmt

#include <linux/cache.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/of_address.h>
#include <linux/soc/mediatek/mt6877-dcm.h>

enum dcm_bank {
	INFRA_AO,
	INFRA_MEM,
	INFRA_BCRM,
	MP_CPUSYS,
	CPCCFG,
	NR_BANKS,
};

/* dcm_base_array +0x1dcd850. CPCCFG is inside the MP_CPUSYS range. */
static const struct {
	const char *name;
	phys_addr_t start;
	u32 size;
} dcm_banks[NR_BANKS] __initconst = {
	[INFRA_AO]   = { "infracfg_ao",     0x10001000, 0x1000 },
	[INFRA_MEM]  = { "infracfg_ao_mem", 0x10002000, 0x1000 },
	[INFRA_BCRM] = { "infra_ao_bcrm",   0x10022000, 0x1000 },
	[MP_CPUSYS]  = { "mp_cpusys_top",   0x0c538000, 0x5000 },
	[CPCCFG]     = { "cpccfg_reg",      0x0c53a800, 0x1000 },
};

struct dcm_reg {
	u8 bank;
	u16 offset;
};

/* dcm_dump_regs +0x896b4c. The diagnostic pass precedes the state
 * checks. In particular, the three memory registers are dump-only.
 */
static const struct dcm_reg dump_regs[] __initconst = {
	{ MP_CPUSYS, 0x22a0 }, { MP_CPUSYS, 0x22a4 },
	{ MP_CPUSYS, 0x22e0 }, { MP_CPUSYS, 0x2440 },
	{ MP_CPUSYS, 0x2500 }, { MP_CPUSYS, 0x2510 },
	{ MP_CPUSYS, 0x2518 }, { MP_CPUSYS, 0x25c0 },
	{ CPCCFG,    0x0100 }, { MP_CPUSYS, 0x4880 },
	{ MP_CPUSYS, 0x489c }, { INFRA_MEM, 0x0028 },
	{ INFRA_MEM, 0x002c }, { INFRA_MEM, 0x0034 },
	{ INFRA_BCRM, 0x038 }, { INFRA_BCRM, 0x03c },
	{ INFRA_AO,  0x0070 }, { INFRA_AO,  0x0074 },
	{ INFRA_AO,  0x00a0 }, { INFRA_AO,  0x0a30 },
};

#define ARMCORE_DCM	BIT(0)
#define MCUSYS_DCM	BIT(1)
#define INFRA_DCM	BIT(2)
#define STALL_DCM	BIT(7)
#define BIG_CORE_DCM	BIT(8)

/* init_dcm_type +0x1dcd84c. Each selected entry has default state 1.
 * BIG_CORE_DCM has no is_on callback and must not be reported as sampled.
 */
#define DCM_INIT_MASK	(ARMCORE_DCM | MCUSYS_DCM | INFRA_DCM | STALL_DCM | \
			 BIG_CORE_DCM)

struct dcm_check {
	u8 bank;
	u16 offset;
	u32 mask;
	u32 expected;
};

/* The four non-null is_on slots in dcm_array (+0x1dcd8a0). */
static const struct dcm_check armcore[] __initconst = {
	/* +0x896944: bus divider, CPU divider 0, CPU divider 1. */
	{ MP_CPUSYS, 0x22e0, 0x03000800, 0x03000800 },
	{ MP_CPUSYS, 0x22a0, 0x03000000, 0x03000000 },
	{ MP_CPUSYS, 0x22a4, 0x03000000, 0x03000000 },
};

static const struct dcm_check mcusys[] __initconst = {
	/* +0x8969ac: ADB, APB, CPUBIU, last core, misc, QDCM, EMI FIFO. */
	{ MP_CPUSYS, 0x2500, BIT(17),    BIT(17) },
	{ MP_CPUSYS, 0x2510, 0x00278000, 0x00278000 },
	{ MP_CPUSYS, 0x25c0, 0x00078000, 0x00078000 },
	{ MP_CPUSYS, 0x2518, BIT(5),     BIT(5) },
	{ MP_CPUSYS, 0x25c0, BIT(8),     BIT(8) },
	{ MP_CPUSYS, 0x4880, BIT(16),    BIT(16) },
	{ MP_CPUSYS, 0x2440, 0x0000ffff, 0x0000ffff },
	{ MP_CPUSYS, 0x22e0, BIT(31),    BIT(31) },
	{ MP_CPUSYS, 0x2518, 0x00000012, 0x00000012 },
	{ MP_CPUSYS, 0x2518, BIT(3),     BIT(3) },
	{ MP_CPUSYS, 0x4880, 0x0000000f, 0x0000000f },
	{ CPCCFG,    0x0100, 0x0000000f, 0x0000000f },
};

static const struct dcm_check infra[] __initconst = {
	/* +0x896894: AXIMEM, INFRA, P2P, PERI bus/module, BCRM. */
	{ INFRA_AO,   0xa30, 0x0007f000, 0x00030000 },
	{ INFRA_AO,   0x070, 0x409003fb, 0x40900203 },
	{ INFRA_AO,   0x0a0, 0x0000000f, 0x00000000 },
	{ INFRA_AO,   0x074, 0x003f83fb, 0x003f83e3 },
	{ INFRA_AO,   0x074, BIT(29),    BIT(29) },
	{ INFRA_BCRM, 0x038, 0x001f0083, 0x00000083 },
	{ INFRA_BCRM, 0x03c, 0x000f8040, 0x00000040 },
};

static const struct dcm_check stall[] __initconst = {
	/* +0x896a74: two independent samples of MP0_DCM_CFG7. */
	{ MP_CPUSYS, 0x489c, BIT(0), BIT(0) },
	{ MP_CPUSYS, 0x489c, BIT(4), BIT(4) },
};

static const struct {
	u32 type;
	const struct dcm_check *checks;
	unsigned int count;
} dcm_groups[] __initconst = {
	{ ARMCORE_DCM, armcore, ARRAY_SIZE(armcore) },
	{ MCUSYS_DCM,  mcusys,  ARRAY_SIZE(mcusys) },
	{ INFRA_DCM,   infra,   ARRAY_SIZE(infra) },
	{ STALL_DCM,   stall,   ARRAY_SIZE(stall) },
};

/* The Image observes INFRA_EMI_DCM_CFG0, CFG1 and CFG3 at +0x896ce8,
 * +0x896d04 and +0x896d20. Reuse those three samples, without touching
 * the live controls at +0x178 and +0x17c or changing the DCM policy.
 */
enum emi_boot_state {
	EMI_BOOT_UNKNOWN,
	EMI_BOOT_REFERENCE,
	EMI_BOOT_OTHER,
	EMI_BOOT_PARTIAL,
	EMI_BOOT_ONES,
	EMI_BOOT_ZERO,
};

static enum emi_boot_state emi_boot __ro_after_init;

const char *mt6877_dcm_emi_boot(void)
{
	switch (READ_ONCE(emi_boot)) {
	case EMI_BOOT_REFERENCE:
		return "reference";
	case EMI_BOOT_OTHER:
		return "other";
	case EMI_BOOT_PARTIAL:
		return "partial";
	case EMI_BOOT_ONES:
		return "all_ones";
	case EMI_BOOT_ZERO:
		return "all_zero";
	default:
		return "unknown";
	}
}

struct emi_boot_sample {
	u32 cfg0, cfg1, cfg3;
	unsigned int seen, count;
};

static void __init emi_boot_record(struct emi_boot_sample *s,
				   u16 offset, u32 value)
{
	switch (offset) {
	case 0x28:
		s->cfg0 = value;
		s->seen |= BIT(0);
		break;
	case 0x2c:
		s->cfg1 = value;
		s->seen |= BIT(1);
		break;
	case 0x34:
		s->cfg3 = value;
		s->seen |= BIT(2);
		break;
	default:
		return;
	}
	s->count++;
}

static enum emi_boot_state __init
emi_boot_classify(const struct emi_boot_sample *s)
{
	if (s->seen != GENMASK(2, 0) || s->count != 3)
		return EMI_BOOT_UNKNOWN;
	if (s->cfg0 == U32_MAX && s->cfg1 == U32_MAX && s->cfg3 == U32_MAX)
		return EMI_BOOT_ONES;
	if (s->cfg0 == U32_MAX || s->cfg1 == U32_MAX || s->cfg3 == U32_MAX)
		return EMI_BOOT_PARTIAL;
	if (!(s->cfg0 | s->cfg1 | s->cfg3))
		return EMI_BOOT_ZERO;

	/* Image +0x895de4, also +0x1a53210 and +0x1a5393c. The low
	 * seven bits of an all-ones first word alone would match.
	 */
	if ((s->cfg0 & 0x7f) == 0x7f && s->cfg1 == 0x40388000 &&
	    s->cfg3 == 0xff)
		return EMI_BOOT_REFERENCE;
	return EMI_BOOT_OTHER;
}

static void __init dcm_dump_regs(void __iomem **base)
{
	struct emi_boot_sample sample = { };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(dump_regs); i++) {
		const struct dcm_reg *reg = &dump_regs[i];
		u32 value = readl_relaxed(base[reg->bank] + reg->offset);

		if (reg->bank == INFRA_MEM)
			emi_boot_record(&sample, reg->offset, value);
		pr_debug("%s+%#x = %#010x\n", dcm_banks[reg->bank].name,
			 reg->offset, value);
	}
	WRITE_ONCE(emi_boot, emi_boot_classify(&sample));
}

static void __init dcm_sync_hw_state(void __iomem **base)
{
	/* +0x896f24 modifies only software defaults. +0x8974f0 replaces
	 * current state for groups with an is_on callback. Use fresh reads
	 * for every predicate, even if an earlier predicate was false.
	 */
	u32 state = DCM_INIT_MASK;
	unsigned int group, i;

	for (group = 0; group < ARRAY_SIZE(dcm_groups); group++) {
		const struct dcm_check *checks = dcm_groups[group].checks;

		for (i = 0; i < dcm_groups[group].count; i++) {
			const struct dcm_check *c = &checks[i];
			u32 value = readl_relaxed(base[c->bank] + c->offset);

			if ((value & c->mask) != c->expected)
				state &= ~dcm_groups[group].type;
		}
	}
	pr_info("defaults %#x, ARMCORE=%d MCUSYS=%d INFRA=%d STALL=%d\n",
		(unsigned int)DCM_INIT_MASK, !!(state & ARMCORE_DCM),
		!!(state & MCUSYS_DCM), !!(state & INFRA_DCM),
		!!(state & STALL_DCM));
}

static int __init mt_dcm_init(void)
{
	void __iomem *base[NR_BANKS];
	struct device_node *np;
	struct resource res;
	unsigned int i;
	int ret = -1;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6877-dcm");
	if (!of_device_is_available(np)) {
		pr_err("missing or disabled DCM node\n");
		of_node_put(np);
		return -1;
	}

	/* +0x89674c maps shared ranges by index without claiming them.
	 * Validate all five resources before the first register access.
	 */
	for (i = 0; i < NR_BANKS; i++) {
		if (of_address_to_resource(np, i, &res) ||
		    res.start != dcm_banks[i].start ||
		    resource_size(&res) != dcm_banks[i].size) {
			pr_err("unexpected range for %s\n", dcm_banks[i].name);
			goto out;
		}
		base[i] = ioremap(res.start, resource_size(&res));
		if (!base[i]) {
			pr_err("cannot map %s\n", dcm_banks[i].name);
			goto out;
		}
	}

	dcm_dump_regs(base);
	dcm_sync_hw_state(base);
	ret = 0;
out:
	while (i)
		iounmap(base[--i]);
	of_node_put(np);
	return ret;
}
late_initcall(mt_dcm_init);
