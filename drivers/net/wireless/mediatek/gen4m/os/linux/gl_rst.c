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

void bl8000_wlan_begin(enum bl8000_wlan_stage stage)
{
	unsigned long flags;

	spin_lock_irqsave(&bl_status_lock, flags);
	bl_stage = stage;
	bl_error = 0;
	spin_unlock_irqrestore(&bl_status_lock, flags);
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
		}
		spin_unlock_irqrestore(&bl_status_lock, flags);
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
