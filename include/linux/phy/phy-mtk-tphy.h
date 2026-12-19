/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PHY_MTK_TPHY_H
#define _LINUX_PHY_MTK_TPHY_H

/* USB2 submodes used by the charger and the SSUSB device controller. */
enum mtk_tphy_submode {
	MTK_PHY_NORMAL = 0,
	MTK_PHY_BC11_SET = 1,
	MTK_PHY_BC11_CLR = 2,
	MTK_PHY_DPDM_PULLDOWN_SET = 3,
	MTK_PHY_DPDM_PULLDOWN_CLR = 4,
	MTK_PHY_DP_PULLUP_SET = 5,
	MTK_PHY_DP_PULLUP_CLR = 6,
};

#endif
