// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 GM30 fuel gauge observations. See Documentation/bl8000/gauge-06.rst.
 * The firmware's retained percentage and this kernel's reconstruction are
 * useful for diagnosis but must never stand in for a live BMD SOC update.
 */
#include <linux/capability.h>
#include <linux/crc32.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power/bl8000-gauge.h>
#include <linux/sysfs.h>

#define FG_TABLES	5
#define FG_POINTS	100
#define FG_FIELDS	3
#define FG_INTERVAL	(2ULL * NSEC_PER_SEC)

struct fg_curve {
	int decic;
	const __be32 *row;
};

struct fg_stats {
	int car, delta, con, ui;
	int boot_mv, zcv_mv, boot_pct, zcv_pct;
	int track_pct;
	u32 tick_s;
	bool rtc_valid, removed, coherent;
};

struct fg_history {
	u64 when;
	u32 ticks;
	int car, con, ui;
	bool valid;
};

static const int temp_decic[FG_TABLES] = { 500, 250, 100, 0, -100 };
static const u32 dt_crc[FG_TABLES] = {
	0x94ccc417, 0x711e3dd3, 0xae73389a, 0xd51d6c1d, 0xca2e1cd8,
};
static DEFINE_MUTEX(fg_lock);
static struct fg_history history;
static struct fg_stats last;
static struct bl8000_fg_raw latest;
static int last_error = -ENODATA;

/* Image +850ad8..+850c18: 31-bit magnitude field, sign in bit 31,
 * one's complement, successive divisions, nearest tenth mAh, tune 980.
 * The board shunt term is unity (R_FG_VALUE=5, internal units 50).
 */
static int fg_car(u32 code)
{
	u32 mag = code & 0x7fffffff;
	bool negative = !!(code & BIT(31));
	u32 tenth;

	if (!mag)
		return 0;
	if (negative)
		mag = 0x7fffffff - mag;
	tenth = (div_u64((u64)mag * 85, 1000) / 10 + 5) / 10;
	tenth = div_u64((u64)tenth * 980, 1000);
	return negative ? -(int)tenth : (int)tenth;
}

/* Interpolate the per-temperature voltage of a single discharge row.
 * Units from battery0_profile_tN: tenths of mAh, tenths of mV, R.
 * The R column is not used to turn loaded VBAT into an invented OCV.
 */
static int fg_voltage(const struct fg_curve *warm, const struct fg_curve *cold,
		      int row, int temp)
{
	int i = row * FG_FIELDS + 1;
	int hi = be32_to_cpu(warm->row[i]);
	int lo = be32_to_cpu(cold->row[i]);

	return lo + (hi - lo) * (temp - cold->decic) /
	       (warm->decic - cold->decic);
}

/* Image +d486ec..+d48800 and +d478ec. Use normalized positions in the
 * actual DT curves. This is not an aged Quse or the Android UI scale.
 * Do not extrapolate or resolve a constant-voltage tail as one point.
 */
static int fg_profile_pct(const struct fg_curve *table, int temp, int v)
{
	const struct fg_curve *a, *b;
	int i, j, hi, lo, x0, x1, full, used;

	for (i = 1; i < FG_TABLES; i++)
		if (temp <= table[i - 1].decic && temp >= table[i].decic)
			break;
	if (i == FG_TABLES || v <= 0)
		return -1;
	a = &table[i - 1];
	b = &table[i];
	full = be32_to_cpu(a->row[(FG_POINTS - 1) * FG_FIELDS]);
	if (full != 81089 ||
	    be32_to_cpu(b->row[(FG_POINTS - 1) * FG_FIELDS]) != 81089U)
		return -1;
	hi = fg_voltage(a, b, 0, temp);
	if (v > hi)
		return -1;
	for (j = 1; j < FG_POINTS; j++) {
		lo = fg_voltage(a, b, j, temp);
		if (lo > hi)
			return -1;
		if (v >= lo) {
			if (lo == hi || (v == lo && j + 1 < FG_POINTS &&
					 fg_voltage(a, b, j + 1, temp) == lo))
				return -1;
			x0 = be32_to_cpu(a->row[(j - 1) * FG_FIELDS]);
			x1 = be32_to_cpu(a->row[j * FG_FIELDS]);
			used = x0 + (x1 - x0) * (hi - v) / (hi - lo);
			return (10000 - used * 10000 / full + 50) / 100;
		}
		hi = lo;
	}
	return -1;
}

static bool fg_retained(const struct bl8000_fg_raw *r, struct fg_stats *s)
{
	/* fgauge_read_RTC_boot_status +851538 and get_info +84ec88.
	 * SWCID 0x59xx uses the opposite plug-out bit to 0x35xx.
	 */
	s->con = (r->con0 >> 9) & 127;
	s->ui = r->rtc_ui & 127;
	s->rtc_valid = (r->chip >> 8) == 0x59 && (r->rtc_ui & BIT(7));
	s->removed = !s->rtc_valid || !(r->rtc0 & BIT(5));
	return !s->removed && s->con >= 1 && s->con <= 100 &&
	       s->ui >= 1 && s->ui <= 100;
}

/* Compare the time base over one boot. An interrupted capture, a reset,
 * counter wrap, a changed retained anchor or a long gap starts a new pair.
 * Never reset FGADC or overwrite either retained field.
 */
static void fg_account(struct fg_history *h, const struct fg_curve *table,
		       const struct bl8000_fg_raw *r, struct fg_stats *s)
{
	bool retained;
	int value, change;
	u64 elapsed, gauge_ns;
	u32 dt;

	*s = (struct fg_stats){ .boot_pct = -1, .zcv_pct = -1,
				.track_pct = -1 };
	s->car = fg_car(r->car);
	s->tick_s = r->ticks >> 1;
	retained = fg_retained(r, s);
	if (r->pon & BIT(15)) {
		value = ((r->pon & 0x7fff) * 63000) >> 15;
		s->boot_mv = value / 10;
		s->boot_pct = fg_profile_pct(table, r->decic, value);
	}
	if (r->zcv & BIT(15)) {
		value = ((r->zcv & 0x7fff) * 63000) >> 15;
		s->zcv_mv = value / 10;
		s->zcv_pct = fg_profile_pct(table, r->decic, value);
	}
	if (h->valid && r->at_ns > h->when && r->ticks > h->ticks &&
	    h->con == s->con && h->ui == s->ui && retained) {
		elapsed = r->at_ns - h->when;
		dt = r->ticks - h->ticks;
		gauge_ns = (u64)dt * (NSEC_PER_SEC / 2);
		/* 0.5 s counter, plus subsecond battery cache skew. */
		if (elapsed <= 600ULL * NSEC_PER_SEC && dt <= 1203 &&
		    gauge_ns <= elapsed + FG_INTERVAL &&
		    elapsed <= gauge_ns + FG_INTERVAL) {
			change = s->car - h->car;
			/* Discard discontinuities larger than the measured
			 * counter can traverse at the FG full-scale current.
			 */
			if (abs(change) <= (int)(dt + 4) * 30) {
				s->delta = change;
				s->coherent = true;
				value = div_s64((s64)change * 10000, 81089);
				value += h->con * 100;
				if (value >= 0 && value <= 10000)
					s->track_pct = (value + 50) / 100;
				return;
			}
		}
	}
	h->valid = retained && r->at_ns && r->ticks;
	h->when = r->at_ns;
	h->ticks = r->ticks;
	h->car = s->car;
	h->con = s->con;
	h->ui = s->ui;
}

/* Keep the OF node referenced while using its tables. */
static int fg_curves(struct device_node *np, struct fg_curve *table)
{
	char prop[48];
	unsigned int i;
	int bytes;
	u32 v;

	if (!np || !of_device_is_available(np) ||
	    !of_device_is_compatible(np, "mediatek,bat_gm30") ||
	    of_property_read_u32(np, "ACTIVE_TABLE", &v) || v != FG_TABLES)
		return -EINVAL;
	for (i = 0; i < FG_TABLES; i++) {
		snprintf(prop, sizeof(prop), "TEMPERATURE_T%u", i);
		if (of_property_read_u32(np, prop, &v) ||
		    (s32)v != temp_decic[i] / 10)
			return -EINVAL;
		table[i].decic = temp_decic[i];
		snprintf(prop, sizeof(prop), "battery0_profile_t%u_num", i);
		if (of_property_read_u32(np, prop, &v) || v != FG_POINTS)
			return -EINVAL;
		snprintf(prop, sizeof(prop), "battery0_profile_t%u_col", i);
		if (of_property_read_u32(np, prop, &v) || v != FG_FIELDS)
			return -EINVAL;
		snprintf(prop, sizeof(prop), "battery0_profile_t%u", i);
		table[i].row = of_get_property(np, prop, &bytes);
		if (!table[i].row || bytes != FG_POINTS * FG_FIELDS * 4 ||
		    (crc32_le(~0U, (const u8 *)table[i].row, bytes) ^ ~0U) !=
		    dt_crc[i])
			return -EINVAL;
	}
	return 0;
}

/*
 * Live BMD input (+d556e8..+d55714): kernel-only, in hundredths of
 * one percent, timestamp of the *actual* update. There is no writable
 * sysfs percentage, netlink command or warm-boot trust shortcut. Only an
 * in-tree, validated GM30 producer can supply this input. Alpine currently
 * has no such producer, so the PPS interlock remains closed.
 */
static int bmd_percent = -1;
static u64 bmd_sample_ns;

int bl8000_gauge_publish(int hundredths, u64 at_ns)
{
	u64 now = ktime_get_boot_ns();
	int ret = 0;

	mutex_lock(&fg_lock);
	if (hundredths < 0 || hundredths > 10000 || !at_ns ||
	    at_ns <= bmd_sample_ns || at_ns > now ||
	    now - at_ns > FG_INTERVAL) {
		bmd_percent = -1;
		ret = -ESTALE;
	} else {
		bmd_percent = (hundredths + 50) / 100;
		bmd_sample_ns = at_ns;
	}
	mutex_unlock(&fg_lock);
	return ret;
}

int bl8000_gauge_soc(int *percent, u64 *sample_ns)
{
	u64 now;
	int ret = -ENODATA;

	if (!percent || !sample_ns)
		return -EINVAL;
	*percent = -1;
	*sample_ns = 0;
	mutex_lock(&fg_lock);
	now = ktime_get_boot_ns();
	if (bmd_percent >= 0 && bmd_percent <= 100 && bmd_sample_ns &&
	    bmd_sample_ns <= now && now - bmd_sample_ns <= FG_INTERVAL) {
		*percent = bmd_percent;
		*sample_ns = bmd_sample_ns;
		ret = 0;
	}
	mutex_unlock(&fg_lock);
	return ret;
}

struct fg_lk {
	int mv10, ma10, mohm, shutdown;
	unsigned int present;
};

/* LK 0x28d30..0x28e24 uses the exact decimal string length. Treat
 * the property as a counted byte array. A trailing NUL is optional.
 */
static bool fg_decimal(const char *p, int len, int low, int high, int *out)
{
	bool neg;
	int x = 0, digit;

	if (!p || len < 1 || len > 12)
		return false;
	if (!p[len - 1])
		len--;
	if (!len)
		return false;
	neg = p[0] == '-';
	if (neg) {
		if (--len <= 0)
			return false;
		p++;
	}
	if (len > 10 || (len > 1 && *p == '0'))
		return false;
	while (len--) {
		digit = *p++ - '0';
		if (digit < 0 || digit > 9 || x > (INT_MAX - digit) / 10)
			return false;
		x = x * 10 + digit;
	}
	if (neg)
		x = -x;
	if (x < low || x > high)
		return false;
	*out = x;
	return true;
}

/* LK 0x4ca0 writes one native little-endian u32, confirmed by the
 * unconverted LDR W at Image +1be0aa4. This is not a DT cell.
 */
static bool fg_rac(const unsigned char *p, int len, int *out)
{
	int x;

	if (!p || len != 4 || p[2] || p[3])
		return false;
	x = p[0] | (p[1] << 8);
	if (x <= 0 || x > 10000)
		return false;
	*out = x;
	return true;
}

static struct fg_lk boot;

static void __init fg_boot_data(void)
{
	struct device_node *chosen = of_find_node_by_path("/chosen");
	const void *p;
	int len = 0;

	if (!chosen)
		return;
	p = of_get_property(chosen, "atag,fg_swocv_v", &len);
	if (fg_decimal(p, len, 1, 63000, &boot.mv10))
		boot.present |= BIT(0);
	p = of_get_property(chosen, "atag,fg_swocv_i", &len);
	if (fg_decimal(p, len, -200000, 200000, &boot.ma10))
		boot.present |= BIT(1);
	p = of_get_property(chosen, "atag,imix_r", &len);
	if (fg_rac(p, len, &boot.mohm))
		boot.present |= BIT(2);
	p = of_get_property(chosen, "atag,shutdown_time", &len);
	if (fg_decimal(p, len, 0, INT_MAX, &boot.shutdown))
		boot.present |= BIT(3);
	of_node_put(chosen);
}

static ssize_t fg_state_show(struct kobject *kobj,
			     struct kobj_attribute *attr, char *buf)
{
	const struct bl8000_fg_raw *r = &latest;
	const struct fg_stats *s = &last;
	u64 now;
	int n;

	mutex_lock(&fg_lock);
	now = ktime_get_boot_ns();
	if (last_error) {
		n = scnprintf(buf, PAGE_SIZE,
			      "sample=none error=%d estimate=-1 live_soc=-1 ",
			      last_error);
	} else {
		n = scnprintf(buf, PAGE_SIZE,
			      "sample=ok error=0 at_ms=%llu age_ms=%llu fg_s=%u car_deci_mah=%d pair=%u delta_deci_mah=%d retained_pct=%d rtc_pct=%d rtc_valid=%u removed=%u pon_mv=%d pon_pct=%d zcv_mv=%d zcv_pct=%d estimate=%d live_soc=%d ",
			      div_u64(r->at_ns, NSEC_PER_MSEC),
			      div_u64(now - r->at_ns, NSEC_PER_MSEC),
			      s->tick_s, s->car, s->coherent, s->delta,
			      s->con, s->ui, s->rtc_valid, s->removed,
			      s->boot_mv, s->boot_pct, s->zcv_mv,
			      s->zcv_pct, s->track_pct,
			      bmd_percent >= 0 && bmd_sample_ns <= now &&
			      now - bmd_sample_ns <= FG_INTERVAL ?
			      bmd_percent : -1);
		n += scnprintf(buf + n, PAGE_SIZE - n,
			       "uv=%d ua=%d decic=%d swcid=%04x spare_hi=%02x ui_hi=%02x con0=%04x fg_init=%u car_raw=%08x fg_ticks=%u pon=%04x zcv=%04x nag_err=%d ",
			       r->uv, r->ua, r->decic, r->chip, r->rtc0,
			       r->rtc_ui, r->con0, r->initialized, r->car,
			       r->ticks, r->pon, r->zcv, r->nag_error);
		if (!r->nag_error) {
			unsigned int i;

			n += scnprintf(buf + n, PAGE_SIZE - n, "nag_pair=");
			for (i = 0; i < ARRAY_SIZE(r->nag); i++)
				n += scnprintf(buf + n, PAGE_SIZE - n, "%04x%c",
					       r->nag[i], i == 9 ? ' ' : ',');
		}
	}
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "lk_fields=%u lk_v10=%d lk_i10=%d lk_r_mohm=%d lk_shutdown_s=%d\n",
		       boot.present, boot.mv10, boot.ma10, boot.mohm,
		       boot.shutdown);
	mutex_unlock(&fg_lock);
	return n;
}

static ssize_t fg_command_store(struct kobject *kobj,
				struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	struct fg_curve table[FG_TABLES];
	struct bl8000_fg_raw raw = { };
	struct device_node *np;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || count > 7 || memchr(buf, 0, count) ||
	    !sysfs_streq(buf, "sample"))
		return -EINVAL;
	if (!mutex_trylock(&fg_lock))
		return -EBUSY;
	np = of_find_node_by_path("/battery");
	ret = fg_curves(np, table);
	if (!ret)
		ret = bl8000_fg_capture(&raw);
	if (!ret) {
		fg_account(&history, table, &raw, &last);
		latest = raw;
	} else {
		history.valid = false;
	}
	last_error = ret;
	of_node_put(np);
	mutex_unlock(&fg_lock);
	return ret ?: (ssize_t)count;
}

static struct kobj_attribute fg_state =
	__ATTR(state, 0400, fg_state_show, NULL);
static struct kobj_attribute fg_command =
	__ATTR(command, 0200, NULL, fg_command_store);
static struct attribute *fg_attrs[] = {
	&fg_state.attr, &fg_command.attr, NULL,
};
static const struct attribute_group fg_group = {
	.name = "bl8000_gauge",
	.attrs = fg_attrs,
};

static int __init bl8000_fg_init(void)
{
	if (!of_machine_is_compatible("mediatek,MT6877"))
		return -ENODEV;
	fg_boot_data();
	return sysfs_create_group(kernel_kobj, &fg_group);
}
late_initcall(bl8000_fg_init);
