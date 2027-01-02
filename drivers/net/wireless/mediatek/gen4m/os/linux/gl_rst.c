// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 single-client recovery. Gen4m public reset interface from
 * MediaTek gl_rst.{c,h}, Motorola e98a79d085446a96344450da24282c2881fcef63.
 * The factory's two reset callbacks are retained. WMT and conninfra own
 * serialization, cancellation and the verified power cycle on this board.
 */
#include "precomp.h"
#include "bl8000_wlan.h"
#include <bl8000_wmt.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>

u_int8_t fgSimplifyResetFlow;
u_int8_t fgIsResetting;
uint64_t u8ResetTime;

static DEFINE_SPINLOCK(bl_status_lock);
static enum bl8000_wlan_stage bl_stage;
static int bl_error;
static int bl_reason;
static bool bl_online;
static struct bl8000_wlan_caps bl_caps;
static const char *bl_domain_state;
static u8 bl_queued, bl_channels2, bl_channels5;

/* Independent of the power/firmware state. A single station can retry
 * within one open, so count observations instead of inventing a linear
 * state. The snapshot outlives ndo_stop and the driver's teardown.
 */
struct bl_join_receipt {
	u16 count[BL_JOIN_COUNT];
	enum bl8000_join_event first;
	int error;
};
static struct bl_join_receipt bl_join;

void bl8000_join_note(enum bl8000_join_event event, int error)
{
	unsigned long flags;

	if ((unsigned int)event >= BL_JOIN_COUNT)
		return;
	spin_lock_irqsave(&bl_status_lock, flags);
	if (bl_join.count[event] != U16_MAX)
		bl_join.count[event]++;
	if (error < 0 && !bl_join.error) {
		bl_join.first = event;
		bl_join.error = error;
	}
	spin_unlock_irqrestore(&bl_status_lock, flags);
}

int bl8000_join_status(char *buf, size_t size, u32 attempt)
{
	static const char *const names[BL_JOIN_COUNT] = {
		[BL_JOIN_OPEN] = "open",
		[BL_JOIN_DOWN] = "down",
		[BL_JOIN_SCAN] = "scan",
		[BL_JOIN_SCAN_OK] = "scan_ok",
		[BL_JOIN_SCAN_ERR] = "scan_err",
		[BL_JOIN_SCAN_DONE] = "scan_done",
		[BL_JOIN_ABORTED] = "aborted",
		[BL_JOIN_BSS] = "bss",
		[BL_JOIN_CONNECT] = "connect",
		[BL_JOIN_POLICY] = "policy",
		[BL_JOIN_INFRA] = "infra",
		[BL_JOIN_AUTH_MODE] = "auth_mode",
		[BL_JOIN_CIPHER] = "cipher",
		[BL_JOIN_SUBMITTED] = "submitted",
		[BL_JOIN_REJECTED] = "rejected",
		[BL_JOIN_SEARCH] = "search",
		[BL_JOIN_RSN_SKIP] = "rsn_skip",
		[BL_JOIN_CHANNEL] = "channel",
		[BL_JOIN_QUEUED] = "queued",
		[BL_JOIN_CH_EVENT] = "ch_event",
		[BL_JOIN_CH_BAD] = "ch_bad",
		[BL_JOIN_EXPIRED] = "expired",
		[BL_JOIN_GRANT] = "grant",
		[BL_JOIN_AUTH] = "auth",
		[BL_JOIN_AUTH_DONE] = "auth_done",
		[BL_JOIN_AUTH_TX_ERR] = "auth_tx_err",
		[BL_JOIN_AUTH_RX] = "auth_rx",
		[BL_JOIN_EXTERNAL] = "external",
		[BL_JOIN_EXT_TX] = "ext_tx",
		[BL_JOIN_EXT_RX] = "ext_rx",
		[BL_JOIN_EXT_REPLY] = "ext_reply",
		[BL_JOIN_ASSOC] = "assoc",
		[BL_JOIN_ASSOC_DONE] = "assoc_done",
		[BL_JOIN_ASSOC_TX_ERR] = "assoc_tx_err",
		[BL_JOIN_ASSOC_RX] = "assoc_rx",
		[BL_JOIN_MEDIA] = "media",
		[BL_JOIN_FAILED] = "failed",
		[BL_JOIN_LOST] = "lost",
		[BL_JOIN_EAPOL_RX] = "eapol_rx",
		[BL_JOIN_EAPOL_TX] = "eapol_tx",
		[BL_JOIN_KEY] = "key",
		[BL_JOIN_KEY_ERR] = "key_err",
		[BL_JOIN_KEY_DONE] = "key_done",
		[BL_JOIN_GTK_CCMP] = "gtk_ccmp",
		[BL_JOIN_GTK_TKIP] = "gtk_tkip",
		[BL_JOIN_GTK_MIC] = "gtk_mic",
		[BL_JOIN_GTK_DROP] = "gtk_drop",
	};
	struct bl_join_receipt s;
	unsigned long flags;
	unsigned int i;
	size_t len;

	spin_lock_irqsave(&bl_status_lock, flags);
	s = bl_join;
	spin_unlock_irqrestore(&bl_status_lock, flags);
	len = scnprintf(buf, size, "wlan_join=1 attempt=%u first=%s error=%d",
			attempt, s.error ? names[s.first] : "none", s.error);
	for (i = 0; i < ARRAY_SIZE(names); i++)
		len += scnprintf(buf + len, size - len, " %s=%u", names[i],
				 (unsigned int)s.count[i]);
	if (size - len < 2)
		return -ENOSPC;
	buf[len++] = '\n';
	buf[len] = '\0';
	return len;
}

/* Anonymous counters only. Changes of role during a single WMT start
 * accumulate. Even on teardown retain the first failure for the bench.
 */
struct bl_roles_receipt {
	u16 count[BL_ROLE_COUNT];
	enum bl8000_role_event first;
	int error;
};
static struct bl_roles_receipt bl_roles;

void bl8000_role_note(enum bl8000_role_event event, int error)
{
	unsigned long flags;

	if ((unsigned int)event >= BL_ROLE_COUNT)
		return;
	spin_lock_irqsave(&bl_status_lock, flags);
	if (bl_roles.count[event] != U16_MAX)
		bl_roles.count[event]++;
	if (error < 0 && !bl_roles.error) {
		bl_roles.first = event;
		bl_roles.error = error;
	}
	spin_unlock_irqrestore(&bl_status_lock, flags);
}

int bl8000_role_status(char *buf, size_t size, u32 attempt)
{
	static const char *const names[BL_ROLE_COUNT] = {
		[BL_ROLE_CONTEXT] = "context",
		[BL_ROLE_CHANGE] = "change",
		[BL_ROLE_AP_REQUEST] = "ap_request",
		[BL_ROLE_AP_FAIL] = "ap_fail",
		[BL_ROLE_BEACON] = "beacon",
		[BL_ROLE_GRANT] = "grant",
		[BL_ROLE_STALE] = "stale",
		[BL_ROLE_CARRIER] = "carrier",
		[BL_ROLE_AP_STOP] = "ap_stop",
		[BL_ROLE_DISCOVERY] = "discovery",
		[BL_ROLE_SCAN_DONE] = "scan_done",
		[BL_ROLE_SCAN_ABORT] = "scan_abort",
		[BL_ROLE_ROC] = "roc",
		[BL_ROLE_READY] = "ready",
		[BL_ROLE_EXPIRED] = "expired",
		[BL_ROLE_MGMT_TX] = "mgmt_tx",
		[BL_ROLE_MGMT_ACK] = "mgmt_ack",
		[BL_ROLE_MGMT_RX] = "mgmt_rx",
		[BL_ROLE_PBC] = "pbc",
		[BL_ROLE_GC_REQUEST] = "gc_request",
		[BL_ROLE_GC_UP] = "gc_up",
		[BL_ROLE_GC_FAIL] = "gc_fail",
		[BL_ROLE_GC_LOST] = "gc_lost",
		[BL_ROLE_PEER_IN] = "peer_in",
		[BL_ROLE_PEER_OUT] = "peer_out",
		[BL_ROLE_PTK] = "ptk",
		[BL_ROLE_KEY_READY] = "key_ready",
		[BL_ROLE_GTK] = "gtk",
		[BL_ROLE_AUTHORIZE] = "authorize",
		[BL_ROLE_DATA_RX] = "data_rx",
		[BL_ROLE_DATA_TX] = "data_tx",
		[BL_ROLE_BLOCKED] = "blocked",
	};
	struct bl_roles_receipt s;
	unsigned long flags;
	unsigned int i;
	size_t len;

	spin_lock_irqsave(&bl_status_lock, flags);
	s = bl_roles;
	spin_unlock_irqrestore(&bl_status_lock, flags);
	len = scnprintf(buf, size, "wlan_roles=1 attempt=%u first=%s error=%d",
			attempt, s.error ? names[s.first] : "none", s.error);
	for (i = 0; i < ARRAY_SIZE(names); i++)
		len += scnprintf(buf + len, size - len, " %s=%u", names[i],
				 (unsigned int)s.count[i]);
	if (size - len < 2)
		return -ENOSPC;
	buf[len++] = '\n';
	buf[len] = '\0';
	return len;
}

void bl8000_wlan_begin(enum bl8000_wlan_stage stage)
{
	unsigned long flags;

	spin_lock_irqsave(&bl_status_lock, flags);
	bl_stage = stage;
	bl_error = 0;
	bl_caps = (struct bl8000_wlan_caps){};
	bl_join = (struct bl_join_receipt){};
	bl_roles = (struct bl_roles_receipt){};
	bl_domain_state = NULL;
	bl_queued = bl_channels2 = bl_channels5 = 0;
	spin_unlock_irqrestore(&bl_status_lock, flags);
}

void bl8000_wlan_note_caps(const struct bl8000_wlan_caps *caps)
{
	unsigned long flags;

	spin_lock_irqsave(&bl_status_lock, flags);
	bl_caps = *caps;
	spin_unlock_irqrestore(&bl_status_lock, flags);
}

void bl8000_wlan_note_domain(const char *state, u8 queued, u8 two, u8 five)
{
	unsigned long flags;

	spin_lock_irqsave(&bl_status_lock, flags);
	bl_domain_state = state;
	bl_queued = queued;
	bl_channels2 = two;
	bl_channels5 = five;
	spin_unlock_irqrestore(&bl_status_lock, flags);
}

int bl8000_wlan_caps_status(char *buf, size_t size, u32 attempt)
{
	struct bl8000_wlan_caps caps;
	unsigned long flags;
	const char *state;
	u8 queued, two, five;

	spin_lock_irqsave(&bl_status_lock, flags);
	caps = bl_caps;
	state = bl_domain_state;
	queued = bl_queued;
	two = bl_channels2;
	five = bl_channels5;
	spin_unlock_irqrestore(&bl_status_lock, flags);
	return scnprintf(buf, size,
		"wlan_caps=%s attempt=%u firmware=%s profile=%s count=%u bytes=%u "
		"sku=%u phy=%u mac=%u mismatch=%u domain=%s queued=%u ch2=%u ch5=%u\n",
		caps.result ?: "idle", attempt, caps.firmware ?: "none",
		caps.profile ?: "none", caps.count, caps.bytes, caps.sku,
		caps.phy, caps.mac, caps.mismatch, state ?: "idle", queued, two, five);
}

void bl8000_wlan_stage(enum bl8000_wlan_stage stage)
{
	unsigned long flags;

	spin_lock_irqsave(&bl_status_lock, flags);
	if (!bl_error)
		bl_stage = stage;
	spin_unlock_irqrestore(&bl_status_lock, flags);
}

int bl8000_wlan_fail(enum bl8000_wlan_stage stage, int err)
{
	unsigned long flags;

	if (err >= 0)
		err = -EIO;
	spin_lock_irqsave(&bl_status_lock, flags);
	if (!bl_error) {
		bl_stage = stage;
		bl_error = err;
	}
	spin_unlock_irqrestore(&bl_status_lock, flags);
	return err;
}

int bl8000_wlan_snapshot(unsigned int *stage)
{
	unsigned long flags;
	int error;

	spin_lock_irqsave(&bl_status_lock, flags);
	*stage = bl_stage;
	error = bl_error;
	spin_unlock_irqrestore(&bl_status_lock, flags);
	return error;
}

int bl8000_wlan_last_error(void)
{
	return READ_ONCE(bl_error);
}

enum bl8000_wlan_stage bl8000_wlan_last_stage(void)
{
	return READ_ONCE(bl_stage);
}

void bl8000_wlan_reset_live(bool live)
{
	unsigned long flags;

	spin_lock_irqsave(&bl_status_lock, flags);
	bl_online = live;
	spin_unlock_irqrestore(&bl_status_lock, flags);
}

void glResetInit(struct GLUE_INFO *glue)
{
	/* No retained GLUE_INFO. It is replaced on each cold restart. */
	bl8000_wlan_reset_live(false);
	WRITE_ONCE(fgIsResetting, FALSE);
}

void glResetUninit(void)
{
	/* WMT drains conninfra on its teardown path outside its mutex. */
	bl8000_wlan_reset_live(false);
	WRITE_ONCE(fgIsResetting, FALSE);
}

void glSetRstReason(enum _ENUM_CHIP_RESET_REASON_TYPE_T reason)
{
	if (reason > 0 && reason < RST_REASON_MAX)
		WRITE_ONCE(bl_reason, reason);
}

int glGetRstReason(void)
{
	return READ_ONCE(bl_reason);
}

u_int8_t kalIsResetting(void)
{
	return READ_ONCE(fgIsResetting);
}

u_int8_t kalIsWholeChipResetting(void)
{
	return kalIsResetting();
}

/* May be called from IRQ. Do not sleep, wait for work, retain a pointer
 * into a caller's buffer or invoke the power sequence from this path.
 */
u_int8_t glResetTrigger(struct ADAPTER *ad, uint32_t reset_flags,
		       const uint8_t *file, uint32_t line)
{
	unsigned long flags;
	bool report = false;
	int ret;

	spin_lock_irqsave(&bl_status_lock, flags);
	if (fgIsResetting) {
		spin_unlock_irqrestore(&bl_status_lock, flags);
		return FALSE;
	}
	if (!bl_online) {
		if (!bl_error) {
			bl_stage = BL_WLAN_RESET;
			bl_error = -EIO;
			report = true;
		}
		spin_unlock_irqrestore(&bl_status_lock, flags);
		if (report)
			pr_err("BL8000 Wi-Fi reset before ready: flags=%#x line=%u reason=%d\n",
			       reset_flags, line, READ_ONCE(bl_reason));
		return FALSE;
	}
	WRITE_ONCE(fgIsResetting, TRUE);
	ret = conninfra_trigger_whole_chip_rst(CONNDRV_TYPE_WIFI, "WLAN");
	if (ret) {
		WRITE_ONCE(fgIsResetting, FALSE);
		if (!bl_error) {
			bl_stage = BL_WLAN_RESET;
			bl_error = ret < 0 ? ret : -EIO;
		}
	} else {
		WRITE_ONCE(u8ResetTime, ktime_get_boot_ns());
	}
	spin_unlock_irqrestore(&bl_status_lock, flags);
	return !ret;
}

void kalSetRstEvent(void)
{
	glResetTrigger(NULL, RST_FLAG_DO_WHOLE_RESET, NULL, 0);
}

void glSendResetRequest(void)
{
	kalSetRstEvent();
}

void glResetWholeChipResetTrigger(char *reason)
{
	kalSetRstEvent();
}

int bl8000_wlan_reset_pre(enum consys_drv_type type, char *reason)
{
	int ret;

	if (type != CONNDRV_TYPE_WIFI)
		return -EOPNOTSUPP;
	/* Force the normal remove path to flush pending OIDs. Never switch
	 * to Android's partial-reset path with old wiphy or DMA resources.
	 */
	WRITE_ONCE(fgIsResetting, TRUE);
	ret = bl8000_wmt_reset_pre();
	WRITE_ONCE(fgIsResetting, FALSE);
	if (ret == -ENOTCONN)
		return ret; /* A retired station cannot fail a newer one. */
	if (!ret && (bl8000_wlan_owns_power() || bl8000_wlan_owns_rf()))
		ret = -EBUSY;
	if (ret)
		return bl8000_wlan_fail(BL_WLAN_RESET, ret);
	return 0;
}

int bl8000_wlan_reset_post(void)
{
	int ret;

	/* conninfra has independently confirmed a clean OFF edge. WMT
	 * rechecks the request and the current generation before probing.
	 */
	ret = bl8000_wmt_reset_post();
	/* WMT records an unexpected cancellation for the matching
	 * generation. A stale post or a deliberate stop is not a new
	 * driver fault. Still return the cancellation to conninfra.
	 */
	if (ret == -ECANCELED)
		return ret;
	if (ret)
		return bl8000_wlan_fail(BL_WLAN_RESET, ret);
	return 0;
}
