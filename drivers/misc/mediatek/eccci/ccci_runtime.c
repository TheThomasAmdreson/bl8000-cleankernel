// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019 MediaTek Inc.
 */

/* MT6877 +8cad4c..8cc0dc, +8cf340..8d01a0. Version 2 and 2.1.
 * Stage AP data in private memory. Publish it once, only on success. */
#include <linux/kernel.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/time.h>
#include <linux/timekeeping.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include "modem_sys.h"
#include "md_sys1_platform.h"
#include "ccci_rtc.h"
#include "ccci_fsm_scp.h"
#include "bl8000-lk.h"

struct ap_cursor {
	u8 *buf;
	u32 used;
};

static int append_runtime_feature(struct ap_cursor *pos,
		const struct ccci_runtime_feature *item, const void *data)
{
	u32 left = CCCI_SMEM_SIZE_RUNTIME_AP - pos->used;

	if (sizeof(*item) > left || item->data_len > left - sizeof(*item) ||
	    (!data && item->data_len))
		return -EOVERFLOW;
	memcpy(pos->buf + pos->used, item, sizeof(*item));
	pos->used += sizeof(*item);
	if (item->data_len) {
		memcpy(pos->buf + pos->used, data, item->data_len);
		pos->used += item->data_len;
	}
	return 0;
}

/* Only normal boot with idle logging is exposed by the native owner. */
static unsigned int get_booting_start_id(struct ccci_modem *md)
{
	return NORMAL_BOOT_ID | (MODE_IDLE << 8);
}

static void config_ap_side_feature(struct ccci_modem *md,
	struct md_query_ap_feature *md_feature)
{
	unsigned int udc_noncache_size = 0, udc_cache_size = 0;
	struct ccci_smem_region *region;

	md->runtime_version = AP_MD_HS_V2;
	md->multi_md_mpu_support = 0;
	md_feature->feature_set[BOOT_INFO].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[EXCEPTION_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[CCIF_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;

	md_feature->feature_set[CCISM_SHARE_MEMORY].support_mask =
		bl8000_md_scp_available() ? CCCI_FEATURE_MUST_SUPPORT :
					     CCCI_FEATURE_NOT_SUPPORT;

	md_feature->feature_set[CCISM_SHARE_MEMORY_EXP].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	if ((md->index == MD_SYS1) && ((get_md_resv_phy_cap_size(MD_SYS1) > 0)
		|| (get_md_resv_sib_size(MD_SYS1) > 0)))
		md_feature->feature_set[MD_PHY_CAPTURE].support_mask
			= CCCI_FEATURE_MUST_SUPPORT;
	else
		md_feature->feature_set[MD_PHY_CAPTURE].support_mask
			= CCCI_FEATURE_NOT_SUPPORT;
	md_feature->feature_set[MD_CONSYS_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[MD1MD3_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;

	region =
		ccci_md_get_smem_by_user_id(MD_SYS1, SMEM_USER_RAW_UDC_DESCTAB);
	if (region)
		udc_cache_size = region->size;
	else
		udc_cache_size = 0;

	region = ccci_md_get_smem_by_user_id(MD_SYS1, SMEM_USER_RAW_UDC_DATA);
	if (region)
		udc_noncache_size = region->size;
	else
		udc_noncache_size = 0;
	if (udc_noncache_size > 0 && udc_cache_size > 0)
		md_feature->feature_set[UDC_RAW_SHARE_MEMORY].support_mask
			= CCCI_FEATURE_MUST_SUPPORT;
	else
		md_feature->feature_set[UDC_RAW_SHARE_MEMORY].support_mask
			= CCCI_FEATURE_NOT_SUPPORT;
	if ((md->index == MD_SYS1) && (get_smem_amms_pos_size(MD_SYS1) > 0))
		md_feature->feature_set[MD_POS_SHARE_MEMORY].support_mask =
			CCCI_FEATURE_MUST_SUPPORT;
	else
		md_feature->feature_set[MD_POS_SHARE_MEMORY].support_mask =
			CCCI_FEATURE_NOT_SUPPORT;

	/* notice: CCB_SHARE_MEMORY should be set to support
	 * when at least one CCB region exists
	 */
	md_feature->feature_set[CCB_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[DHL_RAW_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[LWA_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[DT_NETD_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[DT_USB_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[AUDIO_RAW_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[CCB_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;
	md_feature->feature_set[DHL_RAW_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;
	md_feature->feature_set[LWA_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;
	md_feature->feature_set[DT_NETD_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;
	md_feature->feature_set[DT_USB_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;
	md_feature->feature_set[AUDIO_RAW_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;
	md_feature->feature_set[MISC_INFO_HIF_DMA_REMAP].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[MULTI_MD_MPU].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;

	if (mtk_crystal_exist_status()) {

		md_feature->feature_set[MISC_INFO_RTC_32K_LESS].support_mask
			= CCCI_FEATURE_NOT_SUPPORT;
	} else {

		md_feature->feature_set[MISC_INFO_RTC_32K_LESS].support_mask
			= CCCI_FEATURE_MUST_SUPPORT;
	}
	md_feature->feature_set[MISC_INFO_RANDOM_SEED_NUM].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[MISC_INFO_GPS_COCLOCK].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[MISC_INFO_SBP_ID].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[MISC_INFO_CCCI].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[MISC_INFO_CLIB_TIME].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[MISC_INFO_C2K].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[MD_IMAGE_START_MEMORY].support_mask
		= CCCI_FEATURE_OPTIONAL_SUPPORT;
	md_feature->feature_set[EE_AFTER_EPOF].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;
	md_feature->feature_set[AP_CCMNI_MTU].support_mask
		= CCCI_FEATURE_MUST_SUPPORT;

	/* tire1 features */
	md_feature->feature_set[MISC_INFO_CUSTOMER_VAL].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;
	md_feature->feature_set[MISC_INFO_C2K_MEID].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;
	md_feature->feature_set[SMART_LOGGING_SHARE_MEMORY].support_mask
		= CCCI_FEATURE_NOT_SUPPORT;

	md_feature->feature_set[MD_USIP_SHARE_MEMORY].support_mask =
		CCCI_FEATURE_OPTIONAL_SUPPORT;

	md_feature->feature_set[MD_MTEE_SHARE_MEMORY_ENABLE].support_mask
		= CCCI_FEATURE_OPTIONAL_SUPPORT;

	md_feature->feature_set[MD_WIFI_PROXY_SHARE_MEMORY].support_mask =
		CCCI_FEATURE_OPTIONAL_SUPPORT;

	md_feature->feature_set[NVRAM_CACHE_SHARE_MEMORY].support_mask =
		CCCI_FEATURE_MUST_SUPPORT;

/* This item is reserved,only SP use */
	md_feature->feature_set[SECURITY_SHARE_MEMORY].support_mask =
		CCCI_FEATURE_NOT_SUPPORT;

	md_feature->feature_set[MD_MEM_AP_VIEW_INF].support_mask =
		CCCI_FEATURE_OPTIONAL_SUPPORT;

	/* A CCIF-only owner has no network or DMA endpoint. Do not give
	 * the peer a contiguous AP range covering a returned interval.
	 * A mandatory request is rejected before publishing AP data.
	 * The independently owned NC/cache details remain in HS1 v2/v2.1.
	 */
	if (!bl8000_md_data_enabled()) {
		md_feature->feature_set[MISC_INFO_HIF_DMA_REMAP].support_mask =
			CCCI_FEATURE_NOT_SUPPORT;
		md_feature->feature_set[AP_CCMNI_MTU].support_mask =
			CCCI_FEATURE_NOT_SUPPORT;
		md_feature->feature_set[CCCI_FAST_HEADER].support_mask =
			CCCI_FEATURE_NOT_SUPPORT;
		md_feature->feature_set[MD_IMAGE_START_MEMORY].support_mask =
			CCCI_FEATURE_NOT_SUPPORT;
		md_feature->feature_set[MD_MEM_AP_VIEW_INF].support_mask =
			CCCI_FEATURE_NOT_SUPPORT;
	}
}
static void ccci_sib_region_set_runtime(struct ccci_runtime_feature *rt_feature,
	struct ccci_runtime_share_memory *rt_shm)
{
	phys_addr_t md_sib_mem_addr = 0;
	unsigned int md_sib_mem_size = 0;

	get_md_sib_mem_info(&md_sib_mem_addr, &md_sib_mem_size);
	rt_feature->data_len =
		sizeof(struct ccci_runtime_share_memory);
	rt_shm->addr = 0;
	if (md_sib_mem_addr)
		rt_shm->size = md_sib_mem_size;
	else
		rt_shm->size = 0;
}

static int ccci_md_mem_inf_prepare(int md_id, struct ccci_runtime_feature *f,
				  struct ccci_runtime_md_mem_ap_addr *table)
{
	struct ccci_mem_layout *m = ccci_md_get_mem(md_id);
	const struct ccci_mem_region *r[3];
	unsigned int i;

	if (!m)
		return -ENODEV;
	r[0] = &m->md_bank0;
	r[1] = &m->md_bank4_noncacheable_total;
	r[2] = &m->md_bank4_cacheable_total;
	for (i = 0; i < ARRAY_SIZE(r); i++) {
		table[i].md_view_phy = i ? 0x40000000 : 0;
		if (i == 2)
			table[i].md_view_phy += get_md_smem_cachable_offset(md_id);
		table[i].size = r[i]->size;
		table[i].ap_view_phy_lo32 = lower_32_bits(r[i]->base_ap_view_phy);
		table[i].ap_view_phy_hi32 = upper_32_bits(r[i]->base_ap_view_phy);
	}
	f->feature_id = MD_MEM_AP_VIEW_INF;
	f->data_len = sizeof(*table) * ARRAY_SIZE(r);
	return 0;
}

static void ccci_smem_region_set_runtime(unsigned char md_id, unsigned int id,
	struct ccci_runtime_feature *rt_feature,
	struct ccci_runtime_share_memory *rt_shm)
{
	struct ccci_smem_region *region = ccci_md_get_smem_by_user_id(md_id,
		id);

	if (region) {
		rt_feature->data_len =
			sizeof(struct ccci_runtime_share_memory);
		rt_shm->addr = region->base_md_view_phy;
		rt_shm->size = region->size;
	} else {
		rt_feature->data_len =
			sizeof(struct ccci_runtime_share_memory);
		rt_shm->addr = 0;
		rt_shm->size = 0;
	}
}

static int build_ap_features(unsigned char md_id, unsigned char *data,
			     struct ap_cursor *rt_data)
{
	struct ccci_modem *md = ccci_md_get_modem_by_id(md_id);
	u8 i = 0;
	int j;
	/*runtime data buffer */
	struct ccci_smem_region *region = NULL;
	struct ccci_runtime_feature rt_feature;
	/*runtime feature type */
	struct ccci_runtime_share_memory rt_shm;
	struct ccci_misc_info_element rt_f_element;
	struct ccci_runtime_md_mem_ap_addr rt_mem_view[4];
	struct md_query_ap_feature *md_feature = NULL;
	struct md_query_ap_feature md_feature_ap;
	struct ccci_runtime_boot_info boot_info;
	unsigned int random_seed = 0;
	struct timespec64 t;
	unsigned int c2k_flags = 0;

	memset(&md_feature_ap, 0, sizeof(struct md_query_ap_feature));
	config_ap_side_feature(md, &md_feature_ap);

	md_feature = (struct md_query_ap_feature *)(data +
				sizeof(struct ccci_header));

	if (md_feature->head_pattern != MD_FEATURE_QUERY_PATTERN ||
	    md_feature->tail_pattern != MD_FEATURE_QUERY_PATTERN) {

		return -EBADMSG;
	}

	for (i = BOOT_INFO; i < FEATURE_COUNT; i++) {
		if (md_feature->feature_set[i].support_mask >
		    CCCI_FEATURE_SUPPORT_BACKWARD_COMPAT)
			return -EBADMSG;
		memset(&rt_feature, 0, sizeof(struct ccci_runtime_feature));
		memset(&rt_shm, 0, sizeof(struct ccci_runtime_share_memory));
		memset(&rt_f_element, 0, sizeof(struct ccci_misc_info_element));
		rt_feature.feature_id = i;
		if (md_feature->feature_set[i].support_mask ==
			CCCI_FEATURE_MUST_SUPPORT &&
		    md_feature_ap.feature_set[i].support_mask <
			CCCI_FEATURE_MUST_SUPPORT) {
			bl8000_md_hs1_required(i);
			return -EOPNOTSUPP;
		}

		if (md_feature->feature_set[i].support_mask ==
			CCCI_FEATURE_NOT_EXIST) {
			rt_feature.support_info =
				md_feature->feature_set[i];
		} else if (md_feature->feature_set[i].support_mask ==
			CCCI_FEATURE_MUST_SUPPORT) {
			rt_feature.support_info =
				md_feature->feature_set[i];
		} else if (md_feature->feature_set[i].support_mask ==
			CCCI_FEATURE_OPTIONAL_SUPPORT) {
			if (md_feature->feature_set[i].version ==
			md_feature_ap.feature_set[i].version &&
			md_feature_ap.feature_set[i].support_mask >=
			CCCI_FEATURE_MUST_SUPPORT) {
				rt_feature.support_info.support_mask =
					CCCI_FEATURE_MUST_SUPPORT;
				rt_feature.support_info.version =
					md_feature_ap.feature_set[i].version;
			} else {
				rt_feature.support_info.support_mask =
					CCCI_FEATURE_NOT_SUPPORT;
				rt_feature.support_info.version =
					md_feature_ap.feature_set[i].version;
			}
		} else if (md_feature->feature_set[i].support_mask ==
			CCCI_FEATURE_SUPPORT_BACKWARD_COMPAT) {
			if (md_feature_ap.feature_set[i].support_mask >=
				CCCI_FEATURE_MUST_SUPPORT &&
			    md_feature->feature_set[i].version >=
				md_feature_ap.feature_set[i].version) {
				rt_feature.support_info.support_mask =
					CCCI_FEATURE_MUST_SUPPORT;
				rt_feature.support_info.version =
					md_feature_ap.feature_set[i].version;
			} else {
				rt_feature.support_info.support_mask =
					CCCI_FEATURE_NOT_SUPPORT;
				rt_feature.support_info.version =
					md_feature_ap.feature_set[i].version;
			}
		}

		if (i == CCISM_SHARE_MEMORY &&
		    rt_feature.support_info.support_mask != CCCI_FEATURE_MUST_SUPPORT &&
		    bl8000_md_scp_available() && bl8000_md_scp_stop())
			return -EIO;
		if (rt_feature.support_info.support_mask ==
		CCCI_FEATURE_MUST_SUPPORT) {
			switch (rt_feature.feature_id) {
			case BOOT_INFO:
				memset(&boot_info, 0, sizeof(boot_info));
				rt_feature.data_len = sizeof(boot_info);
				boot_info.boot_channel = CCCI_CONTROL_RX;
				boot_info.booting_start_id =
					get_booting_start_id(md);
				if (append_runtime_feature(rt_data, &rt_feature, &boot_info))
					return -EOVERFLOW;
				break;
			case EXCEPTION_SHARE_MEMORY:
				region = ccci_md_get_smem_by_user_id(md_id,
					SMEM_USER_RAW_MDCCCI_DBG);
				rt_feature.data_len =
				sizeof(struct ccci_runtime_share_memory);
				rt_shm.addr = region->base_md_view_phy;
				rt_shm.size = CCCI_EE_SMEM_TOTAL_SIZE;
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case CCIF_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_CCISM_MCU,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case CCISM_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_CCISM_SCP,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case CCB_SHARE_MEMORY:
				/* notice: we should add up
				 * all CCB region size here
				 */
				/* ctrl control first */
				region = ccci_md_get_smem_by_user_id(md_id,
					SMEM_USER_RAW_CCB_CTRL);
				if (region) {
					rt_feature.data_len =
					sizeof(struct ccci_misc_info_element);
					rt_f_element.feature[0] =
					region->base_md_view_phy;
					rt_f_element.feature[1] =
					region->size;
				}
				/* ccb data second */
				for (j = SMEM_USER_CCB_START;
					j <= SMEM_USER_CCB_END; j++) {
					region = ccci_md_get_smem_by_user_id(
						md_id, j);
					if (j == SMEM_USER_CCB_START
						&& region) {
						rt_f_element.feature[2] =
						region->base_md_view_phy;
						rt_f_element.feature[3] = 0;
					} else if (j == SMEM_USER_CCB_START
							&& region == NULL)
						break;
					if (region)
						rt_f_element.feature[3] +=
						region->size;
				}

				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case DHL_RAW_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_RAW_DHL,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case LWA_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_RAW_LWA,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case MULTI_MD_MPU:

				md->multi_md_mpu_support = 1;
				rt_feature.data_len = 0;
				if (append_runtime_feature(rt_data, &rt_feature, NULL))
					return -EOVERFLOW;
				break;
			case DT_NETD_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_RAW_NETD,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case DT_USB_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_RAW_USB,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case SMART_LOGGING_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_SMART_LOGGING,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case MD1MD3_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_RAW_MD2MD,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;

			case MISC_INFO_HIF_DMA_REMAP:
				rt_feature.data_len =
				sizeof(struct ccci_misc_info_element);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case MISC_INFO_RTC_32K_LESS:
				rt_feature.data_len =
				sizeof(struct ccci_misc_info_element);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case MISC_INFO_RANDOM_SEED_NUM:
				rt_feature.data_len =
				sizeof(struct ccci_misc_info_element);
				get_random_bytes(&random_seed, sizeof(int));
				rt_f_element.feature[0] = random_seed;
				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case MISC_INFO_GPS_COCLOCK:
				rt_feature.data_len =
				sizeof(struct ccci_misc_info_element);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case MISC_INFO_SBP_ID:
				rt_feature.data_len =
				sizeof(struct ccci_misc_info_element);
				rt_f_element.feature[0] = md->sbp_code;
				rt_f_element.feature[1] =
						get_soc_md_rt_rat(MD_SYS1);

				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case MISC_INFO_CCCI:
				rt_feature.data_len =
				sizeof(struct ccci_misc_info_element);
				/* sequence check */
				rt_f_element.feature[0] |= (1 << 0);
				/* polling MD status */
				rt_f_element.feature[0] |= (1 << 1);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case MISC_INFO_CLIB_TIME:
				rt_feature.data_len =
				sizeof(struct ccci_misc_info_element);
				ktime_get_real_ts64(&t);

				/*set seconds information */
				rt_f_element.feature[0] =
				lower_32_bits(t.tv_sec);
				rt_f_element.feature[1] =
				upper_32_bits(t.tv_sec);
				/* Kernel timezone, no Android property dependency. */
				rt_f_element.feature[2] = sys_tz.tz_minuteswest;
				/*not used for now */
				rt_f_element.feature[3] = sys_tz.tz_dsttime;
				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case MISC_INFO_C2K:
				rt_feature.data_len =
				sizeof(struct ccci_misc_info_element);
				c2k_flags = 0;

				if (check_rat_at_rt_setting(MD_SYS1, "C"))
					c2k_flags |= (1 << 2);

				rt_f_element.feature[0] = c2k_flags;
				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case MD_IMAGE_START_MEMORY:
				rt_feature.data_len =
				sizeof(struct ccci_runtime_share_memory);
				rt_shm.addr =
				md->per_md_data.img_info[IMG_MD].address;
				rt_shm.size =
				md->per_md_data.img_info[IMG_MD].size;
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case EE_AFTER_EPOF:
				rt_feature.data_len =
				sizeof(struct ccci_misc_info_element);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case AP_CCMNI_MTU:
				rt_feature.data_len =
				sizeof(unsigned int);
				random_seed =
				NET_RX_BUF - sizeof(struct ccci_header);
				if (append_runtime_feature(rt_data, &rt_feature, &random_seed))
					return -EOVERFLOW;
				break;
			case CCCI_FAST_HEADER:
				rt_feature.data_len = sizeof(unsigned int);
				random_seed = 1;
				if (append_runtime_feature(rt_data, &rt_feature, &random_seed))
					return -EOVERFLOW;
				break;
			case AUDIO_RAW_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_RAW_AUDIO,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case CCISM_SHARE_MEMORY_EXP:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_CCISM_MCU_EXP,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case MD_PHY_CAPTURE:
				ccci_sib_region_set_runtime(&rt_feature,
					&rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case UDC_RAW_SHARE_MEMORY:
				region = ccci_md_get_smem_by_user_id(md_id,
					SMEM_USER_RAW_UDC_DATA);
				if (region) {
					rt_feature.data_len = sizeof(
						struct ccci_misc_info_element);
					rt_f_element.feature[0] =
						region->base_md_view_phy;
					rt_f_element.feature[1] =
						region->size;
				} else {
					rt_feature.data_len = sizeof(
						struct ccci_misc_info_element);
					rt_f_element.feature[0] = 0;
					rt_f_element.feature[1] = 0;
				}
				region = ccci_md_get_smem_by_user_id(md_id,
					SMEM_USER_RAW_UDC_DESCTAB);
				if (region) {
					rt_feature.data_len = sizeof(
						struct ccci_misc_info_element);
					rt_f_element.feature[2] =
						region->base_md_view_phy;
					rt_f_element.feature[3] =
						region->size;
				} else {
					rt_feature.data_len = sizeof(
						struct ccci_misc_info_element);
					rt_f_element.feature[2] = 0;
					rt_f_element.feature[3] = 0;
				}
				if (append_runtime_feature(rt_data, &rt_feature, &rt_f_element))
					return -EOVERFLOW;
				break;
			case MD_CONSYS_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_RAW_MD_CONSYS,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case MD_USIP_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_RAW_USIP,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case MD_MTEE_SHARE_MEMORY_ENABLE:
				rt_feature.data_len = sizeof(unsigned int);
				/* use the random_seed as temp_u32 value */
				random_seed = get_mtee_is_enabled();
				if (append_runtime_feature(rt_data, &rt_feature, &random_seed))
					return -EOVERFLOW;
				break;
			case MD_POS_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_RAW_AMMS_POS,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case MD_WIFI_PROXY_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_MD_WIFI_PROXY,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case NVRAM_CACHE_SHARE_MEMORY:
				ccci_smem_region_set_runtime(md_id,
					SMEM_USER_MD_NVRAM_CACHE,
					&rt_feature, &rt_shm);
				if (append_runtime_feature(rt_data, &rt_feature, &rt_shm))
					return -EOVERFLOW;
				break;
			case MD_MEM_AP_VIEW_INF:
				if (ccci_md_mem_inf_prepare(md_id, &rt_feature, rt_mem_view))
					return -ENODEV;
				if (append_runtime_feature(rt_data, &rt_feature, rt_mem_view))
					return -EOVERFLOW;
				break;
			default:
				return -EOPNOTSUPP;
			};
		} else {
			rt_feature.data_len = 0;
			if (append_runtime_feature(rt_data, &rt_feature, NULL))
				return -EOVERFLOW;
		}

	}

	return 0;
}

int ccci_md_prepare_runtime_data(unsigned char id, unsigned char *data,
				 int length)
{
	struct ccci_smem_region *r;
	struct ap_cursor pos = {};
	int ret;

	if (!data || length != sizeof(struct ccci_header) +
					sizeof(struct md_query_ap_feature))
		return -EMSGSIZE;
	if (bl8000_md_start_permit(id))
		return -ECANCELED;
	r = ccci_md_get_smem_by_user_id(id, SMEM_USER_RAW_RUNTIME_DATA);
	if (!r || r->size < CCCI_SMEM_SIZE_RUNTIME_AP + CCCI_SMEM_SIZE_RUNTIME_MD)
		return -ENXIO;
	pos.buf = kzalloc(CCCI_SMEM_SIZE_RUNTIME_AP, GFP_KERNEL);
	if (!pos.buf)
		return -ENOMEM;
	ret = build_ap_features(id, data, &pos);
	if (!ret && !bl8000_md_start_permit(id)) {
		memcpy_toio(r->base_ap_view_vir, pos.buf, CCCI_SMEM_SIZE_RUNTIME_AP);
		wmb();
	} else if (!ret) {
		ret = -ECANCELED;
	}
	kzfree(pos.buf);
	return ret;
}

static void config_ap_runtime_data_v2(struct ccci_modem *md,
	struct ap_query_md_feature *ap_feature)
{
	struct ccci_smem_region *runtime_data =
		ccci_md_get_smem_by_user_id(md->index,
			SMEM_USER_RAW_RUNTIME_DATA);

	ap_feature->head_pattern = AP_FEATURE_QUERY_PATTERN;
	/*AP query MD feature set */

	ap_feature->share_memory_support = INTERNAL_MODEM;
	ap_feature->ap_runtime_data_addr = runtime_data->base_md_view_phy;
	ap_feature->ap_runtime_data_size = CCCI_SMEM_SIZE_RUNTIME_AP;
	ap_feature->md_runtime_data_addr =
		ap_feature->ap_runtime_data_addr + CCCI_SMEM_SIZE_RUNTIME_AP;
	ap_feature->md_runtime_data_size = CCCI_SMEM_SIZE_RUNTIME_MD;

	ap_feature->set_md_mpu_start_addr =
		md->mem_layout.md_bank4_noncacheable_total.base_md_view_phy;
	ap_feature->set_md_mpu_total_size =
		md->mem_layout.md_bank4_noncacheable_total.size;

	/* Set Flag for modem on feature_set[1].version,
	 * specially: [1].support_mask = 0
	 */
	ap_feature->feature_set[1].support_mask = 0;
	/* ver.1: set_md_mpu_total_size =
	 * ap md1 share + md1&md3 share
	 */
	/* ver.0: set_md_mpu_total_size = ap md1 share */
	ap_feature->feature_set[1].version = 1;
	ap_feature->tail_pattern = AP_FEATURE_QUERY_PATTERN;
}

static void config_ap_runtime_data_v2_1(struct ccci_modem *md,
	struct ap_query_md_feature_v2_1 *ap_feature)
{
	struct ccci_smem_region *runtime_data =
		ccci_md_get_smem_by_user_id(md->index,
			SMEM_USER_RAW_RUNTIME_DATA);

	ap_feature->head_pattern = AP_FEATURE_QUERY_PATTERN;
	/*AP query MD feature set */

	/* to let md know that this is new AP. */
	ap_feature->share_memory_support = MULTI_MD_MPU_SUPPORT;
	ap_feature->ap_runtime_data_addr = runtime_data->base_md_view_phy;
	ap_feature->ap_runtime_data_size = CCCI_SMEM_SIZE_RUNTIME_AP;
	ap_feature->md_runtime_data_addr =
		ap_feature->ap_runtime_data_addr + CCCI_SMEM_SIZE_RUNTIME_AP;
	ap_feature->md_runtime_data_size = CCCI_SMEM_SIZE_RUNTIME_MD;

	ap_feature->noncached_mpu_start_addr =
		md->mem_layout.md_bank4_noncacheable_total.base_md_view_phy;
	ap_feature->noncached_mpu_total_size =
		md->mem_layout.md_bank4_noncacheable_total.size;
	ap_feature->cached_mpu_start_addr =
		md->mem_layout.md_bank4_cacheable_total.base_md_view_phy;
	ap_feature->cached_mpu_total_size =
		md->mem_layout.md_bank4_cacheable_total.size;

	/* Set Flag for modem on feature_set[1].version,
	 * specially: [1].support_mask = 0
	 */
	ap_feature->feature_set[1].support_mask = 0;
	/* ver.1: set_md_mpu_total_size =
	 * ap md1 share + md1&md3 share
	 */
	/* ver.0: set_md_mpu_total_size = ap md1 share */
	ap_feature->feature_set[1].version = 1;
	ap_feature->tail_pattern = AP_FEATURE_QUERY_PATTERN;
}

int ccci_md_send_runtime_data(unsigned char id)
{
	struct ccci_modem *md = ccci_md_get_modem_by_id(id);
	union {
		struct ap_query_md_feature v2;
		struct ap_query_md_feature_v2_1 v21;
	} query = {};
	unsigned int len;
	int ret;

	if (!md || md->runtime_version != AP_MD_HS_V2 ||
	    bl8000_md_start_permit(id))
		return -ENODEV;
	if (md->multi_md_mpu_support) {
		len = sizeof(query.v21);
		config_ap_runtime_data_v2_1(md, &query.v21);
	} else {
		len = sizeof(query.v2);
		config_ap_runtime_data_v2(md, &query.v2);
	}

	ret = bl8000_md_dbm_init(md);
	if (ret)
		return ret;
	return bl8000_ccif_runtime(&query, len);
}
