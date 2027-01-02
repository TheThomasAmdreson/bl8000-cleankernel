/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_GCE_PACKET_H
#define _BL8000_GCE_PACKET_H

/*
 * Internal fixed templates, included by bl8000-gce.c and the host test.
 * No arbitrary operation, register, mask or event source calls.
 * MT6877 descriptor Image +0x1aaf438, +0xe1ce74..84: 24 threads,
 * PC and END in units of eight bytes. CFG0 for OVL, DSI_CFG0 for VFP.
 */
#define GCE_SHIFT		3U
#define GCE_THREADS		24U
#define GCE_DSI_EOF		0x19aU
#define GCE_DSI_SOF		0x18eU
#define GCE_DISP_SUBSYS		1U
#define GCE_CFG_PRIORITY	4U
#define GCE_DSI_PRIORITY	3U
#define GCE_DSI_THREAD		6U
#define GCE_WORDS		10U
#define GCE_NO_CHANGE		BL_NATIVE_NONE
#define GCE_DONE		0x01U
#define GCE_ERROR		0x12U
#define GCE_IRQ_MASK		(GCE_ERROR | GCE_DONE)

static inline bool gce_known_bank(u64 base, u32 frame_bytes)
{
	/* Same lower DRAM and alignment as bl8000_read_layout(). */
	return base >= 0x40000000ULL && !(base & 0xffffU) &&
	       frame_bytes == BL_NATIVE_FRAME &&
	       base <= 0x80000000ULL - ALIGN(BL_NATIVE_SLOTS *
					       BL_NATIVE_FRAME, 65536U);
}

static inline bool gce_known_dma(u64 bus, u64 base)
{
	/* The GCE node has no IOMMU. Keep both packet and PC arithmetic
	 * inside the 32-bit DMA aperture and out of the reserved scanout. */
	return bus >= 0x40000000ULL && !(bus & (PAGE_SIZE - 1U)) &&
	       bus <= 0x100000000ULL - PAGE_SIZE &&
	       (bus + PAGE_SIZE <= base ||
		bus >= base + ALIGN(BL_NATIVE_SLOTS * BL_NATIVE_FRAME, 65536U));
}

/* Image +0x651464..ac packs a little-endian 64-bit instruction.
 * +0x652810 clears a single event. +0x652864 waits and consumes it.
 * +0x653038 waits without consuming it. The SOF following the write is
 * an ordering barrier, never reported to DRM as a page flip.
 */
static inline int gce_packet(__le64 *dst, unsigned int capacity,
			     u64 base, u32 frame_bytes, unsigned int slot,
			     unsigned int from, unsigned int home)
{
	unsigned int n = 0;

	if (!dst || capacity < GCE_WORDS || !gce_known_bank(base, frame_bytes) ||
	    slot > GCE_NO_CHANGE || (home != 0 && home != 2) ||
	    (slot == GCE_NO_CHANGE ? from != GCE_NO_CHANGE :
	     (from >= BL_NATIVE_SLOTS || from == slot)))
		return -EINVAL;
	dst[n++] = cpu_to_le64(0x2000000080000000ULL | ((u64)GCE_DSI_EOF << 32));
	dst[n++] = cpu_to_le64(0x2000000080008001ULL | ((u64)GCE_DSI_EOF << 32));
	if (slot != GCE_NO_CHANGE) {
		u32 addr = (u32)base + slot * frame_bytes;

		/* mtk_ovl_layer_config +720bb0..+720c18, +720c9c..c0,
		 * +720efc, +721098..b8. For linear XR24 at 255 the
		 * alpha-enable field is zero. X may be anything. Turn it
		 * off before switching to DRM. Restore the exact inherited
		 * L0_CON only after switching back to the console. */
		if (from == home) {
			dst[n++] = cpu_to_le64(0xa080000000001400ULL);
			dst[n++] = cpu_to_le64(0x90006032000020ffULL);
		}
		/* Image +0x7228c0..e4 and +0x1a06868 select OVL0_2L.L0.
		 * Its own DT node has no gce-subsys, so +0x651d80 uses
		 * cmdq_pkt_write_value_addr +0x651ad8..b70. The fixed
		 * assignment selects register 0 and high bits 0x1400.
		 * Address operand 0x6f42 holds low 0x6f40 and bit 1.
		 * Only the aligned LK slot address varies, as write data. */
		dst[n++] = cpu_to_le64(0xa080000000001400ULL);
		dst[n++] = cpu_to_le64(0x90006f4200000000ULL | addr);
		if (slot == home) {
			dst[n++] = cpu_to_le64(0xa080000000001400ULL);
			dst[n++] = cpu_to_le64(0x90006032000021ffULL);
		}
	}
	dst[n++] = cpu_to_le64(0x2000000080000000ULL | ((u64)GCE_DSI_SOF << 32));
	dst[n++] = cpu_to_le64(0x2000000000008001ULL | ((u64)GCE_DSI_SOF << 32));
	/* cmdq_pkt_finalize +0x65320c..70. EOC with interrupt, JUMP +8. */
	dst[n++] = cpu_to_le64(0x4000000000000001ULL);
	dst[n++] = cpu_to_le64(0x1000000000000000ULL | (8U >> GCE_SHIFT));
	return n;
}

/* The DSI client has its own mbox. Image +762bb0 loads CRTC+7a0
 * (CLIENT_DSI_CFG in the name table at +1a088d8, index four).
 * +762cd0..e0 clears DSI0 SOF and waits WITHOUT consuming. At
 * +762d7c..8c VFP goes to mtk_ddp_write_relaxed with a full mask.
 * DSI0 has no gce-subsys. Use its own address +28, not an OVL
 * relative offset. No caller-selected event, address, mask or data.
 * Zero Hz selects a local ordering probe without a display write. */
static inline int gce_vfp_packet(__le64 *dst, unsigned int capacity,
				 unsigned int hz)
{
	unsigned int n = 0;
	u32 vfp;

	if (!dst || capacity < GCE_WORDS)
		return -EINVAL;
	switch (hz) {
	case 0:
		vfp = 0;
		break;
	case 60:
		vfp = 2584;
		break;
	case 90:
		vfp = 889;
		break;
	case 120:
		vfp = 40;
		break;
	default:
		return -EINVAL;
	}
	dst[n++] = cpu_to_le64(0x2000000080000000ULL | ((u64)GCE_DSI_SOF << 32));
	dst[n++] = cpu_to_le64(0x2000000000008001ULL | ((u64)GCE_DSI_SOF << 32));
	if (vfp) {
		dst[n++] = cpu_to_le64(0xa080000000001401ULL);
		dst[n++] = cpu_to_le64(0x9000302a00000000ULL | vfp);
	}
	dst[n++] = cpu_to_le64(0x4000000000000001ULL);
	dst[n++] = cpu_to_le64(0x1000000000000000ULL | (8U >> GCE_SHIFT));
	return n;
}

/* An EOC can reach the CPU while the final JUMP is still current.
 * Thread IRQ handler +0xe1b008..18 recognises both packet boundaries.
 */
static inline int gce_verdict(u32 irq, u32 pc, u32 end, u32 expected)
{
	if (irq != GCE_DONE || !expected || end != expected ||
	    (pc != end && pc != end - 1U))
		return -EIO;
	return 0;
}
#endif
