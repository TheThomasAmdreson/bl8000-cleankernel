// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019 MediaTek Inc.
 */

/* MD1 only. Factory +8c8b64, +8c9fe4, +1dd3828 and +1dd3b20. */
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include "modem_sys.h"
#include "bl8000-lk.h"

struct ccci_modem *modem_sys[MAX_MD_NUM];

static struct ccci_smem_region md1_6297_noncacheable_fat[] = {
		{SMEM_USER_RAW_DFD,	        0,	0,	0, },
		{SMEM_USER_RAW_UDC_DATA,	0,	0,	0, },
		{SMEM_USER_MD_WIFI_PROXY,	0,	0,	0,},
#ifdef ENABLE_SECURITY_SHARE_MEMORY
		{SMEM_USER_SECURITY_SMEM,	0,	0, SMF_NCLR_FIRST, },
#endif
		{SMEM_USER_RAW_AMMS_POS,	0,	0, SMF_NCLR_FIRST, },
		{SMEM_USER_RAW_MDCCCI_DBG,	0,	2*1024,	 0, },
		{SMEM_USER_RAW_MDSS_DBG,	0,	14*1024, 0, },
		{SMEM_USER_RAW_RESERVED,	0,	42*1024, 0, },
		{SMEM_USER_RAW_RUNTIME_DATA,	0,	4*1024,	 0, },
		{SMEM_USER_RAW_FORCE_ASSERT,	0,	1*1024,	 0, },
		{SMEM_USER_LOW_POWER,		0,	512,	 0, },
		{SMEM_USER_RAW_DBM,		0,	512,	 0, },
		{SMEM_USER_CCISM_SCP,		0,	32*1024, 0, },
		{SMEM_USER_RAW_CCB_CTRL,	0,	4*1024, SMF_NCLR_FIRST, },
		{SMEM_USER_RAW_NETD,		0,	8*1024,	 0, },
		{SMEM_USER_RAW_USB,	        0,	4*1024,	 0, },
		{SMEM_USER_RAW_AUDIO,		0,	52*1024, SMF_NCLR_FIRST, },
		{SMEM_USER_CCISM_MCU,		0,	(720+1)*1024, SMF_NCLR_FIRST, },
		{SMEM_USER_CCISM_MCU_EXP,	0,	(120+1)*1024, SMF_NCLR_FIRST, },
		{SMEM_USER_MAX, }, /* tail guard */
};
static struct ccci_smem_region md1_6297_cacheable[] = {
/*
 * all CCB user should be put together, and the total size is set
 * in the first one, all reset CCB users' address, offset and size
 * will be re-calculated during port initialization. and please be
 * aware of that CCB user's size will be aligned to 4KB.
 */
{SMEM_USER_RAW_MD_CONSYS,	0,	0, SMF_NCLR_FIRST, },
{SMEM_USER_MD_NVRAM_CACHE,	0,	0, 0, },
{SMEM_USER_CCB_DHL,		0,	0, 0, },
{SMEM_USER_CCB_MD_MONITOR,	0,	0, 0, },
{SMEM_USER_CCB_META,		0,	0, 0, },
{SMEM_USER_RAW_DHL,		0,	0, 0, },
{SMEM_USER_RAW_MDM,		0,	0, 0, },
{SMEM_USER_RAW_UDC_DESCTAB,	0,	0, 0, },
{SMEM_USER_RAW_USIP,		0,	0, SMF_NCLR_FIRST, },
{SMEM_USER_MAX, },
};


static struct ccci_smem_region *get_smem_by_user_id(
	struct ccci_smem_region *regions, enum SMEM_USER_ID user_id)
{
	int i;

	for (i = 0; ; i++) {
		if (!regions || regions[i].id == SMEM_USER_MAX)
			return NULL;

		if (regions[i].id == user_id) {
			if (!get_modem_is_enabled(MD_SYS3) &&
				(regions[i].flag & SMF_MD3_RELATED))
				return NULL;
			else
				return regions + i;
		}
	}
	return NULL;
}

struct ccci_mem_layout *ccci_md_get_mem(int md_id)
{
	if (md_id >= MAX_MD_NUM || md_id < 0 || !modem_sys[md_id])
		return NULL;
	return &modem_sys[md_id]->mem_layout;
}

struct ccci_smem_region *ccci_md_get_smem_by_user_id(int md_id,
	enum SMEM_USER_ID user_id)
{
	struct ccci_smem_region *curr = NULL;

	if (md_id >= MAX_MD_NUM || md_id < 0)
		return NULL;

	if (!modem_sys[md_id])
		return NULL;

	curr = get_smem_by_user_id(
		modem_sys[md_id]->mem_layout.md_bank4_noncacheable, user_id);
	if (curr)
		return curr;
	curr = get_smem_by_user_id(
		modem_sys[md_id]->mem_layout.md_bank4_cacheable, user_id);
	return curr;
}
EXPORT_SYMBOL(ccci_md_get_smem_by_user_id);

struct ccci_per_md *ccci_get_per_md_data(unsigned char md_id)
{
	struct ccci_modem *md = ccci_md_get_modem_by_id(md_id);

	if (md)
		return &md->per_md_data;
	else
		return NULL;
}
EXPORT_SYMBOL(ccci_get_per_md_data);

/* +1ddfa48 stores 20 ccb_configs, stride 24. Sum DL+UL (offsets
 * 16, 20) by user and round once per user, as collect_ccb_info does.
 * Do not expose three aliases of the entire 2 MiB reservation. */
static const u32 ccb_len[] = { 0x70000, 0x8000, 0x100000 };

static int region_addresses(struct ccci_smem_region *r,
			    const struct ccci_mem_region *bank)
{
	for (; r->id != SMEM_USER_MAX; r++) {
		if (r->offset > bank->size || r->size > bank->size - r->offset ||
		    !IS_ALIGNED(r->offset | r->size, sizeof(u32)))
			return -ERANGE;
		r->base_ap_view_phy = bank->base_ap_view_phy + r->offset;
		r->base_ap_view_vir = bank->base_ap_view_vir + r->offset;
		r->base_md_view_phy = bank->base_md_view_phy + r->offset;
	}
	return 0;
}

static int configure_regions(struct ccci_mem_layout *m)
{
	struct ccci_smem_region *r;
	u32 off = 0, base, size;
	int ret;

	m->md_bank4_noncacheable = md1_6297_noncacheable_fat;
	m->md_bank4_cacheable = md1_6297_cacheable;
	for (r = m->md_bank4_noncacheable; r->id != SMEM_USER_MAX; r++) {
		if (!get_nc_smem_region_info(r->id, &r->offset, NULL, &r->size)
		    || !r->size)
			r->offset = off;
		if (r->offset < off || r->offset > m->md_bank4_noncacheable_total.size ||
		    r->size > m->md_bank4_noncacheable_total.size - r->offset)
			return -ERANGE;
		off = r->offset + r->size;
	}
	ret = region_addresses(m->md_bank4_noncacheable,
			       &m->md_bank4_noncacheable_total);
	if (ret)
		return ret;
	if (get_md_cache_region_info(SMEM_USER_CCB_START, &base, &size) ||
	    size < SZ_2M)
		return -ENODATA;
	off = base;
	for (r = m->md_bank4_cacheable; r->id != SMEM_USER_MAX; r++) {
		switch (r->id) {
		case SMEM_USER_CCB_DHL:
		case SMEM_USER_CCB_MD_MONITOR:
		case SMEM_USER_CCB_META:
			r->size = ccb_len[r->id - SMEM_USER_CCB_START];
			r->offset = off;
			off += r->size;
			break;
		case SMEM_USER_RAW_DHL:
		case SMEM_USER_RAW_MDM:
			/* Both IDs describe the same raw log buffer. */
			r->offset = base + SZ_2M;
			r->size = size - SZ_2M;
			break;
		default:
			ret = get_md_cache_region_info(r->id, &r->offset,
						       &r->size);
			if (ret)
				return ret;
		}
	}
	if (off > base + SZ_2M)
		return -ERANGE;
	return region_addresses(m->md_bank4_cacheable,
				&m->md_bank4_cacheable_total);
}

int bl8000_md_config(struct ccci_modem *md)
{
	struct ccci_mem_layout *m = &md->mem_layout;
	struct ccci_mem_region *bank = &m->md_bank0;
	struct ccci_mem_region *nc = &m->md_bank4_noncacheable_total;
	struct ccci_mem_region *c = &m->md_bank4_cacheable_total;
	struct ccci_per_md *p = &md->per_md_data;
	int ret;

	if (md->index != MD_SYS1 || !get_modem_is_enabled(md->index))
		return -ENODEV;
	ret = get_md_resv_mem_info(0, &bank->base_ap_view_phy, &bank->size,
				   &nc->base_ap_view_phy, &nc->size);
	if (ret)
		return ret;
	ret = get_md_resv_csmem_info(0, &c->base_ap_view_phy, &c->size);
	if (ret)
		return ret;

	p->config.load_type = get_md_img_type(0);
	p->config.setting = MD_SETTING_FIRST_BOOT | MD_SETTING_ENABLE;
	p->md_boot_mode = MD_BOOT_MODE_NORMAL;
	p->sim_type = 0xeeeeeeee;
	p->img_info[IMG_MD].type = IMG_MD;
	p->img_info[IMG_DSP].type = IMG_DSP;
	p->img_info[IMG_ARMV7].type = IMG_ARMV7;
	ret = ccci_get_md_check_hdr_inf(0, &p->img_info[IMG_MD], p->img_post_fix);
	if (ret)
		return ret;
	/* Image +1a3edc0[14] and +1a3edfc[25] both equal 0x7d. */
	if (set_soc_md_rt_rat_by_idx(0, CONFIG_MTK_MD1_SUPPORT) ||
	    get_soc_md_rt_rat(0) != get_md_bin_capability(0))
		return -EINVAL;

	nc->base_md_view_phy = 0x40000000 + (nc->base_ap_view_phy & (SZ_32M - 1));
	c->base_md_view_phy = 0x40000000 + get_md_smem_cachable_offset(0)
				+ (c->base_ap_view_phy & (SZ_1M - 1));
	if (nc->base_md_view_phy + nc->size > c->base_md_view_phy)
		return -ERANGE;
	nc->base_ap_view_vir = ccci_map_phy_addr(nc->base_ap_view_phy, nc->size);
	if (!nc->base_ap_view_vir)
		return -ENXIO;
	c->base_ap_view_vir = ccci_map_phy_addr(c->base_ap_view_phy, c->size);
	ret = c->base_ap_view_vir ? configure_regions(m) : -ENXIO;
	if (ret)
		bl8000_md_unmap(md);
	return ret;
}

void bl8000_md_unmap(struct ccci_modem *md)
{
	struct ccci_mem_layout *m = &md->mem_layout;
	struct ccci_mem_region *nc = &m->md_bank4_noncacheable_total;
	struct ccci_mem_region *c = &m->md_bank4_cacheable_total;

	bl8000_lk_unmap(c->base_ap_view_vir, c->base_ap_view_phy);
	bl8000_lk_unmap(nc->base_ap_view_vir, nc->base_ap_view_phy);
	memset(m, 0, sizeof(*m));
}

int bl8000_md_smem_permit(unsigned int id, phys_addr_t base, u32 size)
{
	struct ccci_smem_region *r;

	if (bl8000_md_hif_permit(0) || id >= SMEM_USER_MAX || !size)
		return -EPERM;
	r = ccci_md_get_smem_by_user_id(0, id);
	if (!r || !r->base_ap_view_vir || base != r->base_ap_view_phy ||
	    size > r->size)
		return -ERANGE;
	return 0;
}

void ccci_md_clear_smem(int id, int first_boot)
{
	struct ccci_mem_layout *m = ccci_md_get_mem(id);
	struct ccci_smem_region *r;

	if (!m || !first_boot || bl8000_md_start_permit(id))
		return;
	/* Once only, under the owner lock and BEFORE starting the MD.
	 * DFD is already owned by the CPU crash recorder. No clearing of
	 * rings, SCP, CCB, audio, calibration or unrelated reserved pages. */
	for (r = m->md_bank4_noncacheable; r->id != SMEM_USER_MAX; r++) {
		if (!r->size || r->flag & SMF_NCLR_FIRST)
			continue;
		switch (r->id) {
		case SMEM_USER_RAW_MDCCCI_DBG:
		case SMEM_USER_RAW_MDSS_DBG:
		case SMEM_USER_RAW_RUNTIME_DATA:
		case SMEM_USER_RAW_FORCE_ASSERT:
		case SMEM_USER_LOW_POWER:
		case SMEM_USER_RAW_DBM:
		case SMEM_USER_RAW_NETD:
		case SMEM_USER_RAW_USB:
		case SMEM_USER_MD_WIFI_PROXY:
			memset_io(r->base_ap_view_vir, 0, r->size);
			break;
		}
	}
	wmb();
}
