// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 MT6877. Internal read-only slice of the boot UFS user LU.
 *
 * Explicit ownership only. No probe, new block device, device attribute,
 * exported symbol, caller-supplied CDB, metadata repair or write path.
 * No disk addresses, raw responses or device identifiers in diagnostics.
 */
#include <linux/blkdev.h>
#include <linux/crc32.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/pm_runtime.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <asm/unaligned.h>
#include <scsi/scsi.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_host.h>
#include "ufshcd.h"
#include "bl8000-nv-lun.h"

/* LK +68fd4, +69004/+69014, +554f6, +66cec/+66d0a. */
#define BL_USER_LUN		2U
#define BL_SECTOR		SZ_4K
#define BL_CAPACITY_LEN		32U
#define BL_TIMEOUT		(10 * HZ)
#define BL_IO_BATCH		16U

/* This is the local ufshcd.c private enum, not a UFS revision. */
#define BL_HBA_OPERATIONAL	2U

/* UEFI GPT v1.0, LK +54dc2..+54dc8 and +55518. */
#define BL_GPT_HEADER		92U
#define BL_GPT_ENTRY		128U
#define BL_GPT_LIMIT		128U
#define BL_GPT_BYTES		(BL_GPT_LIMIT * BL_GPT_ENTRY)
#define BL_GPT_BLOCKS		(BL_GPT_BYTES / BL_SECTOR)
#define BL_GPT_NAME_BYTES	72U
#define BL_GPT_NAME_OFF		56U

struct bl_nv_lun_private {
	struct bl_nv_lun *owner;
	struct platform_device *pdev;
	struct Scsi_Host *host;
	struct scsi_device *sdev;
	u8 *sector;
	u64 disk_last;
	u64 first, last, bytes;
	bool bound;
	int error;
};

struct bl_nv_table {
	u64 first, last, array_lba;
	u32 entries, array_crc;
	u8 disk_guid[16];
};

static DEFINE_MUTEX(bl_nv_mutex);
static struct bl_nv_lun_private *bl_nv_owner;

/*
 * 4.19's ufshcd_transfer_rsp_status() passes the SCSI status through,
 * but does not set scsi_get_resid() from UPIU DW3. Observe only the
 * synchronous read in progress. Never change the response, request,
 * command, error handler or residual of any SCSI command.
 *
 * The reader mutex serializes transactions. Completion takes only this
 * short IRQ-safe lock; no SCSI operation runs while it is held. An
 * ambiguous second matching completion poisons this read instead of
 * selecting either response. Do not match SG pages: blk_rq_map_kern()
 * can use a bounce page for a 32-byte READ CAPACITY.
 */
static DEFINE_SPINLOCK(nv_reply_lock);
static struct scsi_device *nv_waiting;
static struct {
	u8 cdb[16];
	unsigned int length;
	bool seen;
	bool full;
} nv_reply;

static void nv_expect(struct scsi_device *sdev, const u8 *cdb, unsigned int len)
{
	unsigned long flags;

	lockdep_assert_held(&bl_nv_mutex);
	spin_lock_irqsave(&nv_reply_lock, flags);
	memcpy(nv_reply.cdb, cdb, sizeof(nv_reply.cdb));
	nv_reply.length = len;
	nv_reply.seen = false;
	nv_reply.full = false;
	WRITE_ONCE(nv_waiting, sdev);
	spin_unlock_irqrestore(&nv_reply_lock, flags);
}

void bl_nv_lun_response(const struct ufshcd_lrb *lrb)
{
	struct scsi_device *expected = READ_ONCE(nv_waiting);
	const struct utp_upiu_rsp *rsp;
	struct scsi_cmnd *cmd;
	unsigned long flags;

	if (!expected || !lrb || lrb->lun != BL_USER_LUN || !lrb->cmd)
		return;
	cmd = lrb->cmd;
	if (cmd->device != expected || cmd->sc_data_direction != DMA_FROM_DEVICE ||
	    cmd->cmd_len != sizeof(nv_reply.cdb) || !cmd->cmnd || !cmd->request ||
	    !blk_rq_is_passthrough(cmd->request))
		return;
	spin_lock_irqsave(&nv_reply_lock, flags);
	if (cmd->device == nv_waiting && scsi_bufflen(cmd) == nv_reply.length &&
	    !memcmp(cmd->cmnd, nv_reply.cdb, sizeof(nv_reply.cdb))) {
		rsp = lrb->ucd_rsp_ptr;
		/* Only an ordinary, unflagged, complete GOOD response. */
		nv_reply.full = !nv_reply.seen && rsp &&
			!(be32_to_cpu(rsp->header.dword_0) & GENMASK(23, 16)) &&
			!(be32_to_cpu(rsp->header.dword_1) & MASK_RSP_UPIU_RESULT) &&
			!be32_to_cpu(rsp->sr.residual_transfer_count);
		nv_reply.seen = true;
	}
	spin_unlock_irqrestore(&nv_reply_lock, flags);
}

static bool nv_received(void)
{
	unsigned long flags;
	bool ok;

	spin_lock_irqsave(&nv_reply_lock, flags);
	WRITE_ONCE(nv_waiting, NULL);
	ok = nv_reply.seen && nv_reply.full;
	memzero_explicit(&nv_reply, sizeof(nv_reply));
	spin_unlock_irqrestore(&nv_reply_lock, flags);
	return ok;
}

static bool nv_running(void)
{
#ifdef CONFIG_SUSPEND
	if (READ_ONCE(pm_suspend_target_state) != PM_SUSPEND_ON)
		return false;
#endif
	return READ_ONCE(system_state) == SYSTEM_RUNNING;
}

/* Pin only the exact OF platform device. No scan of other SCSI hosts,
 * no dependency on a host number and no fallback to a different LUN.
 */
static int nv_platform(struct bl_nv_lun_private *d)
{
	struct device_node *np;
	struct resource r;
	u32 spi[3];
	int ret = -ENODEV;

	if (!IS_ENABLED(CONFIG_MACH_MT6877) || !IS_BUILTIN(CONFIG_SCSI_UFS_MEDIATEK) ||
	    !IS_ENABLED(CONFIG_PM) || IS_ENABLED(CONFIG_BLK_DEV_SD) ||
	    !of_machine_is_compatible("mediatek,MT6877"))
		return -EOPNOTSUPP;
	np = of_find_node_by_path("/ufshci@11270000");
	if (!np || !of_device_is_available(np) || np->parent != of_root ||
	    !of_device_is_compatible(np, "mediatek,mt8183-ufshci") ||
	    of_property_count_u32_elems(np, "reg") != 4 ||
	    of_address_to_resource(np, 0, &r) || r.start != 0x11270000 ||
	    resource_size(&r) != 0x2300 ||
	    of_property_count_u32_elems(np, "interrupts") != 3 ||
	    of_property_read_u32_array(np, "interrupts", spi, ARRAY_SIZE(spi)) ||
	    spi[0] || spi[1] != 137 || spi[2] != IRQ_TYPE_LEVEL_HIGH ||
	    !of_property_read_bool(np, "vcc-fixed-regulator"))
		goto out;
	d->pdev = of_find_device_by_node(np);
	if (d->pdev)
		ret = 0;
out:
	of_node_put(np);
	return ret;
}

/* devres (including the per-instance vops) is valid only under the
 * platform device lock and with the original driver's identity intact.
 */
static int nv_controller(struct bl_nv_lun_private *d)
{
	struct device *dev = &d->pdev->dev;
	struct irq_data *irq;
	struct ufs_hba *hba;
	struct resource *r;

	if (!device_is_registered(dev) || !device_is_bound(dev) ||
	    !dev->driver || strcmp(dev->driver->name, "ufshcd-mtk") ||
	    !dev->of_node || !of_device_is_available(dev->of_node))
		return -ENODEV;
	r = platform_get_resource(d->pdev, IORESOURCE_MEM, 0);
	if (!r || r->start != 0x11270000 || resource_size(r) != 0x2300)
		return -ENODEV;
	hba = platform_get_drvdata(d->pdev);
	if (!hba || hba->dev != dev || !hba->host ||
	    (d->host && hba->host != d->host) || shost_priv(hba->host) != hba ||
	    hba->host->shost_gendev.parent != dev ||
	    !hba->host->hostt || !hba->host->hostt->name ||
	    strcmp(hba->host->hostt->name, UFSHCD) ||
	    !hba->vops || !hba->vops->name ||
	    strcmp(hba->vops->name, "mediatek.ufshci") ||
	    !hba->priv || !hba->mmio_base || !hba->irq)
		return -ENODEV;
	irq = irq_get_irq_data(hba->irq);
	if (!irq || irqd_to_hwirq(irq) != 137 + 32 ||
	    irq_get_trigger_type(hba->irq) != IRQ_TYPE_LEVEL_HIGH)
		return -ENODEV;
	if (!d->host)
		d->host = scsi_host_get(hba->host);
	return d->host ? 0 : -ENODEV;
}

static int nv_device(struct bl_nv_lun_private *d)
{
	struct Scsi_Host *host = d->host;
	struct scsi_device *s;

	lockdep_assert_held(&host->scan_mutex);
	if (!device_is_registered(&host->shost_gendev) ||
	    host->max_channel || host->max_id != 1 || host->max_lun <= BL_USER_LUN ||
	    host->max_cmd_len < 16 || host->shost_state != SHOST_RUNNING)
		return -ENODEV;
	if (!d->sdev)
		d->sdev = scsi_device_lookup(host, 0, 0, BL_USER_LUN);
	s = d->sdev;
	if (!s || !device_is_registered(&s->sdev_gendev) ||
	    s->host != host || s->id || s->channel || s->lun != BL_USER_LUN ||
	    s->type != TYPE_DISK || s->removable || s->no_read_capacity_16 ||
	    !scsi_device_online(s) || !s->request_queue ||
	    blk_queue_dying(s->request_queue) || blk_queue_dead(s->request_queue))
		return -ENODEV;
	return 0;
}

/* No request is submitted under a spinlock. The platform lock and the
 * scan mutex exclude unbind and SCSI device deletion across each batch.
 * References pin identity only; a new host at the same DT node cannot
 * inherit an existing grant.
 */
static int nv_ready(struct bl_nv_lun_private *d)
{
	struct Scsi_Host *host = d->host;
	struct scsi_device *s = d->sdev;
	struct ufs_hba *hba = shost_priv(host);
	unsigned long flags;
	bool ok;

	if (!nv_running() || !pm_runtime_active(hba->dev) ||
	    !pm_runtime_active(&s->sdev_gendev) ||
	    pm_runtime_status_suspended(&s->sdev_gendev))
		return -EHOSTDOWN;
	spin_lock_irqsave(host->host_lock, flags);
	ok = host->shost_state == SHOST_RUNNING && !scsi_host_in_recovery(host) &&
		!host->host_self_blocked && s->sdev_state == SDEV_RUNNING &&
		!s->changed && hba->ufshcd_state == BL_HBA_OPERATIONAL &&
		!hba->eh_flags && hba->is_powered && hba->is_irq_enabled &&
		!hba->pm_op_in_progress && !hba->is_sys_suspended &&
		hba->curr_dev_pwr_mode == UFS_ACTIVE_PWR_MODE &&
		ufshcd_is_link_active(hba) && hba->clk_gating.state == CLKS_ON &&
		!hba->clk_gating.is_suspended;
	spin_unlock_irqrestore(host->host_lock, flags);
	return ok ? 0 : -EHOSTDOWN;
}

static int nv_begin(struct bl_nv_lun_private *d)
{
	struct device *dev = &d->pdev->dev;
	struct ufs_hba *hba;
	int ret;

	if (!nv_running())
		return -EHOSTDOWN;
	if (!device_trylock(dev))
		return -EBUSY;
	ret = nv_controller(d);
	if (ret)
		goto unlock_device;
	if (!mutex_trylock(&d->host->scan_mutex)) {
		ret = -EBUSY;
		goto unlock_device;
	}
	ret = nv_device(d);
	if (ret)
		goto unlock_host;
	if (!pm_runtime_enabled(dev)) {
		ret = -EHOSTDOWN;
		goto unlock_host;
	}
	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		goto unlock_host;
	}
	ret = scsi_autopm_get_device(d->sdev);
	if (ret)
		goto put_hba;
	hba = shost_priv(d->host);
	if (!nv_running() || !hba->is_powered || hba->pm_op_in_progress ||
	    hba->is_sys_suspended || hba->eh_flags ||
	    hba->ufshcd_state != BL_HBA_OPERATIONAL) {
		ret = -EHOSTDOWN;
		goto put_scsi;
	}
	ret = ufshcd_hold(hba, false);
	if (ret)
		goto put_scsi;
	ret = nv_ready(d);
	if (!ret)
		return 0;
	ufshcd_release(hba);
put_scsi:
	scsi_autopm_put_device(d->sdev);
put_hba:
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put(dev);
unlock_host:
	mutex_unlock(&d->host->scan_mutex);
unlock_device:
	device_unlock(dev);
	return ret;
}

static void nv_end(struct bl_nv_lun_private *d)
{
	struct device *dev = &d->pdev->dev;

	ufshcd_release(shost_priv(d->host));
	scsi_autopm_put_device(d->sdev);
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put(dev);
	mutex_unlock(&d->host->scan_mutex);
	device_unlock(dev);
}

/*
 * +84d2c..+84d70 uses SERVICE_ACTION_IN_16, action 0x10 and 32 bytes.
 * Use the SCSI core, not the host's MMIO or a user passthrough ioctl.
 * Only this function constructs CDBs. The staging block is kmalloc'ed,
 * never a stack, caller or vmalloc address handed to the DMA API.
 */
static int nv_transfer(struct bl_nv_lun_private *d, bool capacity, u64 lba)
{
	u8 cdb[16] = {};
	unsigned int len;
	int residual, ret;

	if (capacity) {
		if (lba || d->disk_last || d->bound)
			return -EPERM;
		cdb[0] = SERVICE_ACTION_IN_16;
		cdb[1] = SAI_READ_CAPACITY_16;
		len = BL_CAPACITY_LEN;
		put_unaligned_be32(len, cdb + 10);
	} else {
		if (!d->disk_last || lba > d->disk_last)
			return -ERANGE;
		if (d->bound) {
			if (lba < d->first || lba > d->last)
				return -ERANGE;
		} else if (lba > 1 + BL_GPT_BLOCKS &&
			   lba < d->disk_last - BL_GPT_BLOCKS) {
			/* Before binding: protective MBR and the two GPT areas. */
			return -EPERM;
		}
		cdb[0] = READ_16;
		put_unaligned_be64(lba, cdb + 2);
		put_unaligned_be32(1, cdb + 10);
		len = BL_SECTOR;
	}
	ret = nv_ready(d);
	if (ret)
		return ret;
	memset(d->sector, 0, BL_SECTOR);
	residual = len;
	nv_expect(d->sdev, cdb, len);
	ret = scsi_execute(d->sdev, cdb, DMA_FROM_DEVICE, d->sector, len,
			   NULL, NULL, BL_TIMEOUT, 0, REQ_FAILFAST_MASK, 0, &residual);
	memzero_explicit(cdb, sizeof(cdb));
	if (!nv_received() || ret || residual)
		return -EIO;
	return nv_ready(d);
}

static int nv_geometry(struct bl_nv_lun_private *d)
{
	u64 last;
	int ret;

	ret = nv_transfer(d, true, 0);
	if (ret)
		return ret;
	last = get_unaligned_be64(d->sector);
	/* Require the LK sector size, no extra protection information and
	 * enough space for the two independent GPT copies and user data.
	 */
	if (get_unaligned_be32(d->sector + 8) != BL_SECTOR || (d->sector[12] & 1))
		return -EOPNOTSUPP;
	if (last < 3 + 2 * BL_GPT_BLOCKS || last >= U64_MAX / BL_SECTOR)
		return -ERANGE;
	d->disk_last = last;
	return 0;
}

/* A hybrid map can describe a second owner of the very same sectors.
 * No fallback to looking up an MBR partition, even on a valid signature.
 */
static int nv_protective_mbr(struct bl_nv_lun_private *d)
{
	unsigned int i, protective = 0;
	int ret = nv_transfer(d, false, 0);

	if (ret)
		return ret;
	if (get_unaligned_le16(d->sector + 510) != 0xaa55)
		return -EBADMSG;
	for (i = 0; i < 4; i++) {
		const u8 *p = d->sector + 446 + i * 16;
		u32 blocks = get_unaligned_le32(p + 12);

		if (!p[4] && !blocks)
			continue;
		if (p[4] != 0xee || get_unaligned_le32(p + 8) != 1 ||
		    (blocks != U32_MAX && blocks < d->disk_last))
			return -EBADMSG;
		protective++;
	}
	return protective == 1 ? 0 : -EBADMSG;
}

/* block/partitions/efi.h (GPT v1.0), Image +5c2b68..+5c2dd4.
 * Keep only the checked fields. In particular an untrusted array LBA
 * never authorises an arbitrary read on the LU.
 */
static int nv_header(struct bl_nv_lun_private *d, bool backup,
		     struct bl_nv_table *g)
{
	u64 lba = backup ? d->disk_last : 1;
	u8 *p = d->sector;
	u32 crc, blocks;
	int ret = nv_transfer(d, false, lba);

	if (ret)
		return ret;
	if (memcmp(p, "EFI PART", 8) || get_unaligned_le32(p + 8) != 0x10000 ||
	    get_unaligned_le32(p + 12) != BL_GPT_HEADER ||
	    get_unaligned_le32(p + 20) ||
	    memchr_inv(p + BL_GPT_HEADER, 0, BL_SECTOR - BL_GPT_HEADER))
		return -EBADMSG;
	crc = get_unaligned_le32(p + 16);
	put_unaligned_le32(0, p + 16);
	if ((crc32_le(~0U, p, BL_GPT_HEADER) ^ ~0U) != crc)
		return -EBADMSG;
	if (get_unaligned_le64(p + 24) != lba ||
	    get_unaligned_le64(p + 32) != (backup ? 1 : d->disk_last))
		return -EBADMSG;
	g->first = get_unaligned_le64(p + 40);
	g->last = get_unaligned_le64(p + 48);
	memcpy(g->disk_guid, p + 56, sizeof(g->disk_guid));
	g->array_lba = get_unaligned_le64(p + 72);
	g->entries = get_unaligned_le32(p + 80);
	g->array_crc = get_unaligned_le32(p + 88);
	if (!memchr_inv(g->disk_guid, 0, sizeof(g->disk_guid)) ||
	    !g->entries || g->entries > BL_GPT_LIMIT ||
	    get_unaligned_le32(p + 84) != BL_GPT_ENTRY ||
	    g->first < 2 + BL_GPT_BLOCKS || g->last < g->first ||
	    g->last >= d->disk_last - BL_GPT_BLOCKS)
		return -EBADMSG;
	blocks = DIV_ROUND_UP(g->entries * BL_GPT_ENTRY, BL_SECTOR);
	if (!backup)
		return g->array_lba == 2 ? 0 : -EBADMSG;
	if (g->array_lba < d->disk_last - BL_GPT_BLOCKS ||
	    g->array_lba > d->disk_last - blocks)
		return -EBADMSG;
	return 0;
}

static int nv_array(struct bl_nv_lun_private *d, const struct bl_nv_table *g,
		    u8 *table, bool compare)
{
	unsigned int len = g->entries * BL_GPT_ENTRY;
	unsigned int i;
	u32 crc = ~0U;

	for (i = 0; i < len; i += BL_SECTOR) {
		unsigned int n = min_t(unsigned int, BL_SECTOR, len - i);
		int ret = nv_transfer(d, false, g->array_lba + i / BL_SECTOR);

		if (ret)
			return ret;
		crc = crc32_le(crc, d->sector, n);
		if (compare) {
			if (memcmp(table + i, d->sector, n))
				return -EBADMSG;
		} else {
			memcpy(table + i, d->sector, n);
		}
	}
	return (crc ^ ~0U) == g->array_crc ? 0 : -EBADMSG;
}

/* Compare UTF-16LE code units. Do not truncate them to ASCII bytes, or
 * accept a prefix, a case variant or an embedded terminator plus junk.
 */
static int nv_name(const u8 *name)
{
	static const u8 exact[BL_GPT_NAME_BYTES] = {
		'n', 0, 'v', 0, 'd', 0, 'a', 0, 't', 0, 'a', 0,
	};
	unsigned int i;

	for (i = 0; i < 6; i++) {
		u16 c = get_unaligned_le16(name + 2 * i);

		if (c >= 'A' && c <= 'Z')
			c += 'a' - 'A';
		if (c != exact[2 * i])
			return 0;
	}
	if (get_unaligned_le16(name + 12))
		return 0;
	return memcmp(name, exact, sizeof(exact)) ? -EBADMSG : 1;
}

static bool nv_equal_name(const u8 *a, const u8 *b)
{
	unsigned int i;

	for (i = 0; i < BL_GPT_NAME_BYTES; i += 2) {
		u16 x = get_unaligned_le16(a + i);

		if (x != get_unaligned_le16(b + i))
			return false;
		if (!x)
			return i != 0;
	}
	return true;
}

/* Validate every in-use entry before making the selected range visible.
 * The table is at most 128 entries, so a pairwise check needs no scratch
 * allocation sized by a field from the media.
 */
static int nv_select(struct bl_nv_lun_private *d, const struct bl_nv_table *g,
		     const u8 *table)
{
	u64 first = 0, last = 0;
	unsigned int i, j;

	for (i = 0; i < g->entries; i++) {
		const u8 *p = table + i * BL_GPT_ENTRY;
		u64 start, end;
		int named = nv_name(p + BL_GPT_NAME_OFF);

		if (named < 0)
			return named;
		if (!memchr_inv(p, 0, 16)) {
			if (named)
				return -EBADMSG;
			continue;
		}
		start = get_unaligned_le64(p + 32);
		end = get_unaligned_le64(p + 40);
		if (!memchr_inv(p + 16, 0, 16) || start > end ||
		    start < g->first || end > g->last)
			return -EBADMSG;
		for (j = 0; j < i; j++) {
			const u8 *q = table + j * BL_GPT_ENTRY;

			if (!memchr_inv(q, 0, 16))
				continue;
			if (!memcmp(p + 16, q + 16, 16) ||
			    nv_equal_name(p + BL_GPT_NAME_OFF, q + BL_GPT_NAME_OFF))
				return -EEXIST;
			if (start <= get_unaligned_le64(q + 40) &&
			    end >= get_unaligned_le64(q + 32))
				return -EBADMSG;
		}
		if (named) {
			if (first)
				return -EEXIST;
			first = start;
			last = end;
		}
	}
	if (!first)
		return -ENOENT;
	d->first = first;
	d->last = last;
	d->bytes = (last - first + 1) * BL_SECTOR;
	d->bound = true;
	return 0;
}

static int nv_verify(struct bl_nv_lun_private *d, u8 *table)
{
	struct bl_nv_table primary, alternate;
	int ret;

	BUILD_BUG_ON(BL_GPT_BYTES != SZ_16K);
	BUILD_BUG_ON(BL_GPT_NAME_OFF + BL_GPT_NAME_BYTES != BL_GPT_ENTRY);
	ret = nv_geometry(d);
	if (!ret)
		ret = nv_protective_mbr(d);
	if (!ret)
		ret = nv_header(d, false, &primary);
	if (!ret)
		ret = nv_header(d, true, &alternate);
	if (ret)
		goto out;
	if (primary.first != alternate.first || primary.last != alternate.last ||
	    primary.entries != alternate.entries ||
	    primary.array_crc != alternate.array_crc ||
	    memcmp(primary.disk_guid, alternate.disk_guid, sizeof(primary.disk_guid))) {
		ret = -EBADMSG;
		goto out;
	}
	ret = nv_array(d, &primary, table, false);
	if (!ret)
		ret = nv_array(d, &alternate, table, true);
	if (!ret)
		ret = nv_select(d, &primary, table);
out:
	memzero_explicit(&primary, sizeof(primary));
	memzero_explicit(&alternate, sizeof(alternate));
	memzero_explicit(d->sector, BL_SECTOR);
	return ret;
}

static void nv_free(struct bl_nv_lun_private *d)
{
	if (d->sdev)
		scsi_device_put(d->sdev);
	if (d->host)
		scsi_host_put(d->host);
	if (d->pdev)
		put_device(&d->pdev->dev);
	kzfree(d->sector);
	kzfree(d);
}

int bl_nv_open(struct bl_nv_lun *lun)
{
	struct bl_nv_lun_private *d;
	u8 *table;
	int ret;

	if (!lun)
		return -EINVAL;
	if (in_interrupt() || irqs_disabled() || in_atomic())
		return -EWOULDBLOCK;
	mutex_lock(&bl_nv_mutex);
	if (bl_nv_owner || lun->private) {
		ret = -EBUSY;
		goto out;
	}
	lun->bytes = 0;
	lun->logical = 0;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d) {
		ret = -ENOMEM;
		goto out;
	}
	d->sector = kzalloc(BL_SECTOR, GFP_KERNEL);
	table = kvzalloc(BL_GPT_BYTES, GFP_KERNEL);
	if (!d->sector || !table) {
		ret = -ENOMEM;
		goto fail;
	}
	ret = nv_platform(d);
	if (!ret)
		ret = nv_begin(d);
	if (ret)
		goto fail;
	ret = nv_verify(d, table);
	if (!ret)
		ret = nv_ready(d);
	nv_end(d);
	if (ret)
		goto fail;

	kvfree_sensitive(table, BL_GPT_BYTES);
	d->owner = lun;
	lun->bytes = d->bytes;
	lun->logical = BL_SECTOR;
	lun->private = d;
	bl_nv_owner = d;
	goto out;
fail:
	if (table)
		kvfree_sensitive(table, BL_GPT_BYTES);
	nv_free(d);
out:
	mutex_unlock(&bl_nv_mutex);
	return ret;
}

int bl_nv_read(struct bl_nv_lun *lun, u64 off, void *buf, size_t count)
{
	struct bl_nv_lun_private *d;
	u8 *out = buf;
	size_t done = 0;
	int ret;

	if (!lun || (!buf && count))
		return -EINVAL;
	if (in_interrupt() || irqs_disabled() || in_atomic())
		return -EWOULDBLOCK;
	mutex_lock(&bl_nv_mutex);
	d = bl_nv_owner;
	if (!d || d->owner != lun || d != lun->private || !d->bound) {
		ret = -ENODEV;
		goto unlock;
	}
	ret = d->error;
	if (ret)
		goto unlock;
	/* Public fields are informational. Never take a bound from a caller. */
	if (lun->bytes != d->bytes || lun->logical != BL_SECTOR) {
		ret = -ESTALE;
		goto fail;
	}
	if (off > d->bytes || count > d->bytes - off) {
		ret = -ERANGE;
		goto fail;
	}
	while (done < count) {
		unsigned int budget = BL_IO_BATCH;

		ret = nv_begin(d);
		if (ret)
			goto fail;
		while (done < count && budget--) {
			unsigned int skip = off % BL_SECTOR;
			size_t n = min_t(size_t, count - done, BL_SECTOR - skip);
			u64 lba = d->first + off / BL_SECTOR;

			ret = nv_transfer(d, false, lba);
			if (ret)
				break;
			memcpy(out + done, d->sector + skip, n);
			done += n;
			off += n;
		}
		memzero_explicit(d->sector, BL_SECTOR);
		nv_end(d);
		if (ret)
			goto fail;
		if (done < count)
			cond_resched();
	}
	goto unlock;
fail:
	if (done)
		memzero_explicit(out, done);
	d->error = ret;
unlock:
	mutex_unlock(&bl_nv_mutex);
	return ret;
}

void bl_nv_close(struct bl_nv_lun *lun)
{
	struct bl_nv_lun_private *d;

	if (!lun)
		return;
	mutex_lock(&bl_nv_mutex);
	d = bl_nv_owner;
	if (d && d->owner == lun) {
		bl_nv_owner = NULL;
		memset(lun, 0, sizeof(*lun));
		nv_free(d);
	}
	mutex_unlock(&bl_nv_mutex);
}
