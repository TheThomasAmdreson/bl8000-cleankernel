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
#include <linux/ctype.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/pm_runtime.h>
#include <linux/ratelimit.h>
#include <linux/sched.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <asm/unaligned.h>
#include <scsi/scsi.h>
#include <scsi/scsi_common.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_host.h>
#include "ufshcd.h"
#include "bl8000-nv-lun.h"

/* LK +68fd4, +69004/+69014, +554f6, +66cec/+66d0a. */
#define BL_USER_LUN		2U
#define BL_SECTOR		SZ_4K
#define BL_CAPACITY_LEN		32U
#define BL_CAPACITY10_LEN	8U
#define BL_CAPACITY_RESET_LIMIT	10U
#define BL_READY_LIMIT		3U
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
/* MT6877 RU scatter, UFS_LU2. Use 32 KiB including the header
 * as a placement ceiling, never as an inferred EEA array address.
 * The actual extent must come from both checked on-device headers.
 */
#define BL_SGPT_BYTES		0x8000U
#define BL_SGPT_BLOCKS		(BL_SGPT_BYTES / BL_SECTOR)
#define BL_RU_NVDATA_OFFSET	0x0a208000U
#define BL_RU_NVDATA_BYTES	0x04000000U
#define BL_GPT_NAME_BYTES	72U
#define BL_GPT_NAME_OFF		56U
#define BL_FACTORY_MISC_FIRST	34U
#define BL_FACTORY_MISC_START	8U
#define BL_FACTORY_MISC_LAST	135U

struct bl_nv_lun_private {
	struct bl_nv_lun *owner;
	struct platform_device *pdev;
	struct Scsi_Host *host;
	struct scsi_device *sdev;
	u8 *sector;
	u64 disk_last;
	u64 first, last, bytes;
	bool bound, capacity10, read10;
	bool blank_lba0;
	const char *step;
	int error;
};

struct bl_nv_table {
	u64 first, last, array_lba;
	u32 header_bytes, entries, array_crc;
	u8 disk_guid[16];
	bool backup, authorized;
};

struct bl_nv_slice {
	u64 first, last;
	bool factory_misc;
};

/* Bound the span without ever adding an untrusted LBA to a length.
 * An apparent 512-byte address is diagnostic only. Both LK and the
 * UFS commands address this LU in 4096-byte units.
 */
static const char *nv_array_bounds(u64 disk_last, const struct bl_nv_table *g)
{
	const u64 pos = g->array_lba;
	u32 blocks;

	if (disk_last < 3 + 2 * BL_GPT_BLOCKS || !g->entries ||
	    g->entries > BL_GPT_LIMIT || g->first < 2 + BL_GPT_BLOCKS ||
	    g->last < g->first || g->last >= disk_last - BL_GPT_BLOCKS)
		return "array_window";
	blocks = DIV_ROUND_UP(g->entries * BL_GPT_ENTRY, BL_SECTOR);
	if (!g->backup)
		return pos < 2 || pos - 2 > BL_GPT_BLOCKS - blocks ?
			"array_window" : NULL;

	if (!pos)
		return "array_zero";
	if (pos == 1 || pos == disk_last)
		return "array_header";
	if (pos < 2 + BL_GPT_BLOCKS)
		return "array_primary";
	if (pos < g->first)
		return "array_before_data";
	if (pos <= g->last)
		return "array_usable";
	if (pos > disk_last) {
		const unsigned int ratio = BL_SECTOR / 512U;
		u64 candidate = pos / ratio;

		if (!(pos % ratio) && candidate > g->last && candidate < disk_last &&
		    disk_last - candidate < BL_SGPT_BLOCKS &&
		    disk_last - candidate >= blocks)
			return "array_512_units";
		return "array_past_end";
	}
	if (disk_last - pos < blocks)
		return "array_over_header";
	if (disk_last - pos >= BL_SGPT_BLOCKS)
		return pos - g->last == 1 ? "array_far_edge" : "array_far_gap";
	if (disk_last - pos > BL_GPT_BLOCKS && disk_last - g->last < BL_SGPT_BLOCKS)
		return "array_tail_short";
	return NULL;
}

/* Plain pre-bind requests see only the three fixed metadata blocks.
 * An array read needs its exact, short-lived checked descriptor. No
 * scanning of gaps, alternate address selection or partition fallback.
 */
static bool nv_metadata_lba(u64 disk_last, const struct bl_nv_table *g, u64 lba)
{
	if (disk_last < 3 + 2 * BL_GPT_BLOCKS || lba > disk_last)
		return false;
	if (!g)
		return lba <= 1 || lba == disk_last;
	if (!g->authorized || nv_array_bounds(disk_last, g) || lba < g->array_lba)
		return false;
	return lba - g->array_lba < DIV_ROUND_UP(g->entries * BL_GPT_ENTRY, BL_SECTOR);
}

static DEFINE_MUTEX(bl_nv_mutex);
static struct bl_nv_lun_private *bl_nv_owner;

static int nv_problem(struct bl_nv_lun_private *d, const char *detail, int error)
{
	lockdep_assert_held(&bl_nv_mutex);
	return bl_nv_fail(&d->owner->first, d->step, detail, error);
}

/*
 * 4.19's ufshcd_transfer_rsp_status() passes the SCSI status through,
 * but does not set scsi_get_resid() from UPIU DW3. Observe only the
 * synchronous readiness check or read. Never change the response, request,
 * command, error handler or residual of any SCSI command.
 *
 * The reader mutex serializes transactions. Completion takes only this
 * short IRQ-safe lock; no SCSI operation runs while it is held. An
 * ambiguous second matching completion poisons this read instead of
 * selecting either response. Do not match SG pages: blk_rq_map_kern()
 * can use a bounce page for a 32-byte READ CAPACITY.
 */
enum nv_response {
	NV_NO_RESPONSE,
	NV_MULTIPLE,
	NV_NO_UPIU,
	NV_REQ_HEADER,
	NV_REQ_FLAGS,
	NV_REQ_FORMAT,
	NV_REQ_LENGTH,
	NV_REQ_CDB,
	NV_RSP_TYPE,
	NV_RSP_TAG,
	NV_RSP_EHS,
	NV_RSP_FLAGS,
	NV_RESIDUAL,
	NV_RSP_CODE,
	NV_RSP_STATUS,
	NV_RSP_COMMAND,
	NV_GOOD_SEGMENT,
	NV_GOOD_SENSE,
	NV_BAD_SEGMENT,
	NV_BAD_SENSE_LEN,
	NV_BAD_SENSE,
	NV_TUR_RESET,
	NV_CHECK,
	NV_COMPLETE,
};

static DEFINE_SPINLOCK(nv_reply_lock);
static struct scsi_device *nv_waiting;
static struct {
	u8 cdb[16];
	unsigned int length;
	enum nv_response observed;
} nv_reply;

static void nv_expect(struct scsi_device *sdev, const u8 *cdb, unsigned int len)
{
	unsigned long flags;

	lockdep_assert_held(&bl_nv_mutex);
	spin_lock_irqsave(&nv_reply_lock, flags);
	memcpy(nv_reply.cdb, cdb, sizeof(nv_reply.cdb));
	nv_reply.length = len;
	nv_reply.observed = NV_NO_RESPONSE;
	WRITE_ONCE(nv_waiting, sdev);
	spin_unlock_irqrestore(&nv_reply_lock, flags);
}

/* ufshcd.c sends the CDB zero-padded to 16 bytes. Check the actual
 * UPIU, not just the original SCSI request. The response must belong
 * to this task and carry no residual. A task failure can only signal
 * that a fresh, data-less TEST UNIT READY is needed. It never counts
 * as a completed transfer or authorizes a different CDB.
 */
static enum nv_response nv_observe(const struct ufshcd_lrb *lrb)
{
	const struct utp_upiu_req *req = lrb->ucd_req_ptr;
	const struct utp_upiu_rsp *rsp = lrb->ucd_rsp_ptr;
	u8 flags = nv_reply.length ? UPIU_CMD_FLAGS_READ : UPIU_CMD_FLAGS_NONE;
	u32 header, result, segment;
	bool tur_failed;
	const u8 *sense;
	u16 len;

	if (!req || !rsp)
		return NV_NO_UPIU;
	/* Match the exact no-data or read header emitted by
	 * ufshcd_prepare_utp_scsi_cmd_upiu(), including LU2 and tag.
	 */
	header = be32_to_cpu(req->header.dword_0);
	if (((header >> 16) & 0xff) != flags)
		return NV_REQ_FLAGS;
	if (req->header.dword_0 != UPIU_HEADER_DWORD(UPIU_TRANSACTION_COMMAND,
				flags, BL_USER_LUN, lrb->task_tag))
		return NV_REQ_HEADER;
	if (req->header.dword_1 || req->header.dword_2)
		return NV_REQ_FORMAT;
	if (be32_to_cpu(req->sc.exp_data_transfer_len) != nv_reply.length)
		return NV_REQ_LENGTH;
	if (memcmp(req->sc.cdb, nv_reply.cdb, sizeof(nv_reply.cdb)))
		return NV_REQ_CDB;

	header = be32_to_cpu(rsp->header.dword_0);
	result = be32_to_cpu(rsp->header.dword_1);
	segment = be32_to_cpu(rsp->header.dword_2) & MASK_RSP_UPIU_DATA_SEG_LEN;
	if ((header >> 24) != UPIU_TRANSACTION_RESPONSE)
		return NV_RSP_TYPE;
	if ((header & 0xff) != (u32)lrb->task_tag)
		return NV_RSP_TAG;
	if (be32_to_cpu(rsp->header.dword_2) >> 24)
		return NV_RSP_EHS;
	if (header & GENMASK(23, 16))
		return NV_RSP_FLAGS;
	if (rsp->sr.residual_transfer_count)
		return NV_RESIDUAL;
	if (result & ~MASK_RSP_UPIU_RESULT)
		return NV_RSP_COMMAND;
	/* LK +677ce..+677fa separates a failed TUR with unit attention.
	 * Accept only task failure 1 + CHECK CONDITION for that path.
	 * Linux 4.19 returns the status byte alone to the SCSI midlayer.
	 */
	tur_failed = !nv_reply.length && nv_reply.cdb[0] == TEST_UNIT_READY &&
		     result == (BIT(UPIU_RSP_CODE_OFFSET) | SAM_STAT_CHECK_CONDITION);
	if ((result & MASK_TASK_RESPONSE) && !tur_failed)
		return NV_RSP_CODE;
	if (result == SAM_STAT_GOOD) {
		/* The response data segment is separate from DMA. Both
		 * absent and an explicit big-endian zero-length field mean
		 * zero sense bytes. No padding or extra payload is accepted.
		 */
		if (rsp->sr.sense_data_len)
			return NV_GOOD_SENSE;
		if (segment && segment != sizeof(rsp->sr.sense_data_len))
			return NV_GOOD_SEGMENT;
		return NV_COMPLETE;
	}
	if ((result & MASK_SCSI_STATUS) != SAM_STAT_CHECK_CONDITION)
		return NV_RSP_STATUS;

	/* The SCSI core normalizes the sense separately. A short prefix
	 * must never imply a zero ASCQ, nor can deferred sense authorize
	 * another command. No data from the response is retained here.
	 */
	len = be16_to_cpu(rsp->sr.sense_data_len);
	sense = rsp->sr.sense_data;
	if (segment != (u32)len + sizeof(rsp->sr.sense_data_len))
		return NV_BAD_SEGMENT;
	if (len < 8 || len > sizeof(rsp->sr.sense_data) || 8 + sense[7] > len)
		return NV_BAD_SENSE_LEN;
	switch (sense[0] & 0x7f) {
	case 0x70:
		if (len < 14 || sense[7] < 6 || (sense[2] & 0xe0))
			return NV_BAD_SENSE;
		break;
	case 0x72:
		break;
	default:
		return NV_BAD_SENSE;
	}
	/* +678d4 and +6a36c: fixed-format ASC/ASCQ at offsets 12/13.
	 * No descriptor, deferred error, media change or missing byte can
	 * trigger this special retry. Do not retain the raw sense.
	 */
	if (tur_failed) {
		if ((sense[0] & 0x7f) != 0x70 || 8 + sense[7] != len ||
		    sense[2] != UNIT_ATTENTION || sense[12] != 0x29 || sense[13])
			return NV_RSP_CODE;
		return NV_TUR_RESET;
	}
	return NV_CHECK;
}

void bl_nv_lun_response(const struct ufshcd_lrb *lrb)
{
	struct scsi_device *expected = READ_ONCE(nv_waiting);
	struct scsi_cmnd *cmd;
	unsigned long flags;

	if (!expected || !lrb || lrb->lun != BL_USER_LUN || !lrb->cmd)
		return;
	cmd = lrb->cmd;
	if (cmd->device != expected || !cmd->cmnd || !cmd->request ||
	    !blk_rq_is_passthrough(cmd->request))
		return;
	spin_lock_irqsave(&nv_reply_lock, flags);
	if (cmd->device == nv_waiting && scsi_bufflen(cmd) == nv_reply.length &&
	    (nv_reply.length ?
	     (cmd->sc_data_direction == DMA_FROM_DEVICE &&
	      (cmd->cmd_len == 10 || cmd->cmd_len == sizeof(nv_reply.cdb))) :
	     (cmd->sc_data_direction == DMA_NONE && cmd->cmd_len == 6 &&
	      nv_reply.cdb[0] == TEST_UNIT_READY)) &&
	    cmd->cmd_len == COMMAND_SIZE(nv_reply.cdb[0]) &&
	    !memcmp(cmd->cmnd, nv_reply.cdb, cmd->cmd_len))
		nv_reply.observed = nv_reply.observed == NV_NO_RESPONSE ?
				    nv_observe(lrb) : NV_MULTIPLE;
	spin_unlock_irqrestore(&nv_reply_lock, flags);
}

static enum nv_response nv_received(void)
{
	unsigned long flags;
	enum nv_response observed;

	spin_lock_irqsave(&nv_reply_lock, flags);
	WRITE_ONCE(nv_waiting, NULL);
	observed = nv_reply.observed;
	memzero_explicit(&nv_reply, sizeof(nv_reply));
	spin_unlock_irqrestore(&nv_reply_lock, flags);
	return observed;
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
	const char *detail = "ufs_controller";
	int ret;

	if (!nv_running())
		return nv_problem(d, "ufs_pm", -EHOSTDOWN);
	if (!device_trylock(dev))
		return nv_problem(d, "ufs_busy", -EBUSY);
	ret = nv_controller(d);
	if (ret)
		goto unlock_device;
	detail = "ufs_busy";
	if (!mutex_trylock(&d->host->scan_mutex)) {
		ret = -EBUSY;
		goto unlock_device;
	}
	detail = "ufs_device";
	ret = nv_device(d);
	if (ret)
		goto unlock_host;
	detail = "ufs_pm";
	if (!pm_runtime_enabled(dev)) {
		ret = -EHOSTDOWN;
		goto unlock_host;
	}
	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		goto unlock_host;
	}
	detail = "scsi_pm";
	ret = scsi_autopm_get_device(d->sdev);
	if (ret)
		goto put_hba;
	detail = "ufs_ready";
	hba = shost_priv(d->host);
	if (!nv_running() || !hba->is_powered || hba->pm_op_in_progress ||
	    hba->is_sys_suspended || hba->eh_flags ||
	    hba->ufshcd_state != BL_HBA_OPERATIONAL) {
		ret = -EHOSTDOWN;
		goto put_scsi;
	}
	detail = "ufs_hold";
	ret = ufshcd_hold(hba, false);
	if (ret)
		goto put_scsi;
	detail = "ufs_ready";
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
	return nv_problem(d, detail, ret);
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

static const char *nv_io_detail(enum nv_response observed, int result,
				int residual, const struct scsi_sense_hdr *sense)
{
	switch (observed) {
	case NV_MULTIPLE:
		return "upiu_duplicate";
	case NV_NO_UPIU:
		return "upiu_pointer";
	case NV_REQ_HEADER:
		return "upiu_req_header";
	case NV_REQ_FLAGS:
		return "upiu_req_flags";
	case NV_REQ_FORMAT:
		return "upiu_req_format";
	case NV_REQ_LENGTH:
		return "upiu_req_length";
	case NV_REQ_CDB:
		return "upiu_req_cdb";
	case NV_RSP_TYPE:
		return "upiu_rsp_type";
	case NV_RSP_TAG:
		return "upiu_rsp_tag";
	case NV_RSP_EHS:
		return "upiu_rsp_ehs";
	case NV_RSP_FLAGS:
		return "upiu_rsp_flags";
	case NV_RSP_CODE:
		return "upiu_rsp_code";
	case NV_RSP_STATUS:
		return "upiu_rsp_status";
	case NV_RSP_COMMAND:
		return "upiu_rsp_command";
	case NV_GOOD_SEGMENT:
		return "upiu_good_segment";
	case NV_GOOD_SENSE:
		return "upiu_good_sense";
	case NV_BAD_SEGMENT:
		return "upiu_check_segment";
	case NV_BAD_SENSE_LEN:
		return "upiu_sense_length";
	case NV_RESIDUAL:
		return "upiu_short";
	case NV_BAD_SENSE:
		return "upiu_sense";
	case NV_TUR_RESET:
	case NV_CHECK:
		if (residual)
			return "scsi_resid";
		if (result != ((DRIVER_SENSE << 24) | SAM_STAT_CHECK_CONDITION))
			return "scsi_check_result";
		if (observed == NV_TUR_RESET ||
		    (sense->response_code != 0x70 && sense->response_code != 0x72))
			return "scsi_check_sense";
		if (sense->sense_key == UNIT_ATTENTION)
			return "scsi_attention";
		return "scsi_status";
	default:
		break;
	}
	if (result && (host_byte(result) == DID_TIME_OUT ||
		       driver_byte(result) == DRIVER_TIMEOUT))
		return "scsi_timeout";
	if (observed == NV_NO_RESPONSE &&
	    (!result || result == ((DRIVER_SENSE << 24) | SAM_STAT_CHECK_CONDITION)))
		return "upiu_missing";
	if (result)
		return "scsi_status";
	return residual ? "scsi_resid" : "scsi_mismatch";
}

/* Initial geometry only. RC10 has no PROT_EN field, so the cached
 * INQUIRY must already exclude protection. Do not request new data.
 */
static bool nv_capacity10_allowed(const struct scsi_device *sdev)
{
	return sdev->inquiry && sdev->inquiry_len >= 6 &&
	       sdev->scsi_level > SCSI_2 && !(sdev->inquiry[5] & BIT(0));
}

static bool nv_current_check(enum nv_response observed, int result, int residual,
			     const struct scsi_sense_hdr *sense)
{
	return observed == NV_CHECK && !residual &&
	       result == ((DRIVER_SENSE << 24) | SAM_STAT_CHECK_CONDITION) &&
	       (sense->response_code == 0x70 || sense->response_code == 0x72) &&
	       !sense->ascq;
}

/* Image +831d4..+8329c issues TEST UNIT READY before capacity.
 * There is no sd_revalidate_disk in this profile. A reset can leave
 * a UNIT ATTENTION on LU2 even after another LU has been checked.
 * No data phase, START STOP UNIT, spin-up or change of power policy.
 */
static int nv_unit_ready(struct bl_nv_lun_private *d)
{
	static const u8 cdb[16] = { TEST_UNIT_READY };
	unsigned int i;

	if (d->disk_last || d->bound)
		return nv_problem(d, "bounds", -EPERM);
	for (i = 0; i < BL_READY_LIMIT; i++) {
		struct scsi_sense_hdr sense = {};
		enum nv_response observed;
		int residual = -1;
		int ret = nv_ready(d);

		if (ret)
			return nv_problem(d, "ufs_ready", ret);
		nv_expect(d->sdev, cdb, 0);
		ret = scsi_execute(d->sdev, cdb, DMA_NONE, NULL, 0, NULL, &sense,
				   BL_TIMEOUT, 0, REQ_FAILFAST_MASK, 0, &residual);
		observed = nv_received();
		if (!ret && !residual && observed == NV_COMPLETE) {
			ret = nv_ready(d);
			if (!ret && i)
				pr_info_ratelimited("BL8000 LU2: ready after reset attention\n");
			return nv_problem(d, "ufs_ready", ret);
		}
		/* LK +684ae..+684c4 retries a failed readiness probe.
		 * Require the independently normalized SCSI result to agree
		 * with the exact reset classified in nv_observe. Only a later
		 * standalone GOOD may leave this loop with success.
		 */
		if (observed == NV_TUR_RESET && !residual &&
		    ret == ((DRIVER_SENSE << 24) | SAM_STAT_CHECK_CONDITION) &&
		    sense.response_code == 0x70 && sense.sense_key == UNIT_ATTENTION &&
		    sense.asc == 0x29 && !sense.ascq)
			continue;
		if (!nv_current_check(observed, ret, residual, &sense) ||
		    sense.sense_key != UNIT_ATTENTION || sense.asc != 0x29)
			return nv_problem(d, nv_io_detail(observed, ret, residual, &sense),
					  ret < 0 ? ret : -EIO);
	}
	return nv_problem(d, "scsi_reset", -EIO);
}

/*
 * Image +84d24..+84dd0 (UA reset), +83568..+83590 (RC16 -> RC10),
 * +81f5c..+8209c (READ16/10). LK +667f4..+66834 requests RC10 and
 * +6689e..+668d0 uses READ10 with a 4 KiB logical block.
 * Neither command width authorizes a different device or extent.
 * No generic retry on an I/O error and no replay after a media change.
 */
static int nv_transfer(struct bl_nv_lun_private *d, bool capacity, u64 lba,
		       const struct bl_nv_table *array)
{
	bool ten = !capacity && d->read10;
	unsigned int resets = 0;
	const char *detail;
	int ret;

	if (capacity) {
		if (array || lba || d->disk_last || d->bound)
			return nv_problem(d, "bounds", -EPERM);
	} else {
		if (!d->disk_last || lba > d->disk_last)
			return nv_problem(d, "bounds", -ERANGE);
		if (d->bound) {
			if (array || lba < d->first || lba > d->last)
				return nv_problem(d, "bounds", -ERANGE);
		} else if (!nv_metadata_lba(d->disk_last, array, lba)) {
			return nv_problem(d, "bounds", -EPERM);
		}
	}

	for (;;) {
		struct scsi_sense_hdr sense = {};
		enum nv_response observed;
		u8 cdb[16] = {};
		unsigned int len;
		int residual;

		ret = nv_ready(d);
		if (ret)
			return nv_problem(d, "ufs_ready", ret);
		if (capacity) {
			cdb[0] = ten ? READ_CAPACITY : SERVICE_ACTION_IN_16;
			len = ten ? BL_CAPACITY10_LEN : BL_CAPACITY_LEN;
			if (!ten) {
				cdb[1] = SAI_READ_CAPACITY_16;
				put_unaligned_be32(len, cdb + 10);
			}
		} else {
			len = BL_SECTOR;
			if (ten) {
				if (d->disk_last >= U32_MAX || lba >= U32_MAX)
					return nv_problem(d, "bounds", -ERANGE);
				cdb[0] = READ_10;
				put_unaligned_be32((u32)lba, cdb + 2);
				put_unaligned_be16(1, cdb + 7);
			} else {
				cdb[0] = READ_16;
				put_unaligned_be64(lba, cdb + 2);
				put_unaligned_be32(1, cdb + 10);
			}
		}

		/* Neither a zero-filled staging page nor a skipped DMA may
		 * impersonate an empty sector zero. This is RAM only.
		 */
		memset(d->sector, !capacity && !lba ? 0x5a : 0, BL_SECTOR);
		residual = len;
		nv_expect(d->sdev, cdb, len);
		ret = scsi_execute(d->sdev, cdb, DMA_FROM_DEVICE, d->sector, len,
				   NULL, &sense, BL_TIMEOUT, 0, REQ_FAILFAST_MASK,
				   0, &residual);
		memzero_explicit(cdb, sizeof(cdb));
		observed = nv_received();
		if (!ret && !residual && observed == NV_COMPLETE) {
			if (capacity)
				d->capacity10 = ten;
			else
				d->read10 = ten;
			return nv_problem(d, "ufs_ready", nv_ready(d));
		}
		memzero_explicit(d->sector, BL_SECTOR);
		detail = nv_io_detail(observed, ret, residual, &sense);
		/* The midlayer sets DRIVER_SENSE in scsi_finish_command.
		 * Accept only a complete, matched CHECK CONDITION with a
		 * current, well-formed sense header. No retry on ASC 24h
		 * (invalid field in CDB), host failure or ambiguous transfer.
		 */
		if (!nv_current_check(observed, ret, residual, &sense))
			break;
		if (sense.sense_key == UNIT_ATTENTION && sense.asc == 0x29) {
			if (capacity && ++resets < BL_CAPACITY_RESET_LIMIT)
				continue;
			detail = "scsi_reset";
			break;
		}
		if (sense.sense_key == ILLEGAL_REQUEST && sense.asc == 0x20) {
			/* Only the initial geometry or the first, protective
			 * MBR read may negotiate a shorter command. Never
			 * change formats in the middle of an accepted table.
			 */
			if (!ten && (capacity ? nv_capacity10_allowed(d->sdev) :
				     !d->bound && !lba && d->disk_last < U32_MAX)) {
				ten = true;
				continue;
			}
			detail = "scsi_opcode";
		} else if (sense.sense_key == ILLEGAL_REQUEST && sense.asc == 0x24) {
			detail = "scsi_field";
		}
		break;
	}
	return nv_problem(d, detail, ret < 0 ? ret : -EIO);
}

static int nv_geometry(struct bl_nv_lun_private *d)
{
	u64 last;
	int ret;

	ret = nv_transfer(d, true, 0, NULL);
	if (ret)
		return ret;
	if (d->capacity10) {
		last = get_unaligned_be32(d->sector);
		/* A saturated RC10 cannot establish the backup GPT address. */
		if (last == U32_MAX)
			return nv_problem(d, "capacity_limit", -EOVERFLOW);
		if (get_unaligned_be32(d->sector + 4) != BL_SECTOR)
			return nv_problem(d, "block_size", -EOPNOTSUPP);
	} else {
		last = get_unaligned_be64(d->sector);
		if (get_unaligned_be32(d->sector + 8) != BL_SECTOR)
			return nv_problem(d, "block_size", -EOPNOTSUPP);
		if (d->sector[12] & 1)
			return nv_problem(d, "protection", -EOPNOTSUPP);
	}
	if (last < 3 + 2 * BL_GPT_BLOCKS || last >= U64_MAX / BL_SECTOR)
		return nv_problem(d, "capacity_limit", -ERANGE);
	d->disk_last = last;
	return 0;
}

/* LK +29594..+2959a and +55718..+5571e, /chosen/bootargs on this
 * BL8000. No module parameter, userspace override or second choice.
 */
static bool nv_lk_gpt(void)
{
	const char *cmd;
	int len;
	bool found = false;

	if (!of_chosen)
		return false;
	cmd = of_get_property(of_chosen, "bootargs", &len);
	if (!cmd || len < 6 || len > SZ_4K ||
	    strnlen(cmd, len) != (size_t)len - 1)
		return false;
	while (*cmd) {
		const char *word;
		size_t n;

		cmd = skip_spaces(cmd);
		word = cmd;
		while (*cmd && !isspace(*cmd)) {
			if (*cmd == '"' || *cmd == '\'')
				return false;
			cmd++;
		}
		n = cmd - word;
		if (n == 2 && !memcmp(word, "--", 2))
			break;
		if (n >= 3 && !memcmp(word, "gpt", 3) &&
		    (n == 3 || word[3] == '=')) {
			if (found || n != 5 || memcmp(word, "gpt=1", 5))
				return false;
			found = true;
		}
	}
	return found;
}

/* A hybrid map can describe a second owner of the very same sectors.
 * No fallback to looking up an MBR partition, even on a valid signature.
 */
static int nv_protective_mbr(struct bl_nv_lun_private *d)
{
	unsigned int i, protective = 0;
	int ret = nv_transfer(d, false, 0, NULL);

	if (ret)
		return ret;
	/* Image +5c20e4..+5c212c allows GPT directly for gpt=1. Here an
	 * absent MBR must be entirely blank, with a second identical
	 * read. The known BL8000 layout is also required before binding.
	 * Never ignore a malformed or hybrid map on a nonblank sector.
	 */
	if ((!memchr_inv(d->sector, 0, BL_SECTOR) ||
	     !memchr_inv(d->sector, 0xff, BL_SECTOR)) && nv_lk_gpt()) {
		u8 fill = d->sector[0];

		ret = nv_transfer(d, false, 0, NULL);
		if (ret)
			return ret;
		if (memchr_inv(d->sector, fill, BL_SECTOR))
			return nv_problem(d, "pmbr_changed", -ESTALE);
		d->blank_lba0 = true;
		return 0;
	}
	if (!memchr_inv(d->sector, 0, 512))
		return nv_problem(d, "pmbr_empty", -EBADMSG);
	if (!memchr_inv(d->sector, 0xff, 512))
		return nv_problem(d, "pmbr_erased", -EBADMSG);
	if (get_unaligned_le16(d->sector + 510) != 0xaa55)
		return nv_problem(d, "pmbr_signature", -EBADMSG);
	for (i = 0; i < 4; i++) {
		const u8 *p = d->sector + 446 + i * 16;
		u32 blocks = get_unaligned_le32(p + 12);

		if (!p[4] && !blocks)
			continue;
		if (p[4] != 0xee)
			return nv_problem(d, "pmbr_other", -EBADMSG);
		if (get_unaligned_le32(p + 8) != 1)
			return nv_problem(d, "pmbr_start", -EBADMSG);
		/* This count is only a coverage check, never an I/O limit.
		 * A 512-byte count as in Image +5c236c and the 4 KiB count
		 * both cover the LU. Do not accept a truncated extent.
		 */
		if (!blocks)
			return nv_problem(d, "pmbr_zero_size", -EBADMSG);
		if (blocks != U32_MAX && blocks < d->disk_last)
			return nv_problem(d, "pmbr_short", -EBADMSG);
		if (++protective > 1)
			return nv_problem(d, "pmbr_duplicate", -EBADMSG);
	}
	return protective ? 0 : nv_problem(d, "pmbr_missing", -EBADMSG);
}

/* block/partitions/efi.h (GPT v1.0), Image +5c2b68..+5c2dd4.
 * Keep only the checked fields. In particular an untrusted array LBA
 * never authorises an arbitrary read on the LU.
 */
static int nv_header(struct bl_nv_lun_private *d, bool backup,
		     struct bl_nv_table *g)
{
	u64 lba = backup ? d->disk_last : 1;
	const char *reason;
	u8 *p = d->sector;
	u32 crc;
	int ret = nv_transfer(d, false, lba, NULL);

	if (ret)
		return ret;
	if (memcmp(p, "EFI PART", 8))
		return nv_problem(d, "header_magic", -EBADMSG);
	if (get_unaligned_le32(p + 8) != 0x10000)
		return nv_problem(d, "header_revision", -EBADMSG);
	/* Image +5c2af8..+5c2bd8 bounds the declared header size,
	 * LK +54da6 uses that length for CRC. Only v1 with zero extra
	 * bytes is understood. Do not interpret or skip OEM extensions.
	 */
	g->header_bytes = get_unaligned_le32(p + 12);
	if (g->header_bytes < BL_GPT_HEADER || g->header_bytes > BL_SECTOR)
		return nv_problem(d, "header_size", -EBADMSG);
	if (get_unaligned_le32(p + 20))
		return nv_problem(d, "header_reserved", -EBADMSG);
	if (g->header_bytes > BL_GPT_HEADER &&
	    memchr_inv(p + BL_GPT_HEADER, 0, g->header_bytes - BL_GPT_HEADER))
		return nv_problem(d, "header_extension", -EBADMSG);
	if (g->header_bytes < BL_SECTOR) {
		const u8 *tail = p + g->header_bytes;
		size_t bytes = BL_SECTOR - g->header_bytes;

		if (!memchr_inv(tail, 0xff, bytes))
			return nv_problem(d, "header_erased_tail", -EBADMSG);
		if (memchr_inv(tail, 0, bytes))
			return nv_problem(d, "header_padding", -EBADMSG);
	}
	crc = get_unaligned_le32(p + 16);
	put_unaligned_le32(0, p + 16);
	if ((crc32_le(~0U, p, g->header_bytes) ^ ~0U) != crc)
		return nv_problem(d, "header_crc", -EBADMSG);
	if (get_unaligned_le64(p + 24) != lba)
		return nv_problem(d, "header_self", -EBADMSG);
	if (get_unaligned_le64(p + 32) != (backup ? 1 : d->disk_last))
		return nv_problem(d, "header_peer", -EBADMSG);
	g->first = get_unaligned_le64(p + 40);
	g->last = get_unaligned_le64(p + 48);
	memcpy(g->disk_guid, p + 56, sizeof(g->disk_guid));
	g->array_lba = get_unaligned_le64(p + 72);
	g->entries = get_unaligned_le32(p + 80);
	g->array_crc = get_unaligned_le32(p + 88);
	/* Image +5c221c..+5c2230 compares the two DiskGUIDs. A zero
	 * DiskGUID needs the checked slot A layout before binding.
	 */
	if (!g->entries || g->entries > BL_GPT_LIMIT)
		return nv_problem(d, "entry_count", -EBADMSG);
	if (get_unaligned_le32(p + 84) != BL_GPT_ENTRY)
		return nv_problem(d, "entry_size", -EBADMSG);
	if (g->first < 2 + BL_GPT_BLOCKS || g->last < g->first ||
	    g->last >= d->disk_last - BL_GPT_BLOCKS)
		return nv_problem(d, "usable_range", -EBADMSG);

	/* These booleans are local, not decoded from the media. The
	 * matching header and primary contents are checked in nv_verify.
	 */
	g->backup = backup;
	g->authorized = false;
	reason = nv_array_bounds(d->disk_last, g);
	return reason ? nv_problem(d, reason, -EBADMSG) : 0;
}

static int nv_array(struct bl_nv_lun_private *d, const struct bl_nv_table *g,
		    u8 *table)
{
	unsigned int len = g->entries * BL_GPT_ENTRY;
	unsigned int i;
	u32 crc = ~0U;

	for (i = 0; i < len; i += BL_SECTOR) {
		unsigned int n = min_t(unsigned int, BL_SECTOR, len - i);
		int ret = nv_transfer(d, false, g->array_lba + i / BL_SECTOR, g);

		if (ret)
			return ret;
		crc = crc32_le(crc, d->sector, n);
		if (g->backup) {
			if (memcmp(table + i, d->sector, n))
				return nv_problem(d, "array_mismatch", -EBADMSG);
		} else {
			memcpy(table + i, d->sector, n);
		}
	}
	return (crc ^ ~0U) == g->array_crc ? 0 :
	       nv_problem(d, "array_crc", -EBADMSG);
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

/* EEA entry zero begins after the primary metadata, but before the
 * advertised FirstUsableLBA, and ends inside the usable interval.
 * The two headers and the primary array CRC have already been checked.
 * Restrict this exception to the corroborated displaced-backup layout.
 * It does not select misc for I/O or move the lower bound for anyone else.
 */
static bool nv_factory_misc_gap(const u8 *name, u64 start, u64 end, u64 first)
{
	static const u8 exact[] = { 'm', 0, 'i', 0, 's', 0, 'c', 0 };

	return first == BL_FACTORY_MISC_FIRST &&
		start == BL_FACTORY_MISC_START && end == BL_FACTORY_MISC_LAST &&
		!memcmp(name, exact, sizeof(exact)) &&
		!memchr_inv(name + sizeof(exact), 0,
			    BL_GPT_NAME_BYTES - sizeof(exact));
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

/* EEA V09 confirms these slot A lengths. The candidate byte offsets
 * are from the RU scatter, not measured EEA addresses. They are only
 * an extra rejection condition for a displaced backup. Never use them
 * to locate any partition or to issue I/O.
 */
static const char *nv_factory_mismatch(const u8 *table, unsigned int entries,
				       bool extended)
{
	static const struct {
		const char *name;
		u32 offset, bytes;
	} expected[] = {
		{ "lk_a",     0x2a300000U,   2 * SZ_1M },
		{ "tee_a",    0x33500000U,   5 * SZ_1M },
		{ "dtbo_a",   0x32d00000U,   8 * SZ_1M },
		{ "md1img_a", 0x18000000U, 200 * SZ_1M },
	};
	unsigned int i, j, k;
	unsigned long seen = 0;

	for (i = 0; i < entries; ++i) {
		const u8 *p = table + i * BL_GPT_ENTRY;
		const u8 *name = p + BL_GPT_NAME_OFF;

		if (!memchr_inv(p, 0, 16))
			continue;
		for (j = 0; j < ARRAY_SIZE(expected); ++j) {
			const char *s = expected[j].name;
			u64 blocks;

			for (k = 0; k < BL_GPT_NAME_BYTES / 2 && s[k] &&
			     get_unaligned_le16(name + 2 * k) == (u8)s[k]; k++)
				;
			if (k == BL_GPT_NAME_BYTES / 2 || s[k] ||
			    memchr_inv(name + 2 * k, 0, BL_GPT_NAME_BYTES - 2 * k))
				continue;
			blocks = get_unaligned_le64(p + 40) - get_unaligned_le64(p + 32) + 1;
			if ((seen & BIT(j)) || blocks != expected[j].bytes / BL_SECTOR)
				return "factory_layout";
			if (extended &&
			    get_unaligned_le64(p + 32) != expected[j].offset / BL_SECTOR)
				return "slot_offset";
			seen |= BIT(j);
		}
	}
	return seen == BIT(ARRAY_SIZE(expected)) - 1 ? NULL : "factory_layout";
}

/* Validate every in-use entry before making the selected range visible.
 * The table is at most 128 entries, so a pairwise check needs no scratch
 * allocation sized by a field from the media.
 */
static int nv_validate_entries(struct bl_nv_lun_private *d, const struct bl_nv_table *g,
			       const u8 *table, bool extended, struct bl_nv_slice *slice)
{
	bool no_disk_id = !memchr_inv(g->disk_guid, 0, sizeof(g->disk_guid));
	u64 first = 0, last = 0;
	unsigned int i, j;

	for (i = 0; i < g->entries; i++) {
		const u8 *p = table + i * BL_GPT_ENTRY;
		u64 start, end;
		bool factory_misc_gap;
		int named = nv_name(p + BL_GPT_NAME_OFF);

		if (named < 0)
			return nv_problem(d, "entry_name", named);
		if (!memchr_inv(p, 0, 16)) {
			if (named)
				return nv_problem(d, "entry_inactive", -EBADMSG);
			/* LK +5505a and +55332 walk by starting LBA. Do not
			 * enlarge the accepted tail on ambiguous inactive slots.
			 */
			if (extended && (get_unaligned_le64(p + 32) ||
					 get_unaligned_le64(p + 40)))
				return nv_problem(d, "entry_inactive_range", -EBADMSG);
			continue;
		}
		start = get_unaligned_le64(p + 32);
		end = get_unaligned_le64(p + 40);
		factory_misc_gap = extended && !i &&
			nv_factory_misc_gap(p + BL_GPT_NAME_OFF, start, end, g->first);
		if (!memchr_inv(p + 16, 0, 16))
			return nv_problem(d, "entry_id", -EBADMSG);
		if (start > end || (start < g->first && !factory_misc_gap) ||
		    end > g->last) {
			/* One-shot read-only comparison aid. Never print partition
			 * identifiers or payload; expose only the rejected bounds.
			 */
			pr_info_ratelimited("BL8000 LU2 GPT range: index=%u nvdata=%u "
				"start=%llu end=%llu first=%llu last=%llu disk_last=%llu "
				"extended=%u\n", i, named > 0,
				(unsigned long long)start, (unsigned long long)end,
				(unsigned long long)g->first, (unsigned long long)g->last,
				(unsigned long long)d->disk_last, extended);
			return nv_problem(d, "entry_range", -EBADMSG);
		}
		for (j = 0; j < i; j++) {
			const u8 *q = table + j * BL_GPT_ENTRY;

			if (!memchr_inv(q, 0, 16))
				continue;
			if (!memcmp(p + 16, q + 16, 16))
				return nv_problem(d, "duplicate_id", -EEXIST);
			if (nv_equal_name(p + BL_GPT_NAME_OFF, q + BL_GPT_NAME_OFF))
				return nv_problem(d, "duplicate_name", -EEXIST);
			if (start <= get_unaligned_le64(q + 40) &&
			    end >= get_unaligned_le64(q + 32))
				return nv_problem(d, "entry_overlap", -EBADMSG);
		}
		if (named) {
			if (first)
				return nv_problem(d, "duplicate_name", -EEXIST);
			first = start;
			last = end;
		}
		if (factory_misc_gap)
			slice->factory_misc = true;
	}
	if (!first)
		return nv_problem(d, "no_partition", -ENOENT);
	if (d->blank_lba0 || no_disk_id || extended) {
		const char *why = nv_factory_mismatch(table, g->entries, extended);

		if (why)
			return nv_problem(d, why, -EBADMSG);
	}
	if (extended && (first != BL_RU_NVDATA_OFFSET / BL_SECTOR ||
			 last - first + 1 != BL_RU_NVDATA_BYTES / BL_SECTOR))
		return nv_problem(d, "nvdata_layout", -EBADMSG);
	slice->first = first;
	slice->last = last;
	return 0;
}

static int nv_verify(struct bl_nv_lun_private *d, u8 *table)
{
	struct bl_nv_table primary, alternate;
	struct bl_nv_slice slice = {};
	bool extended;
	int ret;

	BUILD_BUG_ON(BL_GPT_BYTES != SZ_16K);
	BUILD_BUG_ON(BL_GPT_BLOCKS != 4 || BL_SGPT_BLOCKS != 8);
	BUILD_BUG_ON(BL_GPT_NAME_OFF + BL_GPT_NAME_BYTES != BL_GPT_ENTRY);
	d->step = "ufs_tur";
	ret = nv_unit_ready(d);
	if (ret)
		goto out;
	d->step = "ufs_capacity";
	ret = nv_geometry(d);
	if (ret)
		goto out;
	d->step = "gpt_mbr";
	ret = nv_protective_mbr(d);
	if (ret)
		goto out;
	d->step = "gpt_primary";
	ret = nv_header(d, false, &primary);
	if (ret)
		goto out;
	d->step = "gpt_backup";
	ret = nv_header(d, true, &alternate);
	if (ret)
		goto out;
	d->step = "gpt_compare";
	if (primary.header_bytes != alternate.header_bytes)
		ret = nv_problem(d, "copies_size", -EBADMSG);
	else if (primary.first != alternate.first || primary.last != alternate.last)
		ret = nv_problem(d, "copies_range", -EBADMSG);
	else if (primary.entries != alternate.entries)
		ret = nv_problem(d, "copies_count", -EBADMSG);
	else if (primary.array_crc != alternate.array_crc)
		ret = nv_problem(d, "copies_crc", -EBADMSG);
	else if (memcmp(primary.disk_guid, alternate.disk_guid, sizeof(primary.disk_guid)))
		ret = nv_problem(d, "copies_id", -EBADMSG);
	if (ret)
		goto out;
	/* Both CRC-checked headers now agree on the usable interval.
	 * A position outside the old four-block window needs independent
	 * corroboration from the primary entries before any tail read.
	 */
	extended = d->disk_last - alternate.array_lba > BL_GPT_BLOCKS;
	d->step = "gpt_entries";
	primary.authorized = true;
	ret = nv_array(d, &primary, table);
	primary.authorized = false;
	if (ret)
		goto out;
	if (extended) {
		d->step = "gpt_select";
		ret = nv_validate_entries(d, &primary, table, true, &slice);
		if (ret)
			goto out;
	}

	d->step = "gpt_backup_entries";
	alternate.authorized = true;
	ret = nv_array(d, &alternate, table);
	alternate.authorized = false;
	if (ret)
		goto out;
	d->step = "gpt_select";
	if (!extended) {
		ret = nv_validate_entries(d, &primary, table, false, &slice);
		if (ret)
			goto out;
	}
	/* The primary contents were not modified by comparison. Only now
	 * may the partition lease replace the short-lived metadata gates.
	 */
	if (d->blank_lba0)
		pr_info_ratelimited("BL8000 LU2: LK GPT layout verified without MBR\n");
	if (!memchr_inv(primary.disk_guid, 0, sizeof(primary.disk_guid)))
		pr_info_ratelimited("BL8000 LU2: both GPT copies and slot A "
				    "verified without DiskGUID\n");
	if (extended)
		pr_info_ratelimited("BL8000 LU2: displaced backup GPT array verified\n");
	if (slice.factory_misc)
		pr_info_ratelimited("BL8000 LU2: EEA misc layout verified\n");
	d->first = slice.first;
	d->last = slice.last;
	d->bytes = (slice.last - slice.first + 1) * BL_SECTOR;
	d->bound = true;
out:
	nv_problem(d, "gpt_layout", ret);
	memzero_explicit(&slice, sizeof(slice));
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
	lun->first = (struct bl_nv_failure){};
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d) {
		ret = -ENOMEM;
		goto out;
	}
	d->owner = lun;
	d->step = "ufs_open";
	d->sector = kzalloc(BL_SECTOR, GFP_KERNEL);
	table = kvzalloc(BL_GPT_BYTES, GFP_KERNEL);
	if (!d->sector || !table) {
		ret = -ENOMEM;
		goto fail;
	}
	ret = nv_problem(d, "ufs_platform", nv_platform(d));
	if (!ret)
		ret = nv_begin(d);
	if (ret)
		goto fail;
	ret = nv_verify(d, table);
	d->step = "ufs_read";
	if (!ret)
		ret = nv_problem(d, "ufs_ready", nv_ready(d));
	nv_end(d);
	if (ret)
		goto fail;

	kvfree_sensitive(table, BL_GPT_BYTES);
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

			ret = nv_transfer(d, false, lba, NULL);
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
	d->error = nv_problem(d, "bounds", ret);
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
