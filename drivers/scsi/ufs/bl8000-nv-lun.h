/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_NV_LUN_H
#define BL8000_NV_LUN_H

#include <linux/types.h>
#include <linux/soc/mediatek/bl8000-nvdata.h>

struct bl_nv_lun_private;
struct ufshcd_lrb;

/*
 * Internal to the built-in BL8000 calibration reader. Use a stable,
 * zero-initialised object. Do not copy the handle or publish its fields.
 * The range starts at the start of nvdata, never the start of the device.
 */
struct bl_nv_lun {
	u64 bytes;
	unsigned int logical;
	struct bl_nv_lun_private *private;
	struct bl_nv_failure first;
};

/*
 * Process context only. Single owner. No alignment requirement for off,
 * count, or the kernel buffer. Open/read return 0 only on full success.
 * On a transport or media error close the handle. It cannot be reused.
 * Close is idempotent. The caller owns the lifetime of lun and buf.
 */
int bl_nv_open(struct bl_nv_lun *lun);
int bl_nv_read(struct bl_nv_lun *lun, u64 off, void *buf, size_t count);
void bl_nv_close(struct bl_nv_lun *lun);

/* Only GOOD and CHECK CONDITION responses after an OCS success.
 * Before scsi_dma_unmap(), with no changes to the command or reply.
 */
void bl_nv_lun_response(const struct ufshcd_lrb *lrb);

#endif
