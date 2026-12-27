/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6360_PORT_LAB_H
#define MT6360_PORT_LAB_H

#include "mt6360-port-pd.h"

/* Included only in tcpc_mt6360.c. State changes, CC, PD and timers all run
 * on type_c_port0's ordered queue. Slow work never writes the TCPC.
 */
#define BL_ARM_MS	30000
/* The independent 60 s PMU deadline starts before a source is visible
 * at the TCPC. Finish cooperatively before its emergency timeout.
 */
#define BL_RUN_MS	55000
#define BL_CC_MS	120
#define BL_CHECK_MS	200
#define BL_TICK_MS	500
#define BL_PPS_MS	5000
#define BL_ACTION_MS	1800
#define BL_ROLE_OPEN	0x0f
#define BL_RP_DEFAULT	0x05

enum bl_mode { BL_SINK, BL_OTG, BL_SOURCE, BL_PD, BL_PPS };
enum bl_step {
	BL_IDLE, BL_DETACH, BL_GAP, BL_RESERVE, BL_WAIT_RD, BL_RD, BL_RISE,
	BL_VERIFY, BL_START_HOST, BL_ACTIVE, BL_WAIT_RP, BL_RP, BL_CAPS,
	BL_ACCEPT, BL_PS_RDY, BL_COMMIT, BL_OFFER, BL_TX_OK, BL_STATUS,
	BL_MEASURE, BL_STOPPING, BL_BLOCKED,
};
enum bl_task {
	BL_NO_TASK, BL_PREPARE_SOURCE, BL_VALIDATE, BL_ACTIVATE,
	BL_CONTRACT, BL_PICK, BL_TICK,
};
enum bl_ams {
	BL_NO_AMS, BL_PROBE_5V, BL_REQUEST_PPS, BL_READ_STATUS, BL_RETURN_5V,
};
enum bl_command {
	BL_CMD_OTG, BL_CMD_SOURCE, BL_CMD_STOP, BL_CMD_PD, BL_CMD_PD_STOP,
	BL_CMD_ARM_PPS,
};

static const char * const bl_modes[] = { "sink", "otg", "source", "pd", "pps" };
static const char * const bl_steps[] = {
	"idle", "detach", "gap", "reserve", "wait-rd", "rd", "rise",
	"verify", "start-host", "active", "wait-rp", "rp", "caps",
	"accept", "ps-rdy", "commit", "offer", "tx-ok", "status", "measure",
	"stopping", "blocked",
};
static const char * const bl_commands[] = {
	"arm-otg", "arm-source", "stop", "pd", "pd-stop", "arm-pps",
};

struct bl_slow_job {
	struct work_struct work;
	struct completion done;
	enum bl_task kind;
	u32 session, mv, ma, min_mv, max_mv, max_ma;
	u32 read_mv, read_ma;
	u8 flags;
	bool pps, cc2;
	bool cancelled;
	int ret;
};

struct mt6360_trial {
	struct mt6360_tcpc *chip;
	struct delayed_work timer;
	struct work_struct command;
	struct mutex command_lock;
	struct wakeup_source *awake;
	struct bl_slow_job job;
	enum bl_command requested;
	int result;
	bool enabled, suspended;
	/* Only the ordered Type-C worker changes the following fields. */
	struct bl_pd pd;
	struct mt6877_cc_sample cc;
	enum bl_mode mode;
	enum bl_step step, last;
	enum bl_ams next;
	int error;
	u32 session, faults, gap_generation;
	u64 deadline, due, since, check, work_deadline, retry;
	u32 measured_mv, measured_ma, probe_mv, probe_ma;
	u32 seen, peak_mv, peak_ma;
	u8 flags, role;
	u8 off_tries;
	bool held, cc2, reserved, attempted, power, host, route;
	bool connected, returning, stop_requested, vbus_seen, rise_pending;
	bool status_commit, opened, draining, measured;
};

static bool bl_source(const struct mt6360_trial *t)
{
	return t->mode == BL_OTG || t->mode == BL_SOURCE;
}

static bool bl_halting(const struct mt6360_trial *t)
{
	return t->step == BL_STOPPING || t->step == BL_BLOCKED;
}

/* SYSFS reads a cached view. No PD transaction or I2C operation is
 * performed by the reader, including on the normal ACM-only profile.
 */
static void bl_publish(struct mt6360_trial *t)
{
	struct mt6360_tcpc *chip = t->chip;
	struct mt6360_port_view *s = &chip->view;
	bool changed;

	spin_lock(&chip->view_lock);
	changed = s->phase != bl_steps[t->step] ||
		  s->mode != bl_modes[t->mode] ||
		  s->error != t->error || s->source != t->power ||
		  s->host != t->host || s->session != t->session ||
		  s->mv != t->pd.mv || s->ma != t->pd.ma;
	s->mode = bl_modes[t->mode];
	s->phase = bl_steps[t->step];
	s->last = bl_steps[t->last];
	s->session = t->session;
	s->blocked = t->step == BL_BLOCKED;
	s->error = t->error;
	s->host = t->host;
	s->source = t->power;
	s->pd = t->pd.contracted;
	s->pps = t->pd.pps;
	s->mv = t->pd.mv;
	s->ma = t->pd.ma;
	s->apdo = t->pd.caps.apdo;
	s->sent = t->pd.tx_count;
	s->received = t->pd.rx_count;
	s->faults = t->faults;
	s->seen = t->seen;
	s->peak_mv = t->peak_mv;
	s->peak_ma = t->peak_ma;
	s->req_mv = t->pd.req_mv;
	s->req_ma = t->pd.req_ma;
	s->report_valid = t->measured;
	s->report_mv = t->measured_mv;
	s->report_ma = t->measured_ma;
	s->report_flags = t->flags;
	s->fixed_ma = t->pd.caps.first_ma;
	s->cap = t->pd.caps.cap;
	s->advertised = t->pd.caps.advertised;
	s->apdo_min = t->pd.caps.low;
	s->apdo_max = t->pd.caps.high;
	s->apdo_ma = t->pd.caps.rated;
	s->pdo_count = t->pd.caps.nr;
	s->pdo_rev = t->pd.caps.rev;
	memcpy(s->pdo, t->pd.caps.pdo, sizeof(s->pdo));
	s->probe_mv = t->probe_mv;
	s->probe_ma = t->probe_ma;
	s->deny = t->pd.deny;
	spin_unlock(&chip->view_lock);
	if (changed && READ_ONCE(chip->attrs))
		sysfs_notify(&chip->client->dev.kobj, NULL, "port_state");
}

/* The worker never issues an enable-source command. It may sleep in
 * host probe or ADC conversion. Removal always disables VBUS first.
 */
static void bl_slow_work(struct work_struct *work)
{
	struct bl_slow_job *j = container_of(work, struct bl_slow_job, work);
	int ret = -ECANCELED;

	if (READ_ONCE(j->cancelled))
		goto out;
	switch (j->kind) {
	case BL_PREPARE_SOURCE:
		ret = bl8000_vbus_prepare(j->session);
		break;
	case BL_VALIDATE:
		ret = bl8000_vbus_check(j->session);
		break;
	case BL_ACTIVATE:
		if (!bl8000_vbus_ready())
			ret = -ENOLINK;
		else
			ret = bl8000_usb_host(true, j->cc2);
		break;
	case BL_PICK:
		ret = bl8000_sink_offer(j->session, j->min_mv, j->max_mv,
					 j->max_ma, &j->mv, &j->ma);
		break;
	case BL_CONTRACT:
	case BL_TICK:
		ret = j->pps ? bl8000_sink_status(j->session, j->read_mv,
						  j->read_ma, j->flags) : 0;
		if (!ret && READ_ONCE(j->cancelled))
			ret = -ECANCELED;
		if (!ret && j->kind == BL_CONTRACT)
			ret = bl8000_sink_contract(j->session, j->mv, j->ma,
						  j->pps);
		else if (!ret)
			ret = bl8000_sink_tick(j->session, &j->mv, &j->ma);
		break;
	default:
		ret = -EINVAL;
	}
out:
	j->ret = ret;
	complete(&j->done);
}

static int bl_schedule(struct mt6360_trial *t, enum bl_task kind,
		       enum bl_step next)
{
	struct bl_slow_job *j = &t->job;

	if (j->kind != BL_NO_TASK || bl_halting(t))
		return -EBUSY;
	reinit_completion(&j->done);
	j->session = t->session;
	j->mv = t->pd.mv;
	j->ma = t->pd.ma;
	j->min_mv = t->pd.caps.min_mv;
	j->max_mv = t->pd.caps.max_mv;
	j->max_ma = t->pd.caps.max_ma;
	j->read_mv = t->measured_mv;
	j->read_ma = t->measured_ma;
	j->flags = t->flags;
	j->pps = t->pd.pps;
	j->cc2 = t->cc2;
	WRITE_ONCE(j->cancelled, false);
	j->kind = kind;
	t->work_deadline = bl_now() + BL_ACTION_MS;
	if (!queue_work(system_unbound_wq, &j->work)) {
		j->kind = BL_NO_TASK;
		return -EBUSY;
	}
	t->step = next;
	return 0;
}

static int bl_sample(struct mt6360_trial *t)
{
	struct mt6877_cc_sample cc = {};
	int role = -1, ret;

	ret = mt6360_sample_cc(t->chip, &cc, &role);
	if (!ret && (role != t->role || cc.toggling ||
		     (cc.vbus && cc.vsafe0v)))
		ret = -EPROTO;
	mt6360_cache_cc(t->chip, &cc, ret);
	if (!ret)
		t->cc = cc;
	return ret;
}

static bool bl_is_safe0(const struct mt6877_cc_sample *cc)
{
	return cc->vsafe0v && !cc->vbus && !cc->toggling;
}

static bool bl_open(const struct mt6877_cc_sample *cc)
{
	return !cc->cc1 && !cc->cc2;
}

static u8 bl_pin(const struct mt6360_trial *t)
{
	return t->cc2 ? t->cc.cc2 : t->cc.cc1;
}

static bool bl_unique(const struct mt6360_trial *t)
{
	return bl_pin(t) && !(t->cc2 ? t->cc.cc1 : t->cc.cc2);
}

static int bl_role(struct mt6360_trial *t, u8 role)
{
	struct mt6360_tcpc *chip = t->chip;
	int ret;

	ret = bl_write_verify(chip, TCPC_ROLE_CTRL, role);
	if (ret)
		return ret;
	t->role = role;
	if (role == BL_ROLE_OPEN)
		return 0;
	/* Image +b30824..b3098c, fixed CC, DRP off. */
	ret = mt6360_update(chip, MT6360_CTD_CTRL2, BIT(7), BIT(7));
	if (!ret)
		ret = mt6360_update(chip, MT6360_CTD_CTRL2, BIT(6), BIT(6));
	return ret;
}

static u8 bl_rd_role(struct mt6360_tcpc *chip)
{
	return MT6360_RD_BOTH | (chip->rp_level << TCPC_ROLE_CTRL_RP_VAL_SHIFT);
}

/* Idle notifications and the older debounce work must have fully drained
 * before changing the bus direction. Any replug resets the qualification.
 */
static int bl_gap(struct mt6360_trial *t)
{
	struct mt6877_typec *tc = &t->chip->tc;
	u64 now = bl_now();
	int ret;

	ret = mt6877_typec_rescan(tc);
	if (ret)
		return ret;
	if (!tc->cc.sink || !bl_open(&tc->cc) || !bl_is_safe0(&tc->cc) ||
	    tc->state != MT6877_UNATTACHED_SNK || tc->norp_pending) {
		if (t->step == BL_GAP)
			return -ENOLINK;
		return 0;
	}
	if (t->step == BL_DETACH) {
		t->step = BL_GAP;
		t->gap_generation = t->chip->edge_generation;
		t->since = now;
		return 0;
	}
	if (t->gap_generation != t->chip->edge_generation) {
		t->gap_generation = t->chip->edge_generation;
		t->since = now;
		return 0;
	}
	if (now - t->since < BL_CC_MS)
		return 0;
	ret = bl8000_usb_idle();
	if (!ret)
		ret = bl8000_power_idle();
	if (ret)
		return ret == -EBUSY ? 0 : ret;

	/* All three jobs are serialized on the same ordered queue. */
	cancel_delayed_work(&tc->debounce);
	cancel_delayed_work(&tc->low_power);
	t->held = true;
	ret = mt6360_set_low_power_mode(t->chip, false);
	if (ret)
		return ret;
	tc->lpm = false;
	ret = bl_sample(t);
	if (ret || !bl_is_safe0(&t->cc) || !bl_open(&t->cc))
		return ret ?: -EAGAIN;
	if (bl_source(t))
		return bl_schedule(t, BL_PREPARE_SOURCE, BL_RESERVE);
	t->since = 0;
	t->due = 0;
	t->step = BL_WAIT_RP;
	return 0;
}

/* No accessory, Ra or second Rd is supported in this first source path.
 * The peer must present one Rd continuously, with genuine vSafe0V.
 */
static int bl_source_start(struct mt6360_trial *t)
{
	struct mt6877_typec *tc = &t->chip->tc;
	int ret;

	if (t->mode == BL_OTG) {
		ret = mt6877_port_u3(tc->port, !t->cc2, t->cc2);
		if (ret)
			return ret;
	}
	ret = mt6360_set_polarity(t->chip, t->cc2);
	if (ret)
		return ret;
	/* +b3074c..b30774, +b36324..b36384. Rp on the selected pin,
	 * Rd on the other. Never advertise 1.5 A or 3 A on this bench.
	 */
	ret = bl_role(t, t->cc2 ? 0x06 : 0x09);
	if (ret)
		return ret;
	usleep_range(5000, 6000);
	ret = bl_sample(t);
	if (ret || !bl_is_safe0(&t->cc) || !bl_unique(t) || bl_pin(t) != 2)
		return ret ?: -ENOLINK;
	ret = bl8000_usb_idle();
	if (ret)
		return ret;
	/* Catch a detach or an external supply appearing while the host
	 * side was checking its state. Never treat a stale Rd as a lease.
	 */
	ret = mt6360_read16(t->chip, TCPC_ALERT);
	if (ret < 0 || (ret & (TCPC_ALERT_POWER_STATUS |
			      TCPC_ALERT_CC_STATUS | TCPC_ALERT_FAULT)))
		return ret < 0 ? ret : -ENOLINK;
	ret = bl_sample(t);
	if (ret || !bl_is_safe0(&t->cc) || !bl_unique(t) || bl_pin(t) != 2)
		return ret ?: -ENOLINK;
	if (!READ_ONCE(t->chip->ready) || bl_now() >= t->deadline)
		return -ETIMEDOUT;
	t->attempted = true;
	t->due = bl_now() + PD_T_SRC_TURN_ON;
	ret = bl8000_vbus_enable(t->session);
	if (ret)
		return ret;
	t->power = true;
	t->step = BL_RISE;
	return 0;
}

static int bl_source_run(struct mt6360_trial *t, int alert)
{
	struct bl_slow_job *j = &t->job;
	u64 now = bl_now();
	int ret;

	if (t->step == BL_RESERVE) {
		if (!bl_open(&t->cc) || !bl_is_safe0(&t->cc))
			return -EBUSY;
		if (now >= t->work_deadline)
			return -ETIMEDOUT;
		if (!try_wait_for_completion(&j->done))
			return 0;
		j->kind = BL_NO_TASK;
		if (j->ret)
			return j->ret;
		t->reserved = true;
		ret = bl_role(t, BL_RP_DEFAULT);
		if (!ret)
			t->step = BL_WAIT_RD;
		return ret;
	}
	if (t->step == BL_WAIT_RD || t->step == BL_RD) {
		if (!bl_is_safe0(&t->cc))
			return -EBUSY;
		if (bl_open(&t->cc))
			return t->step == BL_RD ? -ENOLINK : 0;
		if (t->step == BL_WAIT_RD)
			t->cc2 = !!t->cc.cc2;
		if (!bl_unique(t) || bl_pin(t) != 2)
			return -ENOTSUPP;
		if (t->step == BL_WAIT_RD || (alert & TCPC_ALERT_CC_STATUS)) {
			t->step = BL_RD;
			t->since = now;
			return 0;
		}
		if (now - t->since < BL_CC_MS)
			return 0;
		return bl_source_start(t);
	}
	if (!bl_unique(t) || bl_pin(t) != 2 || !bl8000_vbus_active())
		return -ENOLINK;
	if (t->step == BL_RISE) {
		if (now >= t->due)
			return -ETIMEDOUT;
		if (!t->cc.vbus)
			return 0;
		t->deadline = now + BL_RUN_MS;
		return bl_schedule(t, BL_VALIDATE, BL_VERIFY);
	}
	if (!t->cc.vbus || t->cc.vsafe0v ||
	    (alert & (TCPC_ALERT_CC_STATUS | TCPC_ALERT_POWER_STATUS)))
		return -ENOLINK;
	if (t->step == BL_VERIFY || t->step == BL_START_HOST) {
		if (now >= t->work_deadline)
			return -ETIMEDOUT;
		if (try_wait_for_completion(&j->done)) {
			enum bl_task done = j->kind;

			j->kind = BL_NO_TASK;
			if (j->ret)
				return j->ret;
			if (!bl8000_vbus_ready())
				return -ENOLINK;
			if (done == BL_VALIDATE) {
				t->seen |= BIT(0);
				t->check = now + BL_CHECK_MS;
				t->connected = true;
				ret = mt6877_port_trial(t->chip->tc.port,
							true,
							t->mode == BL_OTG,
							t->cc2);
				if (ret)
					return ret;
				if (t->mode == BL_OTG) {
					t->route = true;
					return bl_schedule(t, BL_ACTIVATE,
							   BL_START_HOST);
				}
			} else {
				t->host = true;
				t->seen |= BIT(1);
			}
			t->step = BL_ACTIVE;
		}
	}
	if (t->step != BL_VERIFY && now >= t->check) {
		ret = bl8000_vbus_check(t->session);
		if (ret)
			return ret;
		t->check = now + BL_CHECK_MS;
	}
	return 0;
}

/* Start an AMS initiated by the sink only while the PD 3.0 source
 * advertises SinkTxOK. Replying to Source_Capabilities is different:
 * that exchange was initiated by the source.
 */
static void bl_sink_ams(struct mt6360_trial *t, enum bl_ams next)
{
	t->next = next;
	t->step = BL_TX_OK;
	t->due = bl_now() + 300;
}

static int bl_request(struct mt6360_trial *t, bool pps, u32 mv, u32 ma)
{
	struct bl_pd *pd = &t->pd;
	u32 rdo;
	int ret;

	if (mv > pd->ceiling_mv)
		return -EPERM;
	if (pps && (!READ_ONCE(t->chip->ready) ||
		    !pd->contracted || t->mode != BL_PPS ||
		    pd->rev != PD_REV30 || t->returning ||
		    bl_pin(t) != 3 || bl_now() >= t->deadline))
		return -EACCES;
	if (pps) {
		ret = mt6360_read16(t->chip, TCPC_ALERT);
		if (ret < 0 || (ret & (MT6360_SINK_ALERT_MASK | BL_PD_IRQ)))
			return ret < 0 ? ret : -EAGAIN;
		ret = bl_sample(t);
		if (ret || !t->cc.sink || !t->cc.vbus || !bl_unique(t) ||
		    bl_pin(t) != 3)
			return ret ?: -ENOLINK;
	}
	ret = bl_pd_rdo(&pd->caps, pps, mv, ma, &rdo);
	if (ret)
		return ret;
	pd->req_mv = mv;
	pd->req_ma = ma;
	pd->pending_pps = pps;
	ret = bl_pd_transmit(t->chip, pd, PD_DATA_REQUEST, &rdo);
	if (ret)
		return ret;
	t->step = BL_ACCEPT;
	t->due = bl_now() + PD_T_SENDER_RESPONSE;
	return 0;
}

static int bl_sink_send(struct mt6360_trial *t)
{
	struct bl_pd *pd = &t->pd;
	int ret;

	if (bl_now() >= t->due)
		return -ETIMEDOUT;
	if (pd->tx_busy || bl_pin(t) != 3)
		return 0;
	switch (t->next) {
	case BL_PROBE_5V:
		return bl_request(t, true, VSAFE5V, BL_MIN_APDO_MA);
	case BL_REQUEST_PPS:
		return bl_request(t, true, t->job.mv, t->job.ma);
	case BL_RETURN_5V:
		return bl_request(t, false, VSAFE5V, pd->caps.fixed_ma);
	case BL_READ_STATUS:
		ret = bl_pd_transmit(t->chip, pd, PD_CTRL_GET_PPS_STATUS, NULL);
		if (!ret) {
			t->step = BL_STATUS;
			t->due = bl_now() + PD_T_SENDER_RESPONSE;
		}
		return ret;
	default:
		return -EPROTO;
	}
}

static int bl_ps_ready(struct mt6360_trial *t)
{
	struct bl_pd *pd = &t->pd;
	int ret;

	pd->contracted = true;
	pd->mv = pd->req_mv;
	pd->ma = pd->req_ma;
	pd->pps = pd->pending_pps;
	pd->high = pd->pps && pd->mv != VSAFE5V;
	pd->probe = pd->pps && pd->mv == VSAFE5V;
	t->peak_mv = max(t->peak_mv, pd->mv);
	t->peak_ma = max(t->peak_ma, pd->ma);
	if (t->returning)
		return 1; /* ordered stop may now release the sink */
	if (!t->connected) {
		t->connected = true;
		ret = mt6877_port_trial(t->chip->tc.port, false, false, t->cc2);
		if (ret)
			return ret;
	}
	if (pd->pps) {
		pd->keepalive = bl_now() + BL_PPS_MS;
		t->status_commit = true;
		bl_sink_ams(t, BL_READ_STATUS);
		return 0;
	}
	return bl_schedule(t, BL_CONTRACT, BL_COMMIT);
}

static int bl_sink_frame(struct mt6360_trial *t, const struct bl_pd_frame *f)
{
	struct bl_pd *pd = &t->pd;
	unsigned int type = pd_header_type(f->hdr);
	unsigned int cnt = pd_header_cnt(f->hdr);
	int ret;
	u32 sink;

	if (!cnt && !(f->hdr & PD_HEADER_EXT_HDR) &&
	    type == PD_CTRL_SOFT_RESET && t->step == BL_CAPS && !pd->tx_busy) {
		/* The lab never silently reopens a high-voltage contract. */
		pd->tx_id = 0;
		pd->rx_seen = false;
		pd->rev = pd_header_rev(f->hdr);
		t->due = bl_now() + PD_T_SINK_WAIT_CAP;
		return bl_pd_transmit(t->chip, pd, PD_CTRL_ACCEPT, NULL);
	}
	ret = bl_pd_order(pd, f);
	if (ret <= 0)
		return ret;
	if (pd->tx_busy)
		return -EPROTO;
	if (t->step == BL_CAPS) {
		ret = bl_pd_source_caps(f, &pd->caps);
		if (ret)
			return ret;
		return bl_request(t, false, VSAFE5V, pd->caps.fixed_ma);
	}
	if (t->step == BL_STATUS) {
		t->measured = false;
		ret = bl_pd_status(f, &t->measured_mv, &t->measured_ma,
				   &t->flags);
		if (ret) {
			pd->deny = pd->probe ? "probe-status" : "pps-status";
			return ret;
		}
		if (pd->probe) {
			/* +afa28..afa94: characterize the source before
			 * trying the board's elevated-voltage range. Keep
			 * the local switcher at its checked 500 mA limit.
			 */
			t->probe_mv = t->measured_mv;
			t->probe_ma = t->measured_ma;
			if (t->probe_mv < 4850 || t->probe_mv > 5150 ||
			    t->probe_ma > 500) {
				pd->deny = "probe-status";
				return -ERANGE;
			}
			pd->probe_ok = true;
			t->measured = true;
			t->seen |= BIT(4);
			bl_sink_ams(t, BL_RETURN_5V);
			return 0;
		}
		t->measured = true;
		return t->status_commit ?
			bl_schedule(t, BL_CONTRACT, BL_COMMIT) :
			bl_schedule(t, BL_TICK, BL_MEASURE);
	}
	if (cnt || (f->hdr & PD_HEADER_EXT_HDR))
		return -EPROTO;
	if (t->step == BL_ACCEPT && type == PD_CTRL_ACCEPT) {
		t->step = BL_PS_RDY;
		t->due = bl_now() + PD_T_PS_TRANSITION;
		return 0;
	}
	if (t->step == BL_PS_RDY && type == PD_CTRL_PS_RDY)
		return bl_ps_ready(t);
	if (t->step == BL_ACCEPT || t->step == BL_PS_RDY)
		return -EREMOTEIO;
	switch (type) {
	case PD_CTRL_GET_SINK_CAP:
		sink = PDO_FIXED(VSAFE5V, pd->caps.fixed_ma, 0);
		return bl_pd_transmit(t->chip, pd, PD_DATA_SINK_CAP, &sink);
	case PD_CTRL_DR_SWAP:
	case PD_CTRL_PR_SWAP:
	case PD_CTRL_VCONN_SWAP:
	case PD_CTRL_GET_SOURCE_CAP:
	case PD_CTRL_GET_SOURCE_CAP_EXT:
	case PD_CTRL_GET_STATUS:
	case PD_CTRL_GET_PPS_STATUS:
		return bl_pd_transmit(t->chip, pd, pd->rev == PD_REV30 ?
				      PD_CTRL_NOT_SUPP : PD_CTRL_REJECT, NULL);
	case PD_CTRL_PING:
		return 0;
	default:
		return -EPROTO;
	}
}

static int bl_sink_job(struct mt6360_trial *t)
{
	struct bl_slow_job *j = &t->job;
	enum bl_task done;
	u64 now = bl_now();

	if (j->kind == BL_NO_TASK)
		return 0;
	if (now >= t->work_deadline)
		return -ETIMEDOUT;
	if (!try_wait_for_completion(&j->done))
		return 0;
	done = j->kind;
	j->kind = BL_NO_TASK;
	if (j->ret) {
		t->pd.deny = done == BL_PICK ? "preflight" : "charge";
		return j->ret;
	}

	if (done == BL_CONTRACT)
		t->seen |= t->pd.pps ? BIT(3) : BIT(2);
	if (done == BL_PICK ||
	    (done == BL_TICK && t->pd.pps &&
	     (j->mv != t->pd.mv || j->ma != t->pd.ma ||
	      now + BL_ACTION_MS + BL_TICK_MS + 500 >= t->pd.keepalive))) {
		bl_sink_ams(t, BL_REQUEST_PPS);
		return 0;
	}
	if (done == BL_CONTRACT && !t->pd.pps && t->mode == BL_PPS) {
		if (!t->pd.caps.apdo) {
			t->pd.deny = "profile";
			return -EOPNOTSUPP;
		}
		if (!t->pd.probe_ok) {
			bl_sink_ams(t, BL_PROBE_5V);
			return 0;
		}
		/* Both PS_RDY and PMU readback succeeded after leaving PPS.
		 * The shipped 0.6 command ends here even with a valid gauge.
		 */
		t->seen |= BIT(5);
		if (t->pd.ceiling_mv <= VSAFE5V)
			return 1;
		return bl_schedule(t, BL_PICK, BL_OFFER);
	}
	t->check = now + BL_TICK_MS;
	t->step = BL_ACTIVE;
	return 0;
}

static int bl_wait_rp(struct mt6360_trial *t, int alert)
{
	struct mt6360_tcpc *chip = t->chip;
	u64 now = bl_now();
	int ret;

	/* Do not transfer this single-use request to another power source
	 * if the first one drops out while CC is still being qualified.
	 */
	if ((t->vbus_seen || t->rise_pending) && !t->cc.vbus)
		return -ENOLINK;
	if (t->vbus_seen && (alert & TCPC_ALERT_POWER_STATUS))
		return -ENOLINK;
	/* ALERT is read before POWER_STATUS. If the initial VBUS edge
	 * arrived between these reads, look at the latch once more before
	 * claiming the supply. A drop or a second edge still cancels.
	 */
	if (t->cc.vbus && !t->vbus_seen) {
		t->vbus_seen = t->rise_pending ||
			       (alert & TCPC_ALERT_POWER_STATUS);
		t->rise_pending = !t->vbus_seen;
	}
	if (bl_open(&t->cc)) {
		if (t->step == BL_RP)
			return -ENOLINK;
		if (!t->cc.vbus)
			return 0;
		/* A power-only legacy source must return to normal BC1.2. */
		if (!t->since)
			t->since = now;
		return now - t->since >= 300 ? -ENODATA : 0;
	}
	if (t->step == BL_WAIT_RP)
		t->cc2 = !!t->cc.cc2;
	if (!t->cc.sink || !bl_unique(t))
		return -ENOTSUPP;
	if (t->step == BL_WAIT_RP || (alert & TCPC_ALERT_CC_STATUS)) {
		t->step = BL_RP;
		t->since = now;
		return 0;
	}
	if (now - t->since < BL_CC_MS || !t->vbus_seen)
		return 0;
	ret = bl8000_sink_prepare(t->session);
	if (ret == -EINPROGRESS) {
		/* VBUS itself can arrive long after the first Rp. */
		if (!t->due)
			t->due = now + 150;
		return now >= t->due ? -ETIMEDOUT : 0;
	}
	if (ret)
		return ret;
	t->reserved = true;
	ret = mt6360_set_polarity(chip, t->cc2);
	if (ret)
		return ret;
	ret = bl_sample(t);
	if (ret || !t->cc.vbus || !bl_unique(t))
		return ret ?: -ENOLINK;
	ret = bl_pd_enable(chip, &t->pd);
	if (ret)
		return ret;
	t->deadline = now + BL_RUN_MS;
	t->pd.session_end = t->deadline;
	t->pd.cc2 = t->cc2;
	t->step = BL_CAPS;
	t->due = bl_now() + PD_T_SINK_WAIT_CAP;
	return 0;
}

static int bl_sink_run(struct mt6360_trial *t, int alert,
		       const struct bl_pd_frame *f)
{
	struct bl_pd *pd = &t->pd;
	u64 now = bl_now();
	int ret;

	if (t->step == BL_WAIT_RP || t->step == BL_RP)
		return bl_wait_rp(t, alert);
	if (!t->cc.sink || !bl_unique(t) || !t->cc.vbus ||
	    (alert & TCPC_ALERT_POWER_STATUS))
		return -ENOLINK;
	if (pd->tx_busy && now >= pd->tx_deadline)
		return -ETIMEDOUT;
	if (pd->pps && !t->returning && now >= pd->keepalive)
		return -ETIMEDOUT;
	if ((t->step == BL_CAPS || t->step == BL_ACCEPT ||
	     t->step == BL_PS_RDY || t->step == BL_STATUS) && now >= t->due)
		return -ETIMEDOUT;
	ret = bl_pd_tx_done(pd, alert);
	if (ret)
		return ret;
	if (alert & TCPC_ALERT_RX_STATUS) {
		ret = bl_sink_frame(t, f);
		if (ret)
			return ret;
	}
	ret = bl_sink_job(t);
	if (ret || pd->tx_busy)
		return ret;
	if (t->step == BL_TX_OK)
		return bl_sink_send(t);
	if (t->step == BL_ACTIVE && now >= t->check) {
		if (pd->pps) {
			t->status_commit = false;
			bl_sink_ams(t, BL_READ_STATUS);
			return bl_sink_send(t);
		}
		return bl_schedule(t, BL_TICK, BL_MEASURE);
	}
	return 0;
}

static void bl_fault(struct mt6360_trial *t, int err)
{
	if (err < 0) {
		if (!t->pd.deny) {
			if (bl_halting(t))
				t->pd.deny = "restore";
			else if (!t->held)
				t->pd.deny = "replug";
			else if (err == -ENOLINK)
				t->pd.deny = "detached";
			else if (bl_source(t))
				t->pd.deny = "source";
			else if (t->step == BL_CAPS && err == -ETIMEDOUT)
				t->pd.deny = "no-pd";
			else if (t->step == BL_TX_OK)
				t->pd.deny = "sink-tx";
			else if (t->step == BL_STATUS)
				t->pd.deny = t->pd.probe ?
					"probe-status" : "pps-status";
			else
				t->pd.deny = "wire";
		}
		if (!t->error)
			t->error = err;
		t->faults++;
	}
}

static void bl_finish(struct mt6360_trial *t)
{
	t->step = BL_IDLE;
	t->held = false;
	t->pd.contracted = false;
	t->pd.pps = false;
	t->pd.mv = 0;
	t->pd.ma = 0;
	WRITE_ONCE(t->mode, BL_SINK);
	__pm_relax(t->awake);
}

/* Cut the source first, even if xHCI probe or an ADC read is in flight.
 * A failure may mean an ambiguous write so the PMU latch is authoritative.
 * Stop is also repeated after an in-flight sink job has finished.
 */
static int bl_power_off(struct mt6360_trial *t)
{
	int ret = 0;

	if (bl_source(t)) {
		if (t->attempted) {
			ret = bl8000_vbus_disable();
			t->power = bl8000_vbus_active();
			if (t->power && !ret)
				ret = -EIO;
		}
	} else if (t->reserved) {
		ret = bl8000_sink_stop();
	}
	return ret;
}

static void bl_begin_stop(struct mt6360_trial *t, int err)
{
	struct mt6360_tcpc *chip = t->chip;
	int ret;

	if (t->mode == BL_SINK)
		return;
	if (!bl_halting(t))
		t->last = t->step;
	bl_fault(t, err);
	t->step = BL_STOPPING;
	WRITE_ONCE(t->job.cancelled, true);
	if (!t->held) {
		bl_finish(t);
		return;
	}
	bl_fault(t, bl_power_off(t));
	/* A normal PPS stop first requests 5 V. On a failed exchange,
	 * reset once while still attached. Do not transmit to a new peer.
	 */
	if (err != -ENOLINK && (t->pd.high || t->pd.probe) &&
	    t->pd.rx_on && !t->pd.reset &&
	    !bl_sample(t) && t->cc.sink && bl_unique(t) && t->cc.vbus) {
		t->pd.reset = true;
		ret = bl_strobe(chip, TCPC_TRANSMIT, TCPC_TX_HARD_RESET);
		bl_fault(t, ret);
		if (!ret)
			usleep_range(5000, 6000);
	}
	bl_fault(t, bl_pd_disable(chip, &t->pd));
	if (bl_source(t) || t->pd.contracted || t->pd.high) {
		ret = bl_role(t, BL_ROLE_OPEN);
		t->opened = !ret;
		bl_fault(t, ret);
	}
	t->off_tries = 0;
	t->draining = false;
	t->retry = bl_now() + 10;
	t->due = t->retry + PD_T_SAFE_0V;
}

static int bl_restore(struct mt6360_trial *t)
{
	struct mt6360_tcpc *chip = t->chip;
	struct bl_slow_job *j = &t->job;
	int ret, err;

	t->draining = false;
	if (j->kind != BL_NO_TASK) {
		if (!try_wait_for_completion(&j->done)) {
			if (t->power) {
				ret = bl_power_off(t);
				if (ret)
					return ret;
			}
			return -EINPROGRESS;
		}
		if (j->kind == BL_PREPARE_SOURCE && !j->ret)
			t->reserved = true;
		j->kind = BL_NO_TASK;
	}
	ret = bl_power_off(t);
	if (t->route) {
		err = bl8000_usb_host(false, t->cc2);
		if (!err) {
			t->host = false;
			t->route = false;
		}
		ret = ret ?: err;
	}
	if (ret)
		return ret;

	if (t->connected) {
		ret = mt6877_port_trial_end(chip->tc.port);
		if (ret)
			return ret;
		t->connected = false;
	}
	ret = mt6877_port_u3(chip->tc.port, false, false);
	if (ret)
		return ret;
	ret = bl_pd_disable(chip, &t->pd);
	if (ret)
		return ret;
	if (!t->opened && (bl_source(t) || t->pd.contracted || t->pd.high)) {
		ret = bl_role(t, BL_ROLE_OPEN);
		if (ret)
			return ret;
		t->opened = true;
	}
	if (t->attempted || t->pd.contracted || t->pd.high || t->pd.probe) {
		ret = bl_sample(t);
		if (ret)
			return ret;
		t->draining = !bl_is_safe0(&t->cc);
		if (t->draining)
			return -EAGAIN;
	}
	if (t->reserved) {
		ret = bl_source(t) ? bl8000_vbus_release(t->session) :
				     bl8000_sink_release(t->session);
		if (ret == 1 && bl_source(t)) {
			t->draining = true;
			return -EAGAIN;
		}
		if (ret)
			return ret;
		t->reserved = false;
		t->attempted = false;
		t->pd.high = false;
		t->pd.probe = false;
	}
	ret = bl_alert_mask(chip, false);
	if (!ret)
		ret = bl_role(t, bl_rd_role(chip));
	if (ret)
		return ret;
	chip->tc.lpm = false;
	chip->tc.wait_vbus = false;
	chip->tc.norp_pending = false;
	chip->tc.state = MT6877_UNATTACHED_SNK;
	bl_finish(t);
	if (READ_ONCE(chip->ready)) {
		ret = mt6877_typec_rescan(&chip->tc);
		bl_fault(t, ret);
		mod_delayed_work(chip->tc.wq, &chip->irq_work, 0);
	}
	return 0;
}

static void bl_cleanup(struct mt6360_trial *t)
{
	int ret;
	u64 now = bl_now();

	if (now < t->retry)
		return;
	/* A slow external discharge should not permanently strand ACM.
	 * Retry only after a fresh, passive observation of an open port.
	 * Never retry an unconfirmed I2C write or supply error here.
	 */
	if (t->step == BL_BLOCKED) {
		if (!t->draining || !t->opened || t->power ||
		    t->role != BL_ROLE_OPEN || bl_sample(t) ||
		    !bl_is_safe0(&t->cc))
			return;
		/* The PMU detector can lag the TCPC. While waiting, do not
		 * reprogram CC, touch OPA or extend the passive retry window.
		 */
		if (bl_source(t) && t->reserved && t->attempted) {
			ret = bl8000_vbus_release(t->session);
			if (ret == 1)
				return;
			if (ret) {
				t->draining = false;
				bl_fault(t, ret);
				return;
			}
			t->attempted = false;
			t->reserved = false;
		}
		t->draining = false;
		t->step = BL_STOPPING;
	}
	ret = bl_restore(t);
	if (!ret)
		return;
	if (ret == -EINPROGRESS) {
		/* A slow xHCI probe can't delay removal of power. */
		t->retry = now + 25;
		return;
	}
	if (ret == -EAGAIN && now < t->due) {
		t->retry = now + 50;
		return;
	}
	bl_fault(t, ret);
	if (++t->off_tries >= 3) {
		t->step = BL_BLOCKED;
		t->draining = t->draining && ret == -EAGAIN && !t->power;
		t->due = now + BL_ARM_MS;
		dev_err_ratelimited(&t->chip->client->dev,
				    "port restore unconfirmed (%d)\n", ret);
		return;
	}
	t->retry = now + 100;
}

/* Process only masked-in TCPCI events. Copy a received message in full
 * before clearing RX_STATUS. A lost or overflowing FIFO ends the trial.
 */
static int bl_alert(struct mt6360_trial *t, struct bl_pd_frame *frame)
{
	struct mt6360_tcpc *chip = t->chip;
	int rc = 0, err, alert, mask;
	u16 expected = MT6360_SINK_ALERT_MASK | (t->pd.rx_on ? BL_PD_IRQ : 0);
	u8 events[5];

	alert = mt6360_read16(chip, TCPC_ALERT);
	if (alert < 0)
		return alert;
	/* A live source must be cut before any slow vendor fault handling.
	 * The next normal pass acknowledges the old CC and power latches.
	 */
	if (t->attempted) {
		if (alert & (TCPC_ALERT_FAULT | TCPC_ALERT_CC_STATUS))
			return -ENOLINK;
		if (t->step != BL_RISE && (alert & TCPC_ALERT_POWER_STATUS))
			return -ENOLINK;
	}
	mask = mt6360_read16(chip, TCPC_ALERT_MASK);
	if (mask < 0)
		return mask;
	if (mask != expected)
		return -EIO;
	alert &= mask;
	if (!alert)
		return 0;
	if (alert & (TCPC_ALERT_RX_HARD_RST | TCPC_ALERT_RX_BUF_OVF))
		rc = -EPIPE;
	if (alert & TCPC_ALERT_RX_HARD_RST)
		t->pd.reset = true;
	if (alert & TCPC_ALERT_FAULT) {
		err = mt6360_fault_alert(chip);
		rc = err ?: -EIO;
	}
	if (alert & MT6360_ALERT_VENDOR) {
		err = mt6360_read_device(chip, MT6360_MT_INT1, events,
					  sizeof(events));
		if (err)
			return err;
		if ((events[0] & MT6360_VCONN_SHTGND) ||
		    (events[1] & MT6360_VCONN_FAULTS))
			rc = -EIO;
		err = mt6360_vendor_alert(chip);
		if (err)
			return err;
	}
	if (!rc && (alert & TCPC_ALERT_RX_STATUS))
		rc = bl_pd_read(chip, frame);
	err = alert & ~MT6360_ALERT_VENDOR;
	if (err)
		err = bl_strobe(chip, TCPC_ALERT, err);
	return err ?: rc ?: alert;
}

static int bl_stop_pd(struct mt6360_trial *t)
{
	int ret;

	if (!t->pd.pps || t->returning || t->step != BL_ACTIVE ||
	    t->pd.tx_busy || bl_source(t))
		return 1;
	ret = bl8000_sink_stop();
	if (ret)
		return ret;
	t->returning = true;
	/* Never let repeated peer traffic extend the rollback indefinitely. */
	t->deadline = bl_now() + 1200;
	t->pd.session_end = t->deadline;
	bl_sink_ams(t, BL_RETURN_5V);
	return 0;
}

static int bl_step(struct mt6360_trial *t)
{
	struct bl_pd_frame f = {};
	int alert, ret;

	if (bl_halting(t)) {
		bl_cleanup(t);
		return 0;
	}
	if (t->returning && bl_now() >= t->deadline)
		return -ETIMEDOUT;
	if (!t->returning &&
	    (bl_now() >= t->deadline || t->stop_requested)) {
		if (t->stop_requested || (t->attempted && t->step != BL_RISE) ||
		    t->pd.contracted)
			return bl_stop_pd(t);
		return -ETIMEDOUT;
	}
	if (!t->held)
		return bl_gap(t);
	alert = bl_alert(t, &f);
	if (alert < 0)
		return alert;
	ret = bl_sample(t);
	if (ret)
		return ret;
	if (bl_source(t))
		return bl_source_run(t, alert);
	return bl_sink_run(t, alert, &f);
}

static void bl_run(struct mt6360_trial *t)
{
	unsigned int ms;
	int ret;

	if (t->mode == BL_SINK || !READ_ONCE(t->chip->ready))
		return;
	ret = bl_step(t);
	if (ret)
		bl_begin_stop(t, ret > 0 ? 0 : ret);
	bl_publish(t);
	if (t->mode == BL_SINK)
		return;
	if (t->step == BL_BLOCKED) {
		if (!t->draining || bl_now() >= t->due)
			return;
		ms = 250;
	} else if (t->step == BL_RISE || t->step == BL_ACCEPT ||
	    t->step == BL_PS_RDY || t->step == BL_STATUS || t->step == BL_TX_OK)
		ms = 5;
	else if (t->step == BL_ACTIVE || t->step == BL_WAIT_RD ||
		 t->step == BL_DETACH || t->step == BL_WAIT_RP)
		ms = 40;
	else
		ms = 15;
	mod_delayed_work(t->chip->tc.wq, &t->timer, msecs_to_jiffies(ms));
}

static void bl_timer(struct work_struct *work)
{
	struct mt6360_trial *t =
		container_of(to_delayed_work(work), struct mt6360_trial, timer);

	bl_run(t);
}

static atomic_t bl_session_sequence = ATOMIC_INIT(0);

static int bl_new(struct mt6360_trial *t, enum bl_mode mode)
{
	struct mt6360_tcpc *chip = t->chip;
	struct mt6877_typec *tc = &chip->tc;
	int ret;

	if (t->mode != BL_SINK || t->held || t->job.kind != BL_NO_TASK)
		return -EBUSY;
	if (!bl8000_usb_configured() || tc->state != MT6877_ATTACHED_SNK)
		return -ENOTCONN;
	t->role = bl_rd_role(chip);
	ret = bl_sample(t);
	if (ret || !t->cc.sink || !t->cc.vbus || t->cc.vsafe0v ||
	    (!!t->cc.cc1 + !!t->cc.cc2 != 1))
		return ret ?: -ENOLINK;
	do {
		t->session = atomic_inc_return(&bl_session_sequence);
	} while (!t->session);
	/* No sysfs or DT override. Only the host tests model a higher cap. */
	t->pd = (struct bl_pd){ .session = t->session, .ceiling_mv = VSAFE5V };
	t->seen = 0;
	t->peak_mv = 0;
	t->peak_ma = 0;
	t->measured = false;
	t->measured_mv = 0;
	t->measured_ma = 0;
	t->probe_mv = 0;
	t->probe_ma = 0;
	t->flags = 0;
	t->power = false;
	t->host = false;
	t->connected = false;
	t->cc2 = false;
	t->returning = false;
	t->stop_requested = false;
	t->vbus_seen = false;
	t->rise_pending = false;
	t->opened = false;
	t->draining = false;
	t->next = BL_NO_AMS;
	t->error = 0;
	t->faults = 0;
	t->deadline = bl_now() + BL_ARM_MS;
	t->since = 0;
	t->step = BL_DETACH;
	t->last = BL_IDLE;
	__pm_stay_awake(t->awake);
	WRITE_ONCE(t->mode, mode);
	return 0;
}

static void bl_command_work(struct work_struct *work)
{
	struct mt6360_trial *t =
		container_of(work, struct mt6360_trial, command);
	int ret = -EINVAL;

	if (!READ_ONCE(t->chip->ready)) {
		t->result = -ESHUTDOWN;
		return;
	}
	switch (t->requested) {
	case BL_CMD_OTG:
		ret = bl_new(t, BL_OTG);
		break;
	case BL_CMD_SOURCE:
		ret = bl_new(t, BL_SOURCE);
		break;
	case BL_CMD_PD:
		ret = bl_new(t, BL_PD);
		break;
	case BL_CMD_ARM_PPS:
		ret = bl_new(t, BL_PPS);
		break;
	case BL_CMD_PD_STOP:
		if (bl_source(t)) {
			ret = -EINVAL;
			break;
		}
		/* fall through */
	case BL_CMD_STOP:
		ret = 0;
		if (t->step == BL_BLOCKED)
			bl_begin_stop(t, 0);
		else
			t->stop_requested = true;
		break;
	}
	t->result = ret;
	if (!ret)
		bl_run(t);
}

static ssize_t port_command_store(struct device *dev,
				  struct device_attribute *a, const char *buf,
				  size_t count)
{
	struct mt6360_tcpc *chip = dev_get_drvdata(dev);
	struct mt6360_trial *t;
	unsigned int i;
	int ret = -EINVAL;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!chip || !READ_ONCE(chip->ready))
		return -ENODEV;
	t = chip->trial;
	if (!t || !t->enabled)
		return -EOPNOTSUPP;
	if (!count || count > 16 || memchr(buf, 0, count))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(bl_commands); i++)
		if (sysfs_streq(buf, bl_commands[i]))
			break;
	if (i == ARRAY_SIZE(bl_commands))
		return -EINVAL;
	if (!mutex_trylock(&t->command_lock))
		return -EBUSY;
	if (!READ_ONCE(chip->ready) || t->suspended) {
		ret = -ESHUTDOWN;
		goto done;
	}
	t->requested = i;
	if (!queue_work(chip->tc.wq, &t->command)) {
		ret = -EBUSY;
		goto done;
	}
	flush_work(&t->command);
	ret = t->result;
done:
	mutex_unlock(&t->command_lock);
	return ret ? ret : (ssize_t)count;
}
static struct device_attribute dev_attr_port_command =
	__ATTR(port_command, 0200, NULL, port_command_store);

static bool bl_identity(struct mt6360_tcpc *chip, struct device_node *node,
		       int revision)
{
	struct device_node *pd;
	u32 value;
	bool ok;

	if (!node || revision != 0x3493 || chip->client->adapter->nr != 5 ||
	    chip->client->addr != 0x4e || chip->rp_level != 1 ||
	    !of_device_is_compatible(chip->client->dev.of_node,
				     "mediatek,usb_type_c") ||
	    of_property_count_u32_elems(node, "mt6360pd,intr_gpio") != 3 ||
	    of_property_read_u32_index(node, "mt6360pd,intr_gpio", 1, &value) ||
	    value != 5 ||
	    of_property_read_u32_index(node, "mt6360pd,intr_gpio", 2, &value) ||
	    value ||
	    of_property_read_u32(node, "mt-tcpc,role_def", &value) ||
	    value != 5 ||
	    of_property_read_u32(node, "mt6360pd,intr_gpio_num", &value) ||
	    value != 5)
		return false;
	pd = of_get_child_by_name(node, "pd-data");
	if (!pd)
		return false;
	ok = !of_property_read_u32(pd, "pd,vid", &value) &&
	     value == MT6360_VENDOR_ID &&
	     !of_property_read_u32(pd, "pd,pid", &value) &&
	     value == MT6360_PRODUCT_ID &&
	     !of_property_read_u32(pd, "pd,source-pdo-size", &value) &&
	     value == 1 &&
	     of_property_count_u32_elems(pd, "pd,source-pdo-data") == 1 &&
	     !of_property_read_u32(pd, "pd,source-pdo-data", &value) &&
	     value == 0x19096 &&
	     !of_property_read_u32(pd, "pd,sink-pdo-size", &value) &&
	     value == 1 &&
	     of_property_count_u32_elems(pd, "pd,sink-pdo-data") == 1 &&
	     !of_property_read_u32(pd, "pd,sink-pdo-data", &value) &&
	     value == 0x190c8;
	of_node_put(pd);
	return ok;
}

static void bl_init(struct mt6360_tcpc *chip, struct device_node *node,
		    int revision)
{
	struct device *dev = &chip->client->dev;
	struct mt6360_trial *t;

	if (!bl_identity(chip, node, revision))
		return;
	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return;
	if (IS_ENABLED(CONFIG_PM_SLEEP)) {
		t->awake = wakeup_source_register(dev, "bl8000_port_trial");
		if (!t->awake || devm_add_action_or_reset(dev,
					mt6360_wakeup_unregister, t->awake))
			return;
	}
	t->chip = chip;
	mutex_init(&t->command_lock);
	INIT_DELAYED_WORK(&t->timer, bl_timer);
	INIT_WORK(&t->command, bl_command_work);
	INIT_WORK(&t->job.work, bl_slow_work);
	init_completion(&t->job.done);
	t->enabled = true;
	chip->trial = t;
	chip->view.capable = true;
}

/* Removal is outside the ordered queue. The command attribute has already
 * been withdrawn, and the IRQ and both sink timers synchronized.
 */
static void bl_shutdown(struct mt6360_tcpc *chip)
{
	struct mt6360_trial *t = chip->trial;
	unsigned int i;
	int ret = 0;

	if (!t)
		return;
	cancel_delayed_work_sync(&t->timer);
	if (t->mode == BL_SINK)
		return;
	bl_begin_stop(t, -ESHUTDOWN);
	flush_work(&t->job.work);
	for (i = 0; t->mode != BL_SINK && i < 3; i++) {
		ret = bl_restore(t);
		if (!ret)
			break;
		msleep(20);
	}
	if (ret)
		dev_err(&chip->client->dev, "port shutdown not confirmed\n");
	__pm_relax(t->awake);
}
#endif /* MT6360_PORT_LAB_H */
