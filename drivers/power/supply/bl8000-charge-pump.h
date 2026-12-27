/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_CHARGE_PUMP_H
#define _BL8000_CHARGE_PUMP_H

/*
 * SC8541 field mapping and native operations from Image +d72388..d73ea8.
 * The read-only preflight never consumes the interrupt banks. We take
 * ownership of those event registers only in an explicit pump session.
 */
#define BP_DIV_CTRL		0x0f
#define BP_DIV_CHARGE		BIT(4)
#define BP_DIV_RESET		BIT(7)
#define BP_DIV_STAT		0x17
#define BP_DIV_SWITCHING	BIT(6)
#define BP_DIV_HIGH		BIT(4)
#define BP_DIV_LOW		BIT(3)
#define BP_DIV_ADC		0x23

struct bp_pump {
	bool armed, may_run;
	u32 irq;
	u8 irq5;
	int cleanup;
	int ov_bus_mv, ov_bat_mv, oc_bus_ma, oc_bat_ma;
};

static int bp_div_read(struct i2c_client *c, u8 reg, u8 *value)
{
	int ret = i2c_smbus_read_byte_data(c, reg);

	if (ret < 0)
		return ret;
	if (ret == 0xff)
		return -EIO;
	*value = ret;
	return 0;
}

/* +1aa4990 and +d7259c..d72830. Single register, no latch side effects. */
static int bp_div_settings(struct i2c_client *c, struct bp_reading *r)
{
	int ret;

	ret = bp_div_read(c, 0x00, &r->vbat_ovp);
	if (!ret)
		ret = bp_div_read(c, 0x01, &r->vbat_alarm);
	if (!ret)
		ret = bp_div_read(c, 0x02, &r->ibat_ocp);
	if (!ret)
		ret = bp_div_read(c, 0x03, &r->ibat_alarm);
	if (!ret)
		ret = bp_div_read(c, 0x05, &r->range);
	if (!ret)
		ret = bp_div_read(c, 0x06, &r->vbus_ovp);
	if (!ret)
		ret = bp_div_read(c, 0x07, &r->vbus_alarm);
	if (!ret)
		ret = bp_div_read(c, 0x08, &r->ibus_ocp);
	if (!ret)
		ret = bp_div_read(c, 0x0a, &r->div_temp);
	if (!ret)
		ret = bp_div_read(c, 0x10, &r->div_timer);
	if (!ret)
		ret = bp_div_read(c, 0x12, &r->vout);
	if (!ret)
		ret = bp_div_read(c, BP_DIV_CTRL, &r->div_ctrl);
	if (!ret)
		ret = bp_div_read(c, BP_DIV_STAT, &r->div_stat);
	return ret;
}

static int bp_div_snapshot(struct bp_reading *r)
{
	struct i2c_client *c = bl8000_divider_lock();
	int ret;

	if (IS_ERR(c))
		return PTR_ERR(c);
	ret = bp_div_settings(c, r);
	bl8000_divider_unlock(c);
	return ret;
}

#ifdef CONFIG_BL8000_POWER_LAB
/*
 * Never reset the device, issue a whole-register preset or disable
 * temperature, overcurrent, voltage or watchdog protection. Recheck
 * chip identity in bl8000_divider_lock() on every transaction.
 */
static int bp_div_field(struct i2c_client *c, u8 reg, u8 mask, u8 value)
{
	u8 actual, next;
	int ret;

	if (!i2c_check_functionality(c->adapter,
				     I2C_FUNC_SMBUS_WRITE_BYTE_DATA))
		return -EOPNOTSUPP;
	ret = bp_div_read(c, reg, &actual);
	if (ret)
		return ret;
	if (reg == BP_DIV_CTRL && (actual & BP_DIV_RESET))
		return -EBUSY;
	next = (actual & ~mask) | (value & mask);
	if (actual == next)
		return 0;
	ret = i2c_smbus_write_byte_data(c, reg, next);
	if (ret)
		return ret;
	ret = bp_div_read(c, reg, &actual);
	return ret ?: (actual == next ? 0 : -EIO);
}

/* adc_data +d733d0..d73424, high byte first. No global ADC reset. */
static int bp_div_adc_one(struct i2c_client *c, unsigned int channel, int *out)
{
	u8 pair[2];
	int ret;

	ret = i2c_smbus_read_i2c_block_data(c, 0x25 + 2 * channel,
					    sizeof(pair), pair);
	if (ret < 0)
		return ret;
	if (ret != sizeof(pair))
		return -EIO;
	ret = bp_div_adc(channel, (pair[0] << 8) | pair[1]);
	if (ret < 0)
		return ret;
	*out = ret;
	return 0;
}

/*
 * The 50 ms ADC wait holds no lock needed by emergency stop. Only
 * the current lease takes an ADC reading and the ADC selector is not
 * used to control power. Failure to confirm restoration blocks reuse.
 */
static int bp_div_acquire_adc(struct bp_reading *r, int *restore_error)
{
	struct i2c_client *c = bl8000_divider_lock();
	u8 orig, value;
	int ret, clean;

	if (IS_ERR(c))
		return PTR_ERR(c);
	if (!i2c_check_functionality(c->adapter,
				     I2C_FUNC_SMBUS_READ_I2C_BLOCK)) {
		ret = -EOPNOTSUPP;
		goto put;
	}
	ret = bp_div_read(c, BP_DIV_ADC, &orig);
	if (ret)
		goto put;
	if (orig & BIT(7)) {
		ret = -EBUSY;
		goto put;
	}
	ret = bp_div_field(c, BP_DIV_ADC, BIT(7), BIT(7));
	if (!ret) {
		bl8000_divider_unlock(c);
		msleep(50);
		c = bl8000_divider_lock();
		if (IS_ERR(c)) {
			*restore_error = PTR_ERR(c);
			return *restore_error;
		}
		ret = bp_div_read(c, BP_DIV_ADC, &value);
		if (!ret && value != (u8)(orig | BIT(7)))
			ret = -ESTALE;
		if (!ret)
			ret = bp_div_adc_one(c, 1, &r->div_vbus_mv);
		if (!ret)
			ret = bp_div_adc_one(c, 0, &r->div_ibus_ma);
		if (!ret)
			ret = bp_div_adc_one(c, 5, &r->div_vbat_mv);
		if (!ret)
			ret = bp_div_adc_one(c, 9, &r->div_die_c);
	}
	clean = bp_div_read(c, BP_DIV_ADC, &value);
	if (!clean && (value & ~BIT(7)) != orig)
		clean = -ESTALE;
	if (!clean && (value & BIT(7)))
		clean = bp_div_field(c, BP_DIV_ADC, BIT(7), 0);
	if (clean) {
		*restore_error = clean;
		ret = clean;
	}
	if (!ret)
		r->pump_adc = true;
put:
	bl8000_divider_unlock(c);
	return ret;
}

/* +1aa50c0, +d73520..d735dc. Read all event banks only after explicit
 * ownership, keep even the first failing event in the session record.
 */
static int bp_div_events(struct i2c_client *c, struct bp_pump *p, bool loaded)
{
	static const u8 fault[] = { 0xfb, 0xa4, 0xc0, 0x7f, 0x10 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(fault); i++) {
		int v = i2c_smbus_read_byte_data(c, 0x18 + i);

		if (v < 0)
			return v;
		if (i < 4)
			p->irq |= (u32)v << (i * 8);
		else
			p->irq5 |= v;
		if ((v & fault[i]) || (loaded && i == 4 && (v & BP_DIV_LOW)))
			return -EIO;
	}
	return 0;
}

static bool bp_div_match(const struct bp_pump *p, const struct bp_reading *r)
{
	/* +d73774..d73aac. We use the already active limits or make them
	 * stricter. Never write the disable bits or recalibrate current.
	 */
	return !bp_missing_protections(r) && !(r->vbus_ovp & BIT(7)) &&
	       !(r->div_ctrl & BP_DIV_RESET) &&
	       !(r->vout & GENMASK(1, 0)) &&
	       3840 + 10 * (r->vbat_ovp & 0x7f) == p->ov_bat_mv &&
	       7000 + 50 * (r->vbus_ovp & 0x7f) == p->ov_bus_mv &&
	       100 * (r->ibat_ocp & 0x7f) == p->oc_bat_ma &&
	       1000 + 250 * (r->ibus_ocp & 0x1f) == p->oc_bus_ma;
}

static int bp_div_tighten(struct i2c_client *c, u8 reg, u8 mask,
			  unsigned int code)
{
	u8 actual;
	int ret = bp_div_read(c, reg, &actual);

	if (ret)
		return ret;
	/* A preexisting lower threshold remains in force. */
	if (code > mask || (actual & BIT(7)) || code > (actual & mask))
		return -ERANGE;
	return bp_div_field(c, reg, mask, code);
}

/* Image +bb7d8..bba50 for one divider. No dual-charger programming.
 * Never raise an existing cutoff. The resulting lower thresholds remain
 * in force after the session; the DT reset script disables protections.
 */
static int bp_div_protect(struct bp_pump *p, const struct bp_reading *r,
			  unsigned int max_mv, unsigned int max_ma)
{
	struct bp_reading live = {};
	struct i2c_client *c;
	int ret, ov_bus, oc_bus, ov_bat, oc_bat, wire_mv;

	if (max_ma < BP_TA_MIN_MA || max_ma > BP_TA_MAX_MA ||
	    max_mv < BP_TA_MIN_MV || max_mv > BP_TA_MAX_MV ||
	    bp_missing_protections(r))
		return -EINVAL;

	wire_mv = (2 * max_ma * BP_IR_MOHM + 500) / 1000;
	ov_bus = (bp_div_bus_mv(4450 + wire_mv, false) * 110 + 50) / 100;
	ov_bus = min_t(int, ov_bus, max_mv);
	ov_bus = min_t(int, ov_bus, 7000 + 50 * (r->vbus_ovp & 0x7f));
	oc_bus = min_t(int, (max_ma * 110 + 50) / 100,
		       1000 + 250 * (r->ibus_ocp & 0x1f));
	ov_bat = min_t(int, (4450 * 110 + 50) / 100,
		       3840 + 10 * (r->vbat_ovp & 0x7f));
	oc_bat = min_t(int, (2 * max_ma * 110 + 50) / 100,
		       100 * (r->ibat_ocp & 0x7f));
	ov_bus = ov_bus / 50 * 50;
	oc_bus = oc_bus / 250 * 250;
	ov_bat = ov_bat / 10 * 10;
	oc_bat = oc_bat / 100 * 100;
	if (ov_bus <= bp_div_bus_mv(r->bat.uv / 1000, false) ||
	    oc_bus < BP_TA_MIN_MA || ov_bat <= 4450 || oc_bat < 2000)
		return -ERANGE;

	c = bl8000_divider_lock();
	if (IS_ERR(c))
		return PTR_ERR(c);
	ret = bp_div_settings(c, &live);
	if (ret)
		goto out;
	if (bp_missing_protections(&live) || (live.vbus_ovp & BIT(7)) ||
	    (live.div_ctrl & (BP_DIV_RESET | BP_DIV_CHARGE)) ||
	    (live.div_stat & (BP_DIV_SWITCHING | BP_DIV_HIGH)) ||
	    (live.vout & GENMASK(1, 0))) {
		ret = -EBUSY;
		goto out;
	}
	p->armed = true;
	p->ov_bus_mv = ov_bus;
	p->ov_bat_mv = ov_bat;
	p->oc_bus_ma = oc_bus;
	p->oc_bat_ma = oc_bat;
	ret = bp_div_events(c, p, false);
	if (!ret)
		ret = bp_div_tighten(c, 0x06, 0x7f, (ov_bus - 7000) / 50);
	if (!ret)
		ret = bp_div_tighten(c, 0x08, 0x1f, (oc_bus - 1000) / 250);
	if (!ret)
		ret = bp_div_tighten(c, 0x00, 0x7f, (ov_bat - 3840) / 10);
	if (!ret)
		ret = bp_div_tighten(c, 0x02, 0x7f, oc_bat / 100);
	if (!ret)
		ret = bp_div_settings(c, &live);
	if (!ret && !bp_div_match(p, &live))
		ret = -EPROTO;
out:
	bl8000_divider_unlock(c);
	return ret;
}

/* +d7367c..d73694 field 28, +d736f4 field 41. Keep the uncertain
 * flag on a lost acknowledgment. A confirmed stop clears it.
 */
static int bp_div_switch(struct bp_pump *p, bool enable)
{
	struct bp_reading live = {};
	struct i2c_client *c;
	u8 state;
	int ret;

	if (!enable && !p->may_run)
		return 0;
	if (enable && (!p->armed || p->may_run))
		return -EPERM;
	c = bl8000_divider_lock();
	if (IS_ERR(c))
		return PTR_ERR(c);
	if (enable) {
		ret = bp_div_settings(c, &live);
		if (ret)
			goto out;
		if (!bp_div_match(p, &live) ||
		    (live.div_stat & (BP_DIV_SWITCHING | BP_DIV_HIGH |
				      BP_DIV_LOW)) ||
		    (live.div_ctrl & BP_DIV_CHARGE)) {
			ret = -EPROTO;
			goto out;
		}
		ret = bp_div_events(c, p, false);
		if (ret)
			goto out;
		p->may_run = true;
	}
	ret = bp_div_field(c, BP_DIV_CTRL, BP_DIV_CHARGE,
			   enable ? BP_DIV_CHARGE : 0);
	if (!enable && !ret) {
		ret = bp_div_read(c, BP_DIV_STAT, &state);
		if (!ret && (state & BP_DIV_SWITCHING))
			ret = -EBUSY;
		if (!ret)
			p->may_run = false;
	}
out:
	bl8000_divider_unlock(c);
	return ret;
}

/* Validate actual protection bits both before the FIRST raised-voltage
 * request, when the divider must still be off, and while running.
 */
static int bp_div_check(struct bp_pump *p, bool loaded)
{
	struct bp_reading live = {};
	struct i2c_client *c;
	int ret;

	if (!p->armed || p->may_run != loaded)
		return -EPERM;
	c = bl8000_divider_lock();
	if (IS_ERR(c))
		return PTR_ERR(c);
	ret = bp_div_settings(c, &live);
	if (!ret && (!bp_div_match(p, &live) ||
		     !!(live.div_ctrl & BP_DIV_CHARGE) != loaded ||
		     !!(live.div_stat & BP_DIV_SWITCHING) != loaded ||
		     (live.div_stat & BP_DIV_HIGH) ||
		     (loaded && (live.div_stat & BP_DIV_LOW))))
		ret = -EPROTO;
	if (!ret)
		ret = bp_div_events(c, p, loaded);
	bl8000_divider_unlock(c);
	return ret;
}
#endif
#endif
