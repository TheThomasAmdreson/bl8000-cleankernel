// SPDX-License-Identifier: GPL-2.0
/*
 * MT6360 PMU on the MT6877 I2C bus.
 *
 * The I2C address and the interrupt-controller/charger descriptions are
 * siblings. Keep the I2C client's own of_node intact for the bus core.
 */
#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_gpio.h>
#include <linux/of_platform.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>

#include "mt6360_pmu.h"
#include "bl8000-power-internal.h"

#define MT6360_PMU_DEV_INFO		0x00
#define MT6360_PMU_VENDOR_MASK		0xf0
#define MT6360_PMU_VENDOR_ID		0x50
#define MT6360_PMU_IND_MASK		0x0c
#define MT6360_PMU_IRQ_CTRL		0x0d
#define MT6360_PMU_INT_RET		GENMASK(1, 0)
#define MT6360_PMU_IRQ_RETRIGGER	BIT(2)
#define MT6360_PMU_IRQ_STATUS		0xd0
#define MT6360_PMU_IRQ_MASK		0xf0
#define MT6360_PMU_FAULTB_MASK		0xfb
#define MT6360_PMU_FAULTB_BANK		(MT6360_PMU_FAULTB_MASK - MT6360_PMU_IRQ_MASK)
#define MT6360_PMU_IRQ_BANKS		16
#define MT6360_PMU_IRQ_COUNT		(8 * MT6360_PMU_IRQ_BANKS)
#define MT6360_PMU_TREG			4
#define MT6360_PMU_WDTMRI		35
#define MT6360_PMU_ATTACHI		48
#define MT6360_PMU_CHRDET_EXT		60

struct mt6360_pmu {
	struct i2c_client *client;
	struct platform_device *chg;
	struct mutex io_lock;
	struct mutex mask_lock;
	struct mutex meter_lock;
	struct mutex irq_lock;
	atomic_t cable_epoch;
	bool meter_attr;
	bool meter_blocked;
	bool meter_suspended;
	/* Exclude a racing mapping of hwirq 44 while borrowing the ADC. */
	bool meter_reserved;
	bool meter_irq_mapped;
	bool meter_used;
	u8 meter_tail_ctrl[3];
	u8 meter_tail_report;
	int meter_tail_epoch;
	struct irq_domain *domain;
	int gpio;
	int irq;
	bool wake_wired;
	bool irq_wake;
	bool sleeping;
	bool deferred;
	u32 sleep_entries;
	u32 sleep_resumes;
	u32 irq_edges;
	u32 early_edges;
	int sleep_error;
	u8 masks[MT6360_PMU_IRQ_BANKS];
};

static int mt6360_read_locked(struct mt6360_pmu *pmu, u8 reg, u8 len, u8 *buf)
{
	int ret;

	ret = i2c_smbus_read_i2c_block_data(pmu->client, reg, len, buf);
	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

static int mt6360_block_read(struct mt6360_pmu *pmu, u8 reg, u8 len, u8 *buf)
{
	int ret;

	mutex_lock(&pmu->io_lock);
	ret = mt6360_read_locked(pmu, reg, len, buf);
	mutex_unlock(&pmu->io_lock);
	return ret;
}

static int mt6360_block_write(struct mt6360_pmu *pmu, u8 reg, u8 len,
			      const u8 *buf)
{
	int ret;

	mutex_lock(&pmu->io_lock);
	ret = i2c_smbus_write_i2c_block_data(pmu->client, reg, len, buf);
	mutex_unlock(&pmu->io_lock);
	return ret;
}

int mt6360_pmu_reg_read(struct mt6360_pmu *pmu, u8 reg)
{
	u8 val;
	int ret = mt6360_block_read(pmu, reg, 1, &val);

	return ret < 0 ? ret : val;
}

static int mt6360_pmu_reg_write(struct mt6360_pmu *pmu, u8 reg, u8 val)
{
	return mt6360_block_write(pmu, reg, 1, &val);
}

/* Process context, after USBCHGEN has stopped. Clear only the old attachi
 * latch. A parent IRQ thread may already have copied that bit into pending[]
 * without dispatching the child yet. Wait for it outside all PMU/BC locks.
 */
int mt6360_pmu_drain_attachi(struct mt6360_pmu *pmu)
{
	int ret;

	mutex_lock(&pmu->mask_lock);
	ret = mt6360_pmu_reg_write(pmu,
				   MT6360_PMU_IRQ_STATUS + MT6360_PMU_ATTACHI / 8,
				   BIT(MT6360_PMU_ATTACHI % 8));
	mutex_unlock(&pmu->mask_lock);
	if (!ret)
		synchronize_irq(pmu->irq);
	return ret;
}

int mt6360_pmu_reg_update_bits(struct mt6360_pmu *pmu, u8 reg, u8 mask,
			       u8 value)
{
	u8 val;
	int ret;

	mutex_lock(&pmu->io_lock);
	ret = mt6360_read_locked(pmu, reg, 1, &val);
	if (!ret) {
		val = (val & ~mask) | (value & mask);
		ret = i2c_smbus_write_i2c_block_data(pmu->client, reg, 1, &val);
	}
	mutex_unlock(&pmu->io_lock);
	return ret;
}

/*
 * Manual BL8000 measurement. See Documentation/bl8000/usb-meter.rst.
 * No ADC device is instantiated by this PMU driver. Borrow the idle
 * converter only when its interrupt is both unclaimed and masked.
 */
#define MT6360_ADC_CTRL			0x56
#define MT6360_ADC_REPORT		0x5a
#define MT6360_ADC_PREF			GENMASK(7, 4)
#define MT6360_ADC_DONE			44
#define MT6360_ADC_MASK			(MT6360_PMU_IRQ_MASK + 5)
#define MT6360_ADC_EVENT		(MT6360_PMU_IRQ_STATUS + 5)
#define MT6360_ADC_BIT			BIT(4)
#define MT6360_ADC_EN			BIT(7)
#define MT6360_ADC_ZCV			BIT(6)
#define MT6360_ADC_CHANNELS_HI		GENMASK(2, 0)
#define MT6360_ADC_TAG			GENMASK(3, 0)
#define MT6360_ADC_IDLE_DEFAULT		10
#define MT6360_ADC_GUARD_MS		76
#define MT6360_ADC_GUARD_NS		(75ULL * NSEC_PER_MSEC)
#define MT6360_ADC_KNOWN_OFF_MS		26
#define MT6360_ADC_KNOWN_OFF_NS		(25ULL * NSEC_PER_MSEC)
#define MT6360_ADC_DIE			8
#define MT6360_ADC_VBUS			1
#define MT6360_ADC_LK_VBUS		((MT6360_ADC_VBUS << 4) | MT6360_ADC_VBUS)
#define MT6360_ADC_IBUS			5
#define MT6360_ADC_AICR			0x13
#define MT6360_ADC_CHRDET		0xe7
#define MT6360_ADC_CHRDET_BIT		BIT(4)
#define MT6360_ADC_TIMEOUT_MS		240
#define MT6360_ADC_TOTAL_MS		1200

struct mt6360_meter_state {
	u8 ctrl[3];
	u8 report;
	bool done;
};

/* Local to a single channel. Preserve evidence of the first failure,
 * never a partial measurement. Times are offsets, not wall clock time.
 */
struct mt6360_meter_trace {
	const char *timeout;
	const char *at;
	const char *retry;
	u64 entered_ns;
	u64 ack_ns;
	u32 polls, ready, tagged, matched;
	u32 guard_ms, first_ms, ack_ms;
	bool candidate;
};

struct mt6360_meter_reading {
	const char *stage;
	const char *detail;
	const char *pause_stage;
	struct device_node *adc;
	int cleanup;
	u64 armed_ns;
	u64 start_ns;
	u64 failure_ns;
	struct mt6360_meter_trace trace;
	u32 die_ms, vbus_ms, prev_pauses;
	int epoch;
	int online;
	int aicr;
	u8 channel;
	struct mt6360_meter_state idle;
	u8 active[2];
	u8 select;
	bool manual;
	bool held_idle;
	bool selected;
	bool confirmed;
	bool stopping;
	bool tail_expected;
	bool inherited;
	bool fenced;
	bool lagged;
	u16 raw_die, raw_vbus, raw_ibus;
};

static bool mt6360_meter_board(struct mt6360_pmu *pmu,
			       struct device_node *np, int rev)
{
	static const char * const names[] = {
		"USBID", "VBUSDIV5", "VSYS", "VBAT",
		"IBUS", "IBAT", "TEMP_JC", "TS",
	};
	static const u8 channels[] = { 0, 1, 3, 4, 5, 6, 8, 10 };
	struct i2c_client *client = pmu->client;
	struct device_node *adc, *chg;
	struct of_phandle_args args;
	unsigned int i;
	bool match, ok = false;
	u32 val;

	if (rev != 0x53 || !pmu->chg || !client->dev.of_node ||
	    client->addr != 0x34 || client->adapter->nr != 5 ||
	    !of_machine_is_compatible("mediatek,MT6877") ||
	    !of_device_is_compatible(client->dev.of_node, "mediatek,subpmic") ||
	    !np || np->parent != client->dev.of_node->parent)
		return false;

	chg = pmu->chg->dev.of_node;
	adc = of_get_child_by_name(np, "adc");
	if (!adc || !chg || chg->parent != np || !of_device_is_available(adc) ||
	    of_node_check_flag(adc, OF_POPULATED) ||
	    !of_device_is_compatible(adc, "mediatek,mt6360_pmu_adc") ||
	    of_property_match_string(adc, "interrupt-names",
				     "adc_donei") != 2 ||
	    of_property_count_u32_elems(adc, "interrupts") != 6 ||
	    of_property_read_u32_index(adc, "interrupts", 4, &val) ||
	    val != MT6360_ADC_DONE ||
	    of_property_count_strings(chg, "io-channel-names") !=
		ARRAY_SIZE(names) ||
	    of_count_phandle_with_args(chg, "io-channels",
					"#io-channel-cells") !=
		ARRAY_SIZE(names))
		goto out;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		if (of_property_match_string(chg, "io-channel-names",
					     names[i]) != (int)i ||
		    of_parse_phandle_with_args(chg, "io-channels",
					       "#io-channel-cells", i, &args))
			goto out;
		match = args.np == adc && args.args_count == 1 &&
			args.args[0] == channels[i];
		of_node_put(args.np);
		if (!match)
			goto out;
	}
	ok = true;
out:
	of_node_put(adc);
	return ok;
}

/* Preserve the first reason even if an I/O error also affects cleanup. */
static int mt6360_meter_error(struct mt6360_meter_reading *s,
			       const char *why, int err)
{
	if (!s->detail) {
		s->detail = why;
		s->failure_ns = ktime_get_boot_ns();
		if (!s->trace.at)
			s->trace.at = s->stage;
	}
	return err;
}

static u32 mt6360_meter_ms(u64 end, u64 start)
{
	return start && end >= start ? div_u64(end - start, NSEC_PER_MSEC) : 0;
}

static int mt6360_meter_timeout(struct mt6360_meter_reading *s,
				 const char *detail, const char *kind, const char *at)
{
	if (!s->detail) {
		s->trace.timeout = kind;
		s->trace.at = at;
	}
	return mt6360_meter_error(s, detail, -ETIMEDOUT);
}

/*
 * The IRQ parent owns the masks. Its thread filters out masked pending
 * bits before its W1C, including ADC_DONE. We never enable that IRQ,
 * change either mask or write the global interrupt indicator here.
 * The caller holds mask_lock. Order: meter_lock -> mask_lock -> io_lock.
 */
static int mt6360_meter_state(struct mt6360_pmu *pmu,
			       struct mt6360_meter_reading *s,
			       struct mt6360_meter_state *v)
{
	int ret;

	if (!of_device_is_available(s->adc) ||
	    of_node_check_flag(s->adc, OF_POPULATED))
		return mt6360_meter_error(s, "adc_owner", -EBUSY);
	if (pmu->meter_irq_mapped ||
	    irq_find_mapping(pmu->domain, MT6360_ADC_DONE))
		return mt6360_meter_error(s, "irq_claimed", -EBUSY);
	if (!(pmu->masks[5] & MT6360_ADC_BIT))
		return mt6360_meter_error(s, "mask_sw", -EBUSY);
	ret = mt6360_pmu_reg_read(pmu, MT6360_ADC_MASK);
	if (ret < 0)
		return mt6360_meter_error(s, "io", ret);
	if (!(ret & MT6360_ADC_BIT))
		return mt6360_meter_error(s, "mask_hw", -EBUSY);

	ret = mt6360_block_read(pmu, MT6360_ADC_CTRL, sizeof(v->ctrl),
				v->ctrl);
	if (ret)
		return mt6360_meter_error(s, "io", ret);
	ret = mt6360_pmu_reg_read(pmu, MT6360_ADC_EVENT);
	if (ret < 0)
		return mt6360_meter_error(s, "io", ret);
	v->done = !!(ret & MT6360_ADC_BIT);
	ret = mt6360_pmu_reg_read(pmu, MT6360_ADC_REPORT);
	if (ret < 0)
		return mt6360_meter_error(s, "io", ret);
	v->report = ret;
	return 0;
}

/* The current conversion must have been observed on the wire. A masked
 * pending bit alone, even in the LK handoff state, never authorizes W1C.
 * Called with mask_lock held and an already checked active or restored
 * configuration. A positive result is NOT an ACK. It allows only the
 * controlled stop of this channel, never consumption of the report.
 */
static int mt6360_meter_ack(struct mt6360_pmu *pmu,
			     struct mt6360_meter_reading *s,
			     const struct mt6360_meter_state *v,
			     bool may_pause)
{
	int ret;

	if (!s->confirmed || !v->done ||
	    (v->report & MT6360_ADC_TAG) != s->channel)
		return mt6360_meter_error(s, "pending", -EBUSY);
	ret = mt6360_pmu_reg_write(pmu, MT6360_ADC_EVENT, MT6360_ADC_BIT);
	if (ret)
		return mt6360_meter_error(s, "io", ret);
	ret = mt6360_pmu_reg_read(pmu, MT6360_ADC_EVENT);
	if (ret < 0)
		return mt6360_meter_error(s, "io", ret);
	if (ret & MT6360_ADC_BIT) {
		if (may_pause)
			return 1;
		return mt6360_meter_error(s, "sticky", -EAGAIN);
	}
	return 0;
}

/* Detect a cable change even if the final level equals the first one. */
static int mt6360_meter_source(struct mt6360_pmu *pmu,
				struct mt6360_meter_reading *s)
{
	int aicr, online;

	if (ktime_get_boot_ns() - s->start_ns >=
	    MT6360_ADC_TOTAL_MS * NSEC_PER_MSEC)
		return mt6360_meter_timeout(s, "source", "total", "source");
	online = mt6360_pmu_reg_read(pmu, MT6360_ADC_CHRDET);
	if (online < 0)
		return online;
	online = !!(online & MT6360_ADC_CHRDET_BIT);
	aicr = mt6360_pmu_reg_read(pmu, MT6360_ADC_AICR);
	if (aicr < 0)
		return aicr;
	if (s->epoch != atomic_read(&pmu->cable_epoch) ||
	    (s->online >= 0 && (s->online != online || s->aicr != aicr)))
		return -EAGAIN;
	s->online = online;
	s->aicr = aicr;
	return 0;
}

/* No channel may be selected in either scan bitmap. Preserve the
 * 0x58 idle timer even on rollback. The only nonzero
 * value considered here is adc_idle_t from the Image defaults at
 * +0x1965270. The actual probe programs 80 00 00 (+0x5b054..+0x5b0a8).
 * Timing bits in 0x56 and ZCV are outside the meter's ownership.
 */
static int mt6360_meter_quiet(struct mt6360_meter_reading *s,
			       const struct mt6360_meter_state *v)
{
	if ((v->ctrl[0] & MT6360_ADC_CHANNELS_HI) || v->ctrl[1])
		return mt6360_meter_error(s, "channels", -EBUSY);
	if (v->ctrl[0] & MT6360_ADC_ZCV)
		return mt6360_meter_error(s, "zcv", -EBUSY);
	if (v->ctrl[0] & ~MT6360_ADC_EN)
		return mt6360_meter_error(s, "auxiliary", -EBUSY);
	if (v->ctrl[2] && v->ctrl[2] != MT6360_ADC_IDLE_DEFAULT)
		return mt6360_meter_error(s, "timer", -EBUSY);
	return 0;
}

/* A post-stop completion can arrive after the last status read. Only
 * recognize our own preceding channel on the same cable or the exact
 * one-time VBUS handoff left by LK +0x58cfc, +0x58b2a..+0x58b5e.
 * In particular, 0xf in the preference field is not proof of ownership.
 */
static bool mt6360_meter_tail(struct mt6360_pmu *pmu,
			      const struct mt6360_meter_reading *s,
			      const struct mt6360_meter_state *v)
{
	if ((v->report & MT6360_ADC_TAG) == s->channel)
		return false;
	if (!pmu->meter_used && s->channel == MT6360_ADC_DIE &&
	    v->ctrl[0] == MT6360_ADC_EN && !v->ctrl[1] && !v->ctrl[2] &&
	    v->report == MT6360_ADC_LK_VBUS)
		return true;
	return pmu->meter_tail_report &&
	       v->report == pmu->meter_tail_report &&
	       pmu->meter_tail_epoch == s->epoch &&
	       !memcmp(v->ctrl, pmu->meter_tail_ctrl, sizeof(v->ctrl));
}

/* Recheck a recognized idle timer or completion after a whole long
 * guard. Keep the reservation if the selector has already been changed,
 * but never sleep with an I/O or mask lock held.
 */
static int mt6360_meter_settle(struct mt6360_pmu *pmu,
				struct mt6360_meter_reading *s,
				const struct mt6360_meter_state *before)
{
	struct mt6360_meter_state after;
	u64 start = ktime_get_boot_ns();
	int ret;

	mutex_unlock(&pmu->mask_lock);
	msleep(MT6360_ADC_GUARD_MS);
	ret = mt6360_meter_source(pmu, s);
	mutex_lock(&pmu->mask_lock);
	if (ret)
		return mt6360_meter_error(s, "source", ret);
	if (ktime_get_boot_ns() - start <= MT6360_ADC_GUARD_NS)
		return mt6360_meter_timeout(s, "age", "age", "settle");
	ret = mt6360_meter_state(pmu, s, &after);
	if (ret)
		return ret;
	if (after.ctrl[2] != before->ctrl[2])
		return mt6360_meter_error(s, "timer", -EBUSY);
	if (memcmp(after.ctrl, before->ctrl, sizeof(after.ctrl)) ||
	    after.report != before->report || after.done != before->done)
		return mt6360_meter_error(s, "unstable", -EBUSY);
	return 0;
}

static int mt6360_meter_idle(struct mt6360_pmu *pmu,
			      struct mt6360_meter_reading *s)
{
	struct mt6360_meter_state *idle = &s->idle;
	struct mt6360_meter_state check;
	int ret;

	ret = mt6360_meter_state(pmu, s, idle);
	if (ret)
		return ret;
	ret = mt6360_meter_quiet(s, idle);
	if (ret)
		return ret;
	if (!idle->done && !idle->ctrl[2]) {
		/* Catch a completion racing the second idle snapshot. */
		ret = mt6360_meter_state(pmu, s, &check);
		if (ret)
			return ret;
		if (check.ctrl[2] != idle->ctrl[2])
			return mt6360_meter_error(s, "timer", -EBUSY);
		if (memcmp(check.ctrl, idle->ctrl, sizeof(check.ctrl)) ||
		    check.report != idle->report)
			return mt6360_meter_error(s, "unstable", -EBUSY);
		idle->done = check.done;
	}
	if (idle->done && !mt6360_meter_tail(pmu, s, idle))
		return mt6360_meter_error(s, "pending", -EBUSY);
	if (idle->ctrl[2] || idle->done) {
		ret = mt6360_meter_settle(pmu, s, idle);
		if (ret)
			return ret;
		if (idle->done && !mt6360_meter_tail(pmu, s, idle))
			return mt6360_meter_error(s, "unstable", -EBUSY);
	}
	if (ktime_get_boot_ns() - s->start_ns >=
	    MT6360_ADC_TOTAL_MS * NSEC_PER_MSEC)
		return mt6360_meter_timeout(s, "deadline", "total", "idle");

	s->tail_expected = !idle->done && !idle->ctrl[2] &&
			   mt6360_meter_tail(pmu, s, idle);
	pmu->meter_reserved = true;
	pmu->meter_used = true;
	pmu->meter_tail_report = 0;
	s->select = idle->report & MT6360_ADC_PREF;
	s->held_idle = false;
	s->selected = false;
	s->confirmed = false;
	s->stopping = false;
	s->fenced = false;
	s->lagged = false;
	s->inherited = idle->done;
	s->active[0] = MT6360_ADC_EN;
	s->active[1] = 0;
	s->active[s->channel < 8] |= BIT(s->channel % 8);
	return 0;
}

static int mt6360_meter_active(struct mt6360_meter_reading *s,
				const struct mt6360_meter_state *v)
{
	if (v->ctrl[2] != s->idle.ctrl[2])
		return mt6360_meter_error(s, "timer", -EBUSY);
	if (memcmp(v->ctrl, s->active, sizeof(s->active)))
		return mt6360_meter_error(s, "channels", -EBUSY);
	if ((v->report >> 4) != s->channel)
		return mt6360_meter_error(s, "selector", -EBUSY);
	return 0;
}

/* A plain update_bits() would silently replace an unexpected preference
 * observed by its read. Validate that read under io_lock. Keep the live
 * report tag intact and record an attempted write even if its ACK is lost.
 */
static int mt6360_meter_select(struct mt6360_pmu *pmu,
				struct mt6360_meter_reading *s, bool restore)
{
	u8 requested = s->channel << 4;
	u8 expected = restore ? requested : s->select;
	u8 target = restore ? s->select : requested;
	u8 val;
	int ret;

	if (expected == target)
		return 0;
	mutex_lock(&pmu->io_lock);
	ret = mt6360_read_locked(pmu, MT6360_ADC_REPORT, 1, &val);
	if (!ret && ((val & MT6360_ADC_PREF) != expected ||
		     (!restore && val != s->idle.report)))
		ret = mt6360_meter_error(s, "selector", -EBUSY);
	if (!ret) {
		val = (val & MT6360_ADC_TAG) | target;
		if (!restore)
			s->selected = true;
		ret = i2c_smbus_write_i2c_block_data(pmu->client,
						      MT6360_ADC_REPORT, 1, &val);
	}
	mutex_unlock(&pmu->io_lock);
	return ret ? mt6360_meter_error(s, "io", ret) : 0;
}

static const char *mt6360_meter_limit(const struct mt6360_meter_reading *s, u64 reserve_ms)
{
	u64 now = ktime_get_boot_ns();

	if (now - s->start_ns >= MT6360_ADC_TOTAL_MS * NSEC_PER_MSEC)
		return "total";
	if (now - s->armed_ns >= MT6360_ADC_TIMEOUT_MS * NSEC_PER_MSEC)
		return "channel";
	if (now - s->start_ns >= (MT6360_ADC_TOTAL_MS - reserve_ms) * NSEC_PER_MSEC)
		return "total_reserve";
	if (now - s->armed_ns >= (MT6360_ADC_TIMEOUT_MS - reserve_ms) * NSEC_PER_MSEC)
		return "channel_reserve";
	return NULL;
}

static int mt6360_meter_deadline(struct mt6360_meter_reading *s,
				  u64 reserve_ms, const char *at)
{
	const char *limit = mt6360_meter_limit(s, reserve_ms);

	return limit ? mt6360_meter_timeout(s, "deadline", limit, at) : 0;
}

/* A single W1C can leave the signal high, or clear it without a second
 * completion. Both paths require a proven matching event before W1C.
 * Pause only our own channel with ADC_EN still set. The original deadline
 * covers both windows and the intervening quiet time. Called with
 * mask_lock held. Keep the same exclusive ADC reservation.
 */
static int mt6360_meter_pause(struct mt6360_pmu *pmu,
			       struct mt6360_meter_reading *s, u8 report,
			       bool pending)
{
	const u64 reserve = MT6360_ADC_GUARD_MS + MT6360_ADC_KNOWN_OFF_MS + 5;
	struct mt6360_meter_state v;
	u64 resumed;
	int ret;

	/* Reserve both delays and the next 4-5 ms poll. Never refresh
	 * armed_ns or start_ns. If an empty latch leaves insufficient
	 * time to pause, retain the normal wait for the next event.
	 */
	if (!pending) {
		if (mt6360_meter_limit(s, reserve))
			return 0;
		ret = mt6360_meter_source(pmu, s);
		if (ret)
			return mt6360_meter_error(s, "source", ret);
	} else {
		s->trace.retry = "reassert";
		s->pause_stage = "verify";
		ret = mt6360_meter_deadline(s, reserve, "pause");
		if (ret)
			return ret;
	}
	ret = mt6360_meter_state(pmu, s, &v);
	if (ret)
		return ret;
	ret = mt6360_meter_active(s, &v);
	if (ret)
		return ret;
	if (v.report != report || (pending && !v.done))
		return mt6360_meter_error(s, "unstable", -EAGAIN);
	if (!pending) {
		/* An event may have arrived during the recheck. Leave it
		 * untouched for the normal, fully validated sample path.
		 */
		if (v.done || mt6360_meter_limit(s, reserve))
			return 0;
		s->trace.retry = "quiet";
	}

	/* Reuse the verified 80 00 stop sequence, +5bc78..+5bc90.
	 * Keep the original preference saved for final cleanup.
	 */
	s->pause_stage = "stop";
	s->inherited = false;
	s->stopping = true;
	ret = mt6360_block_write(pmu, MT6360_ADC_CTRL, 2, s->idle.ctrl);
	if (ret)
		return mt6360_meter_error(s, "io", ret);
	s->held_idle = true;
	ret = mt6360_meter_state(pmu, s, &v);
	if (ret)
		return ret;
	if (memcmp(v.ctrl, s->idle.ctrl, sizeof(v.ctrl)) || v.report != report)
		return mt6360_meter_error(s, "unstable", -EBUSY);
	s->pause_stage = "settle";
	ret = mt6360_meter_settle(pmu, s, &v);
	if (ret)
		return ret;
	ret = mt6360_meter_deadline(s, MT6360_ADC_KNOWN_OFF_MS + 5, "pause");
	if (ret)
		return ret;
	s->pause_stage = "clear";
	if (v.done) {
		ret = mt6360_meter_ack(pmu, s, &v, false);
		if (ret)
			return ret;
	}
	ret = mt6360_meter_state(pmu, s, &v);
	if (ret)
		return ret;
	if (memcmp(v.ctrl, s->idle.ctrl, sizeof(v.ctrl)) || v.report != report)
		return mt6360_meter_error(s, "unstable", -EBUSY);
	if (v.done)
		return mt6360_meter_error(s, "sticky", -EAGAIN);
	ret = mt6360_meter_deadline(s, MT6360_ADC_KNOWN_OFF_MS + 5, "pause");
	if (ret)
		return ret;

	/* Begin a new arm only from a confirmed empty latch. A lost I2C
	 * acknowledgement here must use the same rollback as the first arm.
	 */
	s->pause_stage = "rearm";
	s->confirmed = false;
	s->stopping = false;
	s->held_idle = false;
	ret = mt6360_block_write(pmu, MT6360_ADC_CTRL, sizeof(s->active),
				 s->active);
	if (ret)
		return mt6360_meter_error(s, "io", ret);
	resumed = ktime_get_boot_ns();
	ret = mt6360_meter_state(pmu, s, &v);
	if (ret)
		return ret;
	ret = mt6360_meter_active(s, &v);
	if (ret)
		return ret;
	s->confirmed = true;
	if (v.done || v.report != report)
		return mt6360_meter_error(s, "unstable", -EAGAIN);

	/* Image +5ba38..+5ba80 permits 25 ms only after >50 ms off.
	 * The preceding identical quiet snapshots were >75 ms apart.
	 * The caller still requires a fresh matching ADC_DONE afterwards.
	 */
	s->pause_stage = "guard";
	mutex_unlock(&pmu->mask_lock);
	msleep(MT6360_ADC_KNOWN_OFF_MS);
	ret = mt6360_meter_source(pmu, s);
	mutex_lock(&pmu->mask_lock);
	if (ret)
		return mt6360_meter_error(s, "source", ret);
	if (ktime_get_boot_ns() - resumed <= MT6360_ADC_KNOWN_OFF_NS)
		return mt6360_meter_timeout(s, "age", "age", "resume");
	s->pause_stage = "fresh";
	return 0;
}

/* The first matching completion proves that the converter has changed
 * hands. A stale tag is never a sample and never a reason to clear an
 * unverified event. Establish an empty latch after the age guard, then
 * require another ADC_DONE and one coherent three-byte report.
 */
static int mt6360_meter_poll(struct mt6360_pmu *pmu,
			      struct mt6360_meter_reading *s, u16 *result,
			      bool more_polls)
{
	struct mt6360_meter_trace *t = &s->trace;
	struct mt6360_meter_state v;
	bool may_pause, tagged;
	u8 report[3];
	int ret;

	ret = mt6360_meter_state(pmu, s, &v);
	if (ret)
		return ret;
	ret = mt6360_meter_active(s, &v);
	if (ret)
		return ret;
	may_pause = more_polls && s->manual && !s->pause_stage &&
		    s->online == 1 && s->idle.ctrl[0] == MT6360_ADC_EN;
	tagged = (v.report & MT6360_ADC_TAG) == s->channel;
	t->polls++;
	t->ready += v.done;
	t->tagged += tagged;
	if (v.done && tagged) {
		if (!t->matched)
			t->first_ms = mt6360_meter_ms(ktime_get_boot_ns(), s->armed_ns);
		t->matched++;
	}
	ret = mt6360_meter_deadline(s, 0, "after_poll");
	if (ret)
		return ret;
	if (!v.done) {
		if (s->inherited)
			return mt6360_meter_error(s, "unstable", -EAGAIN);
		if (!tagged)
			t->ack_ns = 0;
		/* IBUS only. After a confirmed empty ACK, allow one
		 * controlled pause if an entire nominal conversion period
		 * has passed with no next event. Never infer a sample from
		 * a correct tag alone, a missed event or a previous channel.
		 */
		if (may_pause && s->channel == MT6360_ADC_IBUS && tagged &&
		    s->fenced && !s->lagged && t->ready == 1 &&
		    t->matched == 1 && t->ack_ns &&
		    ktime_get_boot_ns() - t->ack_ns > MT6360_ADC_KNOWN_OFF_NS)
			return mt6360_meter_pause(pmu, s, v.report, false);
		s->fenced = true;
		return 0;
	}
	if (!tagged) {
		s->lagged = true;
		s->fenced = false;
		return 0;
	}
	if (!s->fenced) {
		ret = mt6360_meter_ack(pmu, s, &v, may_pause);
		if (ret > 0)
			ret = mt6360_meter_pause(pmu, s, v.report, true);
		else if (!ret) {
			t->ack_ns = ktime_get_boot_ns();
			t->ack_ms = mt6360_meter_ms(t->ack_ns, s->armed_ns);
		}
		if (ret)
			return ret;
		s->inherited = false;
		s->fenced = true;
		return 0;
	}
	ret = mt6360_block_read(pmu, MT6360_ADC_REPORT, sizeof(report), report);
	if (ret)
		return mt6360_meter_error(s, "io", ret);
	if (report[0] != v.report)
		return mt6360_meter_error(s, "report", -EPROTO);
	if (s->channel == MT6360_ADC_IBUS) {
		/* +0x5bda4..+0x5bdcc chooses the current scale while the
		 * IBUS report is live. Reject a changed limit even if it
		 * returns to the old setting during controller cleanup.
		 */
		ret = mt6360_pmu_reg_read(pmu, MT6360_ADC_AICR);
		if (ret < 0)
			return mt6360_meter_error(s, "io", ret);
		if (ret != s->aicr)
			return mt6360_meter_error(s, "source", -EAGAIN);
	}
	ret = mt6360_meter_state(pmu, s, &v);
	if (ret)
		return ret;
	ret = mt6360_meter_active(s, &v);
	if (ret)
		return ret;
	if (!v.done || v.report != report[0])
		return mt6360_meter_error(s, "unstable", -EAGAIN);
	*result = (report[1] << 8) | report[2];
	if (*result == 0xffff)
		return mt6360_meter_error(s, "range", -ERANGE);
	return 1;
}

static int mt6360_meter_wait(struct mt6360_pmu *pmu,
			      struct mt6360_meter_reading *s, u16 *result)
{
	u64 now;
	int ret, i, late;

	/* Image +0x5ba38..+0x5bb80. Use the longer interval, even if we
	 * have no timestamp for the previous sample of this channel.
	 */
	ret = mt6360_meter_deadline(s, 0, "before_guard");
	if (ret)
		return ret;
	msleep(MT6360_ADC_GUARD_MS);
	now = ktime_get_boot_ns();
	s->trace.guard_ms = mt6360_meter_ms(now, s->armed_ns);
	if (now - s->armed_ns <= MT6360_ADC_GUARD_NS)
		return mt6360_meter_timeout(s, "age", "age", "guard");
	for (i = 0; i <= 25; i++) {
		if (i)
			usleep_range(4000, 5000);
		ret = mt6360_meter_deadline(s, 0, i ? "before_poll" : "guard");
		if (ret)
			return ret;
		mutex_lock(&pmu->mask_lock);
		ret = mt6360_meter_deadline(s, 0, "after_lock");
		if (!ret)
			ret = mt6360_meter_poll(pmu, s, result, i < 25);
		mutex_unlock(&pmu->mask_lock);
		if (ret < 0)
			return ret;
		s->trace.candidate = ret > 0;
		late = mt6360_meter_deadline(s, 0, ret ? "after_report" : "after_poll");
		if (late)
			return late;
		if (ret)
			return 0;
	}
	return mt6360_meter_timeout(s, s->lagged ? "report" : "no_done",
				     "polls", "poll_limit");
}

/* Check ownership before every rollback, including a retry after a lost
 * write acknowledgement. Never stop another channel or override a new
 * selector. Only two control bytes are writable by the meter.
 */
static int mt6360_meter_restore(struct mt6360_pmu *pmu,
				 struct mt6360_meter_reading *s, bool armed)
{
	struct mt6360_meter_state v;
	int ret;

	ret = mt6360_meter_state(pmu, s, &v);
	if (ret)
		return ret;
	if (s->confirmed && !s->stopping &&
	    !memcmp(v.ctrl, s->idle.ctrl, sizeof(v.ctrl)))
		return mt6360_meter_error(s, "unstable", -EBUSY);
	if (memcmp(v.ctrl, s->idle.ctrl, sizeof(v.ctrl))) {
		/* After a successful pause we no longer own an active
		 * channel, even if a new owner selected the very same one.
		 */
		if (!armed || s->held_idle)
			return mt6360_meter_error(s, "unstable", -EBUSY);
		ret = mt6360_meter_active(s, &v);
		if (ret)
			return ret;
		s->confirmed = true;
		s->stopping = true;
		ret = mt6360_block_write(pmu, MT6360_ADC_CTRL, 2, s->idle.ctrl);
		if (ret)
			return mt6360_meter_error(s, "io", ret);
		ret = mt6360_meter_state(pmu, s, &v);
		if (ret)
			return ret;
		if (memcmp(v.ctrl, s->idle.ctrl, sizeof(v.ctrl)))
			return mt6360_meter_error(s, "unstable", -EIO);
	}
	if ((v.report & MT6360_ADC_PREF) != s->select) {
		if (!s->selected || (v.report >> 4) != s->channel)
			return mt6360_meter_error(s, "selector", -EBUSY);
		ret = mt6360_meter_select(pmu, s, true);
		if (ret)
			return ret;
		ret = mt6360_meter_state(pmu, s, &v);
		if (ret)
			return ret;
		if (memcmp(v.ctrl, s->idle.ctrl, sizeof(v.ctrl)) ||
		    (v.report & MT6360_ADC_PREF) != s->select)
			return mt6360_meter_error(s, "unstable", -EIO);
	}
	if (!armed || !v.done)
		return 0;
	if (s->inherited && v.report == s->idle.report)
		return 0;
	return mt6360_meter_ack(pmu, s, &v, false);
}

static int mt6360_meter_channel(struct mt6360_pmu *pmu,
				 struct mt6360_meter_reading *s, u16 *result)
{
	struct mt6360_meter_state v;
	int ret, cleanup;
	bool armed = false;
	u8 verify[2];

	memset(&s->trace, 0, sizeof(s->trace));
	s->trace.entered_ns = ktime_get_boot_ns();
	s->armed_ns = 0;
	s->fenced = false;
	s->pause_stage = NULL;
	s->stage = "idle";
	mutex_lock(&pmu->mask_lock);
	ret = mt6360_meter_idle(pmu, s);
	if (ret)
		goto out;

	s->stage = "select";
	ret = mt6360_meter_select(pmu, s, false);
	if (ret) {
		if (!s->selected)
			goto out;
		goto restore;
	}
	ret = mt6360_meter_state(pmu, s, &v);
	if (ret)
		goto restore;
	if (memcmp(v.ctrl, s->idle.ctrl, sizeof(v.ctrl)) ||
	    (v.report >> 4) != s->channel ||
	    ((v.report ^ s->idle.report) & MT6360_ADC_TAG) ||
	    (v.done != s->idle.done && !s->tail_expected)) {
		ret = mt6360_meter_error(s, "unstable", -EBUSY);
		goto restore;
	}

	if (v.done && s->tail_expected) {
		/* The old conversion finished between selection and arm.
		 * No channels are active yet. Require the same quiet guard.
		 */
		ret = mt6360_meter_settle(pmu, s, &v);
		if (ret)
			goto restore;
		s->inherited = true;
	}

	if (ktime_get_boot_ns() - s->start_ns >=
	    MT6360_ADC_TOTAL_MS * NSEC_PER_MSEC) {
		ret = mt6360_meter_timeout(s, "deadline", "total", "start");
		goto restore;
	}
	s->stage = "start";
	armed = true;
	ret = mt6360_block_write(pmu, MT6360_ADC_CTRL, sizeof(s->active),
				 s->active);
	if (ret)
		goto restore;
	s->armed_ns = ktime_get_boot_ns();
	ret = mt6360_block_read(pmu, MT6360_ADC_CTRL, sizeof(verify), verify);
	if (ret || memcmp(s->active, verify, sizeof(verify))) {
		ret = ret ?: -EIO;
		goto restore;
	}
	s->confirmed = true;
	s->stage = "conversion";
	mutex_unlock(&pmu->mask_lock);
	ret = mt6360_meter_wait(pmu, s, result);
	mutex_lock(&pmu->mask_lock);
restore:
	if (ret && !s->detail)
		mt6360_meter_error(s, "io", ret);
	cleanup = mt6360_meter_restore(pmu, s, armed);
	if (cleanup) {
		if (!ret)
			s->trace.at = "restore";
		/* Retry cleanup only. Preserve the first error even if a
		 * second read establishes that restoration succeeded.
		 */
		s->cleanup = cleanup;
		if (mt6360_meter_restore(pmu, s, armed))
			pmu->meter_blocked = true;
		s->stage = "restore";
		ret = ret ?: cleanup;
	}
out:
	mutex_unlock(&pmu->mask_lock);
	if (ret)
		return ret;
	s->stage = "source";
	ret = mt6360_meter_source(pmu, s);
	if (ret)
		return mt6360_meter_error(s, "source", ret);
	/* Retain only channel provenance. Never reuse a measured value. */
	memcpy(pmu->meter_tail_ctrl, s->idle.ctrl, sizeof(s->idle.ctrl));
	pmu->meter_tail_report = s->select | s->channel;
	pmu->meter_tail_epoch = s->epoch;
	return 0;
}

/* Image +5bd48..5be08. Preserve signed division toward zero. */
static int mt6360_meter_temp(u16 raw)
{
	return ((int)raw * 105 - 8000) / 100;
}

static int mt6360_meter_ibus(u16 raw, int aicr)
{
	return raw * ((aicr & 0xf8) < 0x18 ? 1900 : 2500);
}

static int mt6360_meter_sample(struct mt6360_pmu *pmu,
				struct mt6360_meter_reading *s)
{
	int ret;

	s->stage = "identity";
	ret = mt6360_pmu_reg_read(pmu, MT6360_PMU_DEV_INFO);
	if (ret < 0 || ret != 0x53)
		return ret < 0 ? ret : -ENODEV;
	s->stage = "source";
	s->epoch = atomic_read(&pmu->cable_epoch);
	ret = mt6360_meter_source(pmu, s);
	if (ret)
		return ret;
	s->channel = MT6360_ADC_DIE;
	ret = mt6360_meter_channel(pmu, s, &s->raw_die);
	if (ret)
		return ret;
	/* +870780..8707f8 retries/reuses a previous temperature at 120 C.
	 * This diagnostic cannot claim a fresh result in that case.
	 */
	if (!s->raw_die || mt6360_meter_temp(s->raw_die) >= 120) {
		s->stage = "die-range";
		return mt6360_meter_error(s, s->stage, -ERANGE);
	}
	s->die_ms = mt6360_meter_ms(ktime_get_boot_ns(), s->trace.entered_ns);
	if (s->pause_stage)
		s->prev_pauses |= BIT(0);
	s->channel = MT6360_ADC_VBUS;
	ret = mt6360_meter_channel(pmu, s, &s->raw_vbus);
	if (ret)
		return ret;
	if (s->online && !s->raw_vbus) {
		s->stage = "vbus-range";
		return mt6360_meter_error(s, s->stage, -ERANGE);
	}
	s->vbus_ms = mt6360_meter_ms(ktime_get_boot_ns(), s->trace.entered_ns);
	if (s->pause_stage)
		s->prev_pauses |= BIT(1);
	s->channel = MT6360_ADC_IBUS;
	return mt6360_meter_channel(pmu, s, &s->raw_ibus);
}

/* Hold the verified DT child for this request only. A populated IIO
 * driver owns the converter even before it asks for its interrupt.
 */
static int mt6360_meter_borrow(struct mt6360_pmu *pmu,
				struct mt6360_meter_reading *s)
{
	struct device_node *chg = pmu->chg ? pmu->chg->dev.of_node : NULL;
	int ret;

	s->stage = "identity";
	if (!chg || !chg->parent)
		return -ENODEV;
	s->adc = of_get_child_by_name(chg->parent, "adc");
	if (!s->adc)
		return -ENODEV;
	if (s->adc->parent != chg->parent ||
	    !of_device_is_compatible(s->adc, "mediatek,mt6360_pmu_adc"))
		ret = -ENODEV;
	else
		ret = mt6360_meter_sample(pmu, s);
	of_node_put(s->adc);
	s->adc = NULL;
	return ret;
}

static int mt6360_meter_capture(struct mt6360_pmu *pmu,
				struct mt6360_meter_reading *s,
				unsigned int *elapsed, bool *blocked)
{
	struct device *parent = &pmu->client->dev;
	u64 finished;
	int ret;

	if (!mutex_trylock(&pmu->meter_lock))
		return -EBUSY;
	s->start_ns = ktime_get_boot_ns();
	if (pmu->meter_blocked) {
		s->stage = "blocked";
		ret = -EIO;
	} else if (pmu->meter_suspended) {
		ret = -EBUSY;
	} else {
		pm_stay_awake(parent);
		ret = pm_runtime_get_sync(parent);
		if (ret < 0) {
			pm_runtime_put_noidle(parent);
		} else {
			ret = mt6360_meter_borrow(pmu, s);
			if (ret && !s->failure_ns)
				s->failure_ns = ktime_get_boot_ns();
			mutex_lock(&pmu->mask_lock);
			pmu->meter_reserved = false;
			mutex_unlock(&pmu->mask_lock);
			pm_runtime_put(parent);
		}
		pm_relax(parent);
	}
	finished = ktime_get_boot_ns();
	*elapsed = div_u64(finished - s->start_ns, NSEC_PER_MSEC);
	*blocked = pmu->meter_blocked;
	mutex_unlock(&pmu->meter_lock);
	if (!ret && *elapsed >= MT6360_ADC_TOTAL_MS) {
		s->stage = "deadline";
		ret = mt6360_meter_timeout(s, "deadline", "total", "finish");
		s->failure_ns = finished;
	}
	if (ret && !s->failure_ns)
		s->failure_ns = finished;
	return ret;
}

static ssize_t usb_meter_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct mt6360_meter_reading s = {
		.stage = "pm", .online = -1, .manual = true,
	};
	struct mt6360_pmu *pmu;
	struct device *parent;
	unsigned int elapsed;
	bool blocked;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	parent = dev->parent;
	pmu = dev_get_drvdata(parent);
	if (!pmu)
		return -ENODEV;
	ret = mt6360_meter_capture(pmu, &s, &elapsed, &blocked);
	if (ret == -EBUSY && !s.start_ns)
		return ret;
	if (ret) {
		const struct mt6360_meter_trace *t = &s.trace;
		const char *timeout = t->timeout ?: (ret == -ETIMEDOUT ? "external" : "none");

		/* One row must fit the 512-byte Alpine reader. A timed-out
		 * candidate cannot contribute a raw code or a measured value.
		 */
		return scnprintf(buf, PAGE_SIZE,
				 "stage=%s error=%d blocked=%u channel=%u elapsed_ms=%u "
				 "detail=%s cleanup=%d timeout=%s at=%s "
				 "polls=%u ready=%u tagged=%u matched=%u fenced=%u candidate=%u "
				 "prev_pauses=%u retry=%s die_ms=%u vbus_ms=%u fail_ms=%u "
				 "phase_ms=%u armed_ms=%u guard_ms=%u first_ms=%u ack_ms=%u pause=%s\n",
				 s.stage, ret, blocked, s.channel, elapsed,
				 s.detail ?: s.stage, s.cleanup, timeout, t->at ?: s.stage,
				 t->polls, t->ready, t->tagged, t->matched, s.fenced, t->candidate,
				 s.prev_pauses, t->retry ?: "none", s.die_ms, s.vbus_ms,
				 mt6360_meter_ms(s.failure_ns, s.start_ns),
				 mt6360_meter_ms(s.failure_ns, t->entered_ns),
				 mt6360_meter_ms(s.failure_ns, s.armed_ns),
				 t->guard_ms, t->first_ms, t->ack_ms, s.pause_stage ?: "none");
	}

	return scnprintf(buf, PAGE_SIZE,
			 "stage=ok error=0 blocked=0 die_c=%d vbus_uv=%u ibus_ua=%d raw_die=%u raw_vbus=%u raw_ibus=%u elapsed_ms=%u online=%d\n",
			 mt6360_meter_temp(s.raw_die), s.raw_vbus * 6250U,
			 mt6360_meter_ibus(s.raw_ibus, s.aicr), s.raw_die,
			 s.raw_vbus, s.raw_ibus, elapsed, s.online);
}
static struct device_attribute dev_attr_usb_meter =
	__ATTR_RO_MODE(usb_meter, 0400);

static void mt6360_meter_register(struct mt6360_pmu *pmu,
				   struct device_node *np, int rev)
{
	int ret;

	if (!mt6360_meter_board(pmu, np, rev))
		return;
	ret = device_create_file(&pmu->chg->dev, &dev_attr_usb_meter);
	if (ret)
		dev_warn(&pmu->client->dev, "USB meter unavailable: %d\n", ret);
	else
		pmu->meter_attr = true;
}

/* Gate the interrupt indicator while changing masks and clearing events.
 * FAULTB occupies all of bank 11 and bit 7 of bank 12.
 */
static int mt6360_pmu_irq_maskall(struct mt6360_pmu *pmu)
{
	u8 faultb[2], events[MT6360_PMU_IRQ_BANKS];
	int ret, ungate;

	memset(pmu->masks, 0xff, sizeof(pmu->masks));
	ret = mt6360_pmu_reg_write(pmu, MT6360_PMU_IND_MASK, 0xff);
	if (ret)
		return ret;
	ret = mt6360_block_read(pmu, MT6360_PMU_FAULTB_MASK, sizeof(faultb),
				faultb);
	if (ret)
		goto out;
	pmu->masks[MT6360_PMU_FAULTB_BANK] = faultb[0];
	pmu->masks[MT6360_PMU_FAULTB_BANK + 1] = faultb[1] | GENMASK(6, 0);
	ret = mt6360_block_write(pmu, MT6360_PMU_IRQ_MASK, sizeof(pmu->masks),
				 pmu->masks);
	if (ret)
		goto out;
	ret = mt6360_block_read(pmu, MT6360_PMU_IRQ_STATUS, sizeof(events),
				events);
	if (ret)
		goto out;
	ret = mt6360_block_write(pmu, MT6360_PMU_IRQ_STATUS, sizeof(events),
				 events);
out:
	ungate = mt6360_pmu_reg_write(pmu, MT6360_PMU_IND_MASK, 0);
	return ret ?: ungate;
}

static void mt6360_pmu_irq_bus_lock(struct irq_data *d)
{
	struct mt6360_pmu *pmu = irq_data_get_irq_chip_data(d);

	mutex_lock(&pmu->mask_lock);
	if (mt6360_pmu_reg_write(pmu, MT6360_PMU_IND_MASK, 0xff))
		dev_err(&pmu->client->dev, "failed to mask PMU indicator\n");
}

static void mt6360_pmu_irq_enable(struct irq_data *d)
{
	struct mt6360_pmu *pmu = irq_data_get_irq_chip_data(d);

	pmu->masks[d->hwirq >> 3] &= ~BIT(d->hwirq & 7);
}

static void mt6360_pmu_irq_disable(struct irq_data *d)
{
	struct mt6360_pmu *pmu = irq_data_get_irq_chip_data(d);

	pmu->masks[d->hwirq >> 3] |= BIT(d->hwirq & 7);
}

static void mt6360_pmu_irq_bus_sync_unlock(struct irq_data *d)
{
	struct mt6360_pmu *pmu = irq_data_get_irq_chip_data(d);
	struct device *dev = &pmu->client->dev;
	unsigned int bank = d->hwirq >> 3;

	if (mt6360_pmu_reg_write(pmu, MT6360_PMU_IRQ_STATUS + bank,
				 BIT(d->hwirq & 7)))
		dev_err(dev, "failed to clear PMU IRQ %lu\n", d->hwirq);
	if (mt6360_pmu_reg_write(pmu, MT6360_PMU_IRQ_MASK + bank,
				 pmu->masks[bank]))
		dev_err(dev, "failed to update PMU IRQ mask %u\n", bank);
	if (mt6360_pmu_reg_write(pmu, MT6360_PMU_IND_MASK, 0))
		dev_err(dev, "failed to unmask PMU indicator\n");
	mutex_unlock(&pmu->mask_lock);
}

static struct irq_chip mt6360_pmu_irq_chip = {
	.name = "mt6360_pmu_irqs",
	.irq_enable = mt6360_pmu_irq_enable,
	.irq_disable = mt6360_pmu_irq_disable,
	.irq_bus_lock = mt6360_pmu_irq_bus_lock,
	.irq_bus_sync_unlock = mt6360_pmu_irq_bus_sync_unlock,
};

static int mt6360_pmu_irq_domain_map(struct irq_domain *domain,
				     unsigned int virq, irq_hw_number_t hwirq)
{
	struct mt6360_pmu *pmu = domain->host_data;

	if (hwirq >= MT6360_PMU_IRQ_COUNT)
		return -EINVAL;
	if (hwirq == MT6360_ADC_DONE) {
		/* irq_domain_associate() publishes the reverse map only
		 * after .map succeeds. Close that gap for this one IRQ.
		 */
		mutex_lock(&pmu->mask_lock);
		if (pmu->meter_reserved) {
			mutex_unlock(&pmu->mask_lock);
			return -EBUSY;
		}
		pmu->meter_irq_mapped = true;
		pmu->meter_used = true;
		pmu->meter_tail_report = 0;
		mutex_unlock(&pmu->mask_lock);
	}
	irq_set_chip_data(virq, pmu);
	irq_set_chip_and_handler(virq, &mt6360_pmu_irq_chip, handle_simple_irq);
	irq_set_nested_thread(virq, true);
	irq_set_parent(virq, pmu->irq);
	irq_set_noprobe(virq);
	return 0;
}

static void mt6360_pmu_irq_domain_unmap(struct irq_domain *domain,
					unsigned int virq)
{
	struct mt6360_pmu *pmu = domain->host_data;
	struct irq_data *d = irq_get_irq_data(virq);

	irq_set_chip_and_handler(virq, NULL, NULL);
	irq_set_chip_data(virq, NULL);
	if (d && irqd_to_hwirq(d) == MT6360_ADC_DONE) {
		mutex_lock(&pmu->mask_lock);
		pmu->meter_irq_mapped = false;
		mutex_unlock(&pmu->mask_lock);
	}
}

static const struct irq_domain_ops mt6360_pmu_irq_domain_ops = {
	.map = mt6360_pmu_irq_domain_map,
	.unmap = mt6360_pmu_irq_domain_unmap,
	.xlate = irq_domain_xlate_onetwocell,
};

/* Called by the IRQ thread, or once during resume for a deferred edge. */
static int mt6360_pmu_dispatch(struct mt6360_pmu *pmu)
{
	struct device *dev = &pmu->client->dev;
	u8 pending[MT6360_PMU_IRQ_BANKS], masks[MT6360_PMU_IRQ_BANKS];
	unsigned int bank, bit, virq;
	int ret;

	mutex_lock(&pmu->mask_lock);
	ret = mt6360_block_read(pmu, MT6360_PMU_IRQ_STATUS, sizeof(pending),
				pending);
	memcpy(masks, pmu->masks, sizeof(masks));
	if (!ret && ((pending[MT6360_PMU_ATTACHI / 8] &
		     BIT(MT6360_PMU_ATTACHI % 8)) ||
		    (pending[MT6360_PMU_CHRDET_EXT / 8] &
		     BIT(MT6360_PMU_CHRDET_EXT % 8))))
		atomic_inc(&pmu->cable_epoch);
	mutex_unlock(&pmu->mask_lock);
	if (ret)
		goto out;

	/* Leave FAULTB handling to its owner. Never acknowledge masked bits. */
	masks[MT6360_PMU_FAULTB_BANK] = 0xff;
	masks[MT6360_PMU_FAULTB_BANK + 1] |= BIT(7);
	for (bank = 0; bank < ARRAY_SIZE(pending); bank++) {
		pending[bank] &= ~masks[bank];
		for (bit = 0; bit < 8; bit++) {
			if (!(pending[bank] & BIT(bit)))
				continue;
			virq = irq_find_mapping(pmu->domain, bank * 8 + bit);
			if (virq)
				handle_nested_irq(virq);
			else
				dev_warn_ratelimited(dev, "unmapped PMU IRQ %u\n",
						     bank * 8 + bit);
		}
	}
	/* The parent IRQ thread can follow a resume replay of the same
	 * assertion. A second, empty pass has no latches to acknowledge.
	 */
	if (!memchr_inv(pending, 0, sizeof(pending)))
		return 0;
	ret = mt6360_block_write(pmu, MT6360_PMU_IRQ_STATUS, sizeof(pending),
				 pending);
	if (!ret)
		ret = mt6360_pmu_reg_update_bits(pmu, MT6360_PMU_IRQ_CTRL,
						 MT6360_PMU_IRQ_RETRIGGER,
						 MT6360_PMU_IRQ_RETRIGGER);
out:
	if (ret)
		dev_err_ratelimited(dev, "PMU interrupt I/O failed: %d\n", ret);
	return ret;
}

static irqreturn_t mt6360_pmu_irq_entry(int irq, void *data)
{
	struct mt6360_pmu *pmu = data;

	/* Cover the window between the device callback and genirq arming
	 * IRQD_WAKEUP_ARMED, even without a userspace wakeup_count write.
	 */
	WRITE_ONCE(pmu->irq_edges, pmu->irq_edges + 1);
	if (READ_ONCE(pmu->sleeping)) {
		WRITE_ONCE(pmu->early_edges, pmu->early_edges + 1);
		pm_wakeup_hard_event(&pmu->client->dev);
	}
	return IRQ_WAKE_THREAD;
}

static irqreturn_t mt6360_pmu_irq_handler(int irq, void *data)
{
	struct mt6360_pmu *pmu = data;
	struct device *dev = &pmu->client->dev;
	int ret;

	mutex_lock(&pmu->irq_lock);
	if (pmu->sleeping) {
		/* GPIO4 is active low. Leave all PMU latches intact until
		 * I2C5 is available again. The line need not fall twice.
		 */
		WRITE_ONCE(pmu->deferred, true);
		pm_wakeup_hard_event(dev);
	} else {
		ret = pm_runtime_get_sync(dev);
		if (ret < 0) {
			pm_runtime_put_noidle(dev);
		} else {
			ret = mt6360_pmu_dispatch(pmu);
			pm_runtime_put(dev);
		}
		WRITE_ONCE(pmu->deferred, !!ret);
	}
	mutex_unlock(&pmu->irq_lock);
	return IRQ_HANDLED;
}

static void mt6360_pmu_remove_domain(struct mt6360_pmu *pmu)
{
	unsigned int i, virq;

	for (i = 0; i < MT6360_PMU_IRQ_COUNT; i++) {
		virq = irq_find_mapping(pmu->domain, i);
		if (virq)
			irq_dispose_mapping(virq);
	}
	irq_domain_remove(pmu->domain);
}

static int mt6360_pmu_irq_register(struct mt6360_pmu *pmu,
				   struct device_node *np)
{
	struct device *dev = &pmu->client->dev;
	struct irq_data *line;
	const char *label;
	u32 num;
	int gpio, ret;

	gpio = of_get_named_gpio(np, "mt6360,intr_gpio", 0);
	if (gpio < 0)
		return gpio;
	ret = mt6360_pmu_irq_maskall(pmu);
	if (ret)
		return ret;

	label = devm_kasprintf(dev, GFP_KERNEL, "%s.irq", dev_name(dev));
	if (!label)
		return -ENOMEM;
	ret = devm_gpio_request_one(dev, gpio, GPIOF_IN, label);
	if (ret)
		return ret;
	pmu->irq = gpio_to_irq(gpio);
	if (pmu->irq < 0)
		return pmu->irq;
	pmu->gpio = gpio;
	line = irq_get_irq_data(pmu->irq);
	pmu->wake_wired = line && irqd_to_hwirq(line) == 4 &&
		pmu->client->addr == 0x34 && pmu->client->adapter->nr == 5 &&
		!of_property_read_u32(np, "mt6360,intr_gpio_num", &num) &&
		num == 4;

	pmu->domain = irq_domain_add_linear(np, MT6360_PMU_IRQ_COUNT,
					    &mt6360_pmu_irq_domain_ops, pmu);
	if (!pmu->domain)
		return -ENOMEM;
	ret = devm_request_threaded_irq(dev, pmu->irq, mt6360_pmu_irq_entry,
					mt6360_pmu_irq_handler,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					dev_name(dev), pmu);
	if (ret) {
		mt6360_pmu_remove_domain(pmu);
		return ret;
	}
	device_init_wakeup(dev, true);
	return 0;
}

static void mt6360_pmu_irq_unregister(struct mt6360_pmu *pmu)
{
	struct device *dev = &pmu->client->dev;

	if (pmu->irq_wake)
		disable_irq_wake(pmu->irq);
	devm_free_irq(dev, pmu->irq, pmu);
	mt6360_pmu_remove_domain(pmu);
	device_init_wakeup(dev, false);
	mt6360_pmu_irq_maskall(pmu);
}

static struct device_node *mt6360_pmu_node(struct device_node *client_np)
{
	struct device_node *bus, *np;

	if (!client_np)
		return NULL;
	if (of_property_read_bool(client_np, "interrupt-controller"))
		return of_node_get(client_np);
	bus = of_get_parent(client_np);
	if (!bus)
		return NULL;
	np = of_get_child_by_name(bus, "mt6360_pmu_dts");
	of_node_put(bus);
	return np;
}

static int mt6360_pmu_subdev_register(struct mt6360_pmu *pmu,
				      struct device_node *np)
{
	struct device_node *child;

	if (!IS_ENABLED(CONFIG_MT6360_PMU_CHARGER_TYPE_DETECT))
		return 0;
	for_each_available_child_of_node(np, child) {
		if (!of_device_is_compatible(child, "mediatek,mt6360_pmu_chg"))
			continue;
		/* of_device_alloc maps the named IRQ resources in our domain. */
		pmu->chg = of_platform_device_create(child, "mt6360_pmu_chg",
						     &pmu->client->dev);
		of_node_put(child);
		return pmu->chg ? 0 : -ENODEV;
	}
	return -ENODEV;
}

static int mt6360_pmu_i2c_probe(struct i2c_client *client,
				const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct device_node *np;
	struct mt6360_pmu *pmu;
	u32 int_ret = 0;
	int rev, ret;

	rev = i2c_smbus_read_byte_data(client, MT6360_PMU_DEV_INFO);
	if (rev < 0)
		return rev;
	if ((rev & MT6360_PMU_VENDOR_MASK) != MT6360_PMU_VENDOR_ID)
		return -ENODEV;

	np = mt6360_pmu_node(dev->of_node);
	if (!of_device_is_available(np) ||
	    !of_property_read_bool(np, "interrupt-controller")) {
		of_node_put(np);
		return -ENODEV;
	}
	pmu = devm_kzalloc(dev, sizeof(*pmu), GFP_KERNEL);
	if (!pmu) {
		ret = -ENOMEM;
		goto put_node;
	}
	pmu->client = client;
	mutex_init(&pmu->io_lock);
	mutex_init(&pmu->mask_lock);
	mutex_init(&pmu->meter_lock);
	mutex_init(&pmu->irq_lock);
	atomic_set(&pmu->cable_epoch, 0);
	i2c_set_clientdata(client, pmu);
	pm_runtime_set_active(dev);

	of_property_read_u32(np, "int_ret", &int_ret);
	ret = mt6360_pmu_reg_update_bits(pmu, MT6360_PMU_IRQ_CTRL,
					  MT6360_PMU_INT_RET, int_ret);
	if (ret)
		goto inactive;
	pm_runtime_enable(dev);
	ret = mt6360_pmu_irq_register(pmu, np);
	if (ret)
		goto disable_pm;
	ret = mt6360_pmu_subdev_register(pmu, np);
	if (ret)
		goto free_irq;
	mt6360_meter_register(pmu, np, rev);
	dev_info(dev, "MT6360 PMU revision %x, IRQ %d\n", rev & 0xf, pmu->irq);
	of_node_put(np);
	return 0;

free_irq:
	mt6360_pmu_irq_unregister(pmu);
disable_pm:
	pm_runtime_disable(dev);
inactive:
	pm_runtime_set_suspended(dev);
put_node:
	of_node_put(np);
	return ret;
}

static int mt6360_pmu_i2c_remove(struct i2c_client *client)
{
	struct mt6360_pmu *pmu = i2c_get_clientdata(client);

	/* Drain an in-flight sysfs read before releasing the child or IRQ. */
	if (pmu->meter_attr)
		device_remove_file(&pmu->chg->dev, &dev_attr_usb_meter);
	if (pmu->chg)
		of_platform_device_destroy(&pmu->chg->dev, NULL);
	mt6360_pmu_irq_unregister(pmu);
	pm_runtime_disable(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	return 0;
}

ssize_t mt6360_pmu_sleep_state(struct mt6360_pmu *pmu, char *buf)
{
	struct irq_data *line = irq_get_irq_data(pmu->irq);
	bool wake = pmu->wake_wired && device_may_wakeup(&pmu->client->dev) &&
		    line && !irqd_irq_disabled(line);

	return scnprintf(buf, PAGE_SIZE,
			 "irq=%d hwirq=%d wake=%u armed=%u sleeping=%u entries=%u resumes=%u edges=%u early=%u last_error=%d\n",
			 pmu->irq, line ? (int)irqd_to_hwirq(line) : -1, wake,
			 READ_ONCE(pmu->irq_wake), READ_ONCE(pmu->sleeping),
			 READ_ONCE(pmu->sleep_entries), READ_ONCE(pmu->sleep_resumes),
			 READ_ONCE(pmu->irq_edges), READ_ONCE(pmu->early_edges),
			 READ_ONCE(pmu->sleep_error));
}

int mt6360_pmu_suspend_ready(struct mt6360_pmu *pmu)
{
	struct irq_data *line;
	int level;

	if (!pmu || !pmu->wake_wired || !device_may_wakeup(&pmu->client->dev))
		return -ENODEV;
	line = irq_get_irq_data(pmu->irq);
	if (!line || irqd_irq_disabled(line))
		return -EIO;
	if (READ_ONCE(pmu->masks[MT6360_PMU_TREG / 8]) &
	    BIT(MT6360_PMU_TREG % 8))
		return -ENODEV;
	if (READ_ONCE(pmu->sleeping) || READ_ONCE(pmu->deferred))
		return -EBUSY;
	level = gpio_get_value_cansleep(pmu->gpio);
	return level < 0 ? level : level ? 0 : -EBUSY;
}

/*
 * Check the real mask and level while the bus is live. In particular
 * do not read 0x11 (watchdog service), the event banks, or any ADC.
 * No stale diagnostic snapshot is required to enter sleep on battery.
 */
static int mt6360_pmu_sleep_levels(struct mt6360_pmu *pmu)
{
	static const u8 events[] = {
		MT6360_PMU_TREG, MT6360_PMU_WDTMRI,
		MT6360_PMU_ATTACHI, MT6360_PMU_CHRDET_EXT,
	};
	static const struct {
		u8 addr;
		u8 mask;
	} reject[] = {
		{ MT6360_ADC_CHRDET, MT6360_ADC_CHRDET_BIT },
		{ 0x22, BIT(7) },		/* USBCHGEN */
		{ 0xe0, BIT(4) },		/* charger thermal regulation */
		{ 0xe1, BIT(1) | GENMASK(7, 4) },
		{ 0xe3, BIT(3) },		/* safety timer */
	};
	unsigned int i;
	int value;

	value = mt6360_pmu_reg_read(pmu, MT6360_PMU_IND_MASK);
	if (value)
		return value < 0 ? value : -EIO;
	for (i = 0; i < ARRAY_SIZE(events); i++) {
		u8 bank = events[i] / 8;
		u8 bit = BIT(events[i] % 8);

		value = mt6360_pmu_reg_read(pmu, MT6360_PMU_IRQ_MASK + bank);
		if (value < 0)
			return value;
		if ((value | pmu->masks[bank]) & bit)
			return -EIO;
	}
	for (i = 0; i < ARRAY_SIZE(reject); i++) {
		value = mt6360_pmu_reg_read(pmu, reject[i].addr);
		if (value < 0)
			return value;
		if (value & reject[i].mask)
			return -EBUSY;
	}
	value = mt6360_pmu_reg_read(pmu, 0x4a);
	if (value < 0 || (value >> 6) == 3)
		return value < 0 ? value : -EIO;
	value = gpio_get_value_cansleep(pmu->gpio);
	return value < 0 ? value : value ? 0 : -EBUSY;
}

static int mt6360_pmu_disarm(struct mt6360_pmu *pmu)
{
	int ret;

	if (!pmu->irq_wake)
		return 0;
	ret = disable_irq_wake(pmu->irq);
	if (!ret)
		WRITE_ONCE(pmu->irq_wake, false);
	return ret;
}

static int __maybe_unused mt6360_pmu_i2c_suspend(struct device *dev)
{
	struct mt6360_pmu *pmu = dev_get_drvdata(dev);
	int ret;

	if (!mutex_trylock(&pmu->irq_lock)) {
		WRITE_ONCE(pmu->sleep_error, -EBUSY);
		return -EBUSY;
	}
	ret = IS_ENABLED(CONFIG_BL8000_SYSTEM_SLEEP) ?
		mt6360_pmu_suspend_ready(pmu) : 0;
	if (ret)
		goto out;
	if (!mutex_trylock(&pmu->meter_lock)) {
		ret = -EBUSY;
		goto out;
	}
	/* Image +869718 arms GPIO4. Keeping the line enabled here closes
	 * the gap before mtk_eint_do_suspend() installs the wake mask.
	 * Only IRQ dispatch is deferred, including on an aborted suspend.
	 */
	WRITE_ONCE(pmu->sleeping, true);
	if (device_may_wakeup(dev) && !pmu->irq_wake) {
		ret = enable_irq_wake(pmu->irq);
		if (!ret)
			WRITE_ONCE(pmu->irq_wake, true);
	}
	if (!ret && IS_ENABLED(CONFIG_BL8000_SYSTEM_SLEEP)) {
		mutex_lock(&pmu->mask_lock);
		ret = mt6360_pmu_sleep_levels(pmu);
		mutex_unlock(&pmu->mask_lock);
	}
	if (ret) {
		if (mt6360_pmu_disarm(pmu))
			dev_err(dev, "could not disarm PMU wake\n");
		WRITE_ONCE(pmu->sleeping, false);
	} else {
		pmu->meter_suspended = true;
		WRITE_ONCE(pmu->sleep_entries, pmu->sleep_entries + 1);
	}
	mutex_unlock(&pmu->meter_lock);
out:
	WRITE_ONCE(pmu->sleep_error, ret);
	mutex_unlock(&pmu->irq_lock);
	return ret;
}

static int __maybe_unused mt6360_pmu_i2c_resume(struct device *dev)
{
	struct mt6360_pmu *pmu = dev_get_drvdata(dev);
	int level, ret, err = 0;

	mutex_lock(&pmu->irq_lock);
	ret = mt6360_pmu_disarm(pmu);
	level = gpio_get_value_cansleep(pmu->gpio);
	if (pmu->deferred || level == 0) {
		err = mt6360_pmu_dispatch(pmu);
		WRITE_ONCE(pmu->deferred, !!err);
	}
	WRITE_ONCE(pmu->sleeping, false);
	mutex_lock(&pmu->meter_lock);
	pmu->meter_suspended = false;
	mutex_unlock(&pmu->meter_lock);
	ret = ret ?: err ?: (level < 0 ? level : 0);
	WRITE_ONCE(pmu->sleep_resumes, pmu->sleep_resumes + 1);
	WRITE_ONCE(pmu->sleep_error, ret);
	mutex_unlock(&pmu->irq_lock);
	return ret;
}

static SIMPLE_DEV_PM_OPS(mt6360_pmu_pm_ops, mt6360_pmu_i2c_suspend,
			 mt6360_pmu_i2c_resume);

#ifdef CONFIG_BL8000_POWER
/* The same bounded transaction as usb_meter. A second consumer may
 * never bypass board identity, ownership, restoration or freshness.
 */
int bl8000_input_snapshot(struct mt6360_pmu *pmu,
			   struct bl8000_input_reading *out)
{
	struct mt6360_meter_reading s = { .stage = "pm", .online = -1 };
	unsigned int elapsed;
	bool blocked;
	int ret;

	if (!pmu || !READ_ONCE(pmu->meter_attr))
		return -ENODEV;
	ret = mt6360_meter_capture(pmu, &s, &elapsed, &blocked);
	if (ret)
		return ret;
	if (blocked)
		return -EIO;
	out->vbus_uv = s.raw_vbus * 6250;
	out->ibus_ua = mt6360_meter_ibus(s.raw_ibus, s.aicr);
	out->die_c = mt6360_meter_temp(s.raw_die);
	out->online = s.online;
	out->epoch = (u32)s.epoch;
	return 0;
}

int bl8000_input_epoch(struct mt6360_pmu *pmu)
{
	return atomic_read(&pmu->cable_epoch);
}
#endif

static const struct of_device_id mt6360_pmu_of_id[] = {
	{ .compatible = "mediatek,mt6360_pmu" },
	{ .compatible = "mediatek,subpmic" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6360_pmu_of_id);

static const struct i2c_device_id mt6360_pmu_i2c_id[] = {
	{ "mt6360_pmu", 0 },
	{}
};
MODULE_DEVICE_TABLE(i2c, mt6360_pmu_i2c_id);

static struct i2c_driver mt6360_pmu_i2c_driver = {
	.driver = {
		.name = "mt6360_pmu",
		.of_match_table = mt6360_pmu_of_id,
		.pm = &mt6360_pmu_pm_ops,
	},
	.probe = mt6360_pmu_i2c_probe,
	.remove = mt6360_pmu_i2c_remove,
	.id_table = mt6360_pmu_i2c_id,
};
module_i2c_driver(mt6360_pmu_i2c_driver);

MODULE_DESCRIPTION("MT6360 PMU interrupt controller for MT6877");
MODULE_LICENSE("GPL v2");
