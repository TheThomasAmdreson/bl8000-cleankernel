/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_ILI_IRAM_H
#define BL8000_ILI_IRAM_H

/* Only in the separately bound lab build. No path, block parameters or
 * register values can be supplied by the running system.
 */
#include <linux/crc32.h>
#include <linux/vmalloc.h>
#include <generated/bl8000_ili_def.h>

struct ili_segment {
	u32 offset, target, bytes, crc;
	const char *step;
};

static const struct ili_segment ili_parts[] = {
	{ 0,       0,       81920, 0x2aee7bf0, "iram-ap" },
	{ 0x14000, 0x20200,  8192, 0x18b40069, "iram-data" },
	{ 0x16000, 0x20000,   512, 0x01c8a21a, "iram-tuning" },
};

static const u32 ili_dma_regs[] = {
	0x72104, 0x72108, 0x72114, 0x72118, 0x7211c,
};

static u32 ili_bound_pid(void)
{
	return get_unaligned_le32(bl8000_ili_def + 8);
}

static bool ili_family(u32 pid)
{
	/* A conservative MP family filter, not evidence for a specific PID.
	 * 9882 also needs a DDI read and is deliberately excluded.
	 */
	return (pid >> 16) == 0x7807 || (pid >> 16) == 0x9881 ||
	       (pid >> 16) == 0x9883;
}

static int ili_check_image(u32 expected)
{
	unsigned int i;

	BUILD_BUG_ON(sizeof(bl8000_ili_def) != 12 + 0x16200);
	if (!ili_family(expected) || expected != ili_bound_pid() ||
	    memcmp(bl8000_ili_def, "BL8I050", 8))
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(ili_parts); i++) {
		const struct ili_segment *b = &ili_parts[i];
		const u8 *p = bl8000_ili_def + 12 + b->offset;

		if (get_unaligned_be32(p + b->bytes - 4) != b->crc ||
		    crc32_be(~0U, p, b->bytes - 4) != b->crc)
			return -EBADMSG;
	}
	return 0;
}

/* Image +c8fe44..c8ff08 and +c8ffe0. ICE has a one-byte turnaround
 * instead of the normal three-byte prefix. Never use the AP wrapper.
 */
static int ili_reg_read(struct ili_session *s, u32 addr, u32 *out, u8 width)
{
	u8 pos[5] = { 0x82, 0x25, addr, addr >> 8, addr >> 16 };
	u8 tx[5] = { 0x83 }, rx[5];
	int ret;

	if ((width != 1 && width != 4) || addr > 0xffffff)
		return -EINVAL;
	ret = bl8000_spi1_xfer(s->bus, pos, rx, sizeof(pos));
	if (!ret)
		ret = bl8000_spi1_xfer(s->bus, tx, rx, 1 + width);
	if (!ret)
		*out = width == 1 ? rx[1] : get_unaligned_le32(rx + 1);
	return ret;
}

static int ili_reg_write(struct ili_session *s, u32 addr, u32 val, u8 width)
{
	u8 tx[9] = { 0x82, 0x25, addr, addr >> 8, addr >> 16 };
	u8 discard[sizeof(tx)];

	if ((width != 1 && width != 4) || addr > 0xffffff)
		return -EINVAL;
	put_unaligned_le32(val, tx + 5);
	return bl8000_spi1_xfer(s->bus, tx, discard, 5 + width);
}

static int ili_ice_halt(struct ili_session *s, u32 pid)
{
	static const u8 enter[] = { 0x82, 0x25, 0x62, 0x10, 0x18 };
	u8 rx[sizeof(enter)];
	u32 check;
	int ret;

	ret = bl8000_spi1_xfer(s->bus, enter, rx, sizeof(enter));
	if (!ret)
		ret = ili_reg_read(s, 0x4009c, &check, 4);
	if (ret)
		return ret;
	return check == pid ? 0 : -ENODEV;
}

/* Check all fields twice before borrowing the controller's internal
 * DMA1 channel. Never feed an unread or changing snapshot back to it.
 */
static int ili_save_dma(struct ili_session *s, u32 *saved)
{
	unsigned int i;
	u32 v;
	int ret;

	for (i = 0; i < ARRAY_SIZE(ili_dma_regs); i++) {
		ret = ili_reg_read(s, ili_dma_regs[i], &saved[i], 4);
		if (ret)
			return ret;
		if (saved[i] == U32_MAX)
			return -EIO;
	}
	for (i = 0; i < ARRAY_SIZE(ili_dma_regs); i++) {
		ret = ili_reg_read(s, ili_dma_regs[i], &v, 4);
		if (ret || v != saved[i])
			return ret ?: -EAGAIN;
	}
	return 0;
}

struct ili_setting {
	u32 addr, value;
	u8 bytes;
};

static int ili_program(struct ili_session *s, const struct ili_setting *seq,
		       unsigned int count)
{
	unsigned int i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = ili_reg_write(s, seq[i].addr, seq[i].value, seq[i].bytes);
		if (ret)
			return ret;
	}
	return 0;
}

/* +caaba0..caafdc. CRC excludes the stored four-byte trailer. Read both
 * the DMA result and the trailer in IRAM. They have opposite byte order.
 */
static int ili_dma_crc(struct ili_session *s, const struct ili_segment *b)
{
	static const struct ili_setting reset[] = {
		{ 0x40040, 0x800000, 4 }, { 0x40040, 0, 4 },
	};
	const struct ili_setting seq[] = {
		{ 0x72104, b->target, 4 }, { 0x72108, 0x80000001, 4 },
		{ 0x72114, 0x2725c, 4 }, { 0x72118, 0x80000000, 4 },
		{ 0x7211c, b->bytes - 4, 4 },
		{ 0x41016, 0, 1 }, { 0x41017, 3, 1 }, { 0x41016, 1, 1 },
		{ 0x72100, 0x02000000, 4 }, { 0x48006, 2, 1 },
		{ 0x72100, 0x01000000, 4 },
	};
	unsigned int i;
	u32 v, tail;
	int ret;

	if (s->pid >> 8 == 0x988117 || s->pid >> 8 == 0x988118) {
		ret = ili_program(s, reset, ARRAY_SIZE(reset));
		if (ret)
			return ret;
	}
	ret = ili_program(s, seq, ARRAY_SIZE(seq));
	if (ret)
		return ret;
	for (i = 0; i < 50; i++) {
		usleep_range(1000, 1200);
		ret = ili_reg_read(s, 0x48006, &v, 1);
		if (ret || v == 0xff)
			return ret ?: -EIO;
		if (v & BIT(1))
			break;
	}
	if (i == 50)
		return -ETIMEDOUT;
	ret = ili_reg_read(s, 0x4101c, &v, 4);
	if (!ret)
		ret = ili_reg_read(s, b->target + b->bytes - 4, &tail, 4);
	if (ret)
		return ret;
	return v == b->crc && swab32(tail) == b->crc ? 0 : -EBADMSG;
}

/* +c9211c..c921e0. The final writes kick DMA, so this is not generic
 * error cleanup. Only perform the sequence after three verified blocks.
 */
static int ili_restore_dma(struct ili_session *s, const u32 *saved)
{
	static const struct ili_setting resume[] = {
		{ 0x41014, 0, 4 }, { 0x72100, 0x02040000, 4 },
		{ 0x48006, 2, 1 }, { 0x72100, 0x01040000, 4 },
	};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(ili_dma_regs); i++) {
		ret = ili_reg_write(s, ili_dma_regs[i], saved[i], 4);
		if (ret)
			return ret;
	}
	return ili_program(s, resume, ARRAY_SIZE(resume));
}

static int ili_iram_once(struct ili_session *s, u8 *frame)
{
	u32 saved[ARRAY_SIZE(ili_dma_regs)], check;
	unsigned int i;
	int ret;

	s->step = "iram-halt";
	ret = ili_ice_halt(s, s->pid);
	if (ret)
		return ret;
	/* +c956f4..c95738. No engineering flow or retry on mismatch. */
	s->step = "iram-echo";
	ret = ili_reg_write(s, 0x51024, 0xa55a5aa5, 4);
	if (!ret)
		ret = ili_reg_read(s, 0x51024, &check, 4);
	if (ret || check != 0xa55a5aa5)
		return ret ?: -EPROTO;

	s->step = "iram-ice";
	ret = ili_ice_halt(s, s->pid);
	if (ret)
		return ret;
	s->step = "iram-save";
	ret = ili_save_dma(s, saved);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(ili_parts); i++) {
		const struct ili_segment *b = &ili_parts[i];

		s->step = b->step;
		if (!ili_iram_ready())
			return -ENOLINK;
		frame[0] = 0x82;
		frame[1] = 0x25;
		frame[2] = b->target;
		frame[3] = b->target >> 8;
		frame[4] = b->target >> 16;
		memcpy(frame + 5, bl8000_ili_def + 12 + b->offset, b->bytes);
		ret = bl8000_spi1_iram_tx(s->bus, frame, 5 + b->bytes);
		if (ret)
			return ret;
		ret = ili_dma_crc(s, b);
		if (ret)
			return ret;
	}

	if (!ili_iram_ready())
		return -ENOLINK;
	s->step = "iram-restore";
	ret = ili_restore_dma(s, saved);
	if (ret)
		return ret;
	/* Type 1 (+c89cb8, +c92338..c92450). No pulse on shared GPIO25,
	 * no flash erase/program, no direct exit command after this reset.
	 */
	s->step = "iram-reset";
	ret = ili_reg_write(s, 0x40050, 0xa0009878, 4);
	if (!ret)
		ret = ili_reg_write(s, 0x40050, 0xa0019878, 4);
	if (!ret) {
		usleep_range(10000, 11000);
		msleep(20);
	}
	return ret;
}

/* Mark a destructive-to-the-session attempt before halting the MCU.
 * No reset, DMA restart, ICE exit or retry after partial transfer.
 * On failure require a fresh boot. Never execute an incomplete image.
 */
static int ili_load(struct ili_session *s, u32 expected, bool *used)
{
	u8 fw[9], *frame;
	int ret;

	if (*used)
		return -EALREADY;
	s->step = "iram-image";
	ret = ili_check_image(expected);
	if (ret)
		return ret;
	ret = ili_identify(s);
	if (ret || s->pid != expected)
		return ret ?: -ENODEV;
	if (!ili_iram_ready())
		return -ENOLINK;
	frame = vmalloc(ili_parts[0].bytes + 5);
	if (!frame)
		return -ENOMEM;
	*used = true;
	ret = ili_iram_once(s, frame);
	vfree(frame);
	if (ret)
		return ret;
	s->step = "iram-version";
	ret = ili_query(s, 0x21, fw, sizeof(fw));
	if (ret)
		return ret;
	if (get_unaligned_be32(fw + 1) != 0x04a00401)
		return -EPROTO;
	ret = ili_verify_profile(s);
	if (ret)
		return ret;
	if (s->core != 0x02000100)
		return -EPROTONOSUPPORT;
	return 0;
}

#endif
