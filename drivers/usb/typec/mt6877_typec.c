// SPDX-License-Identifier: GPL-2.0
/* MT6877 Rd-only Type-C detection, including Custom.SRC and NoRp.SRC. */
#include <linux/jiffies.h>
#include <linux/module.h>

#include "mt6877_tcpc_internal.h"

/* tcpc_timer_timeout[50], [51], [55] and [44], in microseconds. */
#define TYPEC_CC_DEBOUNCE_US	120000
#define TYPEC_PD_DEBOUNCE_US	10000
#define TYPEC_NORP_SRC_US	300000
#define TYPEC_LOW_POWER_US	500000
#define TYPEC_LPM_RETRIES	5

/* CC changes in AttachWait.SNK compare presence, not the current level. */
static unsigned int rp_mask(const struct mt6877_cc_sample *cc)
{
	return (!!cc->cc1) | ((!!cc->cc2) << 1);
}

/* Before BC1.2, tcpci_sink_vbus uses 100 mA for default Rp. NoRp has
 * its own explicit 500 mA indication. These values never program the PMU.
 */
static u16 typec_sink_ma(u8 rp)
{
	switch (rp) {
	case 3:
		return 3000;
	case 2:
		return 1500;
	default:
		return 100;
	}
}

static int typec_report(struct mt6877_typec *tc, enum mt6877_tcpc_attach attach)
{
	struct mt6877_tcpc_state state = {
		.attach = attach,
		.sink = attach != MT6877_TCPC_NONE,
		.vbus = tc->cc.vbus,
		.polarity = attach != MT6877_TCPC_NONE && tc->polarity,
	};

	if (attach == MT6877_TCPC_NORP_SRC)
		state.sink_ma = 500;
	else if (attach == MT6877_TCPC_CUSTOM_SRC)
		state.sink_ma = typec_sink_ma(tc->cc.cc1);
	else if (attach == MT6877_TCPC_SINK)
		state.sink_ma = typec_sink_ma(tc->polarity ? tc->cc.cc2 :
							  tc->cc.cc1);

	return mt6877_port_report(tc->port, &state);
}

static void typec_debounce(struct mt6877_typec *tc, unsigned int delay_us)
{
	if (!READ_ONCE(tc->stopping))
		mod_delayed_work(tc->wq, &tc->debounce, usecs_to_jiffies(delay_us));
}

static int typec_unattached_entry(struct mt6877_typec *tc)
{
	int ret;

	cancel_delayed_work(&tc->debounce);
	tc->wait_vbus = false;
	tc->norp_pending = false;
	/* Only an ordinary attachment writes the polarity bit. */
	if (tc->state != MT6877_UNATTACHED_SNK) {
		tc->state = MT6877_UNATTACHED_SNK;
		ret = mt6360_set_rd(tc->chip);
		if (ret)
			dev_warn(tc->dev, "could not restore Rd: %d\n", ret);
	}

	ret = mt6877_port_u3(tc->port, false, false);
	if (ret)
		dev_warn(tc->dev, "could not disable U3: %d\n", ret);

	/* Deliver removal even if an I2C or pin operation failed. */
	ret = typec_report(tc, MT6877_TCPC_NONE);
	if (!tc->cc.vbus && !rp_mask(&tc->cc) && !tc->lpm &&
	    !READ_ONCE(tc->stopping)) {
		tc->lpm_tries = TYPEC_LPM_RETRIES;
		queue_delayed_work(tc->wq, &tc->low_power,
				   usecs_to_jiffies(TYPEC_LOW_POWER_US));
	}
	return ret;
}

static int typec_attached_snk_entry(struct mt6877_typec *tc)
{
	bool custom = tc->cc.cc1 && tc->cc.cc2;
	int ret;

	/* Both the CC timer and SNK_VSafe5V use CC1 for Custom.SRC.
	 * Their dual-Rp branches skip set_polarity and set_cc.
	 */
	if (!custom) {
		ret = mt6360_set_polarity(tc->chip, !!tc->cc.cc2);
		if (ret)
			return ret;
		tc->polarity = !!tc->cc.cc2;
		ret = mt6360_set_rd(tc->chip);
		if (ret)
			return ret;
	}
	ret = typec_report(tc, custom ? MT6877_TCPC_CUSTOM_SRC :
				       MT6877_TCPC_SINK);
	if (ret)
		return ret;
	tc->wait_vbus = false;
	tc->state = custom ? MT6877_CUSTOM_SRC : MT6877_ATTACHED_SNK;
	return 0;
}

static int typec_wait_norp(struct mt6877_typec *tc, bool expired)
{
	int ret;

	/* Image +0xb36474 and +0xb35350. A timer from a previous CC
	 * candidate cannot qualify a newly observed VBUS-only connection.
	 */
	if (!tc->norp_pending) {
		cancel_delayed_work(&tc->low_power);
		ret = typec_unattached_entry(tc);
		if (ret)
			return ret;
		tc->norp_pending = true;
		typec_debounce(tc, TYPEC_NORP_SRC_US);
		return 0;
	}
	if (!expired)
		return 0;

	ret = typec_report(tc, MT6877_TCPC_NORP_SRC);
	if (ret)
		return ret;
	tc->norp_pending = false;
	tc->state = MT6877_NORP_SRC;
	return 0;
}

/* This and the two timers run on one ordered, freezable workqueue.
 * A power alert can complete a debounced CC attachment, not bypass it.
 */
static int typec_sample(struct mt6877_typec *tc, bool expired)
{
	struct mt6877_cc_sample sample = {};
	unsigned int prev = rp_mask(&tc->cc), pins;
	bool changed;
	int ret;

	ret = mt6360_read_cc(tc->chip, &sample);
	if (ret)
		return ret;
	pins = rp_mask(&sample);
	changed = tc->cc.cc1 != sample.cc1 || tc->cc.cc2 != sample.cc2;
	tc->cc = sample;

	if (!sample.sink)
		return typec_unattached_entry(tc);

	if (tc->state == MT6877_NORP_SRC) {
		if (sample.vbus && !pins)
			return 0;
		/* A real Rp terminates NoRp before a new CC debounce. */
		ret = typec_unattached_entry(tc);
		if (ret || !pins)
			return ret;
	} else if (tc->state == MT6877_ATTACHED_SNK ||
		   tc->state == MT6877_CUSTOM_SRC) {
		if (sample.vbus && changed) {
			typec_debounce(tc, TYPEC_PD_DEBOUNCE_US);
			return 0;
		}
		if (sample.vbus && !expired)
			return 0;
		if (sample.vbus) {
			if (!pins)
				return typec_wait_norp(tc, expired);
			if (tc->state == MT6877_CUSTOM_SRC) {
				if (sample.cc1 && sample.cc2)
					return 0;
			} else if (tc->polarity ? sample.cc2 : sample.cc1) {
				return typec_report(tc, MT6877_TCPC_SINK);
			}
		}

		/* In fixed Rd mode there is no DRP cycle to retrigger the CC
		 * interrupt. After VBUS loss start qualifying any remaining Rp
		 * immediately, even when neither CC level changed.
		 */
		ret = typec_unattached_entry(tc);
		if (ret || (!pins && !sample.vbus))
			return ret;
	}

	if (!pins) {
		if (sample.vbus)
			return typec_wait_norp(tc, expired);
		return typec_unattached_entry(tc);
	}

	if (tc->state == MT6877_UNATTACHED_SNK || pins != prev) {
		cancel_delayed_work(&tc->debounce);
		cancel_delayed_work(&tc->low_power);
		tc->norp_pending = false;
		tc->wait_vbus = false;
		tc->state = MT6877_UNATTACHED_SNK;
		ret = mt6877_port_u3(tc->port, !!sample.cc1, !!sample.cc2);
		if (ret)
			return ret;
		ret = mt6360_set_low_power_mode(tc->chip, false);
		if (ret) {
			mt6877_port_u3(tc->port, false, false);
			return ret;
		}
		tc->lpm = false;
		tc->state = MT6877_ATTACH_WAIT_SNK;
		/* Publish the initial snapshot before work can complete it. */
		ret = typec_report(tc, MT6877_TCPC_NONE);
		typec_debounce(tc, TYPEC_CC_DEBOUNCE_US);
		return ret;
	}

	if (expired)
		tc->wait_vbus = true;
	if (tc->wait_vbus && sample.vbus)
		return typec_attached_snk_entry(tc);
	return typec_report(tc, MT6877_TCPC_NONE);
}

int mt6877_typec_rescan(struct mt6877_typec *tc)
{
	return typec_sample(tc, false);
}

static void tcpc_typec_handle_timeout(struct work_struct *work)
{
	struct mt6877_typec *tc =
		container_of(to_delayed_work(work), struct mt6877_typec, debounce);
	int ret;

	if (READ_ONCE(tc->stopping))
		return;

	ret = typec_sample(tc, true);
	if (ret) {
		dev_err_ratelimited(tc->dev, "Type-C debounce failed: %d\n", ret);
		typec_debounce(tc, TYPEC_PD_DEBOUNCE_US);
	}
}

static void tcpc_typec_enter_lpm(struct work_struct *work)
{
	struct mt6877_typec *tc =
		container_of(to_delayed_work(work), struct mt6877_typec, low_power);
	int ret;

	if (READ_ONCE(tc->stopping) || tc->state != MT6877_UNATTACHED_SNK ||
	    tc->cc.vbus || tc->cc.cc1 || tc->cc.cc2)
		return;
	ret = mt6360_set_low_power_mode(tc->chip, true);
	if (!ret)
		ret = mt6360_is_low_power_mode(tc->chip);
	if (ret == 1) {
		tc->lpm = true;
		return;
	}
	if (tc->lpm_tries && !READ_ONCE(tc->stopping)) {
		tc->lpm_tries--;
		queue_delayed_work(tc->wq, &tc->low_power,
				   usecs_to_jiffies(TYPEC_LOW_POWER_US));
	}
}

void mt6877_typec_init(struct mt6877_typec *tc)
{
	tc->state = MT6877_UNATTACHED_SNK;
	INIT_DELAYED_WORK(&tc->debounce, tcpc_typec_handle_timeout);
	INIT_DELAYED_WORK(&tc->low_power, tcpc_typec_enter_lpm);
}

void mt6877_typec_stop(struct mt6877_typec *tc)
{
	WRITE_ONCE(tc->stopping, true);
	cancel_delayed_work_sync(&tc->debounce);
	cancel_delayed_work_sync(&tc->low_power);
}

MODULE_DESCRIPTION("MT6877 Type-C sink state machine");
MODULE_LICENSE("GPL v2");
