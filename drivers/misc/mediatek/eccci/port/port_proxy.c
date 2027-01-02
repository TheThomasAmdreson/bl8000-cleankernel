// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 * Native BL8000 CCCI streams. Factory table entries 23, 24, 40, 41,
 * 72..74 (+1dd5a20, stride 0x120). port_dev_write +91031c..910384.
 * No mmap, debug channel, raw register ioctl or packet traces.
 */
#include <linux/capability.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mt6877-md.h>
#ifdef CONFIG_BL8000_NVDATA_RO
#include <linux/err.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/soc/mediatek/bl8000-nvdata.h>
#include <uapi/linux/bl8000-nvdata.h>
#endif
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <asm/unaligned.h>
#include "modem_sys.h"
#include "bl8000-lk.h"
#include "bl8000-speech.h"
#ifdef CONFIG_MTK_NET_CCMNI
#include "bl8000-ccmni.h"
#endif

#define FIRST_MINOR	3
#define MAX_PENDING	64
#define FS_HEADER	(sizeof(struct ccci_header) + sizeof(u32))
#define FS_SLOTS	5

struct stream {
	const char *name;
	u16 rx, tx;
	u8 queue;
	bool fs;
	struct sk_buff_head input;
	wait_queue_head_t wait;
	atomic_t opened;
	atomic_t rx_count, tx_count;
};

struct handle {
	struct stream *stream;
	struct mutex input_lock;
	struct sk_buff *fragment;
	struct delayed_work retry_tx;
	int pending_tx;
#ifdef CONFIG_BL8000_NVDATA_RO
	struct bl_nv_session *nv;
	struct bl_nv_failure nv_first;
	struct pid *nv_reporter;
#endif
	unsigned int epoch;
};

static struct stream mux = {
	.name = "ttyC0", .rx = CCCI_UART2_RX, .tx = CCCI_UART2_TX, .queue = 5,
};
static struct stream fs = {
	.name = "ccci_fs", .rx = CCCI_FS_RX, .tx = CCCI_FS_TX, .queue = 4,
	.fs = true,
};
static struct stream *const ports[] = { &mux, &fs };
static atomic_t rpc_count = ATOMIC_INIT(0), drops = ATOMIC_INIT(0);
static unsigned int epoch;
static dev_t first;
static struct cdev nodes;
static struct class *port_class;

bool bl8000_md_fs_connected(void)
{
	return bl8000_md_prepared() && atomic_read(&fs.opened) == 1;
}

static bool live(struct handle *h)
{
	return bl8000_md_prepared() && h->epoch == smp_load_acquire(&epoch);
}

static bool allowed(struct stream *p)
{
	enum MD_STATE state = ccci_fsm_get_md_state(0);

	return !bl8000_md_start_permit(0) &&
		(state == READY || (p->fs && (state == BOOT_WAITING_FOR_HS1 ||
					     state == BOOT_WAITING_FOR_HS2)));
}

/* One delayed wake, scoped to a single open of ccci_fs or ttyC0.
 * Never poll after the waiter has gone. Do not issue a write here or
 * retain a packet. The next actual poll rechecks the current ring.
 */
static void retry_tx_poll(struct work_struct *work)
{
	struct handle *h = container_of(to_delayed_work(work), struct handle,
					retry_tx);

	if (live(h) && READ_ONCE(h->pending_tx))
		wake_up_interruptible_poll(&h->stream->wait, EPOLLOUT | EPOLLWRNORM);
}

static int port_open(struct inode *inode, struct file *file)
{
	unsigned int index = iminor(inode) - FIRST_MINOR;
	struct stream *p;
	struct handle *h;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (index >= ARRAY_SIZE(ports) ||
	    (file->f_mode & (FMODE_READ | FMODE_WRITE)) != (FMODE_READ | FMODE_WRITE))
		return -EINVAL;
	p = ports[index];
	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->stream = p;
	h->epoch = smp_load_acquire(&epoch);
	mutex_init(&h->input_lock);
	INIT_DELAYED_WORK(&h->retry_tx, retry_tx_poll);
	if (atomic_cmpxchg(&p->opened, 0, 2)) {
		kfree(h);
		return -EBUSY;
	}
	if (!live(h) || !bl8000_md_probe_port_ok(p->fs) ||
	    (!p->fs && !allowed(p))) {
		atomic_set(&p->opened, 0);
		kfree(h);
		return -ENODEV;
	}
	file->private_data = h;
	atomic_set(&p->opened, 1);
	return nonseekable_open(inode, file);
}

static void purge(struct stream *p)
{
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&p->input)))
		ccci_free_skb(skb);
}

static int port_release(struct inode *inode, struct file *file)
{
	struct handle *h = file->private_data;
	struct stream *p = h->stream;

	/* State 2 prevents a new opener racing the purge of this file. */
	atomic_set(&p->opened, 2);
	WRITE_ONCE(h->pending_tx, 0);
	cancel_delayed_work_sync(&h->retry_tx);
	if (p->fs)
		bl8000_md_request_stop(-EPIPE);
	ccci_free_skb(h->fragment);
#ifdef CONFIG_BL8000_NVDATA_RO
	put_pid(h->nv_reporter);
	bl8000_nv_md_release(h->nv);
#endif
	kfree(h);
	purge(p);
	atomic_set(&p->opened, 0);
	return 0;
}

static ssize_t port_read(struct file *file, char __user *buf, size_t n,
			 loff_t *pos)
{
	struct handle *h = file->private_data;
	struct stream *p = h->stream;
	struct sk_buff *skb;
	ssize_t ret;

	if (!n)
		return 0;
	if (mutex_lock_interruptible(&h->input_lock))
		return -ERESTARTSYS;
	for (;;) {
		if (!live(h)) {
			ret = -EPIPE;
			goto out;
		}
		skb = h->fragment ?: skb_dequeue(&p->input);
		if (skb)
			break;
		if (file->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		ret = wait_event_interruptible(p->wait,
				!live(h) || !skb_queue_empty(&p->input));
		if (ret)
			goto out;
	}
	WRITE_ONCE(h->fragment, skb);
	if (p->fs && n < skb->len) {
		ret = -EMSGSIZE;
		goto out;
	}
	n = min_t(size_t, n, skb->len);
	if (copy_to_user(buf, skb->data, n)) {
		ret = -EFAULT;
		goto out;
	}
#ifdef CONFIG_BL8000_NVDATA_RO
	if (p->fs && h->nv && live(h))
		bl8000_nv_md_request(h->nv, skb->data, n);
#endif
	skb_pull(skb, n);
	if (!skb->len) {
		WRITE_ONCE(h->fragment, NULL);
		ccci_free_skb(skb);
		if (live(h) && allowed(p))
			ccci_hif_ask_more_request(CCIF_HIF_ID, p->queue);
	}
	ret = n;
out:
	mutex_unlock(&h->input_lock);
	return ret;
}

static ssize_t port_write(struct file *file, const char __user *buf, size_t n,
			  loff_t *pos)
{
	struct handle *h = file->private_data;
	struct stream *p = h->stream;
	struct sk_buff *skb;
	struct ccci_header *hdr;
	int ret, bytes;

	if (!n)
		return 0;
	if (!live(h) || !allowed(p))
		return -EPIPE;
	if (p->fs) {
		if (n < FS_HEADER || n > CCCI_MTU + FS_HEADER)
			return -EMSGSIZE;
		bytes = n;
	} else {
		n = min_t(size_t, n, CCCI_MTU);
		bytes = n + sizeof(*hdr);
	}
	skb = ccci_alloc_skb(bytes, 1, !(file->f_flags & O_NONBLOCK));
	if (!skb)
		return -ENOMEM;
	hdr = (struct ccci_header *)skb_put(skb, bytes);
	if (!p->fs)
		memset(hdr, 0, sizeof(*hdr));
	if (copy_from_user(skb->data + (p->fs ? 0 : sizeof(*hdr)), buf, n)) {
		ret = -EFAULT;
		goto free;
	}
	if (p->fs && (hdr->channel != CCCI_FS_TX || hdr->data[1] != n ||
		      hdr->reserved >= FS_SLOTS ||
		      (get_unaligned_le32(skb->data + sizeof(*hdr)) >> 16) != 0xffff)) {
		ret = -EBADMSG;
		goto free;
	}
	hdr->channel = p->tx;
	hdr->data[1] = bytes;
	if (!live(h) || !allowed(p)) {
		ret = -EPIPE;
		goto free;
	}
	ret = ccci_hif_send_skb(CCIF_HIF_ID, p->queue, skb, 1,
				!(file->f_flags & O_NONBLOCK));
	WRITE_ONCE(h->pending_tx, ret == -EBUSY ? ALIGN(bytes, 8) : 0);
	if (!ret) {
		atomic_inc(&p->tx_count);
		return n;
	}
free:
	ccci_free_skb(skb);
	return ret == -EBUSY ? -EAGAIN : ret;
}

static __poll_t port_poll(struct file *file, poll_table *wait)
{
	struct handle *h = file->private_data;
	struct stream *p = h->stream;
	__poll_t mask = 0;

	poll_wait(file, &p->wait, wait);
	if (!live(h))
		return EPOLLERR | EPOLLHUP;
	if (READ_ONCE(h->fragment) || !skb_queue_empty(&p->input))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (allowed(p) && (poll_requested_events(wait) & (EPOLLOUT | EPOLLWRNORM))) {
		int need = READ_ONCE(h->pending_tx);
		int room = ccci_hif_write_room(CCIF_HIF_ID, p->queue);

		/* tx_position() requires aligned bytes < free - BL_OVERHEAD.
		 * When even the header does not fit, CCIF already arranges
		 * the wake. A partially drained ring has no separate TX IRQ.
		 */
		if (room < 0)
			mask |= EPOLLERR;
		else if (room > need)
			mask |= EPOLLOUT | EPOLLWRNORM;
		else if (room > 0 && need)
			schedule_delayed_work(&h->retry_tx, msecs_to_jiffies(10));
	}
	return mask;
}

#ifdef CONFIG_BL8000_NVDATA_RO
/* No new storage request, session or fetch grant. The owning thread
 * may read this receipt until its next index attempt, stop or close.
 */
static long nv_last_error(struct handle *h, unsigned long arg)
{
	const struct bl_nv_failure *first = &h->nv_first;
	struct bl_nv_status status = {};

	BUILD_BUG_ON(sizeof(status) != 56);
	lockdep_assert_held(&h->input_lock);
	if (h->nv || !h->nv_reporter || !first->error)
		return -ENODATA;
	if (h->nv_reporter != task_pid(current))
		return -EACCES;
	if (first->error > 0 || first->error < -MAX_ERRNO ||
	    !first->step || !first->detail ||
	    strscpy(status.step, first->step, sizeof(status.step)) <= 0 ||
	    strscpy(status.detail, first->detail, sizeof(status.detail)) <= 0)
		return -EPROTO;
	status.error = first->error;
	if (!live(h) || bl8000_md_is_running())
		return -ESTALE;
	return copy_to_user((void __user *)arg, &status, sizeof(status)) ? -EFAULT : 0;
}

static long calibration_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	struct handle *h = file->private_data;
	long ret;

	if (!h || !h->stream->fs ||
	    (cmd != BL_NV_INDEX && cmd != BL_NV_FETCH && cmd != BL_NV_FINISH &&
	     cmd != BL_NV_LAST_ERROR))
		return -ENOTTY;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (mutex_lock_interruptible(&h->input_lock))
		return -ERESTARTSYS;
	if (!live(h) || (cmd == BL_NV_INDEX && bl8000_md_is_running())) {
		ret = -ESTALE;
	} else if (cmd == BL_NV_LAST_ERROR) {
		ret = nv_last_error(h, arg);
	} else if (cmd == BL_NV_INDEX) {
		put_pid(h->nv_reporter);
		h->nv_reporter = NULL;
		h->nv_first = (struct bl_nv_failure){};
		ret = bl8000_nv_md_ioctl(&h->nv, cmd, arg, &h->nv_first);
		if (ret && h->nv_first.error)
			h->nv_reporter = get_pid(task_pid(current));
	} else {
		ret = bl8000_nv_md_ioctl(&h->nv, cmd, arg, NULL);
	}
	mutex_unlock(&h->input_lock);
	return ret;
}
#endif

static const struct file_operations port_fops = {
	.owner = THIS_MODULE,
	.open = port_open,
	.release = port_release,
	.read = port_read,
	.write = port_write,
	.poll = port_poll,
#ifdef CONFIG_BL8000_NVDATA_RO
	.unlocked_ioctl = calibration_ioctl,
#endif
	.llseek = no_llseek,
};

static int register_ports(void)
{
	unsigned int i;
	struct device *dev;
	int ret;

	ret = alloc_chrdev_region(&first, FIRST_MINOR, ARRAY_SIZE(ports), "bl8000-ccci");
	if (ret)
		return ret;
	port_class = class_create(THIS_MODULE, "ccci_node");
	if (IS_ERR(port_class)) {
		ret = PTR_ERR(port_class);
		port_class = NULL;
		goto release;
	}
	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		init_waitqueue_head(&ports[i]->wait);
		skb_queue_head_init(&ports[i]->input);
	}
	cdev_init(&nodes, &port_fops);
	nodes.owner = THIS_MODULE;
	ret = cdev_add(&nodes, first, ARRAY_SIZE(ports));
	if (ret)
		goto destroy;
	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		dev = device_create(port_class, NULL, first + i, NULL, "%s",
				    ports[i]->name);
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			goto unwind;
		}
	}
#ifdef CONFIG_MTK_NET_CCMNI
	if (bl8000_md_data_enabled()) {
		ret = bl8000_ccmni_init();
		if (ret)
			goto unwind;
	}
#endif
	return 0;
unwind:
	while (i)
		device_destroy(port_class, first + --i);
	cdev_del(&nodes);
destroy:
	class_destroy(port_class);
	port_class = NULL;
release:
	unregister_chrdev_region(first, ARRAY_SIZE(ports));
	return ret;
}

int bl8000_ports_begin(void)
{
	if (atomic_read(&fs.opened) || atomic_read(&mux.opened))
		return -EBUSY;
	if (!port_class)
		return register_ports();
#ifdef CONFIG_MTK_NET_CCMNI
	/* A previous CCIF-only session may already own the char devices. */
	if (bl8000_md_data_enabled())
		return bl8000_ccmni_init();
#endif
	return 0;
}

void bl8000_ports_end(void)
{
	unsigned int i;

	smp_store_release(&epoch, epoch + 1);
	if (!port_class)
		return;
	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		wake_up_interruptible(&ports[i]->wait);
		purge(ports[i]);
	}
}

void bl8000_port_counters(u32 n[6])
{
	n[0] = atomic_read(&fs.rx_count);
	n[1] = atomic_read(&fs.tx_count);
	n[2] = atomic_read(&mux.rx_count);
	n[3] = atomic_read(&mux.tx_count);
	n[4] = atomic_read(&rpc_count);
	n[5] = atomic_read(&drops);
}

static int queue_stream(struct stream *p, struct sk_buff *skb)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&p->input.lock, flags);
	if (atomic_read(&p->opened) != 1 || !allowed(p))
		ret = -ENOTCONN;
	else if (p->input.qlen >= MAX_PENDING)
		ret = -CCCI_ERR_PORT_RX_FULL;
	else
		__skb_queue_tail(&p->input, skb);
	spin_unlock_irqrestore(&p->input.lock, flags);
	if (!ret) {
		atomic_inc(&p->rx_count);
		wake_up_interruptible(&p->wait);
	}
	return ret;
}

static int drop(struct sk_buff *skb)
{
	atomic_inc(&drops);
	ccci_free_skb(skb);
	return -CCCI_ERR_DROP_PACKET;
}

int ccci_port_recv_skb(int id, int hif, struct sk_buff *skb, unsigned int type)
{
	const struct ccci_header *h;
	int ret;

	if (!skb)
		return -EINVAL;
	if (id != MD_SYS1 || bl8000_md_start_permit(id))
		return drop(skb);
#ifdef CONFIG_MTK_NET_CCMNI
	if (hif == DPMAIF_HIF_ID && type == CLDMA_NET_DATA)
		return bl8000_ccmni_rx(skb);
#endif
	if (hif != CCIF_HIF_ID || type != NORMAL_DATA ||
	    skb_is_nonlinear(skb) || skb->len < sizeof(*h))
		return drop(skb);
	h = (const struct ccci_header *)skb->data;
	switch (h->channel) {
#ifdef CONFIG_BL8000_MD_VOICE
	case CCCI_PCM_RX:
		return bl8000_speech_rx(skb) ? 0 : drop(skb);
#endif
	case CCCI_CONTROL_RX:
	case CCCI_SYSTEM_RX:
	case CCCI_STATUS_RX:
	case CCCI_RPC_RX:
		if (h->channel == CCCI_RPC_RX)
			atomic_inc(&rpc_count);
		return bl8000_md_service(skb);
	case CCCI_FS_RX:
		if (skb->len < FS_HEADER || skb->len > FS_HEADER + CCCI_MTU ||
		    h->reserved >= FS_SLOTS)
			return drop(skb);
		ret = queue_stream(&fs, skb);
		break;
	case CCCI_UART2_RX:
		if (skb->len <= sizeof(*h) || skb->len > CCCI_MTU + sizeof(*h) ||
		    h->data[0] == CCCI_MAGIC_NUM)
			return drop(skb);
		skb_pull(skb, sizeof(*h));
		ret = queue_stream(&mux, skb);
		break;
	default:
		return drop(skb);
	}
	return ret == -ENOTCONN ? drop(skb) : ret;
}

void ccci_port_queue_status_notify(int id, int hif, int q, int dir,
				   unsigned int status)
{
#ifdef CONFIG_MTK_NET_CCMNI
	if (!id && hif == DPMAIF_HIF_ID) {
		bl8000_ccmni_queue(q, dir, status);
		return;
	}
#endif
	if (id || !port_class || hif != CCIF_HIF_ID || dir != OUT)
		return;
	if (q == fs.queue)
		wake_up_interruptible(&fs.wait);
	if (q == mux.queue)
		wake_up_interruptible(&mux.wait);
}

void ccci_port_md_status_notify(int id, unsigned int status)
{
#ifdef CONFIG_MTK_NET_CCMNI
	if (!id)
		bl8000_ccmni_state(status);
#endif
	if (!id && port_class) {
		wake_up_interruptible(&fs.wait);
		wake_up_interruptible(&mux.wait);
	}
}

int ccci_port_send_msg_to_md(int id, int ch, unsigned int msg,
			      unsigned int reserved, int blocking)
{
	struct ccci_header *h;
	struct sk_buff *skb;
	int ret;

	if (id || (ch != CCCI_SYSTEM_TX && ch != CCCI_STATUS_TX &&
		   ch != CCCI_CONTROL_TX))
		return -EINVAL;
	if (bl8000_md_start_permit(id) || ccci_fsm_get_md_state(id) != READY)
		return -ENOTCONN;
	skb = ccci_alloc_skb(sizeof(*h), 1, blocking);
	if (!skb)
		return -ENOMEM;
	h = (struct ccci_header *)skb_put(skb, sizeof(*h));
	memset(h, 0, sizeof(*h));
	h->data[0] = CCCI_MAGIC_NUM;
	h->data[1] = msg;
	h->channel = ch;
	h->reserved = reserved;
	ret = ccci_hif_send_skb(CCIF_HIF_ID, 0, skb, 1, blocking);
	if (ret)
		ccci_free_skb(skb);
	return ret;
}
