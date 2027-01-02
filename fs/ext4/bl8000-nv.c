// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 calibration source. New native 4.19 integration. Only names
 * from the MD1 V151/V155.P4 list, the fixed EEA MD1 startup profile,
 * and one Wi-Fi record. No exposed mount, directory, address or path.
 */
#include <linux/backing-dev.h>
#include <linux/bitmap.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mount.h>
#include <linux/mutex.h>
#include <linux/namei.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/bl8000-nvdata.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/uaccess.h>
#include <uapi/linux/bl8000-nvdata.h>
#include <asm/unaligned.h>

#include "ext4.h"
#include "bl8000-nv.h"
#include "bl8000-sbp.h"
#include "../../drivers/scsi/ufs/bl8000-nv-disk.h"

#define NV_FLAGS (SB_KERNMOUNT | SB_NOUSER | SB_RDONLY | SB_NOATIME | SB_SILENT)
#define NV_MODE (FMODE_READ | FMODE_EXCL)
#define NV_TOTAL SZ_128M

#define NV_NAME(i, name, offset) [i] = name,
static const char names[BL_NV_RECORDS][9] = { BL_NV_NAMES(NV_NAME) };
#undef NV_NAME

struct nv_fragment {
	u32 op, cookie, used;
	u8 bytes[0x40c8];
};

struct bl_nv_session {
	struct pid *reader;
	struct bl_nv_catalog index;
	unsigned long ino[BL_NV_RECORDS];
	u32 gen[BL_NV_RECORDS];
	struct nv_fragment pieces[5];
	DECLARE_BITMAP(requested, BL_NV_RECORDS);
	DECLARE_BITMAP(fetched, BL_NV_RECORDS);
};

enum nv_action { NV_SCAN, NV_FETCH, NV_FINISH, NV_WIFI, NV_SBP };

struct nv_job {
	struct kthread_work work;
	enum nv_action action;
	struct bl_nv_session *md;
	unsigned int slot;
	void *buf;
	int error;
	const char *detail;
	struct bl_nv_failure first;
};

/* One worker exclusively owns every mount and file reference. No VFS
 * objects escape the worker. Mount lifetime is bounded by the CCCI FS
 * owner, or one standalone wireless read. No disk open on device probe. */
static DEFINE_MUTEX(nv_control);
static struct kthread_worker *executor;
static struct bl_nv_session *owner;
static struct bl_nv_disk disk;
static struct vfsmount *volume;
/* Only the synchronous mount callback and its sole worker use this.
 * Mount data stays NULL. No caller-controlled string or pointer.
 */
static const char *mount_detail;

/* Only a request actually delivered on the exclusive MD1 filesystem
 * endpoint may grant the corresponding file. A guessed record number
 * in an ioctl cannot turn this source into a calibration dump. */
static void request_name(struct bl_nv_session *md, struct nv_fragment *f)
{
	static const char base[] = "Z:\\NVRAM\\CALIBRAT\\";
	const unsigned int chars = sizeof(base) - 1 + 8;
	const u8 *path;
	char leaf[9] = {};
	unsigned int i, pos = 4, count, name_len;
	u32 amount = 0;

	if (f->used < 8)
		return;
	count = get_unaligned_le32(f->bytes);
	if (count != ((f->op == 0x1001 || f->op == 0x1022) ? 2 : 3))
		return;
	name_len = get_unaligned_le32(f->bytes + 4);
	for (i = 0; i < count; i++) {
		u32 len;

		if (f->used - pos < 4)
			return;
		len = get_unaligned_le32(f->bytes + pos);
		pos += 4;
		if (!len || len > f->used - pos || ALIGN(len, 4) > f->used - pos)
			return;
		if (i == 1) {
			u32 flags;

			if (f->op == 0x1022 || f->op == 0x1024) {
				bool reading = f->op == 0x1022;
				const u8 *record = f->bytes + pos;
				u32 mask;

				if (len != (reading ? 40 : 36))
					return;
				mask = get_unaligned_le32(record);
				if (!(mask & BIT(0)) || (mask & ~(reading ? 31U : 53U)))
					return;
				if (reading) {
					if (!(mask & BIT(4)) || !(mask & BIT(3)) ||
					    !get_unaligned_le32(record + 32) ||
					    get_unaligned_le32(record + 32) > sizeof(f->bytes) - 36)
						return;
				} else if (get_unaligned_le32(record + 32) <= INT_MAX) {
					/* A write to an existing descriptor does not
					 * open the pathname carried in argument 0. */
					return;
				} else if (mask & BIT(5)) {
					amount = get_unaligned_le32(record + 28);
				}
				flags = get_unaligned_le32(f->bytes + pos + 12);
			} else {
				if (len != 4)
					return;
				flags = get_unaligned_le32(f->bytes + pos);
			}
			if (flags & 0x20000) /* truncate the RAM object only */
				return;
		}
		if (i == 2 && f->op == 0x1011 && len != 8)
			return;
		if (i == 2 && amount > len)
			return;
		pos += ALIGN(len, 4);
	}
	if (pos != f->used || (name_len & 1) || name_len > 8192 ||
	    name_len < (chars + 1) * 2)
		return;
	path = f->bytes + 8;
	if (memchr_inv(path + chars * 2, 0, name_len - chars * 2))
		return;
	for (i = 0; i < chars; ++i) {
		char ch = path[2 * i];

		if (path[2 * i + 1] || !ch)
			return;
		if (i < sizeof(base) - 1) {
			if (ch != base[i] && !(base[i] == '\\' && ch == '/'))
				return;
		} else {
			leaf[i - (sizeof(base) - 1)] = ch;
		}
	}
	for (i = 0; i < BL_NV_RECORDS; ++i)
		if (md->index.size[i] && !memcmp(names[i], leaf, sizeof(leaf))) {
			set_bit(i, md->requested);
			return;
		}
}

void bl8000_nv_md_request(struct bl_nv_session *md, const u8 *packet,
			   size_t bytes)
{
	struct nv_fragment *f;
	u32 flags, op, cookie, slot;

	if (!md || task_pid(current) != md->reader || !packet ||
	    bytes <= 20 || bytes > 3476 || get_unaligned_le16(packet + 8) != 14 ||
	    get_unaligned_le32(packet + 4) != bytes || bl8000_md_start_permit(0))
		return;
	slot = get_unaligned_le32(packet + 12);
	if (slot >= ARRAY_SIZE(md->pieces))
		return;
	flags = get_unaligned_le32(packet);
	cookie = flags & GENMASK(29, 0);
	op = get_unaligned_le32(packet + 16);
	f = &md->pieces[slot];
	if (op != 0x1001 && op != 0x1011 && op != 0x1022 && op != 0x1024)
		goto clear;
	if (f->used && (f->op != op || f->cookie != cookie))
		goto clear;
	if (bytes - 20 > sizeof(f->bytes) - f->used)
		goto clear;
	f->op = op;
	f->cookie = cookie;
	memcpy(f->bytes + f->used, packet + 20, bytes - 20);
	f->used += bytes - 20;
	if (flags & BIT(31))
		return;
	request_name(md, f);
clear:
	if (f->used)
		memzero_explicit(f, sizeof(*f));
}

static int set_nv_super(struct super_block *sb, void *data)
{
	struct block_device *bdev = data;

	sb->s_bdev = bdev;
	sb->s_dev = bdev->bd_dev;
	sb->s_bdi = bdi_get(bdev->bd_bdi);
	sb->s_mode = NV_MODE;
	return 0;
}

/* Inspect the fixed ext4 superblock before the regular driver can parse
 * options. Require a clean 4 KiB image and an internal or absent journal.
 * noload on its own does not prove that skipping recovery is safe. */
static int clean_volume(struct super_block *sb)
{
	struct ext4_super_block *es;
	struct buffer_head *bh;
	u64 blocks, limit;
	u32 incompat;
	int err = -EUCLEAN;

	if (!sb_rdonly(sb) || !bdev_read_only(sb->s_bdev) ||
	    bdev_logical_block_size(sb->s_bdev) != SZ_4K ||
	    sb_set_blocksize(sb, SZ_4K) != SZ_4K)
		return -EROFS;
	bh = sb_bread(sb, 0);
	if (!bh)
		return -EIO;
	es = (struct ext4_super_block *)(bh->b_data + 1024);
	incompat = le32_to_cpu(es->s_feature_incompat);
	blocks = ext4_blocks_count(es);
	limit = i_size_read(sb->s_bdev->bd_inode) >> 12;
	if (le16_to_cpu(es->s_magic) != EXT4_SUPER_MAGIC)
		mount_detail = "ext4_magic";
	else if (le32_to_cpu(es->s_log_block_size) != 2 || !blocks || blocks > limit)
		mount_detail = "ext4_layout";
	else if (le16_to_cpu(es->s_state) != EXT4_VALID_FS || es->s_last_orphan ||
		 (incompat & EXT4_FEATURE_INCOMPAT_RECOVER))
		mount_detail = "ext4_dirty";
	else if (es->s_journal_dev || es->s_mount_opts[0] ||
		 (incompat & (EXT4_FEATURE_INCOMPAT_JOURNAL_DEV |
			      EXT4_FEATURE_INCOMPAT_MMP)))
		mount_detail = "ext4_policy";
	else
		err = 0;
	brelse(bh);
	return err;
}

/* The block device was opened by this one task. Mirror the new-super
 * path of fs/super.c:mount_bdev without a user-visible lookup by path.
 * Up to sget we owe one put. From then on kill_block_super owns it. */
static struct dentry *nv_mount(struct file_system_type *type, int flags,
			       const char *name, void *data)
{
	struct block_device *bdev;
	struct super_block *sb;
	int ret;

	if (!executor || current != executor->task || volume || data ||
	    type != &bl8000_nv_type || flags != NV_FLAGS || disk.private)
		return ERR_PTR(-EPERM);
	ret = bl_nv_disk_open(&disk, type, &bdev);
	if (ret) {
		bl_nv_fail(&disk.first, "disk", "disk_open", ret);
		return ERR_PTR(ret);
	}
	mount_detail = "ext4_sget";
	mutex_lock(&bdev->bd_fsfreeze_mutex);
	if (bdev->bd_fsfreeze_count || bdev->bd_super)
		sb = ERR_PTR(-EBUSY);
	else
		sb = sget(type, NULL, set_nv_super, flags | SB_NOSEC, bdev);
	mutex_unlock(&bdev->bd_fsfreeze_mutex);
	if (IS_ERR(sb)) {
		blkdev_put(bdev, NV_MODE);
		return ERR_CAST(sb);
	}
	mount_detail = "ext4_super";
	ret = clean_volume(sb);
	if (!ret) {
		mount_detail = "ext4_fill";
		ret = bl8000_nv_fill_super(sb);
	}
	if (!ret)
		mount_detail = "ext4_policy";
	if (!ret && (!sb->s_root || !sb_rdonly(sb) || !test_opt(sb, NOLOAD) ||
		     test_opt(sb, DISCARD) || EXT4_SB(sb)->s_journal ||
		     ext4_has_feature_journal_needs_recovery(sb)))
		ret = -EUCLEAN;
	if (ret) {
		deactivate_locked_super(sb);
		return ERR_PTR(ret);
	}
	mount_detail = "ext4_mount";
	sb->s_flags |= SB_ACTIVE;
	bdev->bd_super = sb;
	return dget(sb->s_root);
}

/* Intentionally unregistered. vfs_kern_mount uses the direct pointer. */
struct file_system_type bl8000_nv_type = {
	.owner = THIS_MODULE,
	.name = "bl8000-nv",
	.fs_flags = FS_REQUIRES_DEV,
	.mount = nv_mount,
	.kill_sb = kill_block_super,
};

static int mount_nv(struct nv_job *job)
{
	struct vfsmount *mnt;

	if (volume)
		return bl_nv_disk_status(&disk, &job->first);
	if (disk.private)
		return bl_nv_fail(&job->first, "disk", "disk_busy", -EBUSY);
	/* An early failure in vfs_kern_mount need not reach .mount. Never
	 * attribute a prior unmounted disk's result to this request.
	 */
	disk.first = (struct bl_nv_failure){};
	mount_detail = "ext4_mount";
	mnt = vfs_kern_mount(&bl8000_nv_type, NV_FLAGS, "blnv-ro", NULL);
	if (IS_ERR(mnt)) {
		bl_nv_disk_status(&disk, &job->first);
		bl_nv_fail(&job->first, "ext4", mount_detail, PTR_ERR(mnt));
		bl_nv_disk_close(&disk);
		return PTR_ERR(mnt);
	}
	mnt->mnt_flags |= MNT_READONLY | MNT_NODEV | MNT_NOEXEC | MNT_NOSUID | MNT_NOATIME;
	volume = mnt;
	return bl_nv_disk_status(&disk, &job->first);
}

static int unmount_nv(void)
{
	if (volume) {
		mntput(volume); /* MNT_INTERNAL, final reference in this worker */
		volume = NULL;
	}
	bl_nv_disk_close(&disk);
	if (disk.private)
		return -EBUSY;
	return bl_nv_disk_status(&disk, NULL);
}

static bool regular(struct dentry *d, bool directory)
{
	struct inode *inode = d_inode(d);

	if (!volume || !inode || inode->i_sb != volume->mnt_sb ||
	    !sb_rdonly(inode->i_sb) || is_bad_inode(inode) ||
	    IS_ENCRYPTED(inode) || d_is_symlink(d) || d_mountpoint(d))
		return false;
	if (directory)
		return S_ISDIR(inode->i_mode) && inode->i_op == &ext4_dir_inode_operations;
	return S_ISREG(inode->i_mode) && inode->i_nlink == 1 &&
	       inode->i_op == &ext4_file_inode_operations;
}

static struct dentry *descend(struct dentry *parent, const char *name, bool dir)
{
	struct dentry *child;

	if (!regular(parent, true))
		return ERR_PTR(-ENOTDIR);
	child = lookup_one_len_unlocked(name, parent, strlen(name));
	if (IS_ERR(child))
		return child;
	if (d_is_negative(child) || !regular(child, dir)) {
		int err = d_is_negative(child) ? -ENOENT : -EACCES;

		dput(child);
		return ERR_PTR(err);
	}
	return child;
}

static struct dentry *folder(enum nv_action action)
{
	static const char *const md_path[] = { "md", "NVRAM", "CALIBRAT", NULL };
	static const char *const wlan_path[] = { "APCFG", "APRDEB", NULL };
	static const char *const sbp_path[] = { "APCFG", "APRDCL", NULL };
	const char *const *p = action == NV_WIFI ? wlan_path :
			       action == NV_SBP ? sbp_path : md_path;
	struct dentry *parent = dget(volume->mnt_root);

	for (; *p; p++) {
		struct dentry *next = descend(parent, *p, true);

		dput(parent);
		if (IS_ERR(next))
			return next;
		parent = next;
	}
	return parent;
}

static int enumerate(struct bl_nv_session *md, struct dentry *parent)
{
	unsigned int i;
	size_t total = 0;

	md->index.layout = BL_NV_LAYOUT;
	for (i = 0; i < BL_NV_RECORDS; i++) {
		struct dentry *d = descend(parent, names[i], false);
		struct inode *inode;
		loff_t len;

		if (IS_ERR(d)) {
			if (PTR_ERR(d) == -ENOENT)
				continue;
			return PTR_ERR(d);
		}
		inode = d_inode(d);
		len = i_size_read(inode);
		if (len <= 0 || len > BL_NV_MAX_BYTES || len > NV_TOTAL - total) {
			dput(d);
			return -EFBIG;
		}
		md->index.size[i] = len;
		md->index.count++;
		md->ino[i] = inode->i_ino;
		md->gen[i] = inode->i_generation;
		total += len;
		dput(d);
	}
	return total ? 0 : -ENODATA;
}

static int copy_record(struct nv_job *job, struct dentry *parent)
{
	struct bl_nv_session *md = job->md;
	bool wifi = job->action == NV_WIFI;
	const unsigned int id = job->slot;
	size_t bytes = wifi ? BL8000_WIFI_CAL_SIZE : md->index.size[id];
	loff_t pos = 0, expected = bytes + (wifi ? 2 : 0);
	struct path path = { .mnt = volume };
	struct inode *inode;
	struct file *file;
	int ret = 0;

	if (wifi)
		job->detail = "wifi_lookup";
	path.dentry = descend(parent, wifi ? "WIFI" : names[id], false);
	if (IS_ERR(path.dentry))
		return PTR_ERR(path.dentry);
	inode = d_inode(path.dentry);
	if (wifi)
		job->detail = "wifi_size";
	if (i_size_read(inode) != expected ||
	    (!wifi && (md->ino[id] != inode->i_ino || md->gen[id] != inode->i_generation))) {
		ret = -ESTALE;
		goto out;
	}
	if (wifi)
		job->detail = "wifi_open";
	file = dentry_open(&path, O_RDONLY | O_NOFOLLOW | O_NOATIME | O_LARGEFILE,
			   current_cred());
	if (IS_ERR(file)) {
		ret = PTR_ERR(file);
		goto out;
	}
	if (wifi)
		job->detail = "wifi_read";
	file->f_ra.ra_pages = 0;
	while (pos < bytes) {
		size_t n = min_t(size_t, SZ_64K, bytes - pos);
		ssize_t done = kernel_read(file, (u8 *)job->buf + pos, n, &pos);

		if (done < 0 || done != n) {
			ret = done < 0 ? done : -EIO;
			break;
		}
	}
	if (wifi && !ret)
		job->detail = "wifi_verify";
	if (!ret && (i_size_read(inode) != expected || !regular(path.dentry, false)))
		ret = -ESTALE;
	__fput_sync(file);
out:
	dput(path.dentry);
	return ret;
}

/* Runs on the existing read-only volume. File selection and buffer
 * lifetime are internal. Neither the decoded number nor the raw record is
 * ever returned over CCCI FS, sysfs or an ioctl.
 */
static int read_sbp_file(struct dentry *parent, bool cxp, u32 *out)
{
	struct path path = { .mnt = volume };
	struct file *file;
	u8 bytes[26] = {};
	loff_t pos = 0, size;
	ssize_t got;
	int ret;

	path.dentry = descend(parent, cxp ? "CXP_SBP" : "MD_SBP", false);
	if (IS_ERR(path.dentry))
		return PTR_ERR(path.dentry);
	size = i_size_read(d_inode(path.dentry));
	if (size < 0 || size > (cxp ? 15 : 26)) {
		ret = -EFBIG;
		goto done;
	}
	file = dentry_open(&path, O_RDONLY | O_NOFOLLOW | O_NOATIME | O_LARGEFILE,
			   current_cred());
	if (IS_ERR(file)) {
		ret = PTR_ERR(file);
		goto done;
	}
	file->f_ra.ra_pages = 0;
	got = kernel_read(file, bytes, size, &pos);
	if (got != size)
		ret = got < 0 ? got : -EIO;
	else if (i_size_read(d_inode(path.dentry)) != size || !regular(path.dentry, false))
		ret = -ESTALE;
	else
		ret = cxp ? sbp_cxp(bytes, size, out) : sbp_nvm(bytes, size, out);
	__fput_sync(file);
done:
	memzero_explicit(bytes, sizeof(bytes));
	dput(path.dentry);
	return ret;
}

static int select_sbp(struct nv_job *job)
{
	struct dentry *parent = folder(NV_SBP);
	int ret;

	if (IS_ERR(parent)) {
		ret = PTR_ERR(parent);
	} else {
		job->detail = "cxp";
		ret = read_sbp_file(parent, true, job->buf);
		if (ret == -ENOENT) {
			/* No /custom CIP in this RAM profile. EEA libccci_util
			 * +9be0 returns -1 for the project query.
			 */
			job->detail = "nvm";
			ret = read_sbp_file(parent, false, job->buf);
		}
		dput(parent);
	}
	if (ret != -ENOENT)
		return ret;
	job->detail = "default";
	return 0;
}

static void execute(struct kthread_work *work)
{
	struct nv_job *j = container_of(work, struct nv_job, work);
	struct dentry *parent;
	bool temporary = j->action == NV_WIFI && !volume;
	int ret, close_error = 0;

	if (j->action == NV_FINISH) {
		j->error = unmount_nv();
		return;
	}
	if (j->action == NV_SBP) {
		if (!volume) {
			j->error = -ESTALE;
			return;
		}
		ret = bl_nv_disk_status(&disk, &j->first);
		if (!ret)
			ret = select_sbp(j);
		goto done;
	}
	ret = mount_nv(j);
	if (ret)
		goto done;
	j->detail = j->action == NV_WIFI ? "wifi_directory" : "index_directory";
	parent = folder(j->action);
	if (IS_ERR(parent)) {
		ret = PTR_ERR(parent);
		goto done;
	}
	if (j->action == NV_SCAN) {
		ret = enumerate(j->md, parent);
		if (ret == -ENODATA)
			j->detail = "index_empty";
		else if (ret == -EFBIG)
			j->detail = "index_limit";
		else
			j->detail = "index_catalog";
	} else {
		ret = copy_record(j, parent);
	}
	dput(parent);
done:
	/* Prefer the underlying I/O cause over a generic VFS error. Keep
	 * the original return contract for both MD1 and WMT.
	 */
	bl_nv_disk_status(&disk, &j->first);
	ret = ret ?: j->first.error;
	if (j->action == NV_WIFI)
		bl_nv_fail(&j->first, "wifi", j->detail, ret);
	else if (j->action == NV_SCAN)
		bl_nv_fail(&j->first, "index", j->detail, ret);
	if (temporary || (ret && j->action == NV_SCAN)) {
		close_error = unmount_nv();
		bl_nv_disk_status(&disk, &j->first);
		bl_nv_fail(&j->first, "ext4", "ext4_close", close_error);
	}
	j->error = ret ?: close_error;
}

/* All callers wait for completion before releasing a buffer. A stopped
 * daemon cannot leave a worker writing to the next generation's memory. */
static int run(struct nv_job *job)
{
	int ret;

	mutex_lock(&nv_control);
	if (job->action == NV_SBP) {
		ret = bl8000_md_start_permit(0);
		if (ret)
			goto out;
		if (!owner) {
			/* The operator supplied a private RAM tree. Do not
			 * create a mount or obtain a reference on its behalf.
			 */
			job->detail = "ram";
			goto out;
		}
	}
	if (job->action == NV_SCAN && owner) {
		ret = -EBUSY;
		goto out;
	}
	if ((job->action == NV_FETCH || job->action == NV_FINISH) &&
	    (!owner || job->md != owner)) {
		ret = -ESTALE;
		goto out;
	}
	if (!executor) {
		executor = kthread_create_worker(0, "bl8000-cal");
		if (IS_ERR(executor)) {
			ret = PTR_ERR(executor);
			executor = NULL;
			goto out;
		}
	}
	kthread_init_work(&job->work, execute);
	job->error = -EIO;
	if (!kthread_queue_work(executor, &job->work))
		ret = -EBUSY;
	else {
		kthread_flush_work(&job->work);
		ret = job->error;
		if (job->action == NV_SCAN && !ret)
			owner = job->md;
		if (job->action == NV_FINISH)
			owner = NULL;
	}
	if (!owner) {
		kthread_destroy_worker(executor);
		executor = NULL;
	}
out:
	mutex_unlock(&nv_control);
	return ret;
}

int bl8000_nv_md_sbp(u32 *value, const char **source)
{
	struct nv_job job = { .action = NV_SBP, .buf = value };
	int ret;

	if (!value || !source)
		return -EINVAL;
	*value = 0;
	ret = run(&job);
	if (!ret)
		ret = bl8000_md_start_permit(0);
	if (ret)
		*value = 0;
	*source = ret ? "error" : job.detail;
	return ret;
}

int bl8000_nv_md_release(struct bl_nv_session *md)
{
	struct nv_job job = { .action = NV_FINISH, .md = md };
	int ret;

	if (!md)
		return 0;
	ret = run(&job);
	if (ret)
		pr_warn_ratelimited("bl8000-cal: storage close incomplete\n");
	/* If destruction did not even run, retain the backing reference
	 * instead of leaving a freed session as the global owner. */
	if (READ_ONCE(owner) == md)
		return ret ?: -EBUSY;
	put_pid(md->reader);
	kvfree_sensitive(md, sizeof(*md));
	return ret;
}

static long start_index(struct bl_nv_session **session, void __user *arg,
			struct bl_nv_failure *first)
{
	struct bl_nv_session *md;
	struct nv_job job = { .action = NV_SCAN, .detail = "index_worker" };
	int ret;

	if (!first)
		return -EINVAL;
	*first = (struct bl_nv_failure){};
	if (*session)
		return -EALREADY;
	md = kvzalloc(sizeof(*md), GFP_KERNEL);
	if (!md)
		return bl_nv_fail(first, "index", "index_alloc", -ENOMEM);
	job.md = md;
	md->reader = get_pid(task_pid(current));
	ret = run(&job);
	if (ret) {
		/* Keep the transport failure even if VFS returned -EIO.
		 * The only pointers copied here are immutable kernel tokens.
		 */
		*first = job.first;
		bl_nv_fail(first, "index", "index_worker", ret);
		put_pid(md->reader);
		kvfree_sensitive(md, sizeof(*md));
		return ret;
	}
	if (!bl8000_md_prepared() || bl8000_md_is_running() ||
	    bl8000_md_hif_permit(0)) {
		bl8000_nv_md_release(md);
		return bl_nv_fail(first, "index", "index_state", -ESTALE);
	}
	if (copy_to_user(arg, &md->index, sizeof(md->index))) {
		bl8000_nv_md_release(md);
		return bl_nv_fail(first, "index", "index_copy", -EFAULT);
	}
	*session = md;
	return 0;
}

long bl8000_nv_md_ioctl(struct bl_nv_session **session, unsigned int cmd,
			unsigned long arg, struct bl_nv_failure *index_error)
{
	struct bl_nv_session *md = *session;
	struct bl_nv_copy request;
	struct nv_job job = { .action = NV_FETCH, .md = md };
	void __user *uarg = (void __user *)arg;
	unsigned int id;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (cmd == BL_NV_INDEX)
		return start_index(session, uarg, index_error);
	if (cmd == BL_NV_FINISH) {
		if (!md || md->reader != task_pid(current) || arg ||
		    bl8000_md_is_running())
			return -EBUSY;
		*session = NULL;
		return bl8000_nv_md_release(md);
	}
	if (cmd != BL_NV_FETCH)
		return -ENOTTY;
	if (!md || md->reader != task_pid(current) || bl8000_md_start_permit(0))
		return -EACCES;
	if (copy_from_user(&request, uarg, sizeof(request)))
		return -EFAULT;
	id = request.index;
	if (request.layout != BL_NV_LAYOUT || request.reserved ||
	    id >= BL_NV_RECORDS || !request.bytes ||
	    request.bytes != md->index.size[id] || request.bytes > BL_NV_MAX_BYTES ||
	    !request.destination)
		return -EINVAL;
	if (!test_bit(id, md->requested))
		return -EACCES;
	if (test_and_set_bit(id, md->fetched))
		return -EALREADY;
	job.slot = id;
	job.buf = kvmalloc(request.bytes, GFP_KERNEL);
	if (!job.buf)
		return -ENOMEM;
	ret = run(&job);
	if (!ret)
		ret = bl8000_md_start_permit(0);
	if (!ret && copy_to_user(u64_to_user_ptr(request.destination), job.buf, request.bytes))
		ret = -EFAULT;
	kvfree_sensitive(job.buf, request.bytes);
	return ret;
}

int bl8000_nv_wifi_read_status(void *out, size_t bytes, struct bl_nv_failure *first)
{
	struct nv_job job = { .action = NV_WIFI, .buf = out };
	int ret;

	if (!first)
		return -EINVAL;
	*first = (struct bl_nv_failure){};
	if (!out || bytes != BL8000_WIFI_CAL_SIZE)
		return bl_nv_fail(first, "wifi", "wifi_buffer", -EINVAL);
	ret = run(&job);
	if (ret) {
		memzero_explicit(out, bytes);
		*first = job.first;
		bl_nv_fail(first, "wifi", "worker", ret);
	}
	return ret;
}
