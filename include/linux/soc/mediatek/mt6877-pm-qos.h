/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_PM_QOS_H
#define __MT6877_PM_QOS_H

#include <linux/notifier.h>
#include <linux/plist.h>

/* Class numbers in mtk_pm_qos_array, Image +0x19dea68. */
enum mtk_pm_qos_class {
	MTK_PM_QOS_NONE,
	MTK_PM_QOS_MEMORY_BANDWIDTH,
	MTK_PM_QOS_MEMORY_EXT_BANDWIDTH,
	MTK_PM_QOS_HRT_BANDWIDTH,
	MTK_PM_QOS_DDR_OPP,
	MTK_PM_QOS_VCORE_OPP,
	MTK_PM_QOS_SCP_VCORE_REQUEST,
	MTK_PM_QOS_VVPU_OPP,
	MTK_PM_QOS_VMDLA_OPP,
	MTK_PM_QOS_DISP_FREQ,
	MTK_PM_QOS_MDP_FREQ,
	MTK_PM_QOS_VDEC_FREQ,
	MTK_PM_QOS_VENC_FREQ,
	MTK_PM_QOS_IMG_FREQ,
	MTK_PM_QOS_CAM_FREQ,
	MTK_PM_QOS_DPE_FREQ,
	MTK_PM_QOS_MM0_BW_LIMITER,
	MTK_PM_QOS_MM1_BW_LIMITER,
	MTK_PM_QOS_CPU_MEMORY_BANDWIDTH,
	MTK_PM_QOS_GPU_MEMORY_BANDWIDTH,
	MTK_PM_QOS_OTHER_MEMORY_BANDWIDTH,
	MTK_PM_QOS_POWER_MODEL_DDR_REQUEST,
	MTK_PM_QOS_POWER_MODEL_VCORE_REQUEST,
	MTK_PM_QOS_VCORE_DVFS_FORCE_OPP,
	MTK_PM_QOS_MEMORY_BANDWIDTH_TEST,
	MTK_PM_QOS_NUM_CLASSES,
};

#define MTK_PM_QOS_DEFAULT_VALUE	(-1)

struct mtk_pm_qos_request {
	struct plist_node node;
	int pm_qos_class;
};

s32 mtk_pm_qos_request(int id);
bool mtk_pm_qos_request_active(const struct mtk_pm_qos_request *req);
int mtk_pm_qos_add_request(struct mtk_pm_qos_request *req, int id, s32 value);
int mtk_pm_qos_update_request(struct mtk_pm_qos_request *req, s32 value);
void mtk_pm_qos_remove_request(struct mtk_pm_qos_request *req);
int mtk_pm_qos_add_notifier(int id, struct notifier_block *nb);
int mtk_pm_qos_remove_notifier(int id, struct notifier_block *nb);

/* Microvolts by VCORE OPP index. The SCP gear is ordered inversely. */
int mt6877_dvfsrc_vcore_uv(unsigned int level);
int mt6877_dvfsrc_check_scp(unsigned int gear);

struct mt6877_display_status {
	u32 srt_units, hrt_units;
	u32 request, level, target;
	/* Lower OPP indices are faster. -1 means no stable mapping. */
	int vcore_opp, ddr_opp, hrt_opp;
	bool forced;
};

int mt6877_dvfsrc_display_status(struct mt6877_display_status *status);

#endif
