/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __BL8000_WMT_H
#define __BL8000_WMT_H

#include <linux/types.h>

/* MTK wifi_pwr_on.h and the two pointers copied at wmt_chrdev_wifi
 * .text+41fc. A successful registration does not power the radio. */
struct MTK_WCN_WLAN_CB_INFO {
	int (*wlan_probe_cb)(void);
	int (*wlan_remove_cb)(void);
};
int mtk_wcn_wlan_reg(struct MTK_WCN_WLAN_CB_INFO *ops);
int mtk_wcn_wlan_unreg(void);
int get_wifi_process_status(void);
int get_wifi_powered_status(void);

int bl8000_wmt_reset_pre(void);
int bl8000_wmt_reset_post(void);
void bl8000_wmt_regulatory_fault(void);
int bl8000_wmt_calibration(void *out, size_t bytes);
#endif
