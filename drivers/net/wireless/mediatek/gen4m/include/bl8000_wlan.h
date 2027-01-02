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

/* The validated end is private to Gen4m. Only the three bounded labels
 * may be copied into a WMT attempt. No record or fragment is retained.
 */
struct bl8000_wlan_cal_status {
	const char *detail;
	const char *path;
	const char *tail;
	u32 end;
};

int bl8000_wlan_cal_check(const u8 *record, size_t bytes,
			  struct bl8000_wlan_cal_status *status);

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
	/* Keep the original 0..20 values, including ON and OFF. */
	BL_WLAN_WM_CHECK = 21,
	BL_WLAN_N9_CHECK = 22,
	BL_WLAN_WM_DOMAIN = 23,
	BL_WLAN_WM_SLEEP = 24,
	BL_WLAN_WM_VERSION = 25,
	BL_WLAN_WM_ROM = 26,
	BL_WLAN_STA_PREP = 27,
	BL_WLAN_ADAPTER_MEM = 28,
	BL_WLAN_DRIVER_OWN = 29,
	BL_WLAN_NIC_INIT = 30,
	BL_WLAN_HIF_INIT = 31,
	BL_WLAN_ECO = 32,
	BL_WLAN_FW_ENTRY = 33,
	BL_WLAN_PHY_TX = 34,
	BL_WLAN_PHY_WAIT = 35,
	BL_WLAN_PHY_REPLY = 36,
	BL_WLAN_N9_MAP = 37,
	BL_WLAN_N9_SECTION = 38,
	BL_WLAN_N9_FINISH = 39,
	BL_WLAN_FW_READY = 40,
	BL_WLAN_CAP_TX = 41,
	BL_WLAN_CAP_RX = 42,
	BL_WLAN_CAP_FORMAT = 43,
	BL_WLAN_CAP_REQUIRED = 44,
	BL_WLAN_CAP_APPLY = 45,
	BL_WLAN_CAL_TX = 46,
	BL_WLAN_STA_READY = 47,
	BL_WLAN_STA_THREADS = 48,
	BL_WLAN_STA_ID = 49,
	BL_WLAN_STA_WIPHY = 50,
	BL_WLAN_STA_REGD = 51,
	BL_WLAN_STA_NETDEV = 52,
	BL_WLAN_AXI_READY = 53,
	BL_WLAN_POOL_BIND = 54,
	BL_WLAN_POOL_VERIFY = 55,
	BL_WLAN_POOL_FAULT = 56,
	BL_WLAN_POOL_RESERVE = 57,
	BL_WLAN_POOL_ATTACH = 58,
	BL_WLAN_POOL_ALLOC = 59,
	BL_WLAN_POOL_LAYOUT = 60,
	BL_WLAN_CONN_CALLBACK = 61,
	BL_WLAN_WMT_CALLBACK = 62,
	BL_WLAN_CAP_PROFILE = 63,
	BL_WLAN_N9_BOARD = 64,
	BL_WLAN_N9_PLAN = 65,
	BL_WLAN_N9_PASSIVE = 66,
	BL_WLAN_N9_DOMAIN = 67,
	BL_WLAN_N9_AC = 68,
	BL_WLAN_N9_HE = 69,
	BL_WLAN_N9_ANT = 70,
};
/* Return the driver errno and stage from one status-lock acquisition. */
int bl8000_wlan_snapshot(unsigned int *stage);
int bl8000_wlan_memory_status(char *buf, size_t size);
/* Only bounded shape information survives station teardown. No payload,
 * address, region, calibration value or on-air identifier is retained. */
struct bl8000_wlan_caps {
	const char *result;
	const char *profile;
	const char *firmware;
	u16 count;
	u16 bytes;
	u16 mismatch;
	bool sku;
	bool phy;
	bool mac;
};

const char *bl8000_wlan_n9_profile(void);
int bl8000_wlan_select_n9(struct ADAPTER *ad);
bool bl8000_wlan_domain_bound(struct ADAPTER *ad);
void bl8000_wlan_note_caps(const struct bl8000_wlan_caps *caps);
void bl8000_wlan_note_domain(const char *state, u8 queued, u8 two, u8 five);
int bl8000_wlan_caps_status(char *buf, size_t size, u32 attempt);

/* Monotonic within one WMT probe. No per-peer data or raw status words. */
enum bl8000_join_event {
	BL_JOIN_OPEN,
	BL_JOIN_DOWN,
	BL_JOIN_SCAN,
	BL_JOIN_SCAN_OK,
	BL_JOIN_SCAN_ERR,
	BL_JOIN_SCAN_DONE,
	BL_JOIN_ABORTED,
	BL_JOIN_BSS,
	BL_JOIN_CONNECT,
	BL_JOIN_POLICY,
	BL_JOIN_INFRA,
	BL_JOIN_AUTH_MODE,
	BL_JOIN_CIPHER,
	BL_JOIN_SUBMITTED,
	BL_JOIN_REJECTED,
	BL_JOIN_SEARCH,
	BL_JOIN_RSN_SKIP,
	BL_JOIN_CHANNEL,
	BL_JOIN_QUEUED,
	BL_JOIN_CH_EVENT,
	BL_JOIN_CH_BAD,
	BL_JOIN_EXPIRED,
	BL_JOIN_GRANT,
	BL_JOIN_AUTH,
	BL_JOIN_AUTH_DONE,
	BL_JOIN_AUTH_TX_ERR,
	BL_JOIN_AUTH_RX,
	BL_JOIN_EXTERNAL,
	BL_JOIN_EXT_TX,
	BL_JOIN_EXT_RX,
	BL_JOIN_EXT_REPLY,
	BL_JOIN_ASSOC,
	BL_JOIN_ASSOC_DONE,
	BL_JOIN_ASSOC_TX_ERR,
	BL_JOIN_ASSOC_RX,
	BL_JOIN_MEDIA,
	BL_JOIN_FAILED,
	BL_JOIN_LOST,
	BL_JOIN_EAPOL_RX,
	BL_JOIN_EAPOL_TX,
	BL_JOIN_KEY,
	BL_JOIN_KEY_ERR,
	BL_JOIN_KEY_DONE,
	BL_JOIN_GTK_CCMP,
	BL_JOIN_GTK_TKIP,
	BL_JOIN_GTK_MIC,
	BL_JOIN_GTK_DROP,
	BL_JOIN_COUNT,
};
void bl8000_join_note(enum bl8000_join_event event, int error);
int bl8000_join_status(char *buf, size_t size, u32 attempt);

enum bl8000_role_event {
	BL_ROLE_CONTEXT,
	BL_ROLE_CHANGE,
	BL_ROLE_AP_REQUEST,
	BL_ROLE_AP_FAIL,
	BL_ROLE_BEACON,
	BL_ROLE_GRANT,
	BL_ROLE_STALE,
	BL_ROLE_CARRIER,
	BL_ROLE_AP_STOP,
	BL_ROLE_DISCOVERY,
	BL_ROLE_SCAN_DONE,
	BL_ROLE_SCAN_ABORT,
	BL_ROLE_ROC,
	BL_ROLE_READY,
	BL_ROLE_EXPIRED,
	BL_ROLE_MGMT_TX,
	BL_ROLE_MGMT_ACK,
	BL_ROLE_MGMT_RX,
	BL_ROLE_PBC,
	BL_ROLE_GC_REQUEST,
	BL_ROLE_GC_UP,
	BL_ROLE_GC_FAIL,
	BL_ROLE_GC_LOST,
	BL_ROLE_PEER_IN,
	BL_ROLE_PEER_OUT,
	BL_ROLE_PTK,
	BL_ROLE_KEY_READY,
	BL_ROLE_GTK,
	BL_ROLE_AUTHORIZE,
	BL_ROLE_DATA_RX,
	BL_ROLE_DATA_TX,
	BL_ROLE_BLOCKED,
	BL_ROLE_COUNT,
};
void bl8000_role_note(enum bl8000_role_event event, int error);
int bl8000_role_status(char *buf, size_t size, u32 attempt);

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
bool bl8000_wlan_fw_region(u32 dest, u32 len, bool emi);
void bl8000_wlan_fw_release(void);
int bl8000_wlan_wmmcu_load(void);
int bl8000_wlan_vfe_enable(struct ADAPTER *ad);
int bl8000_wlan_rf_off(void);
bool bl8000_wlan_owns_power(void);
bool bl8000_wlan_owns_rf(void);
int bl8000_wlan_cmd_error(void);
void bl8000_wlan_irq_quiet(struct GLUE_INFO *glue);
u8 bl8000_wlan_read_port(struct GLUE_INFO *glue, u16 port, u32 capacity,
			 u8 *dst, u32 bound, u32 *received);
#endif
