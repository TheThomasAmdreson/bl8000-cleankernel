/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_NV_DISK_H
#define BL8000_NV_DISK_H

struct block_device;
struct bl_nv_disk_private;

/*
 * Zero-initialised, stable object, one built-in kernel owner. No opener
 * except the task that invokes bl_nv_disk_open can acquire this disk.
 * error retains the first transport or policy failure after close.
 */
struct bl_nv_disk {
	struct bl_nv_disk_private *private;
	int error;
};

/*
 * Call from a dedicated kernel thread. Success transfers one and only
 * one FMODE_READ | FMODE_EXCL bdev reference to the caller. The same
 * holder must outlive that reference. Give it to kill_block_super OR
 * release it explicitly with blkdev_put on an earlier mount failure.
 *
 * Close only after all file references AND the bdev reference are gone.
 * The owner must serialize the complete lifecycle. A premature close
 * revokes I/O and leaves the live disk pinned until put and another close.
 */
int bl_nv_disk_open(struct bl_nv_disk *d, void *holder, struct block_device **out);
void bl_nv_disk_close(struct bl_nv_disk *d);

#endif
