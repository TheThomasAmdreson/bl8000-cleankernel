/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __BL8000_WLAN_H
#define __BL8000_WLAN_H

#include <linux/types.h>
#include <conninfra.h>

struct ADAPTER;
struct GLUE_INFO;
struct device;

/* The factory record occupies only the first 6144 bytes of Gen4m's 8K area. */
#define BL8000_WLAN_CAL_BYTES 6144U

/* WMT diagnostics. The first negative errno and its phase survive unwind.
 * Neither accessor touches hardware or exposes calibration or frame contents.
 */
enum bl8000_wlan_stage {
	BL_WLAN_IDLE,
	BL_WLAN_AXI,
	BL_WLAN_CAL_FILE,
	BL_WLAN_WM_FILE,
	BL_WLAN_N9_FILE,
	BL_WLAN_CONNINFRA,
	BL_WLAN_WM_POWER,
	BL_WLAN_WM_EMI,
	BL_WLAN_PROBE,
	BL_WLAN_IRQ,
	BL_WLAN_CMD_WINDOW,
	BL_WLAN_PHY,
	BL_WLAN_VFE28,
	BL_WLAN_PCCIF,
	BL_WLAN_N9,
	BL_WLAN_ON,
	BL_WLAN_QUIESCE,
	BL_WLAN_WM_OFF,
	BL_WLAN_PG_OFF,
	BL_WLAN_RESET,
	BL_WLAN_OFF,
};
/* Return the driver errno and stage from one status-lock acquisition. */
int bl8000_wlan_snapshot(unsigned int *stage);
int bl8000_wlan_last_error(void);
enum bl8000_wlan_stage bl8000_wlan_last_stage(void);

/* Called only in conninfra's reset work item, never with its power lock.
 * WMT serializes the registered remove/probe callbacks and owns admission.
 * A return of zero means complete, any negative errno cancels recovery.
 */
int bl8000_wlan_reset_pre(enum consys_drv_type type, char *reason);
int bl8000_wlan_reset_post(void);

/* Gen4m-private helpers. */
void bl8000_wlan_begin(enum bl8000_wlan_stage stage);
void bl8000_wlan_stage(enum bl8000_wlan_stage stage);
int bl8000_wlan_fail(enum bl8000_wlan_stage stage, int err);
void bl8000_wlan_reset_live(bool live);
int bl8000_wlan_cal_prepare(void);
void bl8000_wlan_cal_clear(void);
int bl8000_wlan_fw_prepare(struct device *dev);
bool bl8000_wlan_fw_emi(u32 dest, u32 len);
void bl8000_wlan_fw_release(void);
int bl8000_wlan_wmmcu_load(void);
int bl8000_wlan_vfe_enable(struct ADAPTER *ad);
int bl8000_wlan_rf_off(void);
bool bl8000_wlan_owns_power(void);
bool bl8000_wlan_owns_rf(void);
int bl8000_wlan_cmd_error(void);
void bl8000_wlan_irq_quiet(struct GLUE_INFO *glue);
#endif
