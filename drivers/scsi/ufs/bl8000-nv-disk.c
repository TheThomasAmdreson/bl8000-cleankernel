// SPDX-License-Identifier: GPL-2.0-only
/*
 * A temporary internal block adapter for the BL8000 calibration reader.
 * This is new 4.19 integration, not an Android userspace disk driver.
 *
 * Only a single explicit kernel mount may open it. A missing /dev node
 * is not an access check: every open and every I/O submission is gated.
 */
#include <linux/backing-dev.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/genhd.h>
#include <linux/highmem.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include "bl8000-nv-lun.h"
#include "bl8000-nv-disk.h"

#define BL_NV_NAME	"blnv-ro"
#define BL_NV_MODE	(FMODE_READ | FMODE_EXCL)
#define BL_NV_BLOCK	SZ_4K

enum nv_disk_phase {
	NV_CLOSED,
	NV_ARMED,
	NV_CLAIMED,
	NV_LIVE,
	NV_REVOKED,
	NV_RELEASED,
};

struct bl_nv_disk_private {
	struct bl_nv_disk *owner;
	struct bl_nv_lun lun;
	struct gendisk *disk;
	struct request_queue *queue;
	struct workqueue_struct *workers;
	struct work_struct work;
	struct bio_list pending;
	u8 *page_buf;
	int major;
	bool added;
	/* Protected by nv_gate. */
	enum nv_disk_phase phase;
	struct task_struct *opener;
	void *holder;
	struct block_device *lease;
};

/*
 * Sequence all setup and teardown, but never take this mutex from any
 * block-layer callback or I/O worker. A stale callback only compares
 * disk and queue identities under nv_gate. No access to private_data.
 */
static DEFINE_MUTEX(nv_control);
static DEFINE_SPINLOCK(nv_gate);
static struct bl_nv_disk_private *nv_disk;

/* A synchronous VFS read often reports only -EIO. Retain the reason
 * from the worker before bio_io_error() wakes its caller. No pointers
 * to a job or caller's stack are held by this disk or its work item.
 */
int bl_nv_disk_status(struct bl_nv_disk *d, struct bl_nv_failure *first)
{
	unsigned long flags;
	int error;

	spin_lock_irqsave(&nv_gate, flags);
	error = d->first.error;
	if (error && first && !first->error)
		*first = d->first;
	spin_unlock_irqrestore(&nv_gate, flags);
	return error;
}

static void nv_record(struct bl_nv_disk_private *p, const char *detail, int error)
{
	lockdep_assert_held(&nv_gate);
	bl_nv_fail(&p->owner->first, "disk", detail, error);
	if (p->phase == NV_LIVE)
		p->phase = NV_REVOKED;
}

/* __blkdev_get calls .open on subsequent whole-disk opens as well.
 * bd_start_claiming sets bd_claiming before the first open, and the
 * block core commits bd_holder only after .open returns successfully.
 */
static int nv_disk_admit(struct block_device *bdev, fmode_t mode)
{
	struct bl_nv_disk_private *p;
	unsigned long flags;
	int ret = -EACCES;

	spin_lock_irqsave(&nv_gate, flags);
	p = nv_disk;
	if (!p || p->phase != NV_ARMED || p->opener != current ||
	    !(current->flags & PF_KTHREAD) || mode != BL_NV_MODE ||
	    bdev->bd_disk != p->disk || bdev->bd_queue != p->queue ||
	    bdev->bd_dev != disk_devt(p->disk) || bdev->bd_partno ||
	    bdev->bd_contains != bdev || bdev->bd_part != &p->disk->part0 ||
	    bdev->bd_openers || READ_ONCE(bdev->bd_claiming) != p->holder ||
	    !get_disk_ro(p->disk))
		goto out;
	p->opener = NULL;
	p->lease = bdev;
	/* Still no I/O until the block core has committed the claim. */
	p->phase = NV_CLAIMED;
	ret = 0;
out:
	spin_unlock_irqrestore(&nv_gate, flags);
	return ret;
}

static void nv_disk_release(struct gendisk *disk, fmode_t mode)
{
	struct bl_nv_disk_private *p;
	unsigned long flags;

	spin_lock_irqsave(&nv_gate, flags);
	p = nv_disk;
	if (p && p->disk == disk && p->lease) {
		if (mode != BL_NV_MODE)
			nv_record(p, "disk_release", -EPROTO);
		p->phase = NV_RELEASED;
		p->lease = NULL;
	}
	spin_unlock_irqrestore(&nv_gate, flags);
	/* Never wait for an end_io callback while bd_mutex is held. */
}

static const struct block_device_operations nv_disk_ops = {
	.owner = THIS_MODULE,
	.open = nv_disk_admit,
	.release = nv_disk_release,
};

static bool nv_live(struct bl_nv_disk_private *p)
{
	lockdep_assert_held(&nv_gate);
	return nv_disk == p && p->phase == NV_LIVE && p->lease &&
	       READ_ONCE(p->lease->bd_holder) == p->holder &&
	       READ_ONCE(p->lease->bd_openers) == 1 && get_disk_ro(p->disk);
}

static int nv_bio_range(struct bl_nv_disk_private *p, struct bio *bio)
{
	sector_t start = bio->bi_iter.bi_sector;
	u64 capacity = p->lun.bytes >> SECTOR_SHIFT;
	unsigned int bytes = bio->bi_iter.bi_size;

	if (bio_op(bio) != REQ_OP_READ ||
	    (bio->bi_opf & (REQ_PREFLUSH | REQ_FUA | REQ_NOWAIT | REQ_SWAP)))
		return -EROFS;
	if (bio->bi_partno || !bio->bi_io_vec || !bytes || bio_integrity(bio) ||
	    !IS_ALIGNED(start, BL_NV_BLOCK >> SECTOR_SHIFT) ||
	    !IS_ALIGNED(bytes, BL_NV_BLOCK) || start >= capacity ||
	    (bytes >> SECTOR_SHIFT) > capacity - start)
		return -ERANGE;
	return 0;
}

/* Do not sleep, call the SCSI core, or map pages in the submission path.
 * Queue work before dropping nv_gate so that no stale enqueue can race
 * flush_workqueue() on unmount. All error completions happen unlocked.
 */
static blk_qc_t nv_submit(struct request_queue *q, struct bio *bio)
{
	struct bl_nv_disk_private *p;
	unsigned long flags;
	int ret = -ENODEV;

	bio_set_flag(bio, BIO_QUIET);
	spin_lock_irqsave(&nv_gate, flags);
	p = nv_disk;
	if (p && p->disk == bio->bi_disk && p->queue == q && nv_live(p)) {
		ret = nv_bio_range(p, bio);
		if (ret) {
			nv_record(p, "bio_range", ret);
		} else {
			bio_list_add(&p->pending, bio);
			queue_work(p->workers, &p->work);
		}
	}
	spin_unlock_irqrestore(&nv_gate, flags);
	if (ret)
		bio_io_error(bio);
	return BLK_QC_T_NONE;
}

static bool nv_valid_vectors(struct bio *bio)
{
	struct bvec_iter iter;
	struct bio_vec bv;
	unsigned int left = bio->bi_iter.bi_size;

	/* Walk only the submitted slice. Cloned bios share the original
	 * vector array and need not have their own nonzero bi_vcnt.
	 */
	bio_for_each_segment(bv, bio, iter) {
		if (!bv.bv_page || !bv.bv_len || bv.bv_offset >= PAGE_SIZE ||
		    bv.bv_len > PAGE_SIZE - bv.bv_offset || bv.bv_len > left)
			return false;
		left -= bv.bv_len;
	}
	return !left;
}

static int nv_copy_bio(struct bl_nv_disk_private *p, struct bio *bio)
{
	struct bvec_iter iter;
	struct bio_vec bv;
	u64 off = (u64)bio->bi_iter.bi_sector << SECTOR_SHIFT;
	unsigned long flags;
	int ret = 0;

	if (!nv_valid_vectors(bio))
		return -EINVAL;
	bio_for_each_segment(bv, bio, iter) {
		void *dst;
		bool live;

		spin_lock_irqsave(&nv_gate, flags);
		live = nv_live(p);
		spin_unlock_irqrestore(&nv_gate, flags);
		if (!live) {
			ret = -ESHUTDOWN;
			break;
		}
		ret = bl_nv_read(&p->lun, off, p->page_buf, bv.bv_len);
		if (ret)
			break;
		/* The UFS transaction above may sleep. Keep the mapping and
		 * the release exclusion local to this one memory copy.
		 */
		spin_lock_irqsave(&nv_gate, flags);
		if (nv_live(p)) {
			dst = kmap_atomic(bv.bv_page);
			memcpy(dst + bv.bv_offset, p->page_buf, bv.bv_len);
			kunmap_atomic(dst);
		} else {
			ret = -ESHUTDOWN;
		}
		spin_unlock_irqrestore(&nv_gate, flags);
		memzero_explicit(p->page_buf, bv.bv_len);
		if (ret)
			break;
		flush_dcache_page(bv.bv_page);
		off += bv.bv_len;
	}
	if (ret) {
		memzero_explicit(p->page_buf, PAGE_SIZE);
		zero_fill_bio(bio);
	}
	return ret;
}

static void nv_io_work(struct work_struct *work)
{
	struct bl_nv_disk_private *p =
		container_of(work, struct bl_nv_disk_private, work);
	unsigned int noio = memalloc_noio_save();
	unsigned long flags;

	for (;;) {
		struct bio *bio;
		bool live;
		int ret;

		spin_lock_irqsave(&nv_gate, flags);
		bio = bio_list_pop(&p->pending);
		live = nv_live(p);
		spin_unlock_irqrestore(&nv_gate, flags);
		if (!bio)
			break;
		ret = live ? nv_copy_bio(p, bio) : -ESHUTDOWN;
		spin_lock_irqsave(&nv_gate, flags);
		if (ret && ret != -ESHUTDOWN) {
			/* Only the ordered reader may inspect lun.first here. */
			if (!p->owner->first.error && p->lun.first.error)
				p->owner->first = p->lun.first;
			nv_record(p, "bio_read", ret);
		}
		live = nv_live(p);
		spin_unlock_irqrestore(&nv_gate, flags);
		if (!ret && !live) {
			zero_fill_bio(bio);
			ret = -ESHUTDOWN;
		}
		if (ret)
			bio_io_error(bio);
		else
			bio_endio(bio);
		cond_resched();
	}
	memalloc_noio_restore(noio);
}

static int nv_add_disk(struct bl_nv_disk_private *p)
{
	struct request_queue *q;
	struct gendisk *disk;
	u64 sectors = p->lun.bytes >> SECTOR_SHIFT;
	int major;

	if (p->lun.logical != BL_NV_BLOCK || !sectors ||
	    !IS_ALIGNED(p->lun.bytes, BL_NV_BLOCK) || p->lun.bytes > S64_MAX ||
	    (u64)(sector_t)sectors != sectors)
		return -ERANGE;
	p->page_buf = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (!p->page_buf)
		return -ENOMEM;
	bio_list_init(&p->pending);
	INIT_WORK(&p->work, nv_io_work);
	p->workers = alloc_ordered_workqueue(BL_NV_NAME "-io", WQ_MEM_RECLAIM);
	if (!p->workers)
		return -ENOMEM;
	major = register_blkdev(0, BL_NV_NAME);
	if (major < 0)
		return major;
	p->major = major;
	q = blk_alloc_queue(GFP_KERNEL);
	if (!q)
		return -ENOMEM;
	p->queue = q;
	blk_queue_make_request(q, nv_submit);
	blk_queue_logical_block_size(q, BL_NV_BLOCK);
	blk_queue_physical_block_size(q, BL_NV_BLOCK);
	blk_queue_io_min(q, BL_NV_BLOCK);
	blk_queue_max_hw_sectors(q, 128);
	blk_queue_write_cache(q, false, false);
	blk_queue_flag_set(QUEUE_FLAG_NONROT, q);
	blk_queue_flag_clear(QUEUE_FLAG_ADD_RANDOM, q);
	q->backing_dev_info->ra_pages = 0;

	disk = alloc_disk(1);
	if (!disk)
		return -ENOMEM;
	p->disk = disk;
	disk->major = major;
	disk->first_minor = 0;
	disk->fops = &nv_disk_ops;
	disk->flags = GENHD_FL_NO_PART_SCAN | GENHD_FL_SUPPRESS_PARTITION_INFO;
	strscpy(disk->disk_name, BL_NV_NAME, sizeof(disk->disk_name));
	set_capacity(disk, (sector_t)sectors);
	dev_set_uevent_suppress(disk_to_dev(disk), true);
	set_disk_ro(disk, 1);

	/* A queue reference is taken by add_disk(). No open is permitted
	 * during registration. This 4.19 function has no return value.
	 */
	disk->queue = q;
	add_disk(disk);
	p->added = true;
	if (!device_is_registered(disk_to_dev(disk)) ||
	    disk_to_dev(disk)->devt != MKDEV(major, 0) ||
	    !blk_queue_registered(q) || !q->backing_dev_info->dev ||
	    !get_disk_ro(disk) || get_capacity(disk) != sectors)
		return -ENODEV;
	return 0;
}

/* Must follow the final blkdev_put or a failed first open. The global
 * gate stays closed even if a concurrent lookup still holds a disk ref.
 */
static void nv_destroy_disk(struct bl_nv_disk_private *p)
{
	unsigned long flags;

	lockdep_assert_held(&nv_control);
	spin_lock_irqsave(&nv_gate, flags);
	if (nv_disk == p)
		nv_disk = NULL;
	p->phase = NV_CLOSED;
	p->opener = NULL;
	spin_unlock_irqrestore(&nv_gate, flags);
	if (p->workers)
		flush_workqueue(p->workers);
	if (p->added)
		del_gendisk(p->disk);
	if (p->disk)
		put_disk(p->disk);
	if (p->queue)
		blk_cleanup_queue(p->queue);
	if (p->major > 0)
		unregister_blkdev(p->major, BL_NV_NAME);
	if (p->workers)
		destroy_workqueue(p->workers);
	bl_nv_close(&p->lun);
	kzfree(p->page_buf);
	p->owner->private = NULL;
	kzfree(p);
}

int bl_nv_disk_open(struct bl_nv_disk *d, void *holder, struct block_device **out)
{
	struct bl_nv_disk_private *p;
	struct block_device *bdev;
	unsigned long flags;
	const char *detail = "disk_add";
	int ret;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!d || !holder)
		return -EINVAL;
	if (!(current->flags & PF_KTHREAD) || in_interrupt() ||
	    irqs_disabled() || in_atomic())
		return -EPERM;
	/* The Alpine profile uses tmpfs + an explicit mdev exclusion. */
	if (IS_ENABLED(CONFIG_DEVTMPFS))
		return -EOPNOTSUPP;

	mutex_lock(&nv_control);
	if (nv_disk || d->private) {
		ret = -EBUSY;
		goto unlock;
	}
	d->first = (struct bl_nv_failure){};
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p) {
		ret = -ENOMEM;
		goto unlock;
	}
	p->owner = d;
	d->private = p;
	ret = bl_nv_open(&p->lun);
	if (ret) {
		d->first = p->lun.first;
		bl_nv_fail(&d->first, "ufs_open", "lun_open", ret);
		goto fail;
	}
	ret = nv_add_disk(p);
	if (ret)
		goto fail;

	/* A task pointer is used only while this same task is inside
	 * blkdev_get_by_dev(). It is never retained across task exit.
	 */
	spin_lock_irqsave(&nv_gate, flags);
	detail = "disk_claim";
	p->opener = current;
	p->holder = holder;
	p->phase = NV_ARMED;
	nv_disk = p;
	spin_unlock_irqrestore(&nv_gate, flags);
	bdev = blkdev_get_by_dev(disk_devt(p->disk), BL_NV_MODE, holder);
	spin_lock_irqsave(&nv_gate, flags);
	p->opener = NULL;
	if (IS_ERR(bdev)) {
		ret = PTR_ERR(bdev);
	} else if (p->phase != NV_CLAIMED || bdev != p->lease ||
		   bdev->bd_disk != p->disk || bdev->bd_queue != p->queue ||
		   READ_ONCE(bdev->bd_holder) != holder ||
		   READ_ONCE(bdev->bd_openers) != 1 || !bdev_read_only(bdev) ||
		   bdev_logical_block_size(bdev) != BL_NV_BLOCK ||
		   i_size_read(bdev->bd_inode) != (loff_t)p->lun.bytes) {
		ret = -ENODEV;
	} else {
		p->phase = NV_LIVE;
		*out = bdev;
		ret = 0;
	}
	spin_unlock_irqrestore(&nv_gate, flags);
	if (!ret)
		goto unlock;
	if (!IS_ERR(bdev))
		blkdev_put(bdev, BL_NV_MODE);
fail:
	bl_nv_fail(&d->first, "disk", detail, ret);
	nv_destroy_disk(p);
unlock:
	mutex_unlock(&nv_control);
	return ret;
}

void bl_nv_disk_close(struct bl_nv_disk *d)
{
	struct bl_nv_disk_private *p;
	unsigned long flags;

	if (!d)
		return;
	mutex_lock(&nv_control);
	spin_lock_irqsave(&nv_gate, flags);
	p = nv_disk;
	if (!p || p != d->private || p->owner != d) {
		p = NULL;
	} else if (p->phase != NV_RELEASED || p->lease) {
		/* The caller still owes a blkdev_put. Never free a queue
		 * or LUN that can still be reached through a live bdev.
		 */
		nv_record(p, "disk_release", -EBUSY);
		p = NULL;
	}
	spin_unlock_irqrestore(&nv_gate, flags);
	if (p)
		nv_destroy_disk(p);
	mutex_unlock(&nv_control);
}
