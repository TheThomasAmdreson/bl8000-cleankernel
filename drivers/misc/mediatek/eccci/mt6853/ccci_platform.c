// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2019 MediaTek Inc.
 * BL8000 adaptation of ruby GPL ECCCI mt6853/ccci_platform.c.
 * Original CCIF reset and SRAM trailer verified at Image +91b8c0.
 */
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mfd/syscon.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/mt6877-md.h>

#include "ccci_config.h"
#include "../modem_sys.h"
#include "../fsm/ccci_fsm_scp.h"
#include "../hif/ccci_hif_ccif.h"
#include "md_sys1_platform.h"

#define MD1_INFRA_RST_SET	0x150
#define MD1_INFRA_RST_CLR	0x154
#define MD1_INFRA_RST_MASK	(BIT(8) | BIT(7))
#define MD1_SRAM_END		(APCCIF_CHDATA + CCIF_SRAM_SIZE)
#define MD1_SRAM_TAG		0x7274626e

/* Like +91eefc, do not read a gated CCIF in the interrupt handler.
 * The old read-only ABI returns zero when the bus is not accessible.
 */
int ccif_read32(void *base, unsigned long offset)
{
	unsigned long flags;
	u32 value = 0;

	if (!base || !IS_ALIGNED(offset, sizeof(u32)) || offset >= MD1_SRAM_END)
		return 0;
	spin_lock_irqsave(&devapc_flag_lock, flags);
	if (devapc_check_flag == 1 && !bl8000_md_hif_permit(0))
		value = readl((void __iomem *)base + offset);
	spin_unlock_irqrestore(&devapc_flag_lock, flags);
	return value;
}

static int ccif_store(void __iomem *base, unsigned long offset, u32 value)
{
	unsigned long flags;
	int ret;

	if (!base || !IS_ALIGNED(offset, sizeof(u32)) || offset >= MD1_SRAM_END)
		return -EINVAL;
	spin_lock_irqsave(&devapc_flag_lock, flags);
	ret = bl8000_md_hif_permit(0);
	if (!ret && devapc_check_flag != 1)
		ret = -EHOSTDOWN;
	if (!ret) {
		writel_relaxed(value, base + offset);
		mb();
	}
	spin_unlock_irqrestore(&devapc_flag_lock, flags);
	return ret;
}

void ccif_write32(void __iomem *base, unsigned long offset, u32 value)
{
	ccif_store(base, offset, value);
}

/* Use the same physical syscon as the CCIF transport. The two virtual
 * mappings of AP/MD CCIF in the separate DT consumers need not match.
 */
static bool ccif_reset_target(struct md_ccif_ctrl *ctl)
{
	struct device_node *np, *ccif;
	struct resource res;
	struct regmap *infra;
	u32 size;
	bool match = false;

	if (!ctl->plat_dev || IS_ERR_OR_NULL(ctl->plat_val.infra_ao_base))
		return false;
	ccif = ctl->plat_dev->dev.of_node;
	if (!ccif || !of_device_is_available(ccif) ||
	    !of_device_is_compatible(ccif, "mediatek,ccci_ccif") ||
	    of_property_count_u32_elems(ccif, "mediatek,sram_size") != 1 ||
	    of_property_read_u32(ccif, "mediatek,sram_size", &size) ||
	    size != CCIF_SRAM_SIZE ||
	    of_address_to_resource(ccif, 0, &res) ||
	    res.start != MD1_AP_CCIF_ADDR || resource_size(&res) != SZ_4K ||
	    of_address_to_resource(ccif, 1, &res) ||
	    res.start != MD1_MD_CCIF_ADDR || resource_size(&res) != SZ_4K)
		return false;

	np = of_find_node_by_path("/syscon@10001000");
	if (np && of_device_is_available(np) &&
	    of_device_is_compatible(np, "mediatek,mt6877-infracfg_ao") &&
	    !of_address_to_resource(np, 0, &res) &&
	    res.start == MD1_INFRA_ADDR && resource_size(&res) == SZ_4K) {
		infra = syscon_node_to_regmap(np);
		match = !IS_ERR(infra) && infra == ctl->plat_val.infra_ao_base;
	}
	of_node_put(np);
	return match;
}

/* Confirm both views of precisely the region permitted by LK before
 * even asserting reset. There is no data access to bank 4 here.
 */
static int ccif_trailer(unsigned int id, u32 *address, u32 *length)
{
	struct ccci_modem *md = ccci_md_get_modem_by_id(id);
	struct ccci_smem_region *region;
	struct ccci_mem_region *bank;
	phys_addr_t offset;
	int ret;

	if (!md || md->index != id)
		return -ENODEV;
	region = ccci_md_get_smem_by_user_id(id, SMEM_USER_RAW_MDSS_DBG);
	/* Factory descriptor at +1dd38f0: MDSS, 14 KiB. */
	if (!region || region->id != 13 || region->size != 14 * SZ_1K)
		return -ENODATA;
	ret = bl8000_md_smem_permit(13, region->base_ap_view_phy, region->size);
	if (ret)
		return ret;
	bank = &md->mem_layout.md_bank4_noncacheable_total;
	if (!bank->size || !bank->base_md_view_phy ||
	    region->base_ap_view_phy < bank->base_ap_view_phy ||
	    region->base_md_view_phy < bank->base_md_view_phy ||
	    region->base_md_view_phy > U32_MAX ||
	    region->size - 1 > U32_MAX - region->base_md_view_phy)
		return -ERANGE;
	offset = region->base_ap_view_phy - bank->base_ap_view_phy;
	if (offset >= bank->size || region->size > bank->size - offset ||
	    offset != region->offset || IS_ERR_OR_NULL(bank->base_ap_view_vir) ||
	    region->base_ap_view_vir != bank->base_ap_view_vir + offset ||
	    region->base_md_view_phy - bank->base_md_view_phy != offset ||
	    !IS_ALIGNED(region->base_md_view_phy | region->size, sizeof(u32)))
		return -ERANGE;
	*address = region->base_md_view_phy;
	*length = region->size;
	return 0;
}

/* Called by the HIF owner with its clocks held. This may sleep, unlike
 * the CCIF register helpers. Preserve the vendor SET, CLR, A/B ordering.
 */
int ccci_reset_ccif_hw(unsigned char id, int ccif_id, void __iomem *base_a,
		       void __iomem *base_b, struct md_ccif_ctrl *ctl)
{
	struct regmap *map;
	unsigned long flags;
	u32 address, length;
	unsigned int i;
	int ret, clear;

	if (id || ccif_id != AP_MD1_CCIF || !ctl || ctl->md_id != id ||
	    ctl->hif_id != CCIF_HIF_ID || ctl->plat_val.md_gen != MD_GENERATION ||
	    ctl->sram_size != CCIF_SRAM_SIZE ||
	    IS_ERR_OR_NULL(base_a) || IS_ERR_OR_NULL(base_b) || base_a == base_b ||
	    base_a != ctl->ccif_ap_base || base_b != ctl->ccif_md_base)
		return -EINVAL;
	ret = bl8000_md_hif_permit(id);
	if (ret)
		return ret;
	if (!ccif_reset_target(ctl))
		return -ENODEV;
	ret = ccif_trailer(id, &address, &length);
	if (ret)
		return ret;
	map = ctl->plat_val.infra_ao_base;
	spin_lock_irqsave(&devapc_flag_lock, flags);
	ret = bl8000_md_hif_permit(id);
	if (!ret && devapc_check_flag != 1)
		ret = -EHOSTDOWN;
	spin_unlock_irqrestore(&devapc_flag_lock, flags);
	if (ret)
		return ret;
	ret = regmap_write(map, MD1_INFRA_RST_SET, MD1_INFRA_RST_MASK);
	mb();
	/* Even an ambiguous SET needs its matching deassertion. */
	clear = regmap_write(map, MD1_INFRA_RST_CLR, MD1_INFRA_RST_MASK);
	mb();
	if (ret || clear)
		return ret ?: clear;

	for (i = APCCIF_CHDATA; i < MD1_SRAM_END; i += sizeof(u32)) {
		ret = ccif_store(base_a, i, 0);
		if (!ret)
			ret = ccif_store(base_b, i, 0);
		if (ret)
			return ret;
	}
	ret = ccif_store(base_a, MD1_SRAM_END - 12, MD1_SRAM_TAG);
	if (!ret)
		ret = ccif_store(base_a, MD1_SRAM_END - 8, address);
	if (!ret)
		ret = ccif_store(base_a, MD1_SRAM_END - 4, length);
	return ret;
}

int ccci_platform_init(struct ccci_modem *md)
{
	if (!md || md->index || !md->hw_info || !md->hw_info->plat_val ||
	    !md->hw_info->plat_val->infra_ao_base || !md->hw_info->power)
		return -ENODEV;
	return bl8000_md_hif_permit(md->index);
}

/* Called by the CCIF owner only after the actual clocks are running. */
int ccci_notify_set_scpmem(void)
{
	return bl8000_md_scp_clocked();
}
