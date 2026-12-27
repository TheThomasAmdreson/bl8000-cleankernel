// SPDX-License-Identifier: GPL-2.0
/*
 * MT6359P audio on Blackview BL8000 / MT6877, Linux 4.19.
 * Copyright (c) 2018 MediaTek Inc.
 * Author: KaiChieh Chuang <kaichieh.chuang@mediatek.com>
 *
 * Board adaptation of the GPL ruby sound/soc/codecs/mt6359.c ASoC
 * interface and verified sequences. PMIC byte addresses come from
 * include/linux/mfd/mt6359p/registers.h and the BL8000 Image.
 * Hardware deltas and reduced scope are documented in mt6359-bl8000.rst.
 */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "mt6359.h"

#define HW_ID			0x0008
#define SMT_CON1		0x0032
#define GPIO_DIR0		0x0088
#define GPIO_DIR1		0x008e
#define GPIO_MODE2		0x00d8
#define GPIO_MODE3		0x00de
#define GPIO_MODE4		0x00e4
#define GPIO_SET(r)		((r) + 2)
#define GPIO_CLR(r)		((r) + 4)
#define DCXO_CW12		0x07a8
#define VAUD18_EN		0x1c9a
#define VAUD18_STATUS		0x1c9e
#define AUD_TOP_CKPDN_CON0	0x230c
#define AFE_NCP_CFG0        0x24de /* factory mt_ncp_event +0x14 */
#define AFE_UL_DL_CON0		0x2388
#define AFE_DL_SRC2_CON0_L	0x238a
#define AFE_UL_SRC_CON0_L	0x238e
#define AFE_ADDA6_UL_SRC_CON0_L 0x2392
#define AFE_TOP_CON0		0x2394
#define AUDIO_TOP_CON0		0x2396
#define AFUNC_AUD_CON0		0x239a
#define AFUNC_AUD_CON2		0x239e
#define AFUNC_AUD_CON9		0x23ac
#define AFUNC_AUD_CON11		0x23b0
#define AFE_ADDA_MTKAIF_CFG0	0x23ca
#define AFE_DCCLK_CFG0		0x23e0
#define AFE_DCCLK_CFG1		0x23e2
#define AUDIO_DIG_CFG		0x23e4
#define AUDIO_DIG_CFG1		0x23e6
#define AFE_AUD_PAD_TOP		0x23e8
#define AFE_MTKAIF_MUX_CFG	0x23fa
#define AUDENC(n)		(0x2508 + 2 * (n))
#define AUDDEC(n)		(0x2588 + 2 * (n))
#define ZCD(n)			(0x2608 + 2 * (n))

#define OUT_SELECT		GENMASK(3, 2)
#define OUT_CORE		BIT(0)
#define OUT_BIAS		BIT(1)
#define OUT_SC_DISABLE		BIT(4)
#define OUT_MIN			0x1f
#define ADC_ENABLE		BIT(12)
#define PGA_PRECHARGE		BIT(2)
#define PGA_DCC			BIT(1)
#define PGA_ENABLE		BIT(0)
#define VAUD_UV			1800000
#define MT_STREAM(id, dir)		BIT(((id) << 1) | (dir))
#define MT_DL(id)			MT_STREAM(id, SNDRV_PCM_STREAM_PLAYBACK)
#define MT_UL(id)			MT_STREAM(id, SNDRV_PCM_STREAM_CAPTURE)
#define OUT_MASK		(MT_DL(0) | MT_DL(1))
#define IN_MASK			(MT_UL(0) | MT_UL(1))

enum mt_mux {
	M_RCV, M_LO, M_DAC, M_AIF1, M_AIF2, M_UL1, M_UL2,
	M_MISO0, M_MISO1, M_MISO2,
	M_PGA_L, M_PGA_R, M_PGA_3, M_ADC_L, M_ADC_R, M_ADC_3,
	MUX_COUNT
};

enum mt_gain {
	G_RCV, G_LO, G_MIC1, G_MIC2, G_MIC3, GAIN_COUNT
};

enum mt_supply {
	CLK_BUF, AUDGLB, DL_GPIO, UL_GPIO, CLKSQ, ADC_CLKGEN, DEC_CLK,
	NCP_CK, ZCD_CK, AUDIF_CK, AUD_CK, DCC_CLK, BIAS0, BIAS1, BIAS2,
	TOP_DAC, TOP_ADC, TOP_ADC6, TOP_I2S, TOP_PWR, TOP_RESERVED, TOP_AFE,
	FIFO_CK, SDM, SDM3, NCP, AFE_ON, DL_SRC, ESD_RESIST, LDO_REMOTE, LDO,
	NVREG, IBIST, PGA_L, PGA_R, PGA_3, ADC_L, ADC_R, ADC_3, MTKAIF_TX,
	UL_SRC, UL_SRC34, SUPPLIES
};

struct mt6359_priv {
	struct device *dev;
	struct regmap *map, *pmic;
	struct regulator *vaud18;
	struct regulator *supply;
	struct mt6359_codec_ops ops;
	struct mutex lock;
	/* lock -> gate -> PWRAP fast regmap. trigger never takes lock. */
	spinlock_t gate;
	struct work_struct fail_work;
	u64 powered;
	unsigned long opened, prepared, armed, running;
	u16 out_reg, out_mux;
	unsigned int mux[MUX_COUNT], gain[GAIN_COUNT];
	unsigned int rate[2][2];
	bool switching, bound, removing, suspended, protocol;
	bool cal_power, testing, awaiting_result, written, calibrated;
	bool restore_phases;
	u16 saved[2], phase[2];
	int fault, cleanup;
};

struct mt_write {
	u16 reg, mask, value;
};

static const struct snd_soc_component_driver mt6359_component;

static struct mt6359_priv *codec_private(struct snd_soc_component *c)
{
	if (!c || c->driver != &mt6359_component)
		return NULL;
	return snd_soc_component_get_drvdata(c);
}

/* PMIF SWINF posts writes. A read of the controlled field also waits
 * for completion. Reserved and unrelated fields are never compared.
 */
static int expect(struct regmap *map, u16 reg, u16 mask, u16 value)
{
	unsigned int actual;
	int ret = regmap_read(map, reg, &actual);

	if (ret)
		return ret;
	if (actual == 0xffff || (actual & mask) != (value & mask))
		return -EIO;
	return 0;
}

static int field(struct mt6359_priv *p, u16 reg, u16 mask, u16 value)
{
	int ret;

	if (mask == 0xffff)
		ret = regmap_write(p->map, reg, value);
	else
		ret = regmap_update_bits(p->map, reg, mask, value & mask);
	return ret ?: expect(p->map, reg, mask, value);
}

static void remember(int *first, int ret)
{
	if (!*first && ret)
		*first = ret;
}

/* Fail fast on enable. Attempt every safe shutdown operation on error. */
static int sequence(struct mt6359_priv *p, const struct mt_write *steps,
		    size_t n, bool stop)
{
	size_t i;
	int err = 0;

	for (i = 0; i < n; i++) {
		remember(&err, field(p, steps[i].reg, steps[i].mask,
				     steps[i].value));
		if (err && !stop)
			break;
	}
	return err;
}

#define APPLY(p, seq) sequence(p, seq, ARRAY_SIZE(seq), false)
#define UNDO(p, seq) sequence(p, seq, ARRAY_SIZE(seq), true)

static int check_rail(struct mt6359_priv *p, struct regulator *r)
{
	int ret;

	if (!r || regulator_get_regmap(r) != p->pmic)
		return -EXDEV;
	ret = regulator_get_voltage(r);
	if (ret != VAUD_UV)
		return ret < 0 ? ret : -ERANGE;
	ret = regulator_is_enabled(r);
	if (ret <= 0)
		return ret ?: -EIO;
	ret = expect(p->pmic, VAUD18_EN, BIT(0), BIT(0));
	return ret ?: expect(p->pmic, VAUD18_STATUS, BIT(0), BIT(0));
}

/* Do not adopt an active decoder, microphone path or external loopback.
 * These tests precede the first PMIC audio write in a new power cycle.
 */
static int idle_hardware(struct mt6359_priv *p)
{
	static const struct mt_write idle[] = {
		{ AUDDEC(0), 0x00ff, 0 },
		{ AUDDEC(6), 0x000f, 0 }, { AUDDEC(7), 0x300f, 0 },
		{ AUDENC(0), 0x1001, 0 }, { AUDENC(1), 0x1001, 0 },
		{ AUDENC(2), 0x1001, 0 },
		{ AUDENC(15), 1, 0 }, { AUDENC(16), 1, 0 },
		{ AUDENC(17), 1, 0 },
		{ AUDIO_DIG_CFG, 0x8080, 0 }, { AUDIO_DIG_CFG1, 0x0080, 0 },
		{ AFE_UL_DL_CON0, 1, 0 },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(idle); i++) {
		int ret = expect(p->map, idle[i].reg, idle[i].mask, 0);

		if (ret)
			return ret == -EIO ? -EBUSY : ret;
	}
	return 0;
}

/* +eca700..+eca7e0 and +ecbf98..+ecc134. Keep clock and sync on
 * shutdown as the CLK_P2 path does. SET/CLR are write-only aliases.
 */
static int pad(struct mt6359_priv *p, u16 reg, u16 mask, u16 clear, u16 set)
{
	int ret = regmap_write(p->map, GPIO_CLR(reg), clear);

	if (!ret)
		ret = regmap_write(p->map, GPIO_SET(reg), set);
	return ret ?: field(p, reg, mask, set);
}

static int playback_gpio(struct mt6359_priv *p, bool on)
{
	int ret;

	if (on) {
		ret = pad(p, GPIO_MODE2, 0x0fff, 0x0ffe, 0x0249);
		return ret ?: pad(p, GPIO_MODE3, 0x0007, 0x0006, 0x0001);
	}
	ret = regmap_write(p->map, GPIO_CLR(GPIO_MODE2), 0x0ff8);
	remember(&ret, field(p, GPIO_MODE2, 0x0ff8, 0));
	remember(&ret, field(p, GPIO_DIR0, 0x0e00, 0));
	return ret;
}

static int capture_gpio(struct mt6359_priv *p, bool on)
{
	int ret;

	if (on) {
		ret = pad(p, GPIO_MODE3, 0x0e00, 0x0e00, 0x0200);
		return ret ?: pad(p, GPIO_MODE4, 0x003f, 0x003f, 0x0009);
	}
	ret = regmap_write(p->map, GPIO_CLR(GPIO_MODE3), 0x0e00);
	remember(&ret, field(p, GPIO_MODE3, 0x0e00, 0));
	remember(&ret, regmap_write(p->map, GPIO_CLR(GPIO_MODE4), 0x003f));
	remember(&ret, field(p, GPIO_MODE4, 0x003f, 0));
	remember(&ret, field(p, GPIO_DIR0, 0xe000, 0));
	remember(&ret, field(p, GPIO_DIR1, 0x0003, 0));
	return ret;
}

/* +eca91c..+eca9bc. Do not collapse the two TX FIFO writes. */
static int mtkaif_tx(struct mt6359_priv *p, bool on)
{
	static const struct mt_write enable[] = {
		{ AFE_ADDA_MTKAIF_CFG0, 0xffff, 0x0210 },
		{ AFE_AUD_PAD_TOP, 0xff00, 0x3800 },
		{ AFE_AUD_PAD_TOP, 0xff00, 0x3900 },
	};

	return on ? APPLY(p, enable) :
		    field(p, AFE_AUD_PAD_TOP, 0xff00, 0x3000);
}

static int phases(struct mt6359_priv *p, u16 a, u16 b, bool off)
{
	struct mt_write phase[] = {
		{ AUDIO_DIG_CFG, 0x007f, a },
		{ AUDIO_DIG_CFG, 0x7f00, a },
		{ AUDIO_DIG_CFG1, 0x007f, b },
	};

	return sequence(p, phase, ARRAY_SIZE(phase), off);
}

static bool busy(struct mt6359_priv *p)
{
	return p->opened || p->switching || p->testing || p->awaiting_result ||
	       p->cal_power || p->powered || p->supply || p->out_reg;
}

int mt6359_set_codec_ops(struct snd_soc_component *c,
			 struct mt6359_codec_ops *ops)
{
	struct mt6359_priv *p = codec_private(c);
	int ret = 0;

	if (!p || !ops)
		return -EINVAL;
	mutex_lock(&p->lock);
	if (busy(p) || !p->bound || p->removing)
		ret = -EBUSY;
	else
		p->ops = *ops;
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6359_set_codec_ops);

int mt6359_set_mtkaif_protocol(struct snd_soc_component *c, int protocol)
{
	struct mt6359_priv *p = codec_private(c);
	int ret = 0;

	if (!p)
		return -ENODEV;
	if (protocol != MT6359_MTKAIF_PROTOCOL_2_CLK_P2)
		return -EOPNOTSUPP;
	mutex_lock(&p->lock);
	if (busy(p) || !p->bound || p->removing || p->suspended)
		ret = -EBUSY;
	else if (p->fault)
		ret = p->fault;
	else
		p->protocol = true;
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6359_set_mtkaif_protocol);

static int cal_power_get(struct mt6359_priv *p)
{
	int ret;

	if (p->cal_power)
		return -EBUSY;
	ret = regulator_enable(p->vaud18);
	if (ret)
		return ret;
	p->cal_power = true;
	return check_rail(p, p->vaud18);
}

static int cal_power_put(struct mt6359_priv *p)
{
	int ret;

	if (!p->cal_power)
		return 0;
	ret = regulator_disable(p->vaud18);
	if (!ret)
		p->cal_power = false;
	return ret;
}

/* +eca9c8..+ecab50. The caller owns the AFE test pattern and clocks.
 * Always try both pads even if the first operation fails. A failed
 * phase sweep must not leave the last trial as the admitted setting.
 */
static int end_calibration(struct mt6359_priv *p, bool rollback)
{
	static const struct mt_write stop[] = {
		{ AUDIO_DIG_CFG, 0x8000, 0 }, { AUDIO_DIG_CFG, 0x0080, 0 },
		{ AUDIO_DIG_CFG1, 0x0080, 0 },
		{ AUD_TOP_CKPDN_CON0, 0x0066, 0x0066 },
		{ AUDENC(23), 0x0002, 0 }, { AUDENC(23), 0x0001, 0 },
		{ AUDDEC(13), 0x0010, 0x0010 }, { DCXO_CW12, 0x2000, 0 },
	};
	int ret = 0, err;

	if (p->testing) {
		ret = UNDO(p, stop);
		remember(&ret, mtkaif_tx(p, false));
		remember(&ret, playback_gpio(p, false));
		remember(&ret, capture_gpio(p, false));
		p->testing = false;
	}
	if ((rollback || ret) && p->restore_phases) {
		err = p->cal_power ? 0 : cal_power_get(p);
		if (!err)
			err = phases(p, p->saved[0], p->saved[1], true);
		if (!err)
			p->restore_phases = false;
		remember(&ret, err);
	}
	remember(&ret, cal_power_put(p));
	if (ret) {
		remember(&p->cleanup, ret);
		remember(&p->fault, ret);
	}
	return ret;
}

int mt6359_mtkaif_calibration_enable(struct snd_soc_component *c)
{
	static const struct mt_write clock_and_loop[] = {
		{ DCXO_CW12, 0x2000, 0x2000 },
		{ AUDDEC(13), 0x0010, 0 },
		{ AUDENC(23), 0x0002, 0 }, { AUDENC(23), 0x0001, 1 },
		{ AUD_TOP_CKPDN_CON0, 0x0066, 0 },
		{ AUDIO_DIG_CFG, 0x8000, 0x8000 },
		{ AUDIO_DIG_CFG, 0x0080, 0x0080 },
		{ AUDIO_DIG_CFG1, 0x0080, 0x0080 },
	};
	struct mt6359_priv *p = codec_private(c);
	unsigned int dig0, dig1;
	int ret;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	if (!p->protocol || !p->bound || p->removing || p->suspended ||
	    busy(p) || p->fault) {
		ret = p->fault ?: -EBUSY;
		goto out;
	}
	p->calibrated = false;
	p->written = false;
	ret = cal_power_get(p);
	if (!ret)
		ret = idle_hardware(p);
	if (!ret)
		ret = regmap_read(p->map, AUDIO_DIG_CFG, &dig0);
	if (!ret)
		ret = regmap_read(p->map, AUDIO_DIG_CFG1, &dig1);
	if (ret)
		goto fail;
	p->saved[0] = dig0 & 0x7f7f;
	p->saved[1] = dig1 & 0x007f;
	p->testing = true;
	/* +ecb164. Initial Schmitt inputs, without the HP or fuse path. */
	ret = field(p, SMT_CON1, 0x3ff0, 0x3ff0);
	if (!ret)
		ret = playback_gpio(p, true);
	if (!ret)
		ret = capture_gpio(p, true);
	if (!ret)
		ret = mtkaif_tx(p, true);
	if (!ret)
		ret = APPLY(p, clock_and_loop);
	if (!ret)
		goto out;
fail:
	end_calibration(p, true);
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6359_mtkaif_calibration_enable);

int mt6359_set_mtkaif_calibration_phase(struct snd_soc_component *c,
					int phase_1, int phase_2, int phase_3)
{
	struct mt6359_priv *p = codec_private(c);
	int ret;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	if (!p->testing || !p->cal_power || p->fault) {
		ret = p->fault ?: -EPERM;
		goto out;
	}
	if ((unsigned int)phase_1 > MT6359_PHASE_MAX ||
	    (unsigned int)phase_2 > MT6359_PHASE_MAX ||
	    (unsigned int)phase_3 > MT6359_PHASE_MAX) {
		ret = -ERANGE;
		goto fail;
	}
	p->phase[0] = phase_1 | (phase_2 << 8);
	p->phase[1] = phase_3;
	p->restore_phases = true;
	ret = phases(p, p->phase[0], p->phase[1], false);
	if (!ret) {
		p->written = true;
		goto out;
	}
fail:
	p->written = false;
	remember(&p->fault, ret);
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6359_set_mtkaif_calibration_phase);

int mt6359_mtkaif_calibration_disable(struct snd_soc_component *c)
{
	struct mt6359_priv *p = codec_private(c);
	int ret;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	if (!p->testing) {
		ret = p->fault ?: -EALREADY;
	} else {
		ret = end_calibration(p, !p->written || p->fault);
		p->awaiting_result = true;
		ret = ret ?: p->fault;
	}
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6359_mtkaif_calibration_disable);

int mt6359_mtkaif_calibration_result(struct snd_soc_component *c, bool valid)
{
	struct mt6359_priv *p = codec_private(c);
	int ret = 0;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	if (!p->awaiting_result && !p->testing) {
		ret = p->fault ?: -EPROTO;
		goto out;
	}
	if (valid && !p->testing && !p->cal_power && p->awaiting_result &&
	    p->written && !p->fault && p->bound && !p->removing) {
		p->calibrated = true;
		p->restore_phases = false;
	} else {
		p->calibrated = false;
		ret = end_calibration(p, true);
		ret = ret ?: p->fault ?: (valid ? -EPROTO : 0);
	}
	p->awaiting_result = false;
	p->written = false;
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6359_mtkaif_calibration_result);

/* BL8000 +ecd420..+ecd49c selects the 6.5 MHz ADC clock. */
static int adc_clock(struct mt6359_priv *p, bool on)
{
	static const struct mt_write up[] = {
		{ AUDENC(5), 1, 1 }, { AUDENC(5), 0x18, 0 },
		{ AUDENC(5), 6, 0 }, { AUDENC(5), 0x60, 0x20 },
	};
	static const struct mt_write down[] = {
		{ AUDENC(5), 0x18, 0 }, { AUDENC(5), 6, 0 },
		{ AUDENC(5), 0x60, 0 }, { AUDENC(5), 1, 0 },
	};

	return on ? APPLY(p, up) : UNDO(p, down);
}

/* +ecd514..+ecd5b8. Bit 3 selects another clock path. */
static int dcc_clock(struct mt6359_priv *p, bool on)
{
	static const struct mt_write up[] = {
		{ AFE_DCCLK_CFG0, 0xfff7, 0x2062 },
		{ AFE_DCCLK_CFG0, 0xfff7, 0x2060 },
		{ AFE_DCCLK_CFG0, 0xfff7, 0x2061 },
		{ AFE_DCCLK_CFG1, 0xffff, 0x0100 },
	};
	static const struct mt_write down[] = {
		{ AFE_DCCLK_CFG0, 0xfff7, 0x2060 },
		{ AFE_DCCLK_CFG0, 0xfff7, 0x2062 },
	};

	return on ? APPLY(p, up) : UNDO(p, down);
}

/* +ecdd88, +ecde88 and +ecdf34. DCC, no ECM or low-power mode.
 * AIN2 requires both bias supplies per +1ac3288/+1ac32a8.
 */
static int mic_bias(struct mt6359_priv *p, unsigned int index, bool on)
{
	u16 reg = AUDENC(15 + index);
	int ret;

	if (!on) {
		ret = field(p, reg, 1, 0);
		if (index != 1)
			remember(&ret, field(p, reg, 0xff74, 0));
		return ret;
	}
	if (index == 1) {
		ret = field(p, reg, 0x0174, 0x0060);
	} else {
		ret = field(p, reg, 0xff00, 0);
		if (!ret)
			ret = field(p, reg, 0x0070, 0x0020);
	}
	if (!ret)
		ret = field(p, reg, 4, 0);
	return ret ?: field(p, reg, 1, 1);
}

/* +ecf73c and +ecda3c..+ecdd84. Enable DCC and precharge before
 * the preamplifier. ADC completion, not a timer alone, ends precharge.
 */
static int preamp(struct mt6359_priv *p, unsigned int index, bool on)
{
	u16 reg = AUDENC(index);
	unsigned int sel = p->mux[M_PGA_L + index];
	int ret;

	if (!on) {
		ret = field(p, reg, PGA_ENABLE, 0);
		remember(&ret, field(p, reg, PGA_DCC | PGA_PRECHARGE, 0));
		remember(&ret, field(p, reg, 0x07c0, 0));
		return ret;
	}
	if (!sel || p->mux[M_ADC_L + index] != 2)
		return -EINVAL;
	ret = field(p, reg, 0x00c0, sel << 6);
	if (!ret)
		ret = field(p, reg, PGA_DCC, PGA_DCC);
	if (!ret)
		ret = field(p, reg, PGA_PRECHARGE, PGA_PRECHARGE);
	if (!ret)
		ret = field(p, reg, PGA_ENABLE, PGA_ENABLE);
	if (!ret)
		ret = field(p, reg, 0x0700, p->gain[G_MIC1 + index] << 8);
	if (!ret)
		usleep_range(1000, 1050);
	return ret;
}

/* BL8000-specific +ecec28..+eced48, tables +1acfa38 and +1acfa44.
 * The saturating code toggles only the affected ADC. Both waits and
 * the post-toggle read of CON10 (including for channel 3) are real.
 */
static int mt6359_rc_reset(struct mt6359_priv *p, unsigned int index)
{
	static const u16 reg[] = { AUDENC(10), AUDENC(10), AUDENC(9) };
	static const u8 shift[] = { 0, 8, 6 };
	unsigned int value;
	int ret;

	usleep_range(500, 520);
	ret = regmap_read(p->map, reg[index], &value);
	if (ret)
		return ret;
	value = (value >> shift[index]) & 0x1f;
	if (!value || value == 0x1f) {
		ret = field(p, AUDENC(index), ADC_ENABLE, 0);
		if (!ret)
			ret = field(p, AUDENC(index), ADC_ENABLE, ADC_ENABLE);
		if (!ret)
			ret = regmap_read(p->map, AUDENC(10), &value);
	}
	usleep_range(500, 520);
	return ret;
}

static int adc(struct mt6359_priv *p, unsigned int index, bool on)
{
	u16 reg = AUDENC(index);
	unsigned int sel = p->mux[M_ADC_L + index];
	int ret;

	if (!on) {
		ret = field(p, reg, ADC_ENABLE, 0);
		remember(&ret, field(p, reg, 0x6000 | PGA_PRECHARGE, 0));
		return ret;
	}
	/* The right converter also requests ADC_L_EN (+1ac2f68). */
	if (sel != 2 && (index || sel || p->mux[M_ADC_R] != 2))
		return -EINVAL;
	ret = field(p, reg, 0x6000, sel << 13);
	if (!ret)
		ret = field(p, reg, ADC_ENABLE, ADC_ENABLE);
	if (!ret)
		ret = mt6359_rc_reset(p, index);
	return ret ?: field(p, reg, PGA_PRECHARGE, 0);
}

/* +ecbdec..+ecbf4c. The first pair shares the FIFO clock in bit 1. */
static int sdm(struct mt6359_priv *p, bool third, bool on)
{
	u16 data = third ? AFUNC_AUD_CON11 : AFUNC_AUD_CON2;
	u16 clock = third ? AFUNC_AUD_CON9 : AFUNC_AUD_CON0;
	u16 mask = third ? 0xffff : 0xfffd;
	struct mt_write up[] = {
		{ AFE_TOP_CON0, BIT(0), 0 },
		{ data, mask, 0x0006 }, { clock, 0xffff, 0xcba1 },
		{ data, mask, 0x0003 }, { data, mask, 0x000b },
	};
	struct mt_write down[] = {
		{ data, mask, 0 }, { clock, 0xffff, 0xcba0 },
	};

	return on ? APPLY(p, up) : UNDO(p, down);
}

static int capture_tx(struct mt6359_priv *p, bool on)
{
	u16 miso;
	int ret;

	if (!on)
		return mtkaif_tx(p, false);
	miso = p->mux[M_MISO0] | p->mux[M_MISO1] << 2 |
	       p->mux[M_MISO2] << 8;
	ret = field(p, AFE_MTKAIF_MUX_CFG, 0x030f, miso);
	if (!ret)
		ret = field(p, AFE_TOP_CON0, BIT(1) | BIT(3), 0);
	return ret ?: mtkaif_tx(p, true);
}

/* A checked copy of the supply subsequences at +1ac4548, stride 0x148.
 * DAPM still owns the shared paths. A failed register write cannot be
 * treated as a successful stage just because the core logged the error.
 */
struct mt_step {
	u16 reg, mask, on, off;
	u16 delay_on, delay_off;
};

#define INVERTED(reg, bit) { (reg), BIT(bit), 0, BIT(bit) }
#define POSITIVE(reg, bit) { (reg), BIT(bit), BIT(bit), 0 }
static const struct mt_step steps[SUPPLIES] = {
	[CLK_BUF] = POSITIVE(DCXO_CW12, 13),
	[AUDGLB] = INVERTED(AUDDEC(13), 4),
	[CLKSQ] = POSITIVE(AUDENC(23), 0),
	[DEC_CLK] = POSITIVE(AUDDEC(13), 0),
	[NCP_CK] = INVERTED(AUD_TOP_CKPDN_CON0, 6),
	[ZCD_CK] = INVERTED(AUD_TOP_CKPDN_CON0, 5),
	[AUDIF_CK] = INVERTED(AUD_TOP_CKPDN_CON0, 2),
	[AUD_CK] = { AUD_TOP_CKPDN_CON0, 2, 0, 2, 250, 250 },
	[TOP_DAC] = INVERTED(AUDIO_TOP_CON0, 6),
	[TOP_ADC] = INVERTED(AUDIO_TOP_CON0, 5),
	[TOP_ADC6] = INVERTED(AUDIO_TOP_CON0, 4),
	[TOP_I2S] = INVERTED(AUDIO_TOP_CON0, 3),
	[TOP_PWR] = INVERTED(AUDIO_TOP_CON0, 2),
	[TOP_RESERVED] = INVERTED(AUDIO_TOP_CON0, 0),
	[TOP_AFE] = { AUDIO_TOP_CON0, 0x80, 0, 0x80, 250, 250 },
	[FIFO_CK] = POSITIVE(AFUNC_AUD_CON2, 1),
	[NCP] = POSITIVE(AFE_NCP_CFG0, 0),
	[AFE_ON] = POSITIVE(AFE_UL_DL_CON0, 0),
	[DL_SRC] = POSITIVE(AFE_DL_SRC2_CON0_L, 0),
	[ESD_RESIST] = { AUDDEC(2), 0x0100, 0x0100, 0, 250, 0 },
	[LDO_REMOTE] = POSITIVE(AUDDEC(14), 2),
	[LDO] = POSITIVE(AUDDEC(14), 0),
	[NVREG] = { AUDDEC(14), 0x10, 0x10, 0, 100, 0 },
	[IBIST] = INVERTED(AUDDEC(12), 8),
	[UL_SRC] = POSITIVE(AFE_UL_SRC_CON0_L, 0),
	[UL_SRC34] = POSITIVE(AFE_ADDA6_UL_SRC_CON0_L, 0),
};

static int set_step(struct mt6359_priv *p, unsigned int id, bool on)
{
	const struct mt_step *s = &steps[id];
	int ret = 0;

	switch (id) {
	case DL_GPIO:
		return playback_gpio(p, on);
	case UL_GPIO:
		return capture_gpio(p, on);
	case CLKSQ:
		if (on)
			ret = field(p, AUDENC(23), 0x0002, 0);
		break;
	case ADC_CLKGEN:
		return adc_clock(p, on);
	case DCC_CLK:
		return dcc_clock(p, on);
	case BIAS0 ... BIAS2:
		return mic_bias(p, id - BIAS0, on);
	case SDM:
	case SDM3:
		return sdm(p, id == SDM3, on);
	case NCP:
		if (on)
			ret = field(p, AFE_NCP_CFG0, 0xffff, 0xc800);
		break;
	case PGA_L ... PGA_3:
		return preamp(p, id - PGA_L, on);
	case ADC_L ... ADC_3:
		return adc(p, id - ADC_L, on);
	case MTKAIF_TX:
		return capture_tx(p, on);
	case UL_SRC:
	case UL_SRC34:
		if (on)
			ret = field(p, s->reg, BIT(1), 0);
		break;
	}
	if (ret || !s->reg)
		return ret ?: -EINVAL;
	if (!on && s->delay_off)
		usleep_range(s->delay_off, s->delay_off + 20);
	ret = field(p, s->reg, s->mask, on ? s->on : s->off);
	if (!ret && on && s->delay_on)
		usleep_range(s->delay_on, s->delay_on + 20);
	return ret;
}

static int zcd_on(struct mt6359_priv *p, bool line)
{
	const struct mt_write on[] = {
		{ AUDDEC(11), 0x7, line ? 0 : 2 },
		{ ZCD(0), 0x40, 0 }, { ZCD(0), 0x30, 0 },
		{ ZCD(0), 0x0e, 0x0a }, { ZCD(0), 0x01, 1 },
	};

	return APPLY(p, on);
}

/* +eccb3c..+ecd1b4. Keep bit 4 (short-circuit disable) CLEAR.
 * Do not expose the factory test selector or enable the HP circuitry.
 * The last mux selection is deferred until the matching DAI START.
 */
static int output_on(struct mt6359_priv *p, bool line)
{
	u16 reg = line ? AUDDEC(7) : AUDDEC(6);
	bool third = line && p->mux[M_LO] == 2;
	int id = third ? 1 : 0;
	unsigned int vol = p->gain[line ? G_LO : G_RCV];
	const struct mt_write bias[] = {
		{ reg, OUT_SELECT | OUT_CORE | OUT_BIAS | OUT_SC_DISABLE, 0 },
		{ AUDDEC(11), line ? 0xe000 : 0x1c00, line ? 0x4000 : 0x0800 },
		{ AUDDEC(12), 0xc0, 0x40 },
		{ AUDDEC(12), line ? 0x30 : 0x0c, line ? 0x10 : 4 },
	};
	unsigned long flags;
	int ret;

	if (p->out_reg || !p->supply || !(p->prepared & MT_DL(id)) ||
	    !(p->powered & BIT_ULL(third ? SDM3 : SDM)) ||
	    !(p->powered & BIT_ULL(DL_SRC)) || !(p->powered & BIT_ULL(IBIST)))
		return -ENOLINK;
	if ((line && (!p->mux[M_LO] || p->mux[M_RCV])) ||
	    (!line && (p->mux[M_RCV] != 2 || p->mux[M_LO])))
		return -EINVAL;

	spin_lock_irqsave(&p->gate, flags);
	p->out_reg = reg;
	p->out_mux = 0;
	spin_unlock_irqrestore(&p->gate, flags);

	ret = zcd_on(p, line);
	if (!ret)
		ret = APPLY(p, bias);
	if (!ret)
		ret = field(p, reg, line ? 0x0100 : 0x0080,
			    line ? 0x0100 : 0x0080);
	if (!ret && !line)
		ret = field(p, AUDDEC(10), 0x7000, 0x7000);
	if (!ret)
		ret = field(p, reg, OUT_BIAS, OUT_BIAS);
	if (!ret)
		ret = field(p, reg, OUT_CORE, OUT_CORE);
	if (!ret)
		ret = field(p, line ? ZCD(1) : ZCD(3), 0x1f, vol ? 0x12 : OUT_MIN);
	if (ret)
		return ret;

	if (third)
		ret = field(p, AUDDEC(7), 0x3000, 0x3000);
	else
		ret = field(p, AUDDEC(0), 0x000f, 0x0009);
	if (!ret && line && !third) {
		/* +ecd174..+ecd190. Preserve unrelated decoder fields. */
		ret = field(p, AUDDEC(9), 0xf201, 0xf200);
		if (!ret)
			usleep_range(100, 120);
	} else if (!ret) {
		ret = field(p, AUDDEC(9), 0xf201, 1);
	}
	if (!ret)
		ret = expect(p->map, reg,
			     OUT_CORE | OUT_BIAS | OUT_SELECT | OUT_SC_DISABLE,
			     OUT_CORE | OUT_BIAS);
	if (!ret) {
		spin_lock_irqsave(&p->gate, flags);
		p->out_mux = line ? p->mux[M_LO] << 2 : 8;
		p->armed |= MT_DL(id);
		spin_unlock_irqrestore(&p->gate, flags);
	}
	return ret;
}

/* Close the mux before dropping DAC power or driver bias. Unlike the
 * vendor path, explicitly drop DAC3 as well when leaving playback.
 */
static int output_off(struct mt6359_priv *p)
{
	static const struct mt_write zcd_off[] = {
		{ AUDDEC(11), 7, 4 }, { ZCD(0), 0xffff, 0 },
	};
	unsigned long flags;
	bool line, third;
	u16 reg = p->out_reg;
	int ret;

	if (!reg)
		return 0;
	line = reg == AUDDEC(7);
	third = line && p->mux[M_LO] == 2;
	spin_lock_irqsave(&p->gate, flags);
	p->armed &= ~OUT_MASK;
	p->running &= ~OUT_MASK;
	p->out_mux = 0;
	ret = field(p, reg, OUT_SELECT, 0);
	spin_unlock_irqrestore(&p->gate, flags);

	if (third)
		remember(&ret, field(p, reg, 0x3000, 0));
	else
		remember(&ret, field(p, AUDDEC(0), 0x000f, 0));
	remember(&ret, field(p, line ? ZCD(1) : ZCD(3), 0x1f, OUT_MIN));
	remember(&ret, field(p, reg, OUT_CORE, 0));
	remember(&ret, field(p, reg, OUT_BIAS, 0));
	remember(&ret, UNDO(p, zcd_off));
	if (!ret) {
		spin_lock_irqsave(&p->gate, flags);
		p->out_reg = 0;
		spin_unlock_irqrestore(&p->gate, flags);
	}
	return ret;
}

static int disable_step(struct mt6359_priv *p, unsigned int id)
{
	int ret;

	if (!(p->powered & BIT_ULL(id)))
		return 0;
	ret = set_step(p, id, false);
	if (!ret)
		p->powered &= ~BIT_ULL(id);
	return ret;
}

/* Also used on a partial PMU. The core logs a failed DAPM callback but
 * still walks the list, so revoke every START before unwinding. Never
 * force-disable a shared rail or undo another VAUD18 consumer's vote.
 */
static int quiet(struct mt6359_priv *p)
{
	unsigned long flags;
	int i, ret = 0, err;

	lockdep_assert_held(&p->lock);
	spin_lock_irqsave(&p->gate, flags);
	p->armed = 0;
	p->running = 0;
	spin_unlock_irqrestore(&p->gate, flags);
	if (p->supply) {
		ret = output_off(p);
		for (i = SUPPLIES - 1; i >= 0; i--)
			remember(&ret, disable_step(p, i));
		err = regulator_disable(p->supply);
		if (!err)
			p->supply = NULL;
		remember(&ret, err);
	}
	remember(&p->cleanup, ret);
	return ret;
}

static void fail_locked(struct mt6359_priv *p, int error)
{
	lockdep_assert_held(&p->lock);
	cmpxchg(&p->fault, 0, error);
	quiet(p);
}

static void mt6359_fault_work(struct work_struct *work)
{
	struct mt6359_priv *p = container_of(work, struct mt6359_priv, fail_work);

	mutex_lock(&p->lock);
	quiet(p);
	mutex_unlock(&p->lock);
}

/* +1ac4690. The native regulator callback is used with zero delay.
 * Check its actual provider before enabling and status after enabling.
 */
static int vaud_event(struct snd_soc_dapm_widget *w,
		      struct snd_kcontrol *control, int event)
{
	struct mt6359_priv *p = codec_private(snd_soc_dapm_to_component(w->dapm));
	int ret = 0;

	mutex_lock(&p->lock);
	if (event == SND_SOC_DAPM_PRE_PMU) {
		if (!p->bound || !p->calibrated || p->suspended ||
		    p->removing || p->testing || p->fault || p->supply ||
		    !p->prepared || IS_ERR_OR_NULL(w->regulator) ||
		    regulator_get_regmap(w->regulator) != p->pmic) {
			ret = p->fault ?: -ENOLINK;
			goto done;
		}
		ret = dapm_regulator_event(w, control, event);
		if (!ret) {
			p->supply = w->regulator;
			ret = check_rail(p, p->supply);
		}
		if (!ret)
			ret = idle_hardware(p);
		if (!ret)
			ret = expect(p->map, AUDIO_DIG_CFG, 0x7f7f, p->phase[0]);
		if (!ret)
			ret = expect(p->map, AUDIO_DIG_CFG1, 0x007f, p->phase[1]);
	} else if (p->supply) {
		if (p->powered || p->out_reg || p->supply != w->regulator)
			ret = -EBUSY;
		else {
			ret = dapm_regulator_event(w, control, event);
			if (!ret)
				p->supply = NULL;
		}
	}
done:
	if (ret)
		fail_locked(p, ret);
	mutex_unlock(&p->lock);
	return ret;
}

static int supply_event(struct snd_soc_dapm_widget *w,
			struct snd_kcontrol *control, int event)
{
	struct mt6359_priv *p = codec_private(snd_soc_dapm_to_component(w->dapm));
	unsigned int id = (const struct mt_step *)w->priv - steps;
	int ret = 0;

	if (id >= SUPPLIES)
		return -EINVAL;
	mutex_lock(&p->lock);
	if (event == SND_SOC_DAPM_PRE_PMU) {
		if (!p->supply || p->fault || !p->calibrated || p->removing) {
			ret = p->fault ?: -EHOSTDOWN;
		} else if (!(p->powered & BIT_ULL(id))) {
			/* Mark before writing, including an ambiguous PMIF failure. */
			p->powered |= BIT_ULL(id);
			ret = set_step(p, id, true);
		}
	} else if (p->supply) {
		ret = disable_step(p, id);
	}
	if (ret)
		fail_locked(p, ret);
	mutex_unlock(&p->lock);
	return ret;
}

static int output_event(struct snd_soc_dapm_widget *w, int event, bool line)
{
	struct mt6359_priv *p = codec_private(snd_soc_dapm_to_component(w->dapm));
	int ret = 0;

	mutex_lock(&p->lock);
	if (event == SND_SOC_DAPM_PRE_PMU)
		ret = p->fault ?: output_on(p, line);
	else if (p->supply && p->out_reg == (line ? AUDDEC(7) : AUDDEC(6)))
		ret = output_off(p);
	if (ret)
		fail_locked(p, ret);
	mutex_unlock(&p->lock);
	return ret;
}

static int mt_rcv_event(struct snd_soc_dapm_widget *w,
			struct snd_kcontrol *control, int event)
{
	return output_event(w, event, false);
}

static int mt_lo_event(struct snd_soc_dapm_widget *w,
		       struct snd_kcontrol *control, int event)
{
	return output_event(w, event, true);
}

static bool path_on(struct mt6359_priv *p, unsigned int miso)
{
	unsigned int lane = p->mux[M_MISO0 + miso];

	if (lane > 2)
		return false;
	return (p->powered & BIT_ULL(PGA_L + lane)) &&
	       (p->powered & BIT_ULL(ADC_L + lane)) &&
	       (p->powered & BIT_ULL(lane == 2 ? UL_SRC34 : UL_SRC));
}

static int capture_event(struct snd_soc_dapm_widget *w,
			 struct snd_kcontrol *control, int event)
{
	struct mt6359_priv *p = codec_private(snd_soc_dapm_to_component(w->dapm));
	unsigned long flags, mask = MT_UL(w->shift);
	int ret = 0;

	mutex_lock(&p->lock);
	if (event == SND_SOC_DAPM_POST_PMU) {
		if (!p->supply || p->fault || !(p->prepared & mask) ||
		    !(p->powered & BIT_ULL(MTKAIF_TX)) ||
		    !(p->powered & BIT_ULL(DCC_CLK)) ||
		    !(p->powered & BIT_ULL(AFE_ON)) ||
		    !(w->shift ? path_on(p, 2) : path_on(p, 0) && path_on(p, 1)))
			ret = p->fault ?: -ENOLINK;
	}
	spin_lock_irqsave(&p->gate, flags);
	if (!ret && event == SND_SOC_DAPM_POST_PMU)
		p->armed |= mask;
	else {
		p->armed &= ~mask;
		p->running &= ~mask;
	}
	spin_unlock_irqrestore(&p->gate, flags);
	if (ret)
		fail_locked(p, ret);
	mutex_unlock(&p->lock);
	return ret;
}

/* Production selectors only. The board has one confirmed handset mic.
 * Idle selections cannot request microphone bias. Reserve the hardware
 * index for the undocumented direct ADC path but never connect it.
 */
static const char * const rcv_text[] = { "Open", "Mute", "Voice Playback" };
static const char * const lo_text[] = { "Open", "Playback_L_DAC", "Playback" };
static const char * const normal[] = { "Normal Path" };
static const char * const amic[] = { "AMIC" };
static const char * const miso[] = { "UL1_CH1", "UL1_CH2", "UL2_CH1" };
static const char * const pga_l[] = { "None", "AIN0", "AIN1" };
static const char * const pga_r[] = { "None", "AIN2", "AIN3", "AIN0" };
static const char * const pga_3[] = { "None", "AIN3", "AIN2" };
static const char * const adc_l[] = { "Idle", "AIN0", "Left Preamplifier" };
static const char * const adc_r[] = { "Idle", "AIN0", "Right Preamplifier" };
static const char * const adc_3[] = { "Idle", "AIN0", "Preamplifier" };

#define VIRTUAL(names) SOC_ENUM_SINGLE(SND_SOC_NOPM, 0, ARRAY_SIZE(names), names)
static const struct soc_enum selectors[MUX_COUNT] = {
	[M_RCV] = VIRTUAL(rcv_text), [M_LO] = VIRTUAL(lo_text),
	[M_DAC] = VIRTUAL(normal), [M_AIF1] = VIRTUAL(normal),
	[M_AIF2] = VIRTUAL(normal), [M_UL1] = VIRTUAL(amic),
	[M_UL2] = VIRTUAL(amic),
	[M_MISO0] = VIRTUAL(miso), [M_MISO1] = VIRTUAL(miso),
	[M_MISO2] = VIRTUAL(miso),
	[M_PGA_L] = VIRTUAL(pga_l), [M_PGA_R] = VIRTUAL(pga_r),
	[M_PGA_3] = VIRTUAL(pga_3),
	[M_ADC_L] = VIRTUAL(adc_l), [M_ADC_R] = VIRTUAL(adc_r),
	[M_ADC_3] = VIRTUAL(adc_3),
};

/* Do not hold the codec mutex across DAPM or DPCM callbacks. Hardware
 * fields are applied by their owner after the actual supply is ready.
 */
static int mux_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct mt6359_priv *p = codec_private(snd_soc_dapm_kcontrol_component(k));
	const struct soc_enum *e = (const struct soc_enum *)k->private_value;
	unsigned int id = e - selectors, value = u->value.enumerated.item[0];
	int ret = 0;

	if (id >= MUX_COUNT || value >= e->items)
		return -EINVAL;
	if (id >= M_ADC_L && value == 1)
		return -EOPNOTSUPP;
	mutex_lock(&p->lock);
	if (p->mux[id] == value && !p->switching)
		goto out;
	if (busy(p) || p->suspended || p->removing || p->fault) {
		ret = p->fault ?: -EBUSY;
		goto out;
	}
	if (value && ((id == M_RCV && p->mux[M_LO]) ||
		      (id == M_LO && p->mux[M_RCV]))) {
		ret = -EBUSY;
		goto out;
	}
	p->switching = true;
	mutex_unlock(&p->lock);
	ret = snd_soc_dapm_put_enum_double(k, u);
	mutex_lock(&p->lock);
	if (ret >= 0)
		p->mux[id] = value;
	p->switching = false;
out:
	mutex_unlock(&p->lock);
	return ret;
}

#define SELECT(id, text) [id] = SOC_DAPM_ENUM_EXT(text, selectors[id], \
				snd_soc_dapm_get_enum_double, mux_put)
static const struct snd_kcontrol_new mux_controls[MUX_COUNT] = {
	SELECT(M_RCV, "RCV Select"), SELECT(M_LO, "LO Select"),
	SELECT(M_DAC, "DAC Select"), SELECT(M_AIF1, "AIF Out Select"),
	SELECT(M_AIF2, "AIF Out Select"), SELECT(M_UL1, "UL_SRC_MUX Select"),
	SELECT(M_UL2, "UL_SRC_MUX Select"),
	SELECT(M_MISO0, "MISO_MUX Select"), SELECT(M_MISO1, "MISO_MUX Select"),
	SELECT(M_MISO2, "MISO_MUX Select"), SELECT(M_PGA_L, "PGA L Select"),
	SELECT(M_PGA_R, "PGA R Select"), SELECT(M_PGA_3, "PGA 3 Select"),
	SELECT(M_ADC_L, "ADC L Select"), SELECT(M_ADC_R, "ADC R Select"),
	SELECT(M_ADC_3, "ADC 3 Select"),
};

/* Only two attenuating playback settings. 0x1f is the vendor minimum,
 * not a hardware mute. Mute always disconnects the physical output.
 */
static const char * const dl_levels[] = { "-40Db", "-10Db" };
static const char * const ul_levels[] = { "0Db", "6Db", "12Db", "18Db" };
#define LEVELS(a) SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(a), a)
static const struct soc_enum gains[GAIN_COUNT] = {
	[G_RCV] = LEVELS(dl_levels), [G_LO] = LEVELS(dl_levels),
	[G_MIC1] = LEVELS(ul_levels), [G_MIC2] = LEVELS(ul_levels),
	[G_MIC3] = LEVELS(ul_levels),
};

static int gain_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct mt6359_priv *p = codec_private(snd_soc_kcontrol_component(k));
	const struct soc_enum *e = (const struct soc_enum *)k->private_value;
	unsigned int id = e - gains;

	if (id >= GAIN_COUNT)
		return -EINVAL;
	mutex_lock(&p->lock);
	u->value.enumerated.item[0] = p->gain[id];
	mutex_unlock(&p->lock);
	return 0;
}

static int gain_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct mt6359_priv *p = codec_private(snd_soc_kcontrol_component(k));
	const struct soc_enum *e = (const struct soc_enum *)k->private_value;
	unsigned int id = e - gains, val = u->value.enumerated.item[0];
	int ret = 0;

	if (id >= GAIN_COUNT || val >= e->items)
		return -EINVAL;
	mutex_lock(&p->lock);
	if (busy(p) || p->suspended || p->removing || p->fault)
		ret = p->fault ?: -EBUSY;
	else if (p->gain[id] != val) {
		p->gain[id] = val;
		ret = 1;
	}
	mutex_unlock(&p->lock);
	return ret;
}

static const struct snd_kcontrol_new gain_controls[] = {
	SOC_ENUM_EXT("Handset_PGA_GAIN", gains[G_RCV], gain_get, gain_put),
	SOC_ENUM_EXT("Lineout_PGAL_GAIN", gains[G_LO], gain_get, gain_put),
	SOC_ENUM_EXT("Audio_PGA1_Setting", gains[G_MIC1], gain_get, gain_put),
	SOC_ENUM_EXT("Audio_PGA2_Setting", gains[G_MIC2], gain_get, gain_put),
	SOC_ENUM_EXT("Audio_PGA3_Setting", gains[G_MIC3], gain_get, gain_put),
};

#define POWER_EVENTS (SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD)
#define SUPPLY(label, order, step) \
	{ .id = snd_soc_dapm_supply, .name = label, .subseq = order, \
	  .reg = SND_SOC_NOPM, .mask = 1, .on_val = 1, \
	  .priv = (void *)&steps[step], .event = supply_event, \
	  .event_flags = POWER_EVENTS }
#define JOIN(label) SND_SOC_DAPM_SUPPLY(label, SND_SOC_NOPM, 0, 0, NULL, 0)
#define SELECTOR(label, idx) SND_SOC_DAPM_MUX(label, SND_SOC_NOPM, 0, 0, \
					       &mux_controls[idx])
#define BLOCK(label) SND_SOC_DAPM_PGA(label, SND_SOC_NOPM, 0, 0, NULL, 0)

static const struct snd_soc_dapm_widget widgets[] = {
	{ .id = snd_soc_dapm_regulator_supply, .name = "vaud18",
	  .reg = SND_SOC_NOPM, .event = vaud_event, .event_flags = POWER_EVENTS },
	SUPPLY("CLK_BUF", 0, CLK_BUF),
	SUPPLY("AUDGLB", 2, AUDGLB),
	SUPPLY("DL_GPIO", 4, DL_GPIO),
	SUPPLY("UL_GPIO", 5, UL_GPIO),
	SUPPLY("CLKSQ Audio", 7, CLKSQ),
	SUPPLY("ADC_CLKGEN", 8, ADC_CLKGEN),
	SUPPLY("AUDDEC_CLK", 9, DEC_CLK),
	SUPPLY("AUDNCP_CK", 12, NCP_CK),
	SUPPLY("ZCD13M_CK", 12, ZCD_CK),
	SUPPLY("AUDIF_CK", 12, AUDIF_CK),
	SUPPLY("AUD_CK", 13, AUD_CK),
	SUPPLY("DCC_CLK", 14, DCC_CLK),
	SUPPLY("MIC_BIAS_0", 15, BIAS0),
	SUPPLY("MIC_BIAS_1", 15, BIAS1),
	SUPPLY("MIC_BIAS_2", 15, BIAS2),
	SUPPLY("AUDIO_TOP_DAC_CTL", 19, TOP_DAC),
	SUPPLY("AUDIO_TOP_ADC_CTL", 19, TOP_ADC),
	SUPPLY("AUDIO_TOP_ADDA6_ADC_CTL", 19, TOP_ADC6),
	SUPPLY("AUDIO_TOP_I2S_DL", 19, TOP_I2S),
	SUPPLY("AUDIO_TOP_PWR_CLK", 19, TOP_PWR),
	SUPPLY("AUDIO_TOP_PDN_RESERVED", 19, TOP_RESERVED),
	SUPPLY("AUDIO_TOP_AFE_CTL", 20, TOP_AFE),
	SUPPLY("SDM_FIFO_CLK", 21, FIFO_CK),
	SUPPLY("SDM", 22, SDM),
	SUPPLY("SDM_3RD", 22, SDM3),
	SUPPLY("NCP", 23, NCP),
	SUPPLY("AFE_ON", 24, AFE_ON),
	SUPPLY("AFE_DL_SRC", 25, DL_SRC),
	SUPPLY("ESD_RESIST", 26, ESD_RESIST),
	SUPPLY("LDO_REMOTE", 29, LDO_REMOTE),
	SUPPLY("LDO", 30, LDO),
	SUPPLY("NV_REGULATOR", 31, NVREG),
	SUPPLY("IBIST", 33, IBIST),
	SUPPLY("PGA_L_EN", 34, PGA_L),
	SUPPLY("PGA_R_EN", 34, PGA_R),
	SUPPLY("PGA_3_EN", 34, PGA_3),
	SUPPLY("ADC_L_EN", 35, ADC_L),
	SUPPLY("ADC_R_EN", 35, ADC_R),
	SUPPLY("ADC_3_EN", 35, ADC_3),
	SUPPLY("MTKAIF_TX", 36, MTKAIF_TX),
	SUPPLY("UL_SRC", 38, UL_SRC),
	SUPPLY("UL_SRC_34", 38, UL_SRC34),

	JOIN("AIFTX_Supply"), JOIN("DL Power Supply"), JOIN("DL Digital Clock"),
	JOIN("DL Digital Clock CH_1_2"), JOIN("DL Digital Clock CH_3"),
	SND_SOC_DAPM_AIF_IN("AIF_RX", "AIF1 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_IN("AIF2_RX", "AIF2 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT_E("AIF1TX", "AIF1 Capture", 0, SND_SOC_NOPM, 0, 0,
				capture_event, SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_AIF_OUT_E("AIF2TX", "AIF2 Capture", 0, SND_SOC_NOPM, 1, 0,
				capture_event, SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SELECTOR("DAC In Mux", M_DAC),
	SELECTOR("AIF Out Mux", M_AIF1),
	SELECTOR("AIF2 Out Mux", M_AIF2),
	SELECTOR("MISO0_MUX", M_MISO0), SELECTOR("MISO1_MUX", M_MISO1),
	SELECTOR("MISO2_MUX", M_MISO2),
	SELECTOR("UL_SRC_MUX", M_UL1), SELECTOR("UL2_SRC_MUX", M_UL2),
	SELECTOR("PGA_L_Mux", M_PGA_L), SELECTOR("PGA_R_Mux", M_PGA_R),
	SELECTOR("PGA_3_Mux", M_PGA_3), SELECTOR("ADC_L_Mux", M_ADC_L),
	SELECTOR("ADC_R_Mux", M_ADC_R), SELECTOR("ADC_3_Mux", M_ADC_3),
	BLOCK("PGA_L"), BLOCK("PGA_R"), BLOCK("PGA_3"),
	BLOCK("ADC_L"), BLOCK("ADC_R"), BLOCK("ADC_3"),
	BLOCK("DACL"), BLOCK("DAC_3RD"),
	SND_SOC_DAPM_MUX_E("RCV Mux", SND_SOC_NOPM, 0, 0,
			   &mux_controls[M_RCV], mt_rcv_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_MUX_E("LOL Mux", SND_SOC_NOPM, 0, 0,
			   &mux_controls[M_LO], mt_lo_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("Receiver"),
	SND_SOC_DAPM_OUTPUT("LINEOUT L"),
	SND_SOC_DAPM_INPUT("AIN0"), SND_SOC_DAPM_INPUT("AIN1"),
	SND_SOC_DAPM_INPUT("AIN2"), SND_SOC_DAPM_INPUT("AIN3"),
};

/* Image +1ac26a8, ordered BL8000 rows. The DCC_CLK predicate at
 * +ed0a4c is true for each supported analog preamplifier (DCC only).
 */
static const struct snd_soc_dapm_route routes[] = {
	{ "AIFTX_Supply", NULL, "CLK_BUF" },
	{ "AIFTX_Supply", NULL, "vaud18" },
	{ "AIFTX_Supply", NULL, "AUDGLB" },
	{ "AIFTX_Supply", NULL, "CLKSQ Audio" },
	{ "AIFTX_Supply", NULL, "AUD_CK" },
	{ "AIFTX_Supply", NULL, "AUDIF_CK" },
	{ "AIFTX_Supply", NULL, "AUDIO_TOP_AFE_CTL" },
	{ "AIFTX_Supply", NULL, "AUDIO_TOP_PWR_CLK" },
	{ "AIFTX_Supply", NULL, "AUDIO_TOP_PDN_RESERVED" },
	{ "AIFTX_Supply", NULL, "AUDIO_TOP_I2S_DL" },
	{ "AIFTX_Supply", NULL, "AUDIO_TOP_ADC_CTL" },
	{ "AIFTX_Supply", NULL, "AUDIO_TOP_ADDA6_ADC_CTL" },
	{ "AIFTX_Supply", NULL, "AFE_ON" },
	{ "AIF1TX", NULL, "AIF Out Mux" },
	{ "AIF1TX", NULL, "AIFTX_Supply" },
	{ "AIF1TX", NULL, "UL_GPIO" },
	{ "AIF1TX", NULL, "MTKAIF_TX" },
	{ "AIF2TX", NULL, "AIF2 Out Mux" },
	{ "AIF2TX", NULL, "AIFTX_Supply" },
	{ "AIF2TX", NULL, "UL_GPIO" },
	{ "AIF2TX", NULL, "MTKAIF_TX" },
	{ "AIF Out Mux", "Normal Path", "MISO0_MUX" },
	{ "AIF Out Mux", "Normal Path", "MISO1_MUX" },
	{ "AIF2 Out Mux", "Normal Path", "MISO2_MUX" },
	{ "MISO0_MUX", "UL1_CH1", "UL_SRC_MUX" },
	{ "MISO0_MUX", "UL1_CH2", "UL_SRC_MUX" },
	{ "MISO0_MUX", "UL2_CH1", "UL2_SRC_MUX" },
	{ "MISO1_MUX", "UL1_CH1", "UL_SRC_MUX" },
	{ "MISO1_MUX", "UL1_CH2", "UL_SRC_MUX" },
	{ "MISO1_MUX", "UL2_CH1", "UL2_SRC_MUX" },
	{ "MISO2_MUX", "UL1_CH1", "UL_SRC_MUX" },
	{ "MISO2_MUX", "UL1_CH2", "UL_SRC_MUX" },
	{ "MISO2_MUX", "UL2_CH1", "UL2_SRC_MUX" },
	{ "UL_SRC_MUX", "AMIC", "ADC_L" },
	{ "UL_SRC_MUX", "AMIC", "ADC_R" },
	{ "UL_SRC_MUX", NULL, "UL_SRC" },
	{ "UL2_SRC_MUX", "AMIC", "ADC_3" },
	{ "UL2_SRC_MUX", NULL, "UL_SRC_34" },
	{ "ADC_L", NULL, "ADC_L_Mux" },
	{ "ADC_L", NULL, "ADC_CLKGEN" },
	{ "ADC_L", NULL, "ADC_L_EN" },
	{ "ADC_R", NULL, "ADC_R_Mux" },
	{ "ADC_R", NULL, "ADC_CLKGEN" },
	{ "ADC_R", NULL, "ADC_R_EN" },
	{ "ADC_R", NULL, "ADC_L_EN" },
	{ "ADC_3", NULL, "ADC_3_Mux" },
	{ "ADC_3", NULL, "ADC_CLKGEN" },
	{ "ADC_3", NULL, "ADC_3_EN" },
	{ "ADC_L_Mux", "Left Preamplifier", "PGA_L" },
	{ "ADC_R_Mux", "Right Preamplifier", "PGA_R" },
	{ "ADC_3_Mux", "Preamplifier", "PGA_3" },
	{ "PGA_L", NULL, "PGA_L_Mux" },
	{ "PGA_L", NULL, "PGA_L_EN" },
	{ "PGA_R", NULL, "PGA_R_Mux" },
	{ "PGA_R", NULL, "PGA_R_EN" },
	{ "PGA_3", NULL, "PGA_3_Mux" },
	{ "PGA_3", NULL, "PGA_3_EN" },
	{ "PGA_L", NULL, "DCC_CLK" },
	{ "PGA_R", NULL, "DCC_CLK" },
	{ "PGA_3", NULL, "DCC_CLK" },
	{ "PGA_L_Mux", "AIN0", "AIN0" },
	{ "PGA_L_Mux", "AIN1", "AIN1" },
	{ "PGA_R_Mux", "AIN0", "AIN0" },
	{ "PGA_R_Mux", "AIN2", "AIN2" },
	{ "PGA_R_Mux", "AIN3", "AIN3" },
	{ "PGA_3_Mux", "AIN2", "AIN2" },
	{ "PGA_3_Mux", "AIN3", "AIN3" },
	{ "AIN0", NULL, "MIC_BIAS_0" },
	{ "AIN1", NULL, "MIC_BIAS_1" },
	{ "AIN2", NULL, "MIC_BIAS_0" },
	{ "AIN2", NULL, "MIC_BIAS_2" },
	{ "AIN3", NULL, "MIC_BIAS_2" },
	{ "DL Power Supply", NULL, "CLK_BUF" },
	{ "DL Power Supply", NULL, "vaud18" },
	{ "DL Power Supply", NULL, "AUDGLB" },
	{ "DL Power Supply", NULL, "CLKSQ Audio" },
	{ "DL Power Supply", NULL, "AUDDEC_CLK" },
	{ "DL Power Supply", NULL, "AUDNCP_CK" },
	{ "DL Power Supply", NULL, "ZCD13M_CK" },
	{ "DL Power Supply", NULL, "AUD_CK" },
	{ "DL Power Supply", NULL, "AUDIF_CK" },
	{ "DL Power Supply", NULL, "ESD_RESIST" },
	{ "DL Power Supply", NULL, "LDO" },
	{ "DL Power Supply", NULL, "LDO_REMOTE" },
	{ "DL Power Supply", NULL, "NV_REGULATOR" },
	{ "DL Power Supply", NULL, "IBIST" },
	{ "DL Digital Clock", NULL, "AUDIO_TOP_AFE_CTL" },
	{ "DL Digital Clock", NULL, "AUDIO_TOP_DAC_CTL" },
	{ "DL Digital Clock", NULL, "AUDIO_TOP_PWR_CLK" },
	{ "DL Digital Clock", NULL, "AUDIO_TOP_PDN_RESERVED" },
	{ "DL Digital Clock", NULL, "SDM_FIFO_CLK" },
	{ "DL Digital Clock", NULL, "NCP" },
	{ "DL Digital Clock", NULL, "AFE_ON" },
	{ "DL Digital Clock", NULL, "AFE_DL_SRC" },
	{ "DL Digital Clock CH_1_2", NULL, "DL Digital Clock" },
	{ "DL Digital Clock CH_1_2", NULL, "SDM" },
	{ "DL Digital Clock CH_3", NULL, "DL Digital Clock" },
	{ "DL Digital Clock CH_3", NULL, "SDM_3RD" },
	{ "AIF_RX", NULL, "DL Digital Clock CH_1_2" },
	{ "AIF_RX", NULL, "DL_GPIO" },
	{ "AIF2_RX", NULL, "DL Digital Clock CH_3" },
	{ "AIF2_RX", NULL, "DL_GPIO" },
	{ "DAC In Mux", "Normal Path", "AIF_RX" },
	{ "DACL", NULL, "DAC In Mux" },
	{ "DACL", NULL, "DL Power Supply" },
	{ "DAC In Mux", "Normal Path", "AIF2_RX" },
	{ "DAC_3RD", NULL, "DAC In Mux" },
	{ "DAC_3RD", NULL, "DL Power Supply" },
	{ "LOL Mux", "Playback", "DAC_3RD" },
	{ "LOL Mux", "Playback_L_DAC", "DACL" },
	{ "LINEOUT L", NULL, "LOL Mux" },
	{ "RCV Mux", "Voice Playback", "DACL" },
	{ "Receiver", NULL, "RCV Mux" },
};

static bool lane_selected(struct mt6359_priv *p, unsigned int i)
{
	unsigned int lane = p->mux[M_MISO0 + i];

	return lane < 3 && p->mux[M_ADC_L + lane] == 2 &&
	       p->mux[M_PGA_L + lane];
}

static int selected(struct mt6359_priv *p, unsigned int id, int stream)
{
	if (stream == SNDRV_PCM_STREAM_CAPTURE) {
		if (id)
			return lane_selected(p, 2) ? 0 : -ENOLINK;
		return lane_selected(p, 0) && lane_selected(p, 1) ? 0 : -ENOLINK;
	}
	if (p->mux[M_RCV] == 2 && !p->mux[M_LO])
		return id == 0 ? 0 : -ENOLINK;
	if (p->mux[M_LO] && !p->mux[M_RCV])
		return id == p->mux[M_LO] - 1 ? 0 : -ENOLINK;
	return -ENOLINK;
}

static int mt6359_startup(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct mt6359_priv *p = codec_private(dai->component);
	unsigned long dir;
	int ret = 0;

	if (!p || (unsigned int)dai->id > 1)
		return -ENODEV;
	dir = ss->stream == SNDRV_PCM_STREAM_PLAYBACK ? OUT_MASK : IN_MASK;
	mutex_lock(&p->lock);
	if (p->fault || !p->bound || !p->protocol || !p->calibrated ||
	    p->removing || p->suspended)
		ret = p->fault ?: -EHOSTDOWN;
	else if (p->switching || p->testing || p->awaiting_result ||
		 (p->opened & dir))
		ret = -EBUSY;
	else
		ret = selected(p, dai->id, ss->stream);
	if (!ret)
		p->opened |= MT_STREAM(dai->id, ss->stream);
	mutex_unlock(&p->lock);
	return ret;
}

/* Image +ed4778 stores rates per direction. The rate conversion and
 * bus format are supplied by the real ADDA DAI in the AFE.
 */
static int mt6359_codec_dai_hw_params(struct snd_pcm_substream *ss,
				      struct snd_pcm_hw_params *params,
				      struct snd_soc_dai *dai)
{
	struct mt6359_priv *p = codec_private(dai->component);
	int ret = 0;

	if (params_channels(params) < 1 || params_channels(params) > 2 ||
	    !params_rate(params))
		return -EINVAL;
	mutex_lock(&p->lock);
	if (p->fault || !(p->opened & MT_STREAM(dai->id, ss->stream)) ||
	    p->removing || p->suspended || !p->calibrated)
		ret = p->fault ?: -EHOSTDOWN;
	else
		p->rate[dai->id][ss->stream] = params_rate(params);
	mutex_unlock(&p->lock);
	return ret;
}

static int mt6359_prepare(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct mt6359_priv *p = codec_private(dai->component);
	unsigned long flags, mask = MT_STREAM(dai->id, ss->stream);
	int ret;

	mutex_lock(&p->lock);
	ret = selected(p, dai->id, ss->stream);
	if (!ret && (p->fault || !p->bound || !p->calibrated || p->suspended ||
		     p->removing || !(p->opened & mask) ||
		     !p->rate[dai->id][ss->stream]))
		ret = p->fault ?: -EHOSTDOWN;
	if (!ret) {
		spin_lock_irqsave(&p->gate, flags);
		p->prepared |= mask;
		spin_unlock_irqrestore(&p->gate, flags);
	}
	mutex_unlock(&p->lock);
	return ret;
}

/* This is the non-sleeping side. The MT6877 PWRAP provider has a
 * fast_io regmap (16-bit PMIF SWINF). Only switch the already prepared
 * analog mux here. Never access a regulator or the SSPM IPI in trigger.
 * A failed DAPM event must propagate to ALSA at START.
 */
static int gate_stream(struct mt6359_priv *p, unsigned long mask, bool start)
{
	int ret = 0;

	lockdep_assert_held(&p->gate);
	if (start && (READ_ONCE(p->fault) || p->removing || p->suspended ||
		      !(p->armed & mask) || !(p->prepared & mask)))
		return READ_ONCE(p->fault) ?: -ENOLINK;
	if (start == !!(p->running & mask))
		return 0;
	if (mask & OUT_MASK) {
		if (!p->out_reg || !p->out_mux)
			return -ENOLINK;
		ret = field(p, p->out_reg, OUT_SELECT, start ? p->out_mux : 0);
		if (ret) {
			cmpxchg(&p->fault, 0, ret);
			/* Best effort immediate isolation. Complete the unwind
			 * in process context, including after a failed STOP.
			 */
			regmap_update_bits(p->map, p->out_reg, OUT_SELECT, 0);
			p->armed = 0;
			p->running = 0;
			schedule_work(&p->fail_work);
			return ret;
		}
	}
	if (start)
		p->running |= mask;
	else
		p->running &= ~mask;
	return 0;
}

static int mt6359_trigger(struct snd_pcm_substream *ss, int cmd,
			  struct snd_soc_dai *dai)
{
	struct mt6359_priv *p = codec_private(dai->component);
	unsigned long flags;
	bool start;
	int ret;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		start = true;
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		start = false;
		break;
	default:
		return -EINVAL;
	}
	spin_lock_irqsave(&p->gate, flags);
	ret = gate_stream(p, MT_STREAM(dai->id, ss->stream), start);
	spin_unlock_irqrestore(&p->gate, flags);
	return ret;
}

static int mt6359_hw_free(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct mt6359_priv *p = codec_private(dai->component);
	unsigned long flags, mask = MT_STREAM(dai->id, ss->stream);
	int ret;

	mutex_lock(&p->lock);
	spin_lock_irqsave(&p->gate, flags);
	ret = gate_stream(p, mask, false);
	p->prepared &= ~mask;
	spin_unlock_irqrestore(&p->gate, flags);
	p->rate[dai->id][ss->stream] = 0;
	mutex_unlock(&p->lock);
	return ret;
}

static void mt6359_shutdown(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct mt6359_priv *p = codec_private(dai->component);

	mt6359_hw_free(ss, dai);
	mutex_lock(&p->lock);
	p->opened &= ~MT_STREAM(dai->id, ss->stream);
	mutex_unlock(&p->lock);
}

static const struct snd_soc_dai_ops codec_dai_ops = {
	.startup = mt6359_startup,
	.hw_params = mt6359_codec_dai_hw_params,
	.prepare = mt6359_prepare,
	.trigger = mt6359_trigger,
	.hw_free = mt6359_hw_free,
	.shutdown = mt6359_shutdown,
};

#define PLAYBACK_RATES (SNDRV_PCM_RATE_8000_48000 | SNDRV_PCM_RATE_96000 | \
			SNDRV_PCM_RATE_192000)
#define CAPTURE_RATES (SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 | \
		       SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_48000)
#define FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S16_BE | \
		 SNDRV_PCM_FMTBIT_U16_LE | SNDRV_PCM_FMTBIT_U16_BE | \
		 SNDRV_PCM_FMTBIT_S24_LE | SNDRV_PCM_FMTBIT_S24_BE | \
		 SNDRV_PCM_FMTBIT_U24_LE | SNDRV_PCM_FMTBIT_U24_BE | \
		 SNDRV_PCM_FMTBIT_S32_LE | SNDRV_PCM_FMTBIT_S32_BE | \
		 SNDRV_PCM_FMTBIT_U32_LE | SNDRV_PCM_FMTBIT_U32_BE)
#define PCM_STREAM(label, rate_mask) \
	{ .stream_name = label, .channels_min = 1, .channels_max = 2, \
	  .formats = FORMATS, .rates = (rate_mask) }

/* Image +1ea5460 and +1ea5568. No VOW DAI in this profile. */
static struct snd_soc_dai_driver mt6359_dai_driver[] = {
	{
		.id = 0, .name = "mt6359-snd-codec-aif1",
		.playback = PCM_STREAM("AIF1 Playback", PLAYBACK_RATES),
		.capture = PCM_STREAM("AIF1 Capture", CAPTURE_RATES |
				       SNDRV_PCM_RATE_96000 | SNDRV_PCM_RATE_192000),
		.ops = &codec_dai_ops,
	},
	{
		.id = 1, .name = "mt6359-snd-codec-aif2",
		.playback = PCM_STREAM("AIF2 Playback", PLAYBACK_RATES),
		.capture = PCM_STREAM("AIF2 Capture", CAPTURE_RATES),
		.ops = &codec_dai_ops,
	},
};

static int mt6359_codec_probe(struct snd_soc_component *c)
{
	struct mt6359_priv *p = codec_private(c);
	int ret = 0;

	if (!p)
		return -ENODEV;
	mutex_lock(&p->lock);
	if (p->fault || p->bound || p->removing || busy(p)) {
		ret = p->fault ?: -EBUSY;
		goto out;
	}
	/* Direct audio transactions use the shared PWRAP, +ecad18/+ecb014.
	 * It remains owned by the wrapper for its entire lifetime.
	 */
	snd_soc_component_init_regmap(c, p->map);
	memset(p->mux, 0, sizeof(p->mux));
	memset(p->gain, 0, sizeof(p->gain));
	p->bound = true;
out:
	mutex_unlock(&p->lock);
	return ret;
}

static void stop_codec(struct mt6359_priv *p, bool remove)
{
	unsigned long flags;
	int ret;

	mutex_lock(&p->lock);
	spin_lock_irqsave(&p->gate, flags);
	if (remove)
		p->removing = true;
	p->bound = false;
	p->prepared = 0;
	spin_unlock_irqrestore(&p->gate, flags);
	ret = quiet(p);
	if (p->testing || p->cal_power || p->awaiting_result)
		remember(&ret, end_calibration(p, true));
	if (ret)
		dev_err(p->dev, "audio shutdown unconfirmed (%d)\n", ret);
	p->opened = 0;
	p->protocol = false;
	p->calibrated = false;
	p->awaiting_result = false;
	memset(&p->ops, 0, sizeof(p->ops));
	mutex_unlock(&p->lock);
	cancel_work_sync(&p->fail_work);
}

static void mt6359_codec_remove(struct snd_soc_component *c)
{
	struct mt6359_priv *p = codec_private(c);

	stop_codec(p, false);
	/* snd_soc_component_exit_regmap() would destroy the provider. */
	c->regmap = NULL;
}

static const struct snd_soc_component_driver mt6359_component = {
	.name = CODEC_MT6359_NAME,
	.probe = mt6359_codec_probe,
	.remove = mt6359_codec_remove,
	.controls = gain_controls,
	.num_controls = ARRAY_SIZE(gain_controls),
	.dapm_widgets = widgets,
	.num_dapm_widgets = ARRAY_SIZE(widgets),
	.dapm_routes = routes,
	.num_dapm_routes = ARRAY_SIZE(routes),
	.use_pmdown_time = 0,
	.suspend_bias_off = 1,
};

static int mt6359_pm_suspend(struct device *dev)
{
	struct mt6359_priv *p = dev_get_drvdata(dev);
	unsigned long flags;
	int ret = 0;

	if (!mutex_trylock(&p->lock))
		return -EBUSY;
	if (busy(p) || p->cleanup) {
		ret = -EBUSY;
	} else {
		spin_lock_irqsave(&p->gate, flags);
		p->suspended = true;
		spin_unlock_irqrestore(&p->gate, flags);
	}
	mutex_unlock(&p->lock);
	return ret;
}

static int mt6359_pm_resume(struct device *dev)
{
	struct mt6359_priv *p = dev_get_drvdata(dev);
	unsigned long flags;

	/* The next DAPM enable verifies phase retention before audio. */
	mutex_lock(&p->lock);
	spin_lock_irqsave(&p->gate, flags);
	p->suspended = false;
	spin_unlock_irqrestore(&p->gate, flags);
	mutex_unlock(&p->lock);
	return 0;
}

static SIMPLE_DEV_PM_OPS(mt6359_pm, mt6359_pm_suspend, mt6359_pm_resume);

/* The pinned BL8000 tree has no explicit vaud18-supply property. Linux
 * 4.19 regulator_dev_lookup can resolve the real constraint name. An
 * optional get forbids substitution of a dummy regulator. Require the
 * live PMIC, the exact DT rail and its actual backing IPI map as well.
 */
static int mt6359_provider(struct mt6359_priv *p)
{
	struct device *dev = p->dev, *regdev, *wrapdev;
	struct device_node *np = dev->of_node;
	struct device_node *wrap, *pmic, *regs, *rail, *explicit;
	struct resource res;
	const char *name;
	unsigned int value, lo, hi;
	int ret = -ENODEV;

	wrap = of_parse_phandle(np, "mediatek,pwrap-regmap", 0);
	pmic = of_find_node_by_path("/pwrap@10026000/mt6359-pmic");
	regs = of_find_node_by_path("/pwrap@10026000/mt6359-pmic/mt6359regulator");
	rail = of_find_node_by_path("/pwrap@10026000/mt6359-pmic/mt6359regulator/ldo_vaud18");
	explicit = of_parse_phandle(np, "vaud18-supply", 0);
	if (!wrap || !pmic || !regs || !rail ||
	    !of_device_is_available(wrap) || !of_device_is_available(pmic) ||
	    !of_device_is_available(regs) || !of_device_is_available(rail) ||
	    !of_device_is_compatible(wrap, "mediatek,mt6877-pwrap") ||
	    !of_device_is_compatible(pmic, "mediatek,mt6359-pmic") ||
	    !of_device_is_compatible(regs, "mediatek,mt6359p-regulator") ||
	    pmic->parent != wrap || regs->parent != pmic || rail->parent != regs ||
	    rail->phandle != 0x119 ||
	    of_address_to_resource(wrap, 0, &res) ||
	    res.start != 0x10026000 || resource_size(&res) != 0x1000 ||
	    of_property_read_string(rail, "regulator-name", &name) ||
	    strcmp(name, "vaud18") ||
	    of_property_read_u32(rail, "regulator-min-microvolt", &lo) ||
	    of_property_read_u32(rail, "regulator-max-microvolt", &hi) ||
	    lo != VAUD_UV || hi != VAUD_UV ||
	    (of_find_property(np, "vaud18-supply", NULL) && explicit != rail))
		goto out;
	p->vaud18 = devm_regulator_get_optional(dev, "vaud18");
	if (IS_ERR(p->vaud18)) {
		ret = PTR_ERR(p->vaud18);
		if (ret == -ENODEV)
			ret = -EPROBE_DEFER;
		goto out;
	}
	ret = regulator_get_voltage(p->vaud18);
	if (ret != VAUD_UV) {
		if (ret >= 0)
			ret = -ERANGE;
		goto out;
	}
	p->pmic = regulator_get_regmap(p->vaud18);
	if (IS_ERR_OR_NULL(p->pmic)) {
		ret = p->pmic ? PTR_ERR(p->pmic) : -ENODEV;
		goto out;
	}
	regdev = regmap_get_device(p->pmic);
	ret = -EXDEV;
	if (!regdev || regdev->of_node != pmic ||
	    dev_get_regmap(regdev, "pmic_ipi") != p->pmic)
		goto out;
	wrapdev = regdev->parent;
	if (!wrapdev || wrapdev->of_node != wrap)
		goto out;
	p->map = dev_get_regmap(wrapdev, NULL);
	if (!p->map) {
		ret = -EPROBE_DEFER;
		goto out;
	}
	if (regmap_get_device(p->map) != wrapdev ||
	    regmap_get_val_bytes(p->map) != 2 ||
	    regmap_get_reg_stride(p->map) != 2)
		goto out;
	ret = regmap_read(p->map, HW_ID, &value);
	if (ret)
		goto out;
	if ((value & 0xff00) != 0x5900) {
		ret = -ENODEV;
		goto out;
	}
	if (!device_link_add(dev, regdev, DL_FLAG_AUTOREMOVE_CONSUMER))
		ret = -ENODEV;
out:
	of_node_put(explicit);
	of_node_put(rail);
	of_node_put(regs);
	of_node_put(pmic);
	of_node_put(wrap);
	return ret;
}

static int mt6359_platform_driver_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6359_priv *p;
	u32 type[3];
	int ret;

	if (!of_machine_is_compatible("mediatek,MT6877") ||
	    !of_device_is_available(dev->of_node))
		return -ENODEV;
	/* Factory +ecade4..+ecae34 defaults to DCC (3) on all inputs.
	 * A different physical topology requires its own verified path.
	 */
	if (of_find_property(dev->of_node, "mediatek,mic-type", NULL) &&
	    (of_property_count_u32_elems(dev->of_node, "mediatek,mic-type") != 3 ||
	     of_property_read_u32_array(dev->of_node, "mediatek,mic-type", type, 3) ||
	     type[0] != 3 || type[1] != 3 || type[2] != 3))
		return -EOPNOTSUPP;
	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;
	mutex_init(&p->lock);
	spin_lock_init(&p->gate);
	INIT_WORK(&p->fail_work, mt6359_fault_work);
	ret = mt6359_provider(p);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, p);
	/* No supply enable, analog output or microphone bias at probe. */
	return devm_snd_soc_register_component(dev, &mt6359_component,
					      mt6359_dai_driver,
					      ARRAY_SIZE(mt6359_dai_driver));
}

static int mt6359_platform_remove(struct platform_device *pdev)
{
	stop_codec(platform_get_drvdata(pdev), true);
	return 0;
}

static void mt6359_platform_shutdown(struct platform_device *pdev)
{
	stop_codec(platform_get_drvdata(pdev), true);
}

static const struct of_device_id mt6359_of_match[] = {
	{ .compatible = "mediatek,mt6359-sound" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6359_of_match);

static struct platform_driver mt6359_codec_driver = {
	.probe = mt6359_platform_driver_probe,
	.remove = mt6359_platform_remove,
	.shutdown = mt6359_platform_shutdown,
	.driver = {
		.name = CODEC_MT6359_NAME,
		.of_match_table = mt6359_of_match,
		.suppress_bind_attrs = true,
		.pm = &mt6359_pm,
	},
};
module_platform_driver(mt6359_codec_driver);

MODULE_DESCRIPTION("Blackview BL8000 MT6359P analog codec and MTKAIF");
MODULE_LICENSE("GPL v2");
