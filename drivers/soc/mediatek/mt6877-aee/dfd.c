// SPDX-License-Identifier: GPL-2.0
/*
 * MT6877 DFD handoff. LK +0x1ae30..+0x1afa0 and +0x41ac8,
 * kernel Image +0x1bf3738, +0x1bf3a24, +0x1bf69d8 and +0xb66d04.
 * No writable diagnostics and no mapping of the shared payload here.
 */
#include <linux/arm-smccc.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/soc/mediatek/mt6877-dbgtop.h>

#include "mrdump.h"

#define DFD_PLATFORM_FLAG	0xdb45
#define DFD_FLAG_SIZE		16
#define DFD_FLAG_SLOTS		3
#define DFD_DEBUG_START		0x11d800
#define DFD_DEBUG_END		0x11dc00
#define DFD_BASE_SIZE		0xbf000
#define DFD_CHAIN_LENGTH	0xbe2b
#define DFD_TIMEOUT		0xc8
#define DFD_LATCH		0x44
#define DFD_SMC			0xc2000205
#define DFD_SETUP		0x99716150

static struct {
	u64 address;
	u32 flag_address;
} dfd __initdata;

static u32 __init plat_sram_flag_address(struct device_node *chosen)
{
	u32 max, key, base, size;
	unsigned int i;

	if (of_property_read_u32(chosen, "plat_dbg_info,max", &max) ||
	    max != DFD_FLAG_SLOTS)
		return 0;
	for (i = 0; i < max; i++) {
		if (of_property_read_u32_index(chosen, "plat_dbg_info,key", i, &key))
			return 0;
		if (key != DFD_PLATFORM_FLAG)
			continue;
		if (of_property_read_u32_index(chosen, "plat_dbg_info,base", i, &base) ||
		    of_property_read_u32_index(chosen, "plat_dbg_info,size", i, &size))
			return 0;
		if (size != DFD_FLAG_SIZE || !IS_ALIGNED(base, 4) ||
		    base < DFD_DEBUG_START || base > DFD_DEBUG_END - size)
			return 0;
		return base;
	}
	return 0;
}

/* LK selects non-cacheable shared memory user 10. Its first allocation
 * has offset zero (LK +0x24140) and non-cache DFD size +0x7dc10.
 */
static bool __init dfd_reserved(u64 addr)
{
	struct device_node *node;
	struct reserved_mem *rmem;
	bool ok;

	node = of_find_compatible_node(NULL, NULL, "mediatek,ap_md_nc_smem");
	if (!node)
		return false;
	rmem = of_reserved_mem_lookup(node);
	ok = of_device_is_available(node) && rmem && rmem->base == addr &&
		rmem->size >= DFD_BASE_SIZE;
	of_node_put(node);
	return ok;
}

static bool __init dfd_matches(struct device_node *np, const char *name, u32 v)
{
	u32 value;

	return !of_property_read_u32(np, name, &value) && value == v;
}

static int __init dfd_init(void)
{
	struct device_node *np, *cache, *chosen;
	bool supported;
	u32 addr_low;
	u64 addr;

	if (!of_machine_is_compatible("mediatek,MT6877"))
		return 0;
	np = of_find_compatible_node(NULL, NULL, "mediatek,dfd");
	cache = of_find_compatible_node(NULL, NULL, "mediatek,dfd_cache");
	supported = np && of_device_is_available(np) && cache &&
		dfd_matches(np, "mediatek,enabled", 1) &&
		dfd_matches(np, "mediatek,chain_length", DFD_CHAIN_LENGTH) &&
		dfd_matches(np, "mediatek,check_dfd_support", 1) &&
		dfd_matches(np, "mediatek,dfd_latch_offset", DFD_LATCH) &&
		dfd_matches(np, "mediatek,rg_dfd_timeout", DFD_TIMEOUT) &&
		dfd_matches(cache, "mediatek,enabled", 0);
	of_node_put(cache);
	of_node_put(np);
	if (!supported)
		return 0;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return 0;
	/* +0x1af1a writes the low word under this misleading property name. */
	if (!of_property_read_u64(chosen, "dfd,base_addr", &addr) &&
	    !of_property_read_u32(chosen, "dfd,base_addr_msb", &addr_low) &&
	    addr && !(addr >> 33) && IS_ALIGNED(addr, PAGE_SIZE) &&
	    addr_low == lower_32_bits(addr) && dfd_reserved(addr)) {
		dfd.flag_address = plat_sram_flag_address(chosen);
		if (dfd.flag_address)
			dfd.address = addr;
	}
	of_node_put(chosen);
	return 0;
}
core_initcall(dfd_init);

/* Called only for an active AEE handoff. The cache option is off in this
 * board DT. The separate common-infracfg_ao compatible is absent too.
 */
int __init mt6877_dfd_setup(void)
{
	struct arm_smccc_res res;
	void __iomem *flag;
	u32 encoded;
	int ret;

	if (!dfd.address || !dfd.flag_address || !mt6877_rr_has_debug_area())
		return -ENODEV;
	flag = ioremap_wc(dfd.flag_address, DFD_FLAG_SIZE);
	if (!flag)
		return -ENOMEM;
	encoded = (lower_32_bits(dfd.address) & ~BIT(0)) |
		(upper_32_bits(dfd.address) & 1);
	if (readl(flag + 12) != encoded) {
		ret = -EINVAL;
		goto unmap;
	}
	ret = mt6877_dbgtop_enable_dfd();
	if (ret)
		goto unmap;
	arm_smccc_smc(DFD_SMC, DFD_SETUP, dfd.address, DFD_CHAIN_LENGTH,
		      0, 0, 0, 0, &res);
	if ((s32)res.a0 < 0) {
		ret = -EIO;
		goto unmap;
	}
	writel(readl(flag + 8) | BIT(0), flag + 8);
	mb();
unmap:
	iounmap(flag);
	return ret;
}
