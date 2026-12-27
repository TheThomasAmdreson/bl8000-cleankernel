// SPDX-License-Identifier: GPL-2.0-only
/*
 * BL8000 Gen95 MD1, factory CCCI PCM port +1dd71c0. Native owner:
 * one bounded stream of control messages and one stock USIP profile.
 * See Documentation/bl8000/md-voice.rst for the HAL/MD contracts.
 */
#include <linux/capability.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/uaccess.h>
#include <uapi/linux/bl8000-speech.h>
#include <asm/unaligned.h>
#include "modem_sys.h"
#include "bl8000-lk.h"
#include "bl8000-speech.h"

#define RAW_BYTES	0xd000U
#define USIP_BYTES	0x30000U
#define PARAM_BASE	0x4000U
#define PARAM_LIMIT	0x2ffe0U
#define PARAM_BYTES	0xc000U
#define PARAM_NAME	"bl8000/bl8000-voice-rcv.bin"
#define MD_DATA		0x5080U
#define MD_DATA_SIZE	0x7f60U
#define AP_STATUS	0x20U
#define MD_STATUS	0x24U
#define MD_VERSION	0x78U
#define MAX_FRAMES	32U
#define RX_MAX		3456U
#define ON_BYTES	150U
#define MAIL_BYTES	16U
#define UP_MUTE		0x2f02U
#define DOWN_MUTE	0x2f03U
#define SPEECH_ON	0x2f20U
#define SPEECH_OFF	0x2f21U
#define EPOF		0x2f78U
#define ALIVE		0x2fa0U
#define ACK		0x8000U

/* Queue zero is shared with boot and system messages. Never hold it
 * hostage to a speech client. No samples and no unknown events enter
 * this FIFO. The sequence stamp excludes stale pre-command responses. */
struct voice_frame {
	struct sk_buff *skb;
	u32 stamp;
	u16 id;
};

static DEFINE_SPINLOCK(rx_lock);
static DECLARE_WAIT_QUEUE_HEAD(rx_wait);
static struct voice_frame frames[MAX_FRAMES];
static unsigned int head, count;
static u32 tx_stamp;
static bool receiving, overflow;

struct voice_owner {
	struct pid *pid;
	u32 epoch;
};

/* Fixed mappings owned by MD1 only. Revoke under the same mutex before
 * CCCI removes clocks or releases any shared-memory ownership. */
static DEFINE_MUTEX(voice_lock);
static struct voice_owner *client;
static bool registered;
static struct {
	void __iomem *raw;
	void __iomem *usip;
	u32 epoch, usip_bytes, offset, next, pending_stamp;
	int error;
	u16 version, pending, reply;
	u8 parameters[56];
	bool initialized, placed, active, epof;
} voice;

static bool md_ready(void)
{
	return bl8000_md_probe_port_ok(false) &&
		!bl8000_md_start_permit(0) && ccci_fsm_get_md_state(0) == READY &&
		READ_ONCE(receiving);
}

static int live(struct file *file)
{
	struct voice_owner *o = file->private_data;

	lockdep_assert_held(&voice_lock);
	if (!o || client != o || task_pid(current) != o->pid || !capable(CAP_SYS_ADMIN))
		return -EACCES;
	if (!md_ready() || !o->epoch || o->epoch != voice.epoch ||
	    o->epoch != ccci_get_md_boot_count(0))
		return -EPIPE;
	if (READ_ONCE(overflow))
		return -EOVERFLOW;
	return voice.error;
}

static int fault(int error)
{
	if (!voice.error)
		voice.error = error;
	wake_up_interruptible(&rx_wait);
	return voice.error;
}

static bool marker(void __iomem *base, u32 offset)
{
	u8 mark[32];

	memcpy_fromio(mark, base + offset, sizeof(mark));
	return !memchr_inv(mark, 0x0a, sizeof(mark));
}

static int region(unsigned int id, u32 minimum, void __iomem **out, u32 *size)
{
	struct ccci_mem_layout *m = ccci_md_get_mem(0);
	struct ccci_smem_region *r = ccci_md_get_smem_by_user_id(0, id), *other;
	struct ccci_mem_region *bank;
	bool raw = id == SMEM_USER_RAW_AUDIO;

	if (!m || !r || r->id != id || !r->base_ap_view_vir ||
	    r->size < minimum || (raw && r->size != RAW_BYTES) ||
	    bl8000_md_smem_permit(id, r->base_ap_view_phy, minimum))
		return -ERANGE;
	bank = raw ? &m->md_bank4_noncacheable_total : &m->md_bank4_cacheable_total;
	if (!bank->base_ap_view_vir || r->offset > bank->size ||
	    r->size > bank->size - r->offset ||
	    r->base_ap_view_vir != bank->base_ap_view_vir + r->offset ||
	    r->base_ap_view_phy != bank->base_ap_view_phy + r->offset ||
	    !IS_ALIGNED(r->base_ap_view_phy, 4))
		return -ERANGE;
	other = raw ? m->md_bank4_noncacheable : m->md_bank4_cacheable;
	for (; other && other->id != SMEM_USER_MAX; ++other)
		if (other != r && other->size &&
		    (u64)other->offset < (u64)r->offset + minimum &&
		    (u64)r->offset < (u64)other->offset + other->size)
			return -ERANGE;
	*out = r->base_ap_view_vir;
	*size = r->size;
	return 0;
}

static int geometry(void)
{
	void __iomem *r = voice.raw, *u = voice.usip;

	if (!voice.initialized || !r || !u)
		return -ENXIO;
	if (!marker(r, 0) || !marker(r, RAW_BYTES - 32) ||
	    !marker(u, 0xc00) || !marker(u, PARAM_LIMIT) ||
	    readl(r + 0x28) != 0x80 || readl(r + 0x2c) != 0x3000 ||
	    readl(r + 0x38) != 0x3080 || readl(r + 0x3c) != 0x2000 ||
	    readl(r + 0x48) != MD_DATA || readl(r + 0x4c) != MD_DATA_SIZE ||
	    readl(r + 0x7c) != 0x7c || readl(u + 0xc20) != 0xc28 ||
	    readl(u + 0xc24) != PARAM_BASE || !(readl(r + AP_STATUS) & 1))
		return fault(-EUCLEAN);
	return 0;
}

/* SpeechExtMemCCCI +111884 and SpeechExtMemUSIP +115054. Limit cold
 * initialization to headers and guards. Never reset an existing owner,
 * synthesize the MD ready bit, zero its version or touch private USIP. */
static int initialize(void)
{
	static const u32 bases[] = { 0x80, 0x3080, MD_DATA };
	static const u32 lengths[] = { 0x3000, 0x2000, MD_DATA_SIZE };
	void __iomem *r, *u;
	u32 raw_size, usip_size, md, a, b;
	unsigned int i;
	int ret;

	BUILD_BUG_ON(SMEM_USER_RAW_AUDIO != 9);
	BUILD_BUG_ON(SMEM_USER_RAW_USIP != 24);
	if (voice.initialized)
		return geometry();
	ret = region(SMEM_USER_RAW_AUDIO, RAW_BYTES, &r, &raw_size);
	if (!ret)
		ret = region(SMEM_USER_RAW_USIP, USIP_BYTES, &u, &usip_size);
	if (ret)
		return ret;
	md = readl(r + MD_STATUS);
	if (readl(r + AP_STATUS) || (md & ~1U))
		return -EBUSY;
	for (i = 0; i < ARRAY_SIZE(bases); i++) {
		u32 pos = 0x28 + 16 * i;

		a = readl(r + pos);
		b = readl(r + pos + 4);
		if ((a || b) && (a != bases[i] || b != lengths[i]))
			return -EUCLEAN;
		if (readl(r + pos + 8) || readl(r + pos + 12))
			return -EBUSY;
	}
	a = readl(u + 0xc20);
	b = readl(u + 0xc24);
	if ((a || b) && (a != 0xc28 || b != PARAM_BASE))
		return -EUCLEAN;
	/* A non-empty MD-owned descriptor is not an invitation to format. */
	if (md && (readl(r + 0x28) || readl(r + 0x38) || readl(r + 0x48) || a || b))
		return -EBUSY;
	if (!md_ready() || readl(r + AP_STATUS) || md != readl(r + MD_STATUS))
		return -ESTALE;
	memset_io(u + 0xc00, 0x0a, 32);
	memset_io(u + PARAM_LIMIT, 0x0a, 32);
	writel(0xc28, u + 0xc20);
	writel(PARAM_BASE, u + 0xc24);
	memset_io(r, 0x0a, 32);
	memset_io(r + RAW_BYTES - 32, 0x0a, 32);
	memset_io(r + 0x28, 0, 0x50);
	writel(0x80, r + 0x28);
	writel(0x3000, r + 0x2c);
	writel(0x3080, r + 0x38);
	writel(0x2000, r + 0x3c);
	writel(MD_DATA, r + 0x48);
	writel(MD_DATA_SIZE, r + 0x4c);
	writew(0, r + 0x7a);
	writel(0x7c, r + 0x7c);
	wmb();
	if (!md_ready())
		return -EPIPE;
	writel(1, r + AP_STATUS);
	wmb();
	voice.raw = r;
	voice.usip = u;
	voice.usip_bytes = usip_size;
	voice.initialized = true;
	return geometry();
}

static int version_check(u16 version)
{
	if (!version)
		return 0;
	if ((version & 0xff00) != 0x3000)
		return fault(-EPROTONOSUPPORT);
	if (voice.version && version != voice.version)
		return fault(-ESTALE);
	voice.version = version;
	return 0;
}

static int report(struct bl_voice_status *s)
{
	int ret = geometry();
	u32 md;

	if (ret)
		return ret;
	md = readl(voice.raw + MD_STATUS);
	rmb();
	ret = version_check(readw(voice.raw + MD_VERSION));
	if (ret)
		return ret;
	*s = (struct bl_voice_status){
		.epoch = voice.epoch, .ap_ready = 1, .md_ready = md & 1,
		.md_version = voice.version, .usip_size = voice.usip_bytes,
		.raw_size = RAW_BYTES, .max_payload = ON_BYTES - 22,
	};
	return 0;
}

/* Never export a physical offset or accept one from a caller. The
 * installed stock profile is the sole permitted coefficient source.
 * HAL's one-byte invocation counter at +c0a is the only variable byte. */
static int place_profile(void __user *arg)
{
	struct bl_voice_status status;
	struct bl_voice_params p;
	const struct firmware *fw;
	u8 *copy;
	u32 offset;
	int ret;

	if (copy_from_user(&p, arg, sizeof(p)))
		return -EFAULT;
	if (p.epoch != voice.epoch || p.reserved || p.bytes != PARAM_BYTES ||
	    p.offset || !p.data || voice.epof)
		return -EINVAL;
	if (voice.active || voice.pending || voice.reply || voice.placed)
		return -EBUSY;
	ret = report(&status);
	if (ret || !status.md_ready || !status.md_version)
		return ret ?: -ENOLINK;
	ret = request_firmware_direct(&fw, PARAM_NAME, NULL);
	if (ret)
		return ret;
	ret = -EBADMSG;
	if (fw->size != PARAM_BYTES || get_unaligned_le16(fw->data + 0xc02) != 11 ||
	    get_unaligned_le16(fw->data + 0xc04) != 0x1010 ||
	    get_unaligned_le16(fw->data + 0xc0a) != 0 ||
	    get_unaligned_le16(fw->data + 0xc88) != 0x0b0b ||
	    get_unaligned_le16(fw->data + 0x1800) != 0x0c0c ||
	    get_unaligned_le16(fw->data + 0x1896) != 0x0d0d)
		goto out;
	copy = kvmalloc(PARAM_BYTES, GFP_KERNEL);
	if (!copy) {
		ret = -ENOMEM;
		goto out;
	}
	if (copy_from_user(copy, u64_to_user_ptr(p.data), PARAM_BYTES)) {
		ret = -EFAULT;
		goto wipe;
	}
	if (memcmp(copy, fw->data, 0xc0a) ||
	    memcmp(copy + 0xc0b, fw->data + 0xc0b, PARAM_BYTES - 0xc0b))
		goto wipe;
	offset = voice.next;
	if (offset > PARAM_LIMIT - PARAM_BASE - PARAM_BYTES)
		offset = 0;
	ret = report(&status);
	if (!ret && (!status.md_ready || !status.md_version || !md_ready()))
		ret = -ESTALE;
	if (ret)
		goto wipe;
	memcpy_toio(voice.usip + PARAM_BASE + offset, copy, PARAM_BYTES);
	wmb();
	memcpy(voice.parameters, copy + 0xc12, 24);
	memcpy(voice.parameters + 24, copy + 0xc2c, 32);
	p.offset = offset;
	if (copy_to_user(arg, &p, sizeof(p))) {
		ret = -EFAULT;
		memzero_explicit(voice.parameters, sizeof(voice.parameters));
		goto wipe;
	}
	voice.offset = offset;
	voice.next = offset + PARAM_BYTES;
	voice.placed = true;
wipe:
	kvfree_sensitive(copy, PARAM_BYTES);
out:
	release_firmware(fw);
	return ret;
}

static long speech_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct bl_voice_status status;
	void __user *ptr = (void __user *)arg;
	int ret;

	if (mutex_lock_interruptible(&voice_lock))
		return -ERESTARTSYS;
	ret = live(file);
	if (ret)
		goto out;
	switch (cmd) {
	case BL_VOICE_INITIALIZE:
	case BL_VOICE_STATUS:
		if (cmd == BL_VOICE_INITIALIZE)
			ret = initialize();
		if (!ret)
			ret = report(&status);
		if (!ret && copy_to_user(ptr, &status, sizeof(status)))
			ret = -EFAULT;
		break;
	case BL_VOICE_PARAMS:
		ret = place_profile(ptr);
		break;
	default:
		ret = -ENOTTY;
	}
out:
	mutex_unlock(&voice_lock);
	return ret;
}

static int on_info(const u8 *b)
{
	u8 expected[128] = {};

	if (!voice.placed || voice.active || voice.epof || b[0x11] > 3)
		return -EPERM;
	expected[2] = 3;
	expected[4] = 2;
	expected[5] = 1;
	expected[0x11] = b[0x11];
	put_unaligned_le16(2, expected + 0x12);
	put_unaligned_le32(PARAM_BYTES, expected + 0x14);
	put_unaligned_le32(voice.offset, expected + 0x18);
	memcpy(expected + 0x1c, voice.parameters, sizeof(voice.parameters));
	expected[0x54] = 1;
	return memcmp(b, expected, sizeof(expected)) ? -EBADMSG : 0;
}

static int check_tx(u8 *b, size_t n, u16 *id)
{
	struct bl_voice_status status;
	u16 arg;
	int ret;

	if (get_unaligned_le32(b + 8) != CCCI_PCM_TX)
		return -EINVAL;
	ret = report(&status);
	if (ret)
		return ret;
	if (n == MAIL_BYTES) {
		if (get_unaligned_le32(b) != CCCI_MAGIC_NUM || get_unaligned_le32(b + 12))
			return -EBADMSG;
		*id = get_unaligned_le16(b + 6);
		arg = get_unaligned_le16(b + 4);
		switch (*id) {
		case ALIVE:
		case EPOF:
			return !arg && voice.reply == *id ? 0 : -EPROTO;
		case UP_MUTE:
		case DOWN_MUTE:
			if (!voice.active || voice.epof || arg > 1)
				return -EPERM;
			break;
		case SPEECH_OFF:
			if (!voice.active || arg)
				return -EPERM;
			break;
		default:
			return -EOPNOTSUPP;
		}
	} else {
		*id = SPEECH_ON;
		if (n != ON_BYTES || get_unaligned_le32(b) ||
		    get_unaligned_le32(b + 4) != 134 ||
		    get_unaligned_le16(b + 12) != 134 ||
		    get_unaligned_le16(b + 14) != SPEECH_ON ||
		    get_unaligned_le16(b + 16) != 0xa2a2 ||
		    get_unaligned_le16(b + 18) != 0x19 ||
		    get_unaligned_le16(b + 20) != 128)
			return -EBADMSG;
		ret = on_info(b + 22);
		if (ret)
			return ret;
		/* +910464..+910484. Set total wire length, not info size. */
		put_unaligned_le32(ON_BYTES, b + 4);
	}
	if (voice.pending)
		return -EBUSY;
	if (*id != SPEECH_OFF && (!status.md_ready || !status.md_version))
		return -ENOLINK;
	return 0;
}

static ssize_t speech_write(struct file *file, const char __user *buf, size_t n,
			    loff_t *pos)
{
	struct sk_buff *skb;
	unsigned long flags;
	u32 stamp;
	u16 id;
	int ret;

	if (n != MAIL_BYTES && n != ON_BYTES)
		return -EMSGSIZE;
	skb = ccci_alloc_skb(n, 1, 0);
	if (!skb)
		return -ENOMEM;
	if (copy_from_user(skb_put(skb, n), buf, n)) {
		ret = -EFAULT;
		goto free;
	}
	if (mutex_lock_interruptible(&voice_lock)) {
		ret = -ERESTARTSYS;
		goto free;
	}
	ret = live(file);
	if (!ret)
		ret = check_tx(skb->data, n, &id);
	if (ret)
		goto out;
	spin_lock_irqsave(&rx_lock, flags);
	/* An ALIVE/EPOF reply can interleave with a SpeechOff ACK. */
	if (id != ALIVE && id != EPOF)
		++tx_stamp;
	stamp = tx_stamp;
	spin_unlock_irqrestore(&rx_lock, flags);
	/* Only HIF -EBUSY is a guaranteed unsent full queue. */
	ret = ccci_hif_send_skb(CCIF_HIF_ID, 0, skb, 1, 0);
	if (ret) {
		if (ret == -EBUSY)
			ret = -EAGAIN;
		else
			ret = fault(ret < 0 && ret != -EAGAIN ? ret : -EIO);
		goto out;
	}
	skb = NULL;
	if (id == ALIVE || id == EPOF) {
		voice.reply = 0;
	} else {
		voice.pending = id;
		voice.pending_stamp = stamp;
		if (id == SPEECH_ON) {
			voice.placed = false;
			memzero_explicit(voice.parameters, sizeof(voice.parameters));
		}
	}
	ret = n;
out:
	mutex_unlock(&voice_lock);
free:
	if (skb)
		ccci_free_skb(skb);
	return ret;
}

/* +112930..+112c4c. The only indirect message accepted is a 42-byte
 * ALIVE indication. Do not export its body, or accept an arbitrary
 * offset from the character device. */
static int consume_alive(u32 index)
{
	void __iomem *r = voice.raw;
	u32 rd, wr, available, first;
	u8 event[42];
	u16 version;
	int ret;

	rd = readl(r + 0x50);
	wr = readl(r + 0x54);
	if (wr >= MD_DATA_SIZE || rd >= MD_DATA_SIZE || rd != index)
		return -ERANGE;
	available = (MD_DATA_SIZE + wr - rd) % MD_DATA_SIZE;
	if (available < sizeof(event))
		return -EBADMSG;
	rmb();
	first = min_t(u32, sizeof(event), MD_DATA_SIZE - rd);
	memcpy_fromio(event, r + MD_DATA + rd, first);
	if (first < sizeof(event))
		memcpy_fromio(event + first, r + MD_DATA, sizeof(event) - first);
	if (get_unaligned_le16(event) != 0x1234 || get_unaligned_le16(event + 2) != 0x1a ||
	    get_unaligned_le16(event + 4) != 32 ||
	    get_unaligned_le16(event + 6) != get_unaligned_le16(event + 8))
		return -EBADMSG;
	version = get_unaligned_le16(event + 12);
	memzero_explicit(event, sizeof(event));
	if (!version)
		return -EBADMSG;
	ret = version_check(version);
	if (!ret)
		ret = version_check(readw(r + MD_VERSION));
	if (ret)
		return ret;
	if (readl(r + 0x50) != rd || (readl(r + MD_STATUS) & BIT(1)) || !md_ready())
		return -ESTALE;
	mb();
	writel((rd + sizeof(event)) % MD_DATA_SIZE, r + 0x50);
	wmb();
	return 0;
}

/* +111c24..+111cfc. Reset only on a matching MD SpeechOff ACK.
 * Do not consume the ACK while the peer owns the index handshake. */
static int reset_indices(void)
{
	static const u8 indices[] = { 0x30, 0x34, 0x40, 0x44, 0x50, 0x54 };
	void __iomem *r = voice.raw;
	u32 ap = readl(r + AP_STATUS);
	unsigned int i;
	int ret = 0;

	if (ap != 1 || !md_ready())
		return -ESTALE;
	writel(ap | BIT(1), r + AP_STATUS);
	mb();
	if (readl(r + MD_STATUS) & BIT(1)) {
		ret = -EAGAIN;
	} else {
		for (i = 0; i < ARRAY_SIZE(indices); ++i)
			writel(0, r + indices[i]);
		voice.offset = voice.next = 0;
	}
	wmb();
	writel(ap, r + AP_STATUS);
	wmb();
	return ret;
}

static int acknowledge(struct voice_frame *f)
{
	const u8 *b = f->skb->data;
	unsigned int n = f->skb->len;
	int ret = geometry();

	if (ret)
		return ret;
	switch (f->id) {
	case ALIVE:
	case EPOF:
		if (voice.reply)
			return -EAGAIN;
		if (f->id == ALIVE) {
			if (n == MAIL_BYTES) {
				if (get_unaligned_le16(b + 4) != 42)
					return -EBADMSG;
				ret = consume_alive(get_unaligned_le32(b + 12));
			} else {
				if (n != 58 || get_unaligned_le16(b + 18) != 0x1a ||
				    !get_unaligned_le16(b + 28))
					return -EBADMSG;
				ret = version_check(get_unaligned_le16(b + 28));
			}
			if (ret)
				return ret;
		} else {
			voice.epof = true;
		}
		voice.reply = f->id;
		break;
	default:
		if (voice.pending != f->id || voice.pending_stamp != f->stamp)
			return -ENOMSG;
		if (f->id == SPEECH_ON)
			voice.active = true;
		if (f->id == SPEECH_OFF) {
			ret = reset_indices();
			if (ret)
				return ret;
			voice.active = false;
		}
		voice.pending = 0;
	}
	return 0;
}

static u16 frame_id(const u8 *b, unsigned int n)
{
	u16 id;

	if (n < MAIL_BYTES || n > RX_MAX || get_unaligned_le16(b + 8) != CCCI_PCM_RX)
		return 0;
	if (get_unaligned_le32(b) == CCCI_MAGIC_NUM) {
		if (n != MAIL_BYTES)
			return 0;
		id = get_unaligned_le16(b + 6);
	} else {
		if (n < 26 || get_unaligned_le32(b + 4) != n ||
		    get_unaligned_le16(b + 16) != 0x1234 ||
		    get_unaligned_le16(b + 20) != n - 26 ||
		    get_unaligned_le16(b + 22) != get_unaligned_le16(b + 24))
			return 0;
		id = get_unaligned_le16(b + 14);
	}
	switch (id) {
	case ACK | UP_MUTE:
	case ACK | DOWN_MUTE:
	case ACK | SPEECH_ON:
	case ACK | SPEECH_OFF:
	case ACK | EPOF:
	case ACK | ALIVE:
		return id & ~ACK;
	default:
		return 0;
	}
}

bool bl8000_speech_rx(struct sk_buff *skb)
{
	unsigned long flags;
	u16 id = frame_id(skb->data, skb->len);
	bool taken = false;

	if (!id)
		return false;
	spin_lock_irqsave(&rx_lock, flags);
	if (receiving && md_ready()) {
		if (count < MAX_FRAMES) {
			frames[(head + count) % MAX_FRAMES] =
				(struct voice_frame){ .id = id, .skb = skb, .stamp = tx_stamp };
			WRITE_ONCE(count, count + 1);
			taken = true;
		} else {
			WRITE_ONCE(overflow, true);
		}
	}
	spin_unlock_irqrestore(&rx_lock, flags);
	wake_up_interruptible(&rx_wait);
	return taken;
}

/* The only consumer, including teardown, is serialized by voice_lock. */
static struct voice_frame peek(void)
{
	struct voice_frame f = {};
	unsigned long flags;

	lockdep_assert_held(&voice_lock);
	spin_lock_irqsave(&rx_lock, flags);
	if (count)
		f = frames[head];
	spin_unlock_irqrestore(&rx_lock, flags);
	return f;
}

static void pop(void)
{
	unsigned long flags;
	struct sk_buff *skb;

	lockdep_assert_held(&voice_lock);
	spin_lock_irqsave(&rx_lock, flags);
	skb = frames[head].skb;
	frames[head] = (struct voice_frame){};
	head = (head + 1) % MAX_FRAMES;
	WRITE_ONCE(count, count - 1);
	spin_unlock_irqrestore(&rx_lock, flags);
	ccci_free_skb(skb);
}

static ssize_t speech_read(struct file *file, char __user *buf, size_t n,
			   loff_t *pos)
{
	struct voice_frame f;
	unsigned int bytes, attempts = 0;
	int ret;

	if (!n)
		return 0;
	if (mutex_lock_interruptible(&voice_lock))
		return -ERESTARTSYS;
	ret = live(file);
	if (ret)
		goto out;
	if (!voice.initialized) {
		ret = -EACCES;
		goto out;
	}
	do {
		f = peek();
		if (!f.skb || attempts++ == MAX_FRAMES) {
			ret = -EAGAIN;
			goto out;
		}
		bytes = f.skb->len;
		if (n < bytes) {
			ret = -EMSGSIZE;
			goto out;
		}
		ret = acknowledge(&f);
		if (ret == -EAGAIN)
			goto out;
		if (ret == -ENOMSG)
			pop();
	} while (ret == -ENOMSG);
	if (!ret && !md_ready())
		ret = -EPIPE;
	if (!ret && copy_to_user(buf, f.skb->data, bytes))
		ret = -EFAULT;
	pop();
	ret = ret ? fault(ret) : (int)bytes;
out:
	mutex_unlock(&voice_lock);
	return ret;
}

static __poll_t speech_poll(struct file *file, poll_table *wait)
{
	__poll_t events = 0;

	poll_wait(file, &rx_wait, wait);
	mutex_lock(&voice_lock);
	if (live(file))
		events = EPOLLERR | EPOLLHUP;
	else if (READ_ONCE(count))
		events = EPOLLIN | EPOLLRDNORM;
	mutex_unlock(&voice_lock);
	return events;
}

static int speech_open(struct inode *inode, struct file *file)
{
	struct voice_owner *o;
	unsigned long boots;
	int ret = 0;

	if (!capable(CAP_SYS_ADMIN) || !(file->f_flags & O_NONBLOCK) ||
	    (file->f_mode & (FMODE_READ | FMODE_WRITE)) != (FMODE_READ | FMODE_WRITE))
		return -EPERM;
	o = kzalloc(sizeof(*o), GFP_KERNEL);
	if (!o)
		return -ENOMEM;
	mutex_lock(&voice_lock);
	boots = ccci_get_md_boot_count(0);
	if (!md_ready() || !boots || boots > U32_MAX)
		ret = -ENOLINK;
	else if (client)
		ret = -EBUSY;
	else if (voice.error || voice.epof || READ_ONCE(overflow) ||
		 (voice.epoch && voice.epoch != boots))
		ret = -EUCLEAN;
	else {
		voice.epoch = boots;
		o->epoch = boots;
		o->pid = get_pid(task_pid(current));
		client = o;
		file->private_data = o;
	}
	mutex_unlock(&voice_lock);
	if (ret) {
		kfree(o);
		return ret;
	}
	return nonseekable_open(inode, file);
}

static int speech_release(struct inode *inode, struct file *file)
{
	struct voice_owner *o = file->private_data;

	mutex_lock(&voice_lock);
	if (client == o) {
		if (voice.pending || voice.active || voice.reply)
			fault(-EUCLEAN);
		voice.placed = false;
		memzero_explicit(voice.parameters, sizeof(voice.parameters));
		client = NULL;
	}
	mutex_unlock(&voice_lock);
	put_pid(o->pid);
	kfree(o);
	return 0;
}

static const struct file_operations speech_ops = {
	.owner = THIS_MODULE,
	.open = speech_open,
	.release = speech_release,
	.unlocked_ioctl = speech_ioctl,
	.read = speech_read,
	.write = speech_write,
	.poll = speech_poll,
	.llseek = no_llseek,
};

static struct miscdevice speech_node = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ccci_aud",
	.fops = &speech_ops,
	.mode = 0600,
};

int bl8000_speech_begin(void)
{
	unsigned long flags;
	int ret = 0;

	mutex_lock(&voice_lock);
	if (!registered) {
		ret = misc_register(&speech_node);
		if (ret)
			goto out;
		registered = true;
	}
	if (receiving || voice.initialized || client || READ_ONCE(count)) {
		ret = -EBUSY;
		goto out;
	}
	memzero_explicit(&voice, sizeof(voice));
	spin_lock_irqsave(&rx_lock, flags);
	head = tx_stamp = 0;
	WRITE_ONCE(overflow, false);
	WRITE_ONCE(receiving, true);
	spin_unlock_irqrestore(&rx_lock, flags);
out:
	mutex_unlock(&voice_lock);
	return ret;
}

void bl8000_speech_revoke(void)
{
	unsigned long flags;

	/* After start_grant is withdrawn and before HIF/PM teardown. Neither
	 * mmap nor an asynchronous file worker can outlive this barrier. */
	mutex_lock(&voice_lock);
	spin_lock_irqsave(&rx_lock, flags);
	WRITE_ONCE(receiving, false);
	spin_unlock_irqrestore(&rx_lock, flags);
	client = NULL;
	while (READ_ONCE(count))
		pop();
	if (voice.initialized && voice.raw && !bl8000_md_hif_permit(0) &&
	    readl(voice.raw + AP_STATUS) == 1) {
		/* Withdraw only our AP readiness. No MD bit, data or index reset. */
		writel(0, voice.raw + AP_STATUS);
		wmb();
	}
	memzero_explicit(&voice, sizeof(voice));
	mutex_unlock(&voice_lock);
	wake_up_interruptible(&rx_wait);
}
