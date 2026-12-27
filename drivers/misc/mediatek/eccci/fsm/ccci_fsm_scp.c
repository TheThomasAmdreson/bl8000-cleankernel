// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * MD1-only adaptation of ruby GPL ECCCI fsm/ccci_fsm_scp.c.
 * Native MT6877 two-word mailboxes, Image +8d91e8..+8d9ebc.
 * The SCP controller and CCCI owner are built in. No raw ABI.
 */
#include <linux/atomic.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/soc/mediatek/mt6877-scp.h>
#include <linux/workqueue.h>

#include "../modem_sys.h"
#include "../mt6853/md_sys1_platform.h"
#include "../mt6853/modem_secure_base.h"
#include "ccci_fsm_scp.h"

#define MD_SCP_EVENTS	16
#define MD_SCP_WAIT	(30 * HZ)
#define MD_SCP_BOOTING	1
#define MD_SCP_RBREADY	2

enum md_scp_phase {
	MD_SCP_OFF,
	MD_SCP_BOUND,
	MD_SCP_CLOCKED,
	MD_SCP_WAIT_ACK,
	MD_SCP_WAIT_RING,
	MD_SCP_LINKED,
};

/* The owner serializes prepare and stop. The IRQ never takes the control
 * mutex or sends a packet. Each queued event is a value copy. The work
 * uses only atomic grant checks, never the owner's mutex.
 */
static DEFINE_MUTEX(protocol);
static DEFINE_SPINLOCK(queue_lock);
static struct {
	struct mt6877_scp_md_event events[MD_SCP_EVENTS];
	u32 epoch;
	u32 submission;
	unsigned int head, count;
	unsigned long deadline;
	enum md_scp_phase phase;
	bool active, subscribed;
} bridge;
static atomic_t fault = ATOMIC_INIT(0);
static void md_scp_rx_work(struct work_struct *work);
static void md_scp_timeout(struct work_struct *work);
static DECLARE_WORK(rx_work, md_scp_rx_work);
static DECLARE_DELAYED_WORK(md_scp_deadline_work, md_scp_timeout);

static void md_scp_fail(int reason)
{
	if (reason >= 0)
		reason = -EIO;
	if (smp_load_acquire(&bridge.active) &&
	    !atomic_cmpxchg(&fault, 0, reason))
		bl8000_md_request_stop(reason);
}

bool bl8000_md_scp_available(void)
{
	u32 epoch;

	if (!smp_load_acquire(&bridge.active) || atomic_read(&fault))
		return false;
	epoch = READ_ONCE(bridge.epoch);
	return epoch && mt6877_scp_md_epoch() == epoch &&
	       !bl8000_md_start_permit(MD_SYS1);
}

/* Native pin 7 has no CCIF framing. The source driver already checked
 * md_id=0, op=CCCI_OP_SCP_STATE, length=8 and copied the state word.
 */
static int md_scp_notifier(struct notifier_block *nb, unsigned long type,
			   void *arg)
{
	const struct mt6877_scp_md_event *event = arg;
	unsigned long flags;
	unsigned int pos;

	if (!smp_load_acquire(&bridge.active))
		return NOTIFY_DONE;
	if (type == MT6877_SCP_STOP) {
		/* A controller reset invalidates the memory handoff. Never
		 * reprogram a new SCP instance using stale MD permission.
		 */
		md_scp_fail(-ECONNRESET);
		return NOTIFY_OK;
	}
	if (type != MT6877_SCP_CCCI || !event)
		return NOTIFY_DONE;
	spin_lock_irqsave(&queue_lock, flags);
	if (!smp_load_acquire(&bridge.active) ||
	    event->epoch != READ_ONCE(bridge.epoch)) {
		spin_unlock_irqrestore(&queue_lock, flags);
		return NOTIFY_DONE;
	}
	if (bridge.count == MD_SCP_EVENTS) {
		spin_unlock_irqrestore(&queue_lock, flags);
		md_scp_fail(-ENOSPC);
		return NOTIFY_OK;
	}
	pos = (bridge.head + bridge.count) % MD_SCP_EVENTS;
	bridge.events[pos] = *event;
	bridge.count++;
	spin_unlock_irqrestore(&queue_lock, flags);
	schedule_work(&rx_work);
	return NOTIFY_OK;
}

static struct notifier_block md_scp_nb = { .notifier_call = md_scp_notifier };

/* +8d91f4 selects exactly SMEM_USER_CCISM_SCP. +8d9214 takes the AP
 * address, not the modem's bank-4 address. Only one u32 is transmitted.
 */
static int md_scp_region(struct ccci_smem_region **result)
{
	struct ccci_modem *md = ccci_md_get_modem_by_id(MD_SYS1);
	struct ccci_mem_region *bank;
	struct ccci_smem_region *r;
	int ret;

	if (!md || md->index)
		return -ENODEV;
	r = ccci_md_get_smem_by_user_id(MD_SYS1, SMEM_USER_CCISM_SCP);
	if (!r || !r->size)
		return -EOPNOTSUPP;
	if (r->id != 16 || r->size != SZ_32K ||
	    !IS_ALIGNED(r->base_ap_view_phy | r->offset, sizeof(u32)) ||
	    !r->base_ap_view_phy || IS_ERR_OR_NULL(r->base_ap_view_vir))
		return -ERANGE;
	if (r->base_ap_view_phy > U32_MAX - (SZ_32K - 1))
		return -EOPNOTSUPP;
	bank = &md->mem_layout.md_bank4_noncacheable_total;
	if (IS_ERR_OR_NULL(bank->base_ap_view_vir) ||
	    r->offset > bank->size || r->size > bank->size - r->offset ||
	    r->base_ap_view_phy < bank->base_ap_view_phy ||
	    r->base_ap_view_phy - bank->base_ap_view_phy != r->offset ||
	    r->base_md_view_phy < bank->base_md_view_phy ||
	    r->base_md_view_phy - bank->base_md_view_phy != r->offset ||
	    r->base_ap_view_vir != bank->base_ap_view_vir + r->offset)
		return -ERANGE;
	ret = bl8000_md_smem_permit(16, r->base_ap_view_phy, r->size);
	if (!ret && result)
		*result = r;
	return ret;
}

int bl8000_md_scp_prepare(void)
{
	u32 epoch;
	int ret;

	mutex_lock(&protocol);
	if (bridge.subscribed || bridge.phase != MD_SCP_OFF) {
		ret = -EBUSY;
		goto out;
	}
	ret = bl8000_md_start_permit(MD_SYS1);
	if (ret)
		goto out;
	epoch = mt6877_scp_md_epoch();
	if (!epoch) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	ret = md_scp_region(NULL);
	if (ret)
		goto out;
	ret = mt6877_scp_register_notifier(&md_scp_nb);
	if (ret)
		goto out;
	bridge.subscribed = true;
	WRITE_ONCE(bridge.epoch, epoch);
	bridge.phase = MD_SCP_BOUND;
	atomic_set(&fault, 0);
	smp_store_release(&bridge.active, true);
	/* Close the race with a reset between discovery and registration. */
	if (!bl8000_md_scp_available())
		ret = -ESTALE;
out:
	mutex_unlock(&protocol);
	if (ret == -ESTALE && READ_ONCE(bridge.subscribed))
		bl8000_md_scp_stop();
	return ret;
}

int bl8000_md_scp_clocked(void)
{
	struct arm_smccc_res res;
	unsigned long flags;
	bool running;
	int ret;

	mutex_lock(&protocol);
	if (!bl8000_md_scp_available() || bridge.phase != MD_SCP_BOUND) {
		ret = -ENOLINK;
		goto out;
	}
	ret = md_scp_region(NULL);
	if (ret)
		goto out;
	spin_lock_irqsave(&devapc_flag_lock, flags);
	running = devapc_check_flag == 1;
	spin_unlock_irqrestore(&devapc_flag_lock, flags);
	if (!running || !bl8000_md_scp_available()) {
		ret = -EHOSTDOWN;
		goto out;
	}
	/* +9214e0..+921518. CCIF clocks are held by the HIF owner.
	 * SCP_CLK_SET_DONE takes no address or caller-supplied arguments.
	 */
	arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL, SCP_CLK_SET_DONE,
		      0, 0, 0, 0, 0, 0, &res);
	if (res.a0 || !bl8000_md_scp_available()) {
		ret = -EIO;
		goto out;
	}
	bridge.phase = MD_SCP_CLOCKED;
out:
	mutex_unlock(&protocol);
	return ret;
}

static void md_scp_wait(enum md_scp_phase phase)
{
	lockdep_assert_held(&protocol);
	bridge.phase = phase;
	bridge.deadline = jiffies + MD_SCP_WAIT;
	mod_delayed_work(system_wq, &md_scp_deadline_work, MD_SCP_WAIT);
}

static void md_scp_timeout(struct work_struct *work)
{
	unsigned long now;

	mutex_lock(&protocol);
	now = jiffies;
	if (bridge.active && (bridge.phase == MD_SCP_WAIT_ACK ||
			      bridge.phase == MD_SCP_WAIT_RING)) {
		if (time_before(now, bridge.deadline))
			mod_delayed_work(system_wq, &md_scp_deadline_work,
					 bridge.deadline - now);
		else
			md_scp_fail(-ETIMEDOUT);
	}
	mutex_unlock(&protocol);
}

static int md_scp_request(void)
{
	int ret;

	if (ccci_fsm_get_md_state(MD_SYS1) != READY ||
	    !bl8000_md_scp_available())
		return -ESHUTDOWN;
	/* +8d9e5c..+8d9e70. No MD3 control packet on this board. */
	ret = ccci_port_send_msg_to_md(MD_SYS1, CCCI_SYSTEM_TX,
				       CCISM_SHM_INIT, 0, 1);
	if (!ret)
		md_scp_wait(MD_SCP_WAIT_ACK);
	return ret;
}

void bl8000_md_scp_state(enum MD_STATE state)
{
	int ret = 0;

	mutex_lock(&protocol);
	if (!bridge.active)
		goto out;
	if (state == READY) {
		if (bridge.phase == MD_SCP_CLOCKED)
			ret = md_scp_request();
		else if (bridge.phase == MD_SCP_BOUND)
			ret = -ENOLINK;
	} else if (state == EXCEPTION && bl8000_md_scp_available()) {
		ret = mt6877_scp_md_state(bridge.epoch, MD_STATE_EXCEPTION);
	}
	if (ret)
		md_scp_fail(ret);
out:
	mutex_unlock(&protocol);
}

int bl8000_md_scp_ack(u32 reserved)
{
	struct ccci_smem_region *r;
	int ret;

	/* +8d91f8 preserves md_id from w0. The reserved word in w1 is
	 * unused and must never select the shared-memory destination.
	 */
	mutex_lock(&protocol);
	if (!bridge.active) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (bridge.phase != MD_SCP_WAIT_ACK ||
	    ccci_fsm_get_md_state(MD_SYS1) != READY) {
		ret = -EPROTO;
		goto out;
	}
	if (!bl8000_md_scp_available() || time_after_eq(jiffies, bridge.deadline)) {
		ret = -ESTALE;
		goto out;
	}
	ret = mt6877_md_runtime_ready(ccci_md_get_modem_by_id(MD_SYS1));
	if (!ret)
		ret = md_scp_region(&r);
	if (ret)
		goto out;
	if (!bl8000_md_scp_available()) {
		ret = -ESHUTDOWN;
		goto out;
	}
	/* Exactly one initialization for this acknowledged request. */
	bridge.phase = MD_SCP_CLOCKED;
	memset_io(r->base_ap_view_vir, 0, r->size);
	mb();
	ret = mt6877_scp_md_init(bridge.epoch, r->base_ap_view_phy,
				&bridge.submission);
	if (!ret)
		md_scp_wait(MD_SCP_WAIT_RING);
	else
		md_scp_fail(ret);
out:
	mutex_unlock(&protocol);
	return ret;
}

static int md_scp_event(const struct mt6877_scp_md_event *event)
{
	int ret;

	if (bridge.epoch != event->epoch || !bl8000_md_scp_available())
		return -ESHUTDOWN;
	if (event->state == MD_SCP_BOOTING) {
		/* +8d9b2c. Only a previously completed native session can
		 * start this path. A controller-level reset is fatal above.
		 */
		if (bridge.phase == MD_SCP_LINKED &&
		    event->submission == bridge.submission)
			return md_scp_request();
		if (bridge.phase == MD_SCP_WAIT_RING &&
		    event->submission == bridge.submission)
			return -ECONNRESET;
		return 0;
	}
	if (event->state != MD_SCP_RBREADY ||
	    bridge.phase != MD_SCP_WAIT_RING || !bridge.submission ||
	    event->submission != bridge.submission)
		return 0;
	if (time_after_eq(jiffies, bridge.deadline))
		return -ETIMEDOUT;
	if (ccci_fsm_get_md_state(MD_SYS1) != READY)
		return -ENOTCONN;
	ret = ccci_port_send_msg_to_md(MD_SYS1, CCCI_SYSTEM_TX,
				       CCISM_SHM_INIT_DONE, 0, 1);
	if (!ret && bl8000_md_scp_available())
		ret = mt6877_scp_md_state(bridge.epoch, MD_STATE_READY);
	else if (!ret)
		ret = -ESHUTDOWN;
	if (!ret) {
		bridge.phase = MD_SCP_LINKED;
		cancel_delayed_work(&md_scp_deadline_work);
	}
	return ret;
}

static void md_scp_rx_work(struct work_struct *work)
{
	struct mt6877_scp_md_event event;
	unsigned long flags;
	int ret;

	for (;;) {
		spin_lock_irqsave(&queue_lock, flags);
		if (!bridge.count || !smp_load_acquire(&bridge.active)) {
			spin_unlock_irqrestore(&queue_lock, flags);
			return;
		}
		event = bridge.events[bridge.head];
		bridge.head = (bridge.head + 1) % MD_SCP_EVENTS;
		bridge.count--;
		spin_unlock_irqrestore(&queue_lock, flags);

		mutex_lock(&protocol);
		ret = bridge.active ? md_scp_event(&event) : 0;
		if (ret)
			md_scp_fail(ret);
		mutex_unlock(&protocol);
		if (ret)
			return;
	}
}

int bl8000_md_scp_stop(void)
{
	unsigned long flags;
	int ret;

	mutex_lock(&protocol);
	if (!bridge.subscribed) {
		mutex_unlock(&protocol);
		return 0;
	}
	smp_store_release(&bridge.active, false);
	bridge.phase = MD_SCP_OFF;
	mutex_unlock(&protocol);

	/* Synchronous removal drains the atomic notifier before work
	 * cancellation. No synthetic CCCI_OP_SHM_RESET or SCP reboot.
	 */
	ret = mt6877_scp_unregister_notifier(&md_scp_nb);
	cancel_work_sync(&rx_work);
	cancel_delayed_work_sync(&md_scp_deadline_work);
	spin_lock_irqsave(&queue_lock, flags);
	bridge.head = 0;
	bridge.count = 0;
	spin_unlock_irqrestore(&queue_lock, flags);
	mutex_lock(&protocol);
	if (!ret || ret == -ENOENT)
		bridge.subscribed = false;
	WRITE_ONCE(bridge.epoch, 0);
	bridge.submission = 0;
	mutex_unlock(&protocol);
	return ret;
}
