/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_ILI_REPORT_H
#define BL8000_ILI_REPORT_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/types.h>
#else
#include <errno.h>
#include <stddef.h>
#endif

#define BL8000_ILI_AP43_SIZE	43U
#define BL8000_ILI_AP43_ID	0x5aU
#define BL8000_ILI_SLOTS	10U

struct bl8000_ili_point {
	unsigned short x;
	unsigned short y;
};

struct bl8000_ili_frame {
	/* Bit i identifies slot i, including after a gap in the slots. */
	unsigned int active;
	unsigned int started;
	unsigned int released;
	struct bl8000_ili_point slot[BL8000_ILI_SLOTS];
};

/*
 * Decode a complete AP payload, excluding transport framing. Only use
 * this after independently establishing the embedded CTPM_FW_DEF profile
 * (1080x2460, normalized coordinates, resolution 0, customer off, no pen).
 * The packet alone cannot establish that the controller uses this profile.
 *
 * Pass the last accepted active mask, initially zero. On error the entire
 * output is unchanged. A valid empty frame releases all previous contacts.
 * Only active slots have meaningful coordinates. No hardware or input I/O.
 */
static inline int
bl8000_ili_decode_ap43(const unsigned char *data, size_t len,
		       unsigned int previous, struct bl8000_ili_frame *out)
{
	struct bl8000_ili_frame next = { 0 };
	unsigned int i, sum = 0;

	if (!data || !out || previous >= (1U << BL8000_ILI_SLOTS))
		return -EINVAL;
	if (len != BL8000_ILI_AP43_SIZE)
		return -EMSGSIZE;
	if (data[0] != BL8000_ILI_AP43_ID)
		return -EOPNOTSUPP;

	/* The final byte is the additive inverse of bytes 0..41 modulo 256. */
	for (i = 0; i < BL8000_ILI_AP43_SIZE; i++)
		sum += data[i];
	if (sum & 0xffU)
		return -EBADMSG;

	for (i = 0; i < BL8000_ILI_SLOTS; i++) {
		const unsigned char *p = data + 1 + 4 * i;
		unsigned int x, y;

		/* Slot byte 3 and payload byte 41 only enter the checksum. */
		if (p[0] == 0xff && p[1] == 0xff && p[2] == 0xff)
			continue;

		x = ((p[0] & 0xf0U) << 4) | p[1];
		y = ((p[0] & 0x0fU) << 8) | p[2];
		/* Reject the whole frame if scaling would leave either axis. */
		if (x >= 2048U || y >= 2048U)
			return -ERANGE;

		next.slot[i].x = (unsigned short)((x * 1080UL) >> 11);
		next.slot[i].y = (unsigned short)((y * 2460UL) >> 11);
		next.active |= 1U << i;
	}

	next.started = next.active & ~previous;
	next.released = previous & ~next.active;
	*out = next;
	return 0;
}

#endif /* BL8000_ILI_REPORT_H */
