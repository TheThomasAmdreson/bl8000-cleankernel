/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_ILI_PROTO_H
#define BL8000_ILI_PROTO_H

#include <linux/bl8000-spi1.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <asm/unaligned.h>

#include "bl8000-ili-report.h"

/* vendor.Image +c8c918..934. The IRQ used for a command is consumed
 * by that command. It must not also initiate a finger report read.
 */
#define ILI_WAIT_MS	600

struct ili_session {
	struct bl8000_spi1 *bus;
	struct completion ready;
	atomic_t pending;
	const char *step;
	u32 core, pid;
	u8 ack, header, format;
	bool uncertain;
};

/* Families mentioned in MP diagnostics, not a binding of a PID to DEF.
 * The 9882 DDI exception and unlisted families need further analysis.
 */
static inline bool ili_family(u32 pid)
{
	return (pid >> 16) == 0x7807 || (pid >> 16) == 0x9881 ||
	       (pid >> 16) == 0x9883;
}

static inline bool ili_command_irq(struct ili_session *s)
{
	if (!atomic_cmpxchg(&s->pending, 1, 0))
		return false;
	complete(&s->ready);
	return true;
}

/* ESD presence check (+c8a77c), and normal reads (+c8cea4).
 * All dummy clocks are zero. The first 3 bytes include ACK at rx[1].
 */
static int ili_read(struct ili_session *s, u8 opcode, u8 *dest, size_t n)
{
	u8 tx[BL8000_ILI_AP43_SIZE + 3] = { 0 };
	u8 rx[sizeof(tx)];
	int ret;

	if (!n || n > BL8000_ILI_AP43_SIZE)
		return -EMSGSIZE;
	tx[0] = opcode;
	ret = bl8000_spi1_xfer(s->bus, tx, rx, n + 3);
	if (ret)
		return ret;
	WRITE_ONCE(s->ack, rx[1]);
	if (rx[1] != 0xa3)
		return -EPROTO;
	WRITE_ONCE(s->header, rx[3]);
	memcpy(dest, rx + 3, n);
	return 0;
}

/* Non-ICE command wrapper (+c8cc84..c8cd98). Only the fixed identification
 * queries below are supported. These do not change the report format.
 */
static int ili_query(struct ili_session *s, u8 cmd, u8 *out, size_t n)
{
	u8 prefix[] = { 0x82, 0, 2, 0xf6, cmd };
	u8 query[] = { 0x82, 0, 1, cmd };
	u8 discard[sizeof(prefix)];
	int ret;

	if (cmd == 0x24 || cmd == 0x20 || cmd == 0x21) {
		ret = bl8000_spi1_xfer(s->bus, prefix, discard, sizeof(prefix));
		if (ret)
			return ret;
		usleep_range(1000, 1200);
	}
	reinit_completion(&s->ready);
	atomic_set(&s->pending, 1);
	ret = bl8000_spi1_xfer(s->bus, query, discard, sizeof(query));
	if (!ret) {
		usleep_range(1000, 1200);
		if (!wait_for_completion_timeout(&s->ready,
						 msecs_to_jiffies(ILI_WAIT_MS)))
			ret = -ETIMEDOUT;
	}
	atomic_set(&s->pending, 0);
	if (ret)
		return ret;
	ret = ili_read(s, 0x83, out, n);
	if (ret)
		return ret;
	return out[0] == cmd ? 0 : -EPROTO;
}

static int ili_verify_profile(struct ili_session *s)
{
	u8 data[14];
	int ret;

	s->step = "ack";
	ret = ili_read(s, 0x82, data, 1);
	if (ret)
		return ret;

	/* +c9412c..c943a4, +c9483c. The old core decodes 0x37 differently. */
	s->step = "core";
	ret = ili_query(s, 0x24, data, 6);
	if (ret)
		return ret;
	s->core = get_unaligned_be32(data + 1);
	if (s->core <= 0x0106ffff || s->core == U32_MAX)
		return -EPROTONOSUPPORT;

	/* +c94dc4..c94ee4, protocol table +1e4f94c. LE axis maxima. */
	s->step = "axes";
	ret = ili_query(s, 0x20, data, sizeof(data));
	if (ret)
		return ret;
	if (data[1] || data[2] || get_unaligned_le16(data + 3) != 2047 ||
	    get_unaligned_le16(data + 5) != 2047)
		return -ERANGE;

	/* +c94818..c94958. BE display size, normalized coordinates. */
	s->step = "panel";
	ret = ili_query(s, 0x29, data, 6);
	if (ret)
		return ret;
	if (get_unaligned_be16(data + 1) != 1080 ||
	    get_unaligned_be16(data + 3) != 2460 || data[5])
		return -ERANGE;

	/* +c949b0..c94a58. Resolution 0, customer off (7), pen off (3). */
	s->step = "format";
	ret = ili_query(s, 0x37, data, 2);
	if (ret)
		return ret;
	s->format = data[1];
	return s->format == 0xf8 ? 0 : -EOPNOTSUPP;
}

static int ili_frame(struct ili_session *s, unsigned int last,
		     struct bl8000_ili_frame *out)
{
	u8 data[BL8000_ILI_AP43_SIZE];
	int ret;

	ret = ili_read(s, 0x83, data, sizeof(data));
	if (ret)
		return ret;
	return bl8000_ili_decode_ap43(data, sizeof(data), last, out);
}

/* Separate manual identification only. Keep MCU running (w1=1 at
 * +c903c8), select only the PID address +c95f10..34, read four bytes,
 * always attempt to leave ICE even after a transfer error. No generic
 * register access or writes to controller memory are exported.
 */
static int ili_identify(struct ili_session *s)
{
	static const u8 enter[] = { 0x82, 0x1f, 0x62, 0x10, 0x18 };
	static const u8 select_pid[] = { 0x82, 0x25, 0x9c, 0x00, 0x04 };
	static const u8 read_pid[] = { 0x83, 0, 0, 0, 0 };
	static const u8 leave[] = { 0x82, 0x1b, 0x62, 0x10, 0x18 };
	u8 rx[5];
	int ret, cleanup;
	u32 pid = 0;
	unsigned int i;

	s->step = "id-enter";
	ret = bl8000_spi1_xfer(s->bus, enter, rx, sizeof(enter));
	for (i = 0; !ret && i < 2; i++) {
		u32 check;

		s->step = "id-select";
		ret = bl8000_spi1_xfer(s->bus, select_pid, rx,
				       sizeof(select_pid));
		if (ret)
			break;
		s->step = "id-read";
		ret = bl8000_spi1_xfer(s->bus, read_pid, rx, sizeof(read_pid));
		if (ret)
			break;
		check = get_unaligned_le32(rx + 1);
		if (!(check >> 16) || (check >> 16) == 0xffff ||
		    check == (check & 0xff) * 0x01010101U ||
		    (i && pid != check))
			ret = -EPROTO;
		pid = check;
	}
	cleanup = bl8000_spi1_xfer(s->bus, leave, rx, sizeof(leave));
	if (cleanup) {
		s->step = "id-exit";
		s->uncertain = true;
		return cleanup;
	}
	if (!ret) {
		s->pid = pid;
		if (!ili_family(pid)) {
			s->step = "id-other";
			return -EOPNOTSUPP;
		}
		s->step = "identified";
	}
	return ret;
}

#endif
