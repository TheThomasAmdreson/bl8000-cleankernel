// SPDX-License-Identifier: GPL-2.0
/*
 * BL8000 AW88394 profile loader. Adapted from AW883xx v1.2.0,
 * aw_bin_parse.c, aw_monitor.c and aw_device.c.
 * Copyright (c) 2021 MediaTek Inc.
 *
 * Support only the board ACF, its Music profile and channel zero.
 * Firmware and the individual speaker calibration remain external.
 */

#include <asm/unaligned.h>
#include <crypto/hash.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <linux/slab.h>

#include "aw88394.h"

#define AW_ACF_NAME		"bl8000/aw883xx_acf.bin"
#define AW_CAL_NAME		"/run/bl8000/audio/aw_cali.bin"
#define AW_ACF_BYTES		78259U
#define AW_DDE_OFF		0x50U
#define AW_DDE_BYTES		64U
#define AW_BIN_HEADER		60U
#define AW_MONITOR_BYTES	192U

/* The 46 register indices in the verified channel-zero Music section. */
static const u8 aw_reg_order[AW_REG_COUNT] = {
	0x03, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
	0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13,
	0x38, 0x43, 0x44, 0x47, 0x50, 0x51, 0x52, 0x53,
	0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x60, 0x61,
	0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
	0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x04,
};

static int aw_acf_identity(const struct firmware *fw)
{
	static const u8 expected[] = {
		0xba, 0x08, 0xd5, 0x18, 0x0a, 0x54, 0x02, 0x5d,
		0x94, 0xde, 0xd5, 0x2f, 0xe4, 0x4f, 0xd3, 0x6e,
		0xeb, 0x68, 0xc6, 0xe4, 0x4d, 0xb9, 0xb7, 0x87,
		0x4c, 0x4f, 0xb8, 0x2f, 0xa8, 0xdd, 0x7b, 0xb4,
	};
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	u8 digest[sizeof(expected)];
	int ret;

	if (fw->size != AW_ACF_BYTES)
		return -EMSGSIZE;
	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);

	ret = -EINVAL;
	if (crypto_shash_digestsize(tfm) != sizeof(digest))
		goto free_hash;
	desc = kzalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (!desc) {
		ret = -ENOMEM;
		goto free_hash;
	}
	desc->tfm = tfm;
	ret = crypto_shash_digest(desc, fw->data, fw->size, digest);
	if (!ret && memcmp(digest, expected, sizeof(expected)))
		ret = -EBADMSG;
	kfree(desc);
free_hash:
	crypto_free_shash(tfm);
	return ret;
}

/* 0x18 xor before shift plus carry-in in aw_dev_crc8_check. */
static u8 aw_crc8(const u8 *buf, unsigned int len)
{
	unsigned int bit;
	u8 crc = 0;

	while (len--) {
		crc ^= *buf++;
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ ((crc & 1) ? 0x8c : 0);
	}
	return crc;
}

static bool aw_sum_valid(const u8 *data, u32 size)
{
	u32 i, sum = 0;

	if (size < 4)
		return false;
	for (i = 4; i < size; i++)
		sum += data[i];
	return sum == get_unaligned_le32(data);
}

static int aw_monitor_range(const u8 *data, u32 n, s16 *lo, s16 *hi)
{
	s16 bottom, top, previous = 0;
	unsigned int i;

	for (i = 0; i < n; i++, data += 12) {
		bottom = (s16)get_unaligned_le16(data);
		top = (s16)get_unaligned_le16(data + 2);
		if (bottom > top || (i && top >= previous))
			return -EBADMSG;
		if (!i)
			*hi = top;
		*lo = bottom;
		previous = bottom;
	}
	return 0;
}

/* The stock profile leaves automatic host gain/ipeak/vmax updates off. */
static int aw_monitor_parse(struct aw_profile *p, const u8 *d)
{
	int ret;

	if (!aw_sum_valid(d, AW_MONITOR_BYTES) ||
	    get_unaligned_le32(d + 4) != 0x10100 ||
	    memcmp(d + 8, "AW88394", 8) ||
	    get_unaligned_le32(d + 0x1c) != 5000 ||
	    get_unaligned_le32(d + 0x20) != 1 ||
	    get_unaligned_le32(d + 0x24) != 0x7c ||
	    get_unaligned_le32(d + 0x28) != 1000 ||
	    get_unaligned_le32(d + 0x2c) != 4 ||
	    get_unaligned_le32(d + 0x30) != 12 ||
	    get_unaligned_le32(d + 0x34) != 0x54 ||
	    get_unaligned_le32(d + 0x38) != 1000 ||
	    get_unaligned_le32(d + 0x3c) != 5 ||
	    get_unaligned_le32(d + 0x40) != 12 ||
	    get_unaligned_le32(d + 0x44) != 0x84)
		return -EBADMSG;

	ret = aw_monitor_range(d + 0x54, 4, &p->temp_lo, &p->temp_hi);
	if (ret)
		return ret;
	return aw_monitor_range(d + 0x84, 5, &p->mv_lo, &p->mv_hi);
}

static int aw_validate_regs(struct aw_profile *p, const u8 *data)
{
	unsigned int i;
	u16 reg, val, code;

	for (i = 0; i < ARRAY_SIZE(aw_reg_order); i++) {
		reg = get_unaligned_le16(data + 4 * i);
		val = get_unaligned_le16(data + 4 * i + 2);
		if (reg != aw_reg_order[i])
			return -EBADMSG;

		switch (reg) {
		case AW_SYSINTM:
			if (val != 0xffff)
				return -EBADMSG;
			break;
		case AW_SYSCTRL:
			if (!(val & AW_I2SEN) ||
			    (val & (AW_RCV_MODE | AW_DSPBY | AW_PWDN |
				    AW_AMPPD | AW_HMUTE)))
				return -EINVAL;
			break;
		case AW_SYSCTRL2:
			code = val >> 6;
			p->attenuation = (code >> 6) * AW_VOL_STEP + (code & 63);
			if ((code & 63) >= AW_VOL_STEP ||
			    p->attenuation > AW_VOL_MAX)
				return -EINVAL;
			break;
		case AW_I2SCTRL:
			/* I2S, mono mix, two 32-bit slots, 64 fs, 48 kHz. */
			if ((val & 0x7fff) != 0x0ce8)
				return -EINVAL;
			break;
		case AW_I2SCFG1:
			if (!(val & AW_RX_EN))
				return -EINVAL;
			break;
		case AW_I2SCFG3:
			if (!(val & AW_VDSEL))
				return -EINVAL;
			break;
		}
	}
	p->regs = data;
	return 0;
}

static bool aw_bin_valid(const u8 *b, u32 size, u32 type)
{
	return size >= AW_BIN_HEADER &&
	       aw_sum_valid(b, size) &&
	       get_unaligned_le32(b + 4) == 0x01000000 &&
	       get_unaligned_le32(b + 8) == type &&
	       get_unaligned_le32(b + 12) == 1 &&
	       get_unaligned_le32(b + 16) == size - AW_BIN_HEADER &&
	       !memcmp(b + 24, "AW88394", 8);
}

static int aw_parse_music(struct aw_profile *p, const u8 *data, u32 size)
{
	/* The last section is checked but is not a register or DSP transfer. */
	static const u32 types[] = { 0, 0x10, 0x21, 0x12 };
	const u8 *table = data + AW_BIN_HEADER, *b;
	u32 i, pos = 4 + 8 * ARRAY_SIZE(types), len, body;
	int ret;

	if (size < pos + AW_BIN_HEADER || !aw_bin_valid(data, size, 0x2000) ||
	    get_unaligned_le32(table) != ARRAY_SIZE(types))
		return -EBADMSG;
	body = size - AW_BIN_HEADER;
	for (i = 0; i < ARRAY_SIZE(types); i++) {
		len = get_unaligned_le32(table + 8 + i * 8);
		if (get_unaligned_le32(table + 4 + i * 8) != pos ||
		    pos > body || len > body - pos)
			return -EBADMSG;
		b = table + pos;
		if (!aw_bin_valid(b, len, types[i]))
			return -EBADMSG;
		switch (types[i]) {
		case 0:
			if (len != 64 + AW_REG_COUNT * 4 ||
			    get_unaligned_le32(b + 32) != 2 ||
			    get_unaligned_le32(b + 36) != 2 ||
			    get_unaligned_le32(b + 60) != AW_REG_COUNT)
				return -EBADMSG;
			ret = aw_validate_regs(p, b + 64);
			if (ret)
				return ret;
			break;
		case 0x10:
			if (len != 72 + AW_CFG_BYTES ||
			    get_unaligned_le32(b + 60) != AW_CFG_BASE ||
			    get_unaligned_le32(b + 64) != AW_CFG_BYTES / 4 ||
			    get_unaligned_le32(b + 68) != 4)
				return -EBADMSG;
			p->cfg = kmemdup(b + 72, AW_CFG_BYTES, GFP_KERNEL);
			if (!p->cfg)
				return -ENOMEM;
			/* Do not silently replace an external temperature source. */
			if ((get_unaligned_le16(p->cfg +
			     AW_CFG_OFFSET(AW_CFG_MONITOR)) & BIT(0)) ||
			    (get_unaligned_le16(p->cfg +
			     AW_CFG_OFFSET(AW_CFG_TEMP)) & (BIT(4) | BIT(14))))
				return -EOPNOTSUPP;
			break;
		case 0x21:
			if (len != 72 + AW_FW_BYTES ||
			    get_unaligned_le32(b + 64) != AW_FW_BASE ||
			    get_unaligned_le32(b + 68) != AW_FW_BYTES)
				return -EBADMSG;
			p->fw = b + 72;
			break;
		}
		pos += len;
	}
	return pos == body ? 0 : -EBADMSG;
}

static int aw_acf_parse(struct aw_profile *p)
{
	static const struct {
		u16 id;
		u32 type;
		u32 len;
	} expected[] = {
		{ 8, 7, 0x46a5 },		/* Fm */
		{ 0, 10, AW_MONITOR_BYTES },	/* Monitor */
		{ 0, 7, 0x46a5 },		/* Music */
		{ 10, 7, 0xa259 },		/* Receiver */
	};
	const u8 *base = p->acf->data, *entry = base + AW_DDE_OFF;
	u32 pos = AW_DDE_OFF + ARRAY_SIZE(expected) * AW_DDE_BYTES;
	u32 i, len;
	int ret;

	if (get_unaligned_le32(base) != 0x0a15f908 ||
	    get_unaligned_le32(base + 0x34) != ARRAY_SIZE(expected) * AW_DDE_BYTES ||
	    get_unaligned_le32(base + 0x38) != ARRAY_SIZE(expected) ||
	    get_unaligned_le32(base + 0x3c) != AW_DDE_OFF ||
	    get_unaligned_le32(base + 0x40) != 1)
		return -EBADMSG;
	for (i = 0; i < ARRAY_SIZE(expected); i++, entry += AW_DDE_BYTES) {
		len = get_unaligned_le32(entry + 0x20);
		if (get_unaligned_le32(entry) != 2 ||
		    memcmp(entry + 4, "aw883xx", 8) ||
		    get_unaligned_le16(entry + 0x14) != 0 ||
		    get_unaligned_le16(entry + 0x1a) != expected[i].id ||
		    get_unaligned_le32(entry + 0x1c) != expected[i].type ||
		    len != expected[i].len ||
		    get_unaligned_le32(entry + 0x24) != pos ||
		    pos > AW_ACF_BYTES || len > AW_ACF_BYTES - pos ||
		    get_unaligned_le32(entry + 0x28) != aw_crc8(base + pos, len))
			return -EBADMSG;

		if (expected[i].type == 10) {
			ret = aw_monitor_parse(p, base + pos);
			if (ret)
				return ret;
		} else if (expected[i].id == 0) {
			ret = aw_parse_music(p, base + pos, len);
			if (ret)
				return ret;
		}
		pos += len;
	}
	return pos == AW_ACF_BYTES ? 0 : -EBADMSG;
}

/*
 * Image +0xee3748/+0xee3754 writes "%10d", +0xee3950 reads 10 bytes per
 * channel. Keep the factory field private. No default and no recalibration.
 */
static int aw_read_calibration(struct aw_pa *pa)
{
	struct file *file;
	struct inode *inode;
	loff_t pos = 0;
	u8 cal[10];
	ssize_t n;
	unsigned int i = 0;
	u32 re = 0;
	int ret;

	/* Individual data is accepted only from a private runtime file,
	 * never from firmware search directories or a persistent volume. */
	file = filp_open(AW_CAL_NAME, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);
	if (IS_ERR(file))
		return PTR_ERR(file);
	inode = file_inode(file);
	ret = -EPERM;
	if (inode->i_sb->s_magic != TMPFS_MAGIC || !S_ISREG(inode->i_mode) ||
	    (inode->i_mode & 07777) != 0600 || inode->i_nlink != 1 ||
	    !uid_eq(inode->i_uid, GLOBAL_ROOT_UID) ||
	    !gid_eq(inode->i_gid, GLOBAL_ROOT_GID))
		goto out;
	ret = -EBADMSG;
	if (i_size_read(inode) != sizeof(cal))
		goto out;
	n = kernel_read(file, cal, sizeof(cal), &pos);
	if (n < 0) {
		ret = n;
		goto out;
	}
	if (n != sizeof(cal) || i_size_read(inode) != sizeof(cal))
		goto out;
	while (i < 10 && cal[i] == ' ')
		i++;
	/* Only 4 or 5 decimal digits can lie inside the board range. */
	if (i < 5 || i > 6 || cal[i] == '0')
		goto out;
	for (; i < 10; i++) {
		if (cal[i] < '0' || cal[i] > '9')
			goto out;
		re = re * 10 + cal[i] - '0';
	}
	if (re <= 4000 || re >= 30000) {
		ret = -ERANGE;
		goto out;
	}
	pa->profile.re_mohm = re;
	ret = 0;
out:
	memzero_explicit(cal, sizeof(cal));
	filp_close(file, NULL);
	return ret;
}

int aw88394_load(struct aw_pa *pa)
{
	struct aw_profile *p = &pa->profile;
	int ret;

	pa->state = BL_AW_ACF;
	ret = request_firmware_direct(&p->acf, AW_ACF_NAME, NULL);
	if (ret)
		return ret;
	ret = aw_acf_identity(p->acf);
	if (ret)
		return ret;
	ret = aw_acf_parse(p);
	if (ret)
		return ret;
	pa->state = BL_AW_CALIBRATION;
	return aw_read_calibration(pa);
}

void aw88394_unload(struct aw_pa *pa)
{
	struct aw_profile *p = &pa->profile;

	if (p->cfg) {
		memzero_explicit(p->cfg, AW_CFG_BYTES);
		kfree(p->cfg);
	}
	release_firmware(p->acf);
	memzero_explicit(p, sizeof(*p));
}
