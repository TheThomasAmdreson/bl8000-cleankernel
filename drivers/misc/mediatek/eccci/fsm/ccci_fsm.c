// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * One native MD1 owner, replacing Android monitor and debug ioctls.
 * Factory +8d4008 control packets, fsm_main_thread, +8e46a0 HIF.
 * Open FS -> start -> HS1 query -> AP response -> HS2 -> READY.
 * No automatic radio start, forced assert, raw dump or boot loop.
 */
#include <linux/capability.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/pm.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/skbuff.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/soc/mediatek/bl8000-nvdata.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include "modem_sys.h"
#include "md_sys1_platform.h"
#include "ccci_fsm_scp.h"
#include "ccci_auxadc.h"
#include "bl8000-lk.h"
#include "bl8000-speech.h"

#define HS_TIMEOUT	(30 * HZ)
#define POLL_PERIOD	(15 * HZ)
#define SERVICE_LIMIT	64
#define PROBE_PREPARE_TIMEOUT	(60 * HZ)
#define PROBE_READY_TIMEOUT	(5 * HZ)

static DEFINE_MUTEX(owner);
static struct sk_buff_head service;
static bool memory_grant, start_grant, prepared, closing, pm_busy;
static enum MD_STATE state = INVALID;
static const char *stage = "idle", *failure_point = "none";
static const char *power_path = "none";
static const char *sbp_source = "none";
static int last_error, cleanup_error;
static unsigned long deadline, boots;
static bool pending_poll, data_grant;
/* A short CCIF handshake belongs to the foreground FS thread. It has
 * no data grant, speech service, CMUX client or renewable ready timer.
 */
static struct pid *ccif_probe;
/* Explicitly requested EEA source trust lasts one data session only.
 * The foreground preparer and starter must be the same task. No
 * automatic downgrade from strict or upgrade from CCIF.
 */
static struct pid *eea_owner;
enum md_session_mode { MD_STRICT, MD_CCIF, MD_CCIF_TEST, MD_EEA_A };
/* Keep phase receipts for the last owner (test, voice or data). No
 * associated packet or battery sample survives the callback. */
static struct {
	bool hs1;
	bool reply;
	bool hs2;
	unsigned int early_sys;
	unsigned int sys_sent;
	int missing_feature;
} probe_trace;
static bool hs_timed;
static atomic_t stop_reason = ATOMIC_INIT(0);
static atomic_t rejected = ATOMIC_INIT(0);
static void service_workfn(struct work_struct *work);
static void timeout_workfn(struct work_struct *work);
static void stop_workfn(struct work_struct *work);
static DECLARE_WORK(service_work, service_workfn);
static DECLARE_WORK(stop_work, stop_workfn);
static DECLARE_DELAYED_WORK(timeout_work, timeout_workfn);

enum MD_STATE ccci_fsm_get_md_state(int id)
{
	return id == MD_SYS1 ? smp_load_acquire(&state) : INVALID;
}

unsigned long ccci_get_md_boot_count(int id)
{
	return id == MD_SYS1 ? READ_ONCE(boots) : 0;
}

int bl8000_md_hif_permit(unsigned int id)
{
	return id || !smp_load_acquire(&memory_grant) ? -EPERM : 0;
}

bool bl8000_md_data_enabled(void)
{
	return IS_ENABLED(CONFIG_MTK_NET_CCMNI) &&
		smp_load_acquire(&data_grant) && !bl8000_md_hif_permit(MD_SYS1) &&
		!bl8000_lk_dpmaif_status();
}

bool bl8000_md_eea_session(void)
{
	return bl8000_md_data_enabled() && READ_ONCE(eea_owner) &&
	       bl8000_lk_eea_pack();
}

bool bl8000_md_prepared(void)
{
	return smp_load_acquire(&prepared);
}

bool bl8000_md_probe_port_ok(bool fs)
{
	struct pid *who = READ_ONCE(ccif_probe);

	/* No dereference outside owner. An epoch check in the port driver
	 * is independently required for every opened stream.
	 */
	return !who || (fs && who == task_pid(current));
}

bool bl8000_md_is_running(void)
{
	return smp_load_acquire(&start_grant);
}

/* The timeout worker also serializes on owner. A late control packet
 * must not extend an expired phase while the worker waits for the lock. */
static bool phase_expired(void)
{
	return (READ_ONCE(ccif_probe) || smp_load_acquire(&hs_timed)) &&
		time_after_eq(jiffies, READ_ONCE(deadline));
}

static int next_phase_timeout(unsigned long period)
{
	unsigned long now = jiffies;

	lockdep_assert_held(&owner);
	if ((ccif_probe || hs_timed) && time_after_eq(now, deadline))
		return -ETIMEDOUT;
	WRITE_ONCE(deadline, now + period);
	smp_store_release(&hs_timed, true);
	mod_delayed_work(system_wq, &timeout_work, period);
	return 0;
}

int bl8000_md_start_permit(unsigned int id)
{
	if (bl8000_md_hif_permit(id) || !bl8000_md_is_running() ||
	    atomic_read(&stop_reason) || READ_ONCE(closing))
		return -ECANCELED;
	if (phase_expired())
		return -ETIMEDOUT;
	return bl8000_md_fs_connected() ? 0 : -ENOTCONN;
}

void bl8000_md_request_stop(int error)
{
	if (!bl8000_md_is_running())
		return;
	if (!atomic_cmpxchg(&stop_reason, 0, error < 0 ? error : -EIO))
		schedule_work(&stop_work);
}

static int transition(enum MD_STATE next)
{
	int ret;

	lockdep_assert_held(&owner);
	smp_store_release(&state, next);
	ccci_port_md_status_notify(0, next);
	ret = ccci_hif_state_notification(0, next);
	if (!ret)
		bl8000_md_scp_state(next);
	return ret;
}

/* Only owner takes work from the queue. On stop the producer is first
 * disabled and flushed via HIF, then the previous session is discarded. */
static int stop_locked(int reason)
{
	struct sk_buff *skb;
	int ret = 0, drain = 0, scp;

	lockdep_assert_held(&owner);
	if (!memory_grant)
		return 0;
	if (!reason && prepared && phase_expired())
		reason = -ETIMEDOUT;
	if (reason && !last_error) {
		last_error = reason;
		failure_point = stage;
	}
	stage = "stopping";
	smp_store_release(&start_grant, false);
	smp_store_release(&hs_timed, false);
	smp_store_release(&prepared, false);
	bl8000_speech_revoke();
	cancel_delayed_work(&timeout_work);
	scp = bl8000_md_scp_stop();
	if (state != GATED && state != INVALID)
		ret = transition(WAITING_TO_STOP);
	if (modem_sys[0]) {
		modem_sys[0]->sbp_code = 0;
		drain = bl8000_md_stop();
	}
	bl8000_ports_end();
	while ((skb = skb_dequeue(&service)))
		ccci_free_skb(skb);
	pending_poll = false;
	cleanup_error = drain ?: ret ?: scp;
	if (drain) {
		/* No re-arm or free while hardware still owns a buffer. A
		 * manual stop can retry quiesce, never start a second MD. */
		stage = "stop-incomplete";
		smp_store_release(&state, EXCEPTION);
		return drain;
	}
	smp_store_release(&state, GATED);
	ccci_port_md_status_notify(0, GATED);
	if (ccif_probe) {
		struct pid *who = ccif_probe;

		WRITE_ONCE(ccif_probe, NULL);
		put_pid(who);
	}
	smp_store_release(&data_grant, false);
	smp_store_release(&memory_grant, false);
	if (eea_owner) {
		struct pid *who = eea_owner;

		WRITE_ONCE(eea_owner, NULL);
		put_pid(who);
	}
	atomic_set(&stop_reason, 0);
	stage = "stopped";
	return cleanup_error;
}

static void stop_workfn(struct work_struct *work)
{
	int ret;

	mutex_lock(&owner);
	ret = atomic_read(&stop_reason);
	if (ret && start_grant)
		stop_locked(ret);
	mutex_unlock(&owner);
}

int bl8000_md_shutdown_sync(void)
{
	int ret;

	WRITE_ONCE(closing, true);
	mutex_lock(&owner);
	ret = stop_locked(-ESHUTDOWN);
	mutex_unlock(&owner);
	return ret;
}

static int prepare_locked(enum md_session_mode mode)
{
	bool probe = mode == MD_CCIF_TEST;
	bool only_ccif = probe || mode == MD_CCIF;
	bool eea = mode == MD_EEA_A;
	int ret;

	if (memory_grant || ccif_probe || eea_owner)
		return -EBUSY;
	memset(&probe_trace, 0, sizeof(probe_trace));
	sbp_source = "none";
	last_error = cleanup_error = 0;
	failure_point = "none";
	stage = "lk";
	ret = bl8000_lk_status();
	if (ret)
		goto fail;
	/* An unsafe MD-side remap is not an implicit request to drop
	 * networking. Require a separate, explicit CCIF-only prepare. */
	if (probe) {
		stage = "probe-emi";
		ret = bl8000_lk_ccif_probe_check();
		if (ret)
			goto fail;
	} else if (eea) {
		stage = "eea-verify";
		ret = bl8000_lk_check_eea_dma();
		if (ret)
			goto fail;
	} else if (!only_ccif) {
		stage = "dpmaif-remap";
		ret = bl8000_md_verified_remap(NULL);
		if (ret)
			goto fail;
	}
	stage = "rf-adc";
	ret = ccci_get_adc_val();
	if (ret < 0)
		goto fail;
	atomic_set(&stop_reason, 0);
	smp_store_release(&memory_grant, true);
	smp_store_release(&data_grant, !only_ccif);
	stage = "resources";
	ret = bl8000_md_register();
	if (ret)
		goto fail;
	stage = "ports";
	ret = bl8000_ports_begin();
	if (ret)
		goto fail;
	/* A missing optional audio endpoint must not prevent SIM/data/SMS. */
	if (!probe && bl8000_speech_begin())
		pr_warn_ratelimited("BL8000: MD1 speech port unavailable\n");
	smp_store_release(&state, GATED);
	stage = "prepared";
	if (probe || eea) {
		/* A terminal can disappear even before the FS descriptor is
		 * acquired. The normal HS1 and HS2 timers take over on start. */
		WRITE_ONCE(deadline, jiffies + PROBE_PREPARE_TIMEOUT);
		if (probe) {
			WRITE_ONCE(ccif_probe, get_pid(task_pid(current)));
		} else {
			WRITE_ONCE(eea_owner, get_pid(task_pid(current)));
			smp_store_release(&hs_timed, true);
		}
		mod_delayed_work(system_wq, &timeout_work, PROBE_PREPARE_TIMEOUT);
	}
	smp_store_release(&prepared, true);
	return 0;
fail:
	failure_point = stage;
	last_error = ret;
	stage = "idle";
	smp_store_release(&data_grant, false);
	smp_store_release(&memory_grant, false);
	return ret;
}

static int start_locked(void)
{
	int ret;

	if (!prepared || !memory_grant || state != GATED || start_grant)
		return -EBUSY;
	if (!bl8000_md_fs_connected())
		return -ENOTCONN;
	if (ccif_probe) {
		/* Indexing the local calibration can take time. Revalidate
		 * before permitting any HIF or MD1 activity. */
		stage = "probe-emi";
		ret = bl8000_lk_ccif_probe_check();
		if (!ret && time_after_eq(jiffies, deadline)) {
			stage = "probe-timeout";
			ret = -ETIMEDOUT;
		}
		if (ret)
			goto fail;
	}
	stage = "md-sbp";
	if (!modem_sys[0]) {
		ret = -ENODEV;
		goto fail;
	}
	smp_store_release(&start_grant, true);
	ret = bl8000_md_start_permit(0);
	modem_sys[0]->sbp_code = 0;
#ifdef CONFIG_BL8000_NVDATA_RO
	if (!ret && bl8000_lk_eea_md1())
		ret = bl8000_nv_md_sbp(&modem_sys[0]->sbp_code, &sbp_source);
#endif
	if (ret)
		goto fail;
	if (eea_owner) {
		stage = "eea-verify";
		if (!data_grant || !strcmp(sbp_source, "ram") || !strcmp(sbp_source, "none"))
			ret = -ENODATA;
		else
			ret = bl8000_lk_check_eea_dma();
		if (!ret)
			ret = bl8000_md_start_permit(0);
		if (ret)
			goto fail;
	}
	stage = "prepare-scp";
	ret = bl8000_md_scp_prepare();
	if (ret && ret != -EOPNOTSUPP)
		goto fail;
	ret = bl8000_md_start_permit(0);
	stage = "prepare-hif";
	if (!ret)
		ret = bl8000_hif_prepare(0);
	if (ret)
		goto fail;
	stage = "activate-hif";
	ret = transition(BOOT_WAITING_FOR_HS1);
	if (ret)
		goto fail;
	stage = "md-power";
	ret = bl8000_md_run(&power_path);
	if (ret)
		goto fail;
	ret = next_phase_timeout(HS_TIMEOUT);
	if (ret) {
		stage = "probe-timeout";
		goto fail;
	}
	stage = "wait-hs1";
	return 0;
fail:
	stop_locked(ret);
	return ret;
}

/* Called under owner while staging HS1. No feature payload is logged. */
void bl8000_md_hs1_required(unsigned int feature)
{
	lockdep_assert_held(&owner);
	/* i is bounded by FEATURE_COUNT in ccci_runtime.c. */
	probe_trace.missing_feature = feature + 1;
	switch (feature) {
	case MISC_INFO_HIF_DMA_REMAP:
		stage = "hs1-needs-dma";
		break;
	case AP_CCMNI_MTU:
		stage = "hs1-needs-mtu";
		break;
	case CCCI_FAST_HEADER:
		stage = "hs1-needs-fast";
		break;
	case MD_IMAGE_START_MEMORY:
	case MD_MEM_AP_VIEW_INF:
		stage = "hs1-needs-map";
		break;
	}
}

/* Image +911890/+91330c gates SYSTEM_TX on READY. Requests for these
 * two board reports can arrive while waiting for the boot handshake.
 * All owners coalesce only requests never sent at all.
 * The mask belongs to this generation and cannot outlive a new prepare.
 */
static const unsigned int early_requests[] = {
	MD_SW_MD1_TX_POWER_REQ, MD_GET_BATTERY_INFO,
};

static int system_message(struct sk_buff *skb)
{
	const struct ccci_header *h = (const struct ccci_header *)skb->data;
	unsigned int i;

	lockdep_assert_held(&owner);
	if (state == BOOT_WAITING_FOR_HS1 || state == BOOT_WAITING_FOR_HS2) {
		for (i = 0; i < ARRAY_SIZE(early_requests); i++) {
			if (h->data[1] == early_requests[i]) {
				probe_trace.early_sys |= BIT(i);
				return 0;
			}
		}
	}
	return bl8000_md_system(skb);
}

static int reply_after_hs2(void)
{
	unsigned int i;
	int ret;

	lockdep_assert_held(&owner);
	if (state != READY || (ccif_probe && data_grant))
		return -EPROTO;
	for (i = 0; i < ARRAY_SIZE(early_requests); i++) {
		if (!(probe_trace.early_sys & BIT(i)) || (probe_trace.sys_sent & BIT(i)))
			continue;
		stage = "hs2-system";
		ret = mt6877_md_runtime_ready(modem_sys[0]);
		if (ret)
			return ret;
		ret = bl8000_md_system_reply(early_requests[i]);
		if (ret)
			return ret;
		probe_trace.sys_sent |= BIT(i);
	}
	return bl8000_md_start_permit(0);
}

static int control(struct sk_buff *skb)
{
	const struct ccci_header *h = (const struct ccci_header *)skb->data;
	int ret;

	if (phase_expired())
		return -ETIMEDOUT;
	switch (h->data[1]) {
	case MD_INIT_START_BOOT:
		if (h->reserved == MD_INIT_CHK_ID) {
			if (state != BOOT_WAITING_FOR_HS1)
				return -EPROTO;
			probe_trace.hs1 = true;
			stage = "hs1-features";
			ret = ccci_md_prepare_runtime_data(0, skb->data, skb->len);
			if (ret)
				return ret;
			if (phase_expired())
				return -ETIMEDOUT;
			stage = "hs1-response";
			ret = transition(BOOT_WAITING_FOR_HS2);
			if (!ret && phase_expired())
				ret = -ETIMEDOUT;
			if (!ret)
				ret = ccci_md_send_runtime_data(0);
			if (ret)
				return ret;
			probe_trace.reply = true;
			ret = next_phase_timeout(HS_TIMEOUT);
			if (ret)
				return ret;
			stage = "wait-hs2";
			return 0;
		}
		if (state != BOOT_WAITING_FOR_HS2)
			return -EPROTO;
		probe_trace.hs2 = true;
		ret = mt6877_md_runtime_ready(modem_sys[0]);
		if (!ret && phase_expired())
			ret = -ETIMEDOUT;
		if (!ret)
			ret = transition(READY);
		if (ret)
			return ret;
		if (ccif_probe) {
			ret = next_phase_timeout(PROBE_READY_TIMEOUT);
			if (ret)
				return ret;
		}
		ret = reply_after_hs2();
		if (ret)
			return ret;
		smp_store_release(&hs_timed, false);
		if (!ccif_probe)
			cancel_delayed_work(&timeout_work);
		stage = "ready";
		boots++;
		return 0;
	case MD_EX:
	case MD_EX_REC_OK:
	case MD_EX_PASS:
	case CCCI_DRV_VER_ERROR:
		return -EREMOTEIO;
	case C2K_HB_MSG:
		pending_poll = false;
		return 0;
	case C2K_CCISM_SHM_INIT_ACK:
		return state == READY && bl8000_md_scp_available() ?
			bl8000_md_scp_ack(h->reserved) : -EPROTO;
	case C2K_STATUS_IND_MSG:
	case C2K_STATUS_QUERY_MSG:
		modem_sys[0]->per_md_data.dtr_state = !!(h->reserved & BIT(31));
		return 0;
	default:
		atomic_inc(&rejected);
		return 0;
	}
}

int bl8000_md_service(struct sk_buff *skb)
{
	unsigned long flags;
	int ret = 0;

	if (bl8000_md_start_permit(0))
		return -ESHUTDOWN;
	spin_lock_irqsave(&service.lock, flags);
	if (service.qlen >= SERVICE_LIMIT)
		ret = -CCCI_ERR_PORT_RX_FULL;
	else
		__skb_queue_tail(&service, skb);
	spin_unlock_irqrestore(&service.lock, flags);
	if (!ret)
		schedule_work(&service_work);
	return ret;
}

static void service_workfn(struct work_struct *work)
{
	struct sk_buff *skb;
	int count = 0;

	mutex_lock(&owner);
	while (start_grant && count++ < SERVICE_LIMIT &&
	       (skb = skb_dequeue(&service))) {
		const struct ccci_header *h = (const struct ccci_header *)skb->data;
		int ret = bl8000_md_start_permit(0);

		if (!ret) {
			switch (h->channel) {
			case CCCI_CONTROL_RX:
				ret = control(skb);
				break;
			case CCCI_SYSTEM_RX:
				ret = system_message(skb);
				break;
			case CCCI_RPC_RX:
				ret = bl8000_md_rpc(skb);
				break;
			case CCCI_STATUS_RX:
				pending_poll = false;
				break;
			}
		}
		if (ret == -EOPNOTSUPP && h->channel != CCCI_CONTROL_RX) {
			atomic_inc(&rejected);
			ret = 0;
		}
		ccci_free_skb(skb);
		if (ret) {
			stop_locked(atomic_read(&stop_reason) ?: ret);
			break;
		}
	}
	if (start_grant) {
		ccci_hif_ask_more_request(CCIF_HIF_ID, 0);
		ccci_hif_ask_more_request(CCIF_HIF_ID, 1);
		if (!skb_queue_empty(&service))
			schedule_work(&service_work);
	}
	mutex_unlock(&owner);
}

static void timeout_workfn(struct work_struct *work)
{
	unsigned long now;

	mutex_lock(&owner);
	if (ccif_probe || (eea_owner && !start_grant)) {
		/* Keep a failed quiesce visible. Only a manual stop may
		 * retry it. Never act on a later ordinary session. */
		if (!memory_grant || !prepared)
			goto out;
	} else if (!start_grant || (state == READY && !pending_poll)) {
		goto out;
	}
	now = jiffies;
	if (time_before(now, deadline))
		mod_delayed_work(system_wq, &timeout_work, deadline - now);
	else
		stop_locked(-ETIMEDOUT);
out:
	mutex_unlock(&owner);
}

static ssize_t version_show(struct kobject *obj, struct kobj_attribute *a,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "6\n");
}

static ssize_t state_show(struct kobject *obj, struct kobj_attribute *a,
			  char *buf)
{
	const struct bl8000_lk_report *lk = bl8000_lk_report();
	const char *dma;
	struct ccci_modem *md;
	u32 n[6];
	int len, dma_ret;

	mutex_lock(&owner);
	dma_ret = bl8000_lk_dma_result(&dma);
	md = modem_sys[0];
	bl8000_port_counters(n);
	len = scnprintf(buf, PAGE_SIZE,
		"lk=%s lk_error=%d stage=%s state=%u ready=%d prepared=%d fs=%d "
		"power=%d power_error=%d grant=%d session=%lu poll_wait=%d failed_at=%s error=%d "
		"cleanup=%d fs_rx=%u fs_tx=%u mux_rx=%u mux_tx=%u rpc=%u "
		"drops=%u unsupported=%d lk_header=%s lk_bank=%s lk_slots=%s "
		"lk_dpmaif=%s lk_nc=%s lk_cache=%s "
		"probe_hs1=%d probe_reply=%d probe_hs2=%d early_sys=%u sys_sent=%u "
		"hs1_missing=%d sbp_source=%s dma_mode=%s md_profile=%s eea_pack=%d "
		"hif_wake_error=%d ccif_probe=%u "
		"dma_check=%s dma_error=%d ccif_only=%u\n",
		bl8000_lk_stage(), bl8000_lk_status(), stage, state,
		state == READY && !bl8000_md_start_permit(0), prepared,
		bl8000_md_fs_connected(), md ? mt6877_md_power_active(md) : 0,
		md ? mt6877_md_power_error(md) : 0, memory_grant, boots, pending_poll,
		failure_point, last_error, cleanup_error, n[0], n[1], n[2],
		n[3], n[4], n[5], atomic_read(&rejected),
		lk->header, lk->bank, lk->slots, lk->dpmaif, lk->nc, lk->cache,
		probe_trace.hs1, probe_trace.reply, probe_trace.hs2,
		probe_trace.early_sys, probe_trace.sys_sent,
		probe_trace.missing_feature - 1, sbp_source,
		!memory_grant ? "none" : !data_grant ? "ccif" : eea_owner ? "eea" : "strict",
		bl8000_lk_status() ? "unknown" : bl8000_lk_eea_md1() ? "eea155" : "v151",
		bl8000_lk_eea_pack(), bl8000_hif_wake_error(),
		ccif_probe ? 1U : 0U, dma, dma_ret, (unsigned int)(memory_grant && !data_grant));
	mutex_unlock(&owner);
	return len;
}

static ssize_t power_state_show(struct kobject *obj, struct kobj_attribute *a,
				char *buf)
{
	int len;

	mutex_lock(&owner);
	len = mt6877_md_power_report(modem_sys[0], power_path, buf, PAGE_SIZE);
	mutex_unlock(&owner);
	return len;
}

static ssize_t command_store(struct kobject *obj, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	mutex_lock(&owner);
	if (sysfs_streq(buf, "stop"))
		ret = stop_locked(atomic_read(&stop_reason));
	else if (sysfs_streq(buf, "stop-ccif-once")) {
		/* start_locked and the timeout worker already drain on
		 * failure. Do not automatically retry a failed stop. */
		if (ccif_probe != task_pid(current))
			ret = -ESTALE;
		else if (!prepared)
			ret = cleanup_error ?: -EBUSY;
		else
			ret = stop_locked(atomic_read(&stop_reason));
	} else if (closing || pm_busy)
		ret = -EBUSY;
	else if (sysfs_streq(buf, "start-ccif-once")) {
		if (ccif_probe != task_pid(current) || data_grant)
			ret = -ESTALE;
		else if (start_grant)
			ret = -EBUSY;
		else if (time_after_eq(jiffies, deadline))
			ret = -ETIMEDOUT;
		else
			ret = start_locked();
	} else if (ccif_probe)
		ret = -EBUSY;
	else if (sysfs_streq(buf, "check-dma"))
		ret = memory_grant ? -EBUSY : bl8000_md_verified_remap(NULL);
	else if (sysfs_streq(buf, "check-eea"))
		ret = memory_grant ? -EBUSY : bl8000_lk_check_eea_dma();
	else if (sysfs_streq(buf, "prepare-eea"))
		ret = prepare_locked(MD_EEA_A);
	else if (sysfs_streq(buf, "prepare"))
		ret = prepare_locked(MD_STRICT);
	else if (sysfs_streq(buf, "prepare-ccif"))
		ret = prepare_locked(MD_CCIF);
	else if (sysfs_streq(buf, "prepare-ccif-once"))
		ret = prepare_locked(MD_CCIF_TEST);
	else if (sysfs_streq(buf, "start-eea"))
		ret = eea_owner == task_pid(current) ? start_locked() : -ESTALE;
	else if (sysfs_streq(buf, "start"))
		ret = eea_owner ? -EPERM : start_locked();
	else if (sysfs_streq(buf, "ping") && state == READY && !pending_poll) {
		/* The Android poller runs only with MDLOG attached. Without
		 * that client a status request must be explicit. */
		ret = ccci_port_send_msg_to_md(0, CCCI_STATUS_TX, 0, 0, 1);
		if (!ret) {
			pending_poll = true;
			WRITE_ONCE(deadline, jiffies + POLL_PERIOD);
			mod_delayed_work(system_wq, &timeout_work, POLL_PERIOD);
		}
	} else
		ret = -EINVAL;
	mutex_unlock(&owner);
	return ret ? ret : count;
}

static struct kobj_attribute version_attr = __ATTR_RO(version);
static struct kobj_attribute state_attr = __ATTR(state, 0400, state_show, NULL);
static struct kobj_attribute power_state_attr =
	__ATTR(power_state, 0400, power_state_show, NULL);
static struct kobj_attribute command_attr = __ATTR(command, 0200, NULL, command_store);

static int pm_event(struct notifier_block *nb, unsigned long event, void *data)
{
	int ret = NOTIFY_DONE;

	mutex_lock(&owner);
	switch (event) {
	case PM_HIBERNATION_PREPARE:
	case PM_SUSPEND_PREPARE:
	case PM_RESTORE_PREPARE:
		if (memory_grant)
			ret = NOTIFY_BAD;
		else
			pm_busy = true;
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_SUSPEND:
	case PM_POST_RESTORE:
		pm_busy = false;
		break;
	}
	mutex_unlock(&owner);
	return ret;
}

static int reboot_event(struct notifier_block *nb, unsigned long event, void *data)
{
	int ret = bl8000_md_shutdown_sync();

	if (ret)
		pr_err("bl8000-md: incomplete shutdown (%d)\n", ret);
	return NOTIFY_DONE;
}

static struct notifier_block pm_nb = { .notifier_call = pm_event };
static struct notifier_block reboot_nb = {
	.notifier_call = reboot_event,
	.priority = 128,
};

static int __init owner_init(void)
{
	struct kobject *legacy, *obj;
	int ret;

	skb_queue_head_init(&service);
	legacy = kobject_create_and_add("ccci", kernel_kobj);
	if (!legacy)
		return -ENOMEM;
	obj = kobject_create_and_add("bl8000_md", kernel_kobj);
	if (!obj) {
		kobject_put(legacy);
		return -ENOMEM;
	}
	ret = register_pm_notifier(&pm_nb);
	if (ret)
		goto release;
	ret = register_reboot_notifier(&reboot_nb);
	if (ret)
		goto dereg_pm;
	ret = sysfs_create_file(legacy, &version_attr.attr);
	if (!ret)
		ret = sysfs_create_file(obj, &state_attr.attr);
	if (!ret)
		ret = sysfs_create_file(obj, &power_state_attr.attr);
	if (!ret)
		ret = sysfs_create_file(obj, &command_attr.attr);
	if (!ret)
		return 0;
	unregister_reboot_notifier(&reboot_nb);
dereg_pm:
	unregister_pm_notifier(&pm_nb);
release:
	kobject_put(obj);
	kobject_put(legacy);
	return ret;
}
late_initcall(owner_init);
