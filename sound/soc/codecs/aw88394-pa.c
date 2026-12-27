// SPDX-License-Identifier: GPL-2.0
/*
 * AW88394, BL8000. Adapted from AW883xx v1.2.0 aw883xx.c, aw_device.c,
 * aw_init.c, aw_monitor.c and aw_calib.c.
 * Copyright (c) 2021 MediaTek Inc.
 *
 * This is the PID 0x2049 speaker path only. No raw register interface,
 * calibration procedure, OTP programming, other profiles or bypass audio.
 */

#include <asm/unaligned.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/limits.h>
#include <linux/soc/mediatek/bl8000-display.h>

#include "aw88394.h"

#define AW_RAM_BURST		128
#define AW_PLL_OK		0x0011
#define AW_RUNNING		0x0311
#define AW_DSP_FAULT		BIT(12)
#define AW_WDT_FAULT		BIT(6)
#define AW_NO_CLOCK		BIT(5)
/* OVP2, UVLO, boost overcurrent, OVP, output overcurrent, overtemperature. */
#define AW_POWER_FAULTS		0xcc0a
#define AW_CLOCK_EVENTS		0x0071
#define AW_FAULTS		(AW_POWER_FAULTS | AW_DSP_FAULT | AW_WDT_FAULT)

static int aw_read(struct aw_pa *pa, u8 reg, u16 *value)
{
	struct i2c_client *cl = pa->client;
	u8 bytes[2];
	struct i2c_msg msg[] = {
		{ .addr = cl->addr, .buf = &reg, .len = 1 },
		{ .addr = cl->addr, .flags = I2C_M_RD, .buf = bytes, .len = 2 },
	};
	int ret;

	ret = i2c_transfer(cl->adapter, msg, ARRAY_SIZE(msg));
	if (ret != 2)
		return ret < 0 ? ret : -EIO;
	*value = get_unaligned_be16(bytes);
	return 0;
}

static int aw_send(struct aw_pa *pa, const u8 *bytes, int len)
{
	int ret = i2c_master_send(pa->client, (const char *)bytes, len);

	if (ret != len)
		return ret < 0 ? ret : -EIO;
	return 0;
}

static int aw_write(struct aw_pa *pa, u8 reg, u16 value)
{
	u8 bytes[3];

	if (!pa->identified)
		return -ENODEV;
	if (!((reg >= AW_SYSINTM && reg <= AW_DBGCTRL) ||
	      reg == 0x38 || reg == AW_DSPMADD || reg == AW_DSPMDAT ||
	      reg == 0x43 || reg == 0x44 || reg == 0x47 ||
	      (reg >= 0x50 && reg <= 0x59) || (reg >= 0x60 && reg <= 0x6e)))
		return -EPERM;
	bytes[0] = reg;
	put_unaligned_be16(value, bytes + 1);
	return aw_send(pa, bytes, sizeof(bytes));
}

static int aw_expect(struct aw_pa *pa, u8 reg, u16 mask, u16 expected)
{
	u16 value;
	int ret;

	ret = aw_read(pa, reg, &value);
	if (ret)
		return ret;
	return (value & mask) == expected ? 0 : -EIO;
}

static int aw_update(struct aw_pa *pa, u8 reg, u16 mask, u16 bits)
{
	u16 val;
	int ret;

	ret = aw_read(pa, reg, &val);
	if (ret)
		return ret;
	return aw_write(pa, reg, (val & ~mask) | (bits & mask));
}

/* A read of register zero clears the DSP chip select. */
static int aw_dsp_finish(struct aw_pa *pa, int error)
{
	int ret = aw_expect(pa, AW_ID, 0xffff, AW_PID);

	if (ret)
		pa->identified = false;
	return error ? error : ret;
}

static int aw_dsp_read(struct aw_pa *pa, u16 addr, bool wide, u32 *value)
{
	u16 lo, hi = 0;
	int ret;

	ret = aw_write(pa, AW_DSPMADD, addr);
	if (!ret)
		ret = aw_read(pa, AW_DSPMDAT, &lo);
	if (!ret && wide)
		ret = aw_read(pa, AW_DSPMDAT, &hi);
	if (!ret)
		*value = lo | ((u32)hi << 16);
	return aw_dsp_finish(pa, ret);
}

static int aw_dsp_write(struct aw_pa *pa, u16 addr, bool wide, u32 value)
{
	u32 actual;
	int ret;

	ret = aw_write(pa, AW_DSPMADD, addr);
	if (!ret)
		ret = aw_write(pa, AW_DSPMDAT, value & 0xffff);
	if (!ret && wide)
		ret = aw_write(pa, AW_DSPMDAT, value >> 16);
	ret = aw_dsp_finish(pa, ret);
	if (ret)
		return ret;
	ret = aw_dsp_read(pa, addr, wide, &actual);
	if (ret)
		return ret;
	return value == actual ? 0 : -EIO;
}

/* Image +0xee0128..+0xee02fc, with the PA muted and DSP halted. */
static int aw_sram_check(struct aw_pa *pa)
{
	static const u16 patterns[] = { 0x5555, 0xaaaa };
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(patterns); i++) {
		ret = aw_write(pa, AW_DSPMADD, patterns[i]);
		if (!ret)
			ret = aw_expect(pa, AW_DSPMADD, 0xffff, patterns[i]);
		if (ret)
			return aw_dsp_finish(pa, ret);
	}
	ret = aw_dsp_write(pa, AW_FW_BASE, false, 0xaaaa);
	if (ret)
		return ret;
	return aw_dsp_write(pa, AW_CFG_BASE, false, 0x5555);
}

static int aw_upload(struct aw_pa *pa, u16 addr, const u8 *data, u32 len)
{
	u8 buf[AW_RAM_BURST + 1];
	unsigned int i, n;
	int ret;

	if (!((addr == AW_FW_BASE && len == AW_FW_BYTES) ||
	      (addr == AW_CFG_BASE && len == AW_CFG_BYTES)))
		return -EINVAL;
	ret = aw_write(pa, AW_DSPMADD, addr);
	buf[0] = AW_DSPMDAT;
	while (!ret && len) {
		n = min_t(u32, len, AW_RAM_BURST);
		for (i = 0; i < n; i += 2)
			put_unaligned_be16(get_unaligned_le16(data + i),
					   buf + 1 + i);
		/* No retry on a partial write. The DSP pointer auto-increments. */
		ret = aw_send(pa, buf, n + 1);
		data += n;
		len -= n;
	}
	return aw_dsp_finish(pa, ret);
}

static int aw_cfg_read(struct aw_pa *pa, u16 addr, bool wide, u32 *result)
{
	u32 value, expected, off = AW_CFG_OFFSET(addr);
	const u8 *cfg = pa->profile.cfg;
	int ret;

	if (addr < AW_CFG_BASE || off > AW_CFG_BYTES - (wide ? 4 : 2))
		return -EINVAL;
	expected = wide ? get_unaligned_le32(cfg + off) :
			  get_unaligned_le16(cfg + off);
	ret = aw_dsp_read(pa, addr, wide, &value);
	if (ret)
		return ret;
	if (value != expected)
		return -EBADMSG;
	if (result)
		*result = value;
	return 0;
}

static int aw_cfg_write(struct aw_pa *pa, u16 addr, bool wide, u32 value)
{
	u8 *cfg = pa->profile.cfg;
	u32 off = AW_CFG_OFFSET(addr);
	int ret;

	if (addr < AW_CFG_BASE || off > AW_CFG_BYTES - (wide ? 4 : 2) ||
	    (!wide && value > U16_MAX))
		return -EINVAL;
	ret = aw_dsp_write(pa, addr, wide, value);
	if (ret)
		return ret;
	if (wide)
		put_unaligned_le32(value, cfg + off);
	else
		put_unaligned_le16(value, cfg + off);
	return 0;
}

/* Image +0xedf494..+0xedf648, +0xedf804. Keep each division in order. */
static int aw_set_vcalb(struct aw_pa *pa)
{
	u16 i_sense, v_sense;
	u32 adj, value;
	int icalk, vcalk, ret;

	ret = aw_cfg_read(pa, AW_CFG_VCALB, false, &adj);
	if (ret)
		return ret;
	/* Music requires VSENSE. Do not fall back to the other DAC path. */
	ret = aw_expect(pa, AW_I2SCFG3, AW_VDSEL, AW_VDSEL);
	if (ret)
		return ret;
	ret = aw_read(pa, AW_EFRM2, &i_sense);
	if (ret)
		return ret;
	ret = aw_read(pa, AW_EFRH, &v_sense);
	if (ret)
		return ret;
	icalk = 1000 + sign_extend32(i_sense & 0x3ff, 9);
	vcalk = 1000 + sign_extend32(v_sense & 0x3ff, 9);
	if (icalk <= 0 || vcalk <= 0 || !adj)
		return -ERANGE;
	/* The trim widths bound the first product below 2^27. */
	value = ((4096U * 16500 / 3667) * icalk) / vcalk;
	if (!value || adj > S32_MAX / value)
		return -ERANGE;
	value = (value * adj) >> 12;
	if (!value || value > U16_MAX)
		return -ERANGE;
	return aw_cfg_write(pa, AW_CFG_VCALB, false, value);
}

static int aw_calibrate(struct aw_pa *pa)
{
	u32 ra, re;
	int ret;

	ret = aw_cfg_read(pa, AW_CFG_RA, true, &ra);
	if (ret)
		return ret;
	if (ra > U32_MAX / 1000)
		return -ERANGE;
	ra = (ra * 1000) >> 12;
	re = pa->profile.re_mohm;
	if (re <= 4000 || re >= 30000 || ra > (U32_MAX >> 12) - re)
		return -ERANGE;
	return aw_cfg_write(pa, AW_CFG_RE, true, ((re + ra) << 12) / 1000);
}

static u16 aw_volume_bits(unsigned int db8)
{
	return (((db8 / AW_VOL_STEP) << 6) | (db8 % AW_VOL_STEP)) << 6;
}

static int aw_fade(struct aw_pa *pa, bool in)
{
	int target = pa->profile.attenuation;
	int level = in ? AW_VOL_MAX : target;
	int last = in ? target : AW_VOL_MAX;
	int ret;

	for (;;) {
		ret = aw_update(pa, AW_SYSCTRL2, 0xffc0, aw_volume_bits(level));
		if (ret || level == last)
			return ret;
		if (in) {
			level = max(level - AW_VOL_STEP, last);
			usleep_range(100, 110);
		} else {
			level = min(level + AW_VOL_STEP, last);
			usleep_range(500, 510);
		}
	}
}

static int aw_profile_regs(struct aw_pa *pa)
{
	const u8 *p = pa->profile.regs;
	unsigned int i;
	int ret;
	u16 reg, value;

	/* Never let the profile turn on the PA before its DSP is verified. */
	ret = aw_update(pa, AW_SYSCTRL, AW_HMUTE | AW_AMPPD,
			AW_HMUTE | AW_AMPPD);
	if (ret)
		return ret;

	for (i = 0; i < AW_REG_COUNT; i++, p += 4) {
		reg = get_unaligned_le16(p);
		value = get_unaligned_le16(p + 2);
		switch (reg) {
		case AW_SYSCTRL:
			value |= AW_HMUTE | AW_AMPPD | AW_DSPBY;
			break;
		case AW_SYSCTRL2:
			value = (value & 0x3f) | aw_volume_bits(AW_VOL_MAX);
			break;
		case AW_HAGCCFG7:
			value &= ~AW_AGC_DSP_CTL;
			break;
		case AW_I2SCFG1:
			value &= ~AW_TX_EN;
			break;
		}
		ret = aw_write(pa, reg, value);
		if (ret)
			return ret;
	}
	ret = aw_expect(pa, AW_SYSCTRL, AW_HMUTE | AW_AMPPD | AW_DSPBY |
			AW_PWDN | AW_RCV_MODE, AW_HMUTE | AW_AMPPD | AW_DSPBY);
	if (ret)
		return ret;
	return aw_expect(pa, AW_I2SCFG1, AW_RX_EN | AW_TX_EN, AW_RX_EN);
}

int aw88394_standby(struct aw_pa *pa)
{
	int ret, restore;

	pa->state = BL_AW_PANEL;
	ret = bl8000_pa_panel_permit();
	if (ret)
		return ret;
	pa->state = BL_AW_ID;
	ret = aw_expect(pa, AW_ID, 0xffff, AW_PID);
	if (ret)
		return ret;
	pa->identified = true;
	pa->state = BL_AW_TRANSFER;
	ret = aw_profile_regs(pa);
	if (ret)
		return ret;
	ret = aw_update(pa, AW_DBGCTRL, AW_MEM_HCLK, 0);
	if (ret)
		return ret;

	pa->state = BL_AW_SRAM;
	ret = aw_sram_check(pa);
	if (ret)
		goto restore;
	pa->state = BL_AW_DSP_IMAGE;
	ret = aw_upload(pa, AW_FW_BASE, pa->profile.fw, AW_FW_BYTES);
	if (ret)
		goto restore;
	ret = aw_upload(pa, AW_CFG_BASE, pa->profile.cfg, AW_CFG_BYTES);
	if (ret)
		goto restore;
	pa->state = BL_AW_TRIM;
	ret = aw_set_vcalb(pa);
	if (ret)
		goto restore;
	ret = aw_cfg_read(pa, AW_CFG_RA, true, NULL);
	if (ret)
		goto restore;
	pa->state = BL_AW_MONITOR;
	ret = aw_cfg_read(pa, AW_CFG_MONITOR, false, NULL);
	if (!ret)
		ret = aw_cfg_read(pa, AW_CFG_TEMP, false, NULL);
restore:
	if (!pa->identified)
		return ret ? ret : -ENODEV;
	restore = aw_update(pa, AW_DBGCTRL, AW_MEM_HCLK, AW_MEM_HCLK);
	if (ret)
		return ret;
	pa->state = BL_AW_TRANSFER;
	if (restore)
		return restore;

	/* Factory aw_device_init leaves the programmed DSP in standby. */
	usleep_range(1000, 1100);
	ret = aw_update(pa, AW_SYSCTRL, AW_PWDN, AW_PWDN);
	if (ret)
		return ret;
	return aw_expect(pa, AW_SYSCTRL, AW_HMUTE | AW_AMPPD | AW_DSPBY |
			 AW_PWDN, AW_HMUTE | AW_AMPPD | AW_DSPBY | AW_PWDN);
}

/* Poll clock lock before enabling the amplifier, then the switching stage. */
static int aw_wait_status(struct aw_pa *pa, u16 required)
{
	unsigned int i;
	u16 val;
	int ret;

	for (i = 0; i < 10; i++) {
		ret = aw_read(pa, AW_SYSST, &val);
		if (ret)
			return ret;
		if (val & AW_POWER_FAULTS)
			return -ERANGE;
		if ((val & (required | AW_NO_CLOCK)) == required)
			return 0;
		usleep_range(2000, 2010);
	}
	return -ETIMEDOUT;
}

/* Factory CCO recovery always restores bypass before accepting lock. */
static int aw_lock_pll(struct aw_pa *pa)
{
	int ret, restore;
	u16 val;

	ret = aw_wait_status(pa, AW_PLL_OK);
	if (ret != -ETIMEDOUT)
		return ret;
	ret = aw_read(pa, AW_PLLCTRL1, &val);
	if (ret)
		return ret;
	if (!(val & AW_CCO_BYPASS))
		return -ETIMEDOUT;
	ret = aw_update(pa, AW_PLLCTRL1, AW_CCO_BYPASS, 0);
	if (ret)
		return ret;
	ret = aw_wait_status(pa, AW_PLL_OK);
	restore = aw_update(pa, AW_PLLCTRL1, AW_CCO_BYPASS, AW_CCO_BYPASS);
	if (ret || restore)
		return ret ? ret : restore;
	usleep_range(2000, 2010);
	return aw_wait_status(pa, AW_PLL_OK);
}

static int aw_verify_program(struct aw_pa *pa)
{
	u32 data;
	unsigned int i, word;
	int ret;

	/* +0xee3554..+0xee35c0: ten samples, rounded stride in DSP words. */
	for (i = 0; i < 10; i++) {
		word = i * (AW_FW_BYTES / 2 / 10);
		ret = aw_dsp_read(pa, AW_FW_BASE + word, false, &data);
		if (ret)
			return ret;
		if (data != get_unaligned_le16(pa->profile.fw + word * 2))
			return -EBADMSG;
	}
	return 0;
}

static int aw_dsp_crc(struct aw_pa *pa)
{
	u32 crc;
	int ret, i;
	u16 sysst;

	/*
	 * +0xee0fd0..+0xee11c4: reflected CRC32C over the calibrated LE
	 * mirror, up to but excluding the two-word CRC at 0x9f42.
	 */
	crc = __crc32c_le(~0U, pa->profile.cfg, AW_CFG_OFFSET(AW_CFG_CRC));
	ret = aw_cfg_write(pa, AW_CFG_CRC, true, crc ^ ~0U);
	if (ret)
		return ret;
	ret = aw_update(pa, AW_HAGCCFG7, AW_AGC_DSP_CTL, AW_AGC_DSP_CTL);
	if (ret)
		return ret;
	ret = aw_expect(pa, AW_HAGCCFG7, AW_AGC_DSP_CTL, AW_AGC_DSP_CTL);
	if (ret)
		return ret;
	ret = aw_update(pa, AW_SYSCTRL, AW_DSPBY, 0);
	if (ret)
		return ret;
	ret = aw_expect(pa, AW_SYSCTRL, AW_HMUTE | AW_DSPBY, AW_HMUTE);
	if (ret)
		return ret;
	usleep_range(5000, 5100);
	for (i = 0; i < 2; i++) {
		ret = aw_read(pa, AW_SYSST, &sysst);
		if (ret)
			return ret;
		if (sysst & AW_POWER_FAULTS)
			return -ERANGE;
		if (!(sysst & AW_DSP_FAULT))
			return aw_update(pa, AW_HAGCCFG7, AW_AGC_DSP_CTL, 0);
	}
	return -EBADMSG;
}

static int aw_dsp_start(struct aw_pa *pa)
{
	u16 val;
	int ret, i;

	for (i = 0; i < 5; i++) {
		ret = aw_update(pa, AW_SYSCTRL, AW_DSPBY, AW_DSPBY);
		if (ret)
			return ret;
		ret = aw_update(pa, AW_SYSCTRL, AW_DSPBY, 0);
		if (ret)
			return ret;
		usleep_range(1000, 1010);
		ret = aw_read(pa, AW_WDT, &val);
		if (ret)
			return ret;
		if (val & 0xff)
			return 0;
		usleep_range(2000, 2010);
	}
	return -ETIMEDOUT;
}

/*
 * The factory tables contain hysteresis gaps. Only check the outer bounds;
 * never interpolate a gain or a boost setting and never write an override.
 */
static int aw_check_environment(struct aw_pa *pa)
{
	struct aw_profile *p = &pa->profile;
	u16 raw;
	int ret, mv, temp;

	ret = aw_read(pa, AW_VBAT, &raw);
	if (ret)
		return ret;
	if (!raw || raw > 1023)
		return -ERANGE;
	mv = (raw * 6025) / 1023;
	if (mv < p->mv_lo || mv > p->mv_hi)
		return -ERANGE;
	ret = aw_read(pa, AW_TEMP, &raw);
	if (ret)
		return ret;
	temp = sign_extend32(raw & 0x3ff, 9);
	return temp < p->temp_lo || temp > p->temp_hi ? -ERANGE : 0;
}

static int aw_operating_status(struct aw_pa *pa, bool muted)
{
	u16 val;
	int ret;

	ret = aw_read(pa, AW_SYSST, &val);
	if (ret)
		return ret;
	if ((val & (AW_RUNNING | AW_FAULTS | AW_NO_CLOCK)) != AW_RUNNING)
		return -EIO;
	ret = aw_read(pa, AW_WDT, &val);
	if (ret)
		return ret;
	if (!(val & 0xff))
		return -ETIMEDOUT;
	ret = aw_expect(pa, AW_SYSCTRL, AW_DSPBY | AW_AMPPD | AW_PWDN |
			AW_RCV_MODE | AW_HMUTE, muted ? AW_HMUTE : 0);
	if (ret)
		return ret;
	ret = aw_read(pa, AW_SYSINT, &val);
	if (ret)
		return ret;
	if (val & (AW_FAULTS | AW_CLOCK_EVENTS))
		return -EIO;
	return aw_check_environment(pa);
}

int aw88394_check(struct aw_pa *pa)
{
	int ret;

	ret = bl8000_pa_panel_permit();
	if (ret)
		return ret;
	return aw_operating_status(pa, false);
}

int aw88394_play(struct aw_pa *pa)
{
	const u16 standby = AW_HMUTE | AW_PWDN | AW_AMPPD | AW_DSPBY;
	int ret;
	u16 stale;

	pa->state = BL_AW_PANEL;
	ret = bl8000_pa_panel_permit();
	if (ret)
		return ret;
	pa->state = BL_AW_ID;
	ret = aw_expect(pa, AW_ID, 0xffff, AW_PID);
	if (ret) {
		pa->identified = false;
		return ret;
	}
	pa->state = BL_AW_POWER;
	ret = aw_expect(pa, AW_SYSCTRL, standby | AW_RCV_MODE, standby);
	if (ret)
		return ret;
	ret = aw_update(pa, AW_SYSCTRL, AW_PWDN, 0);
	if (ret)
		return ret;
	usleep_range(2000, 2010);

	pa->state = BL_AW_CLOCK;
	ret = aw_lock_pll(pa);
	if (ret)
		return ret;
	ret = aw_expect(pa, AW_I2SCTRL, 0x7fff, 0x0ce8);
	if (ret)
		return ret;
	pa->state = BL_AW_POWER;
	ret = aw_update(pa, AW_SYSCTRL, AW_AMPPD, 0);
	if (ret)
		return ret;
	usleep_range(1000, 1050);
	ret = aw_wait_status(pa, AW_RUNNING);
	if (ret)
		return ret;
	ret = aw_check_environment(pa);
	if (ret)
		return ret;

	pa->state = BL_AW_DSP_IMAGE;
	ret = aw_verify_program(pa);
	if (ret)
		return ret;
	ret = aw_cfg_write(pa, AW_CFG_FS, true, AW_RATE / 8);
	if (ret)
		return ret;
	pa->state = BL_AW_CALIBRATION;
	ret = aw_calibrate(pa);
	if (ret)
		return ret;
	pa->state = BL_AW_DSP_CRC;
	ret = aw_dsp_crc(pa);
	if (ret)
		return ret;
	pa->state = BL_AW_WATCHDOG;
	ret = aw_dsp_start(pa);
	if (ret)
		return ret;

	/*
	 * Clear latched startup clock transitions under hard mute. A new
	 * clock event or a latched power fault precludes unmuting.
	 */
	pa->state = BL_AW_MONITOR;
	ret = aw_read(pa, AW_SYSINT, &stale);
	if (ret)
		return ret;
	if (stale & AW_POWER_FAULTS)
		return -ERANGE;
	ret = aw_operating_status(pa, true);
	if (ret)
		return ret;
	ret = aw_expect(pa, AW_SYSCTRL2, 0xffc0, aw_volume_bits(AW_VOL_MAX));
	if (ret)
		return ret;
	ret = bl8000_pa_panel_permit();
	if (ret)
		return ret;
	ret = aw_update(pa, AW_SYSCTRL, AW_HMUTE, 0);
	if (ret)
		return ret;
	ret = aw_fade(pa, true);
	if (ret)
		return ret;
	return aw_operating_status(pa, false);
}

int aw88394_feedback(struct aw_pa *pa, bool enable)
{
	u16 bits = enable ? AW_TX_EN : 0;
	int ret;

	ret = aw_update(pa, AW_I2SCFG1, AW_TX_EN, bits);
	if (!ret)
		ret = aw_expect(pa, AW_I2SCFG1, AW_TX_EN, bits);
	if (!ret)
		pa->tx_enabled = enable;
	return ret;
}

int aw88394_quiet(struct aw_pa *pa, bool fade)
{
	int ret;

	/* The owner asserts physical reset even if the bus has failed. */
	if (!pa->identified)
		return -ENODEV;
	if (fade) {
		ret = aw_fade(pa, false);
		if (ret)
			return ret;
	}
	ret = aw_update(pa, AW_SYSCTRL, AW_HMUTE, AW_HMUTE);
	if (ret)
		return ret;
	usleep_range(4000, 4100);
	ret = aw88394_feedback(pa, false);
	if (ret)
		return ret;
	usleep_range(1000, 1100);
	ret = aw_write(pa, AW_SYSINTM, 0xffff);
	if (ret)
		return ret;
	ret = aw_update(pa, AW_SYSCTRL, AW_DSPBY, AW_DSPBY);
	if (ret)
		return ret;
	ret = aw_update(pa, AW_SYSCTRL, AW_AMPPD, AW_AMPPD);
	if (ret)
		return ret;
	return aw_update(pa, AW_SYSCTRL, AW_PWDN, AW_PWDN);
}
