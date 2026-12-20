// SPDX-License-Identifier: GPL-2.0-only
/* BL8000 NanoHub. Direct, explicit SCP queries only. No stream or DMA. */
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/iio/iio.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/timekeeping.h>
#include <asm/unaligned.h>

#include "scp.h"

#define SENSOR_TIMEOUT_MS	500	/* +8ba028, 125 ticks at 250 Hz */
#define SENSOR_CACHE_NS		(5ULL * NSEC_PER_SEC)
#define SENSOR_NAME_LEN		16

/* The IRQ side may only signal the matching request in this SCP boot. */
struct sensor_link {
	struct mt6877_scp *scp;
	u32 epoch;
	u32 sent;
	u32 replies;
	u32 signals;
	u32 rejected;
	int blocked;
	int last;
	bool announced;
	bool initialized;
	u8 pending;
	u8 handle;
	u8 reply[SCP_SENSOR_BYTES];
};

struct sensor_sample {
	u32 epoch;
	char name[SENSOR_NAME_LEN + 1];
	int error;
	int remote;
	int iio_error;
	u64 stamp;
	u64 received;
	s32 raw[3];
	bool checked;
	bool valid;
};

struct sensor {
	const char *label;
	const char *iio_name;
	u8 handle;
	u8 axes;
	u32 hf_div;
	enum iio_chan_type type;
	struct sensor_sample sample;
	struct iio_chan_spec channels[3];
	bool registered;
};

/* +8b7f18..805c initializes types 1,4,2,5,8,6. Wire handles are type - 1. */
#define SENSOR(_label, _id, _axes, _type, _div) \
	{ .label = _label, .iio_name = "bl8000-scp-" _label, \
	  .handle = _id, .axes = _axes, .type = _type, .hf_div = _div }
static struct sensor sensors[] = {
	SENSOR("accel",     0, 3, IIO_ACCEL, 1000),
	SENSOR("mag",       1, 3, IIO_MAGN, 100),
	SENSOR("gyro",      3, 3, IIO_ANGL_VEL, 1000000),
	SENSOR("light",     4, 1, IIO_LIGHT, 1),
	SENSOR("proximity", 7, 1, IIO_PROXIMITY, 1),
	SENSOR("pressure",  5, 1, IIO_PRESSURE, 100),
};

static bool board_ok;
static const char *scp_dt = "missing";
static DEFINE_MUTEX(query_lock);
static DEFINE_SPINLOCK(reply_lock);
static DECLARE_COMPLETION(answer);
static struct sensor_link link_state;

/* Called before each SCP boot. No MMIO or messages from this path. */
void scp_sensors_restart(struct mt6877_scp *scp)
{
	unsigned long flags;
	u32 epoch;

	spin_lock_irqsave(&reply_lock, flags);
	epoch = link_state.epoch + 1;
	if (link_state.pending)
		complete(&answer);
	memset(&link_state, 0, sizeof(link_state));
	link_state.scp = scp;
	link_state.epoch = epoch;
	spin_unlock_irqrestore(&reply_lock, flags);
}

static void sensor_block_locked(int error)
{
	if (!link_state.blocked)
		link_state.blocked = error;
	if (link_state.pending) {
		link_state.pending = 0;
		complete(&answer);
	}
}

/* +8b915c, +8b7458. Notification 0 may precede the AP's READY event. */
void scp_sensors_receive(struct mt6877_scp *scp,
			 const struct mt6877_scp_message *msg)
{
	const u8 *p = msg->payload;
	enum scp_state state;
	unsigned long flags;
	u8 pending;

	if (msg->channel || msg->id != 3)
		return;
	spin_lock_irqsave(&reply_lock, flags);
	state = READ_ONCE(scp->state);
	if (link_state.scp != scp || (state != SCP_ONLINE &&
	    state != SCP_BOOTING && state != SCP_SYNCING))
		goto out;
	pending = link_state.pending;
	if (p && msg->size >= 3 && msg->size <= SCP_SENSOR_BYTES &&
	    p[1] == SCP_SENSOR_INIT && !p[2]) {
		link_state.signals++;
		link_state.initialized = true;
		if (pending == SCP_SENSOR_INIT) {
			link_state.pending = 0;
			complete(&answer);
		}
		goto out;
	}

	/*
	 * Neither the legacy header nor GET_DATA has a transaction cookie.
	 * An unsolicited response, direct-push notification, malformed packet
	 * or ambiguous completion ends this session until a new SCP boot.
	 */
	if (link_state.blocked || state != SCP_ONLINE || !p ||
	    msg->size != SCP_SENSOR_BYTES || !pending ||
	    pending == SCP_SENSOR_INIT || p[0] != link_state.handle ||
	    p[1] != pending || (pending == SCP_SENSOR_INFO && !p[2] &&
	    get_unaligned_le32(p + 4) != SCP_SENSOR_NAME_ID)) {
		link_state.rejected++;
		sensor_block_locked(-EPROTO);
		goto out;
	}
	memcpy(link_state.reply, p, SCP_SENSOR_BYTES);
	link_state.replies++;
	link_state.pending = 0;
	complete(&answer);
out:
	spin_unlock_irqrestore(&reply_lock, flags);
}

/* Verify the *entire* no-map layout inherited from scp_shared_init().
 * No read/write of block contents, no physical address sent to firmware.
 */
static bool sensor_layout_ok(const struct mt6877_scp *scp)
{
	static const u32 sizes[SCP_BLOCKS] = {
		[1] = 0x4e300, [2] = SZ_1M, [3] = 0x180000,
		[4] = 0x19000, [7] = 0x19000,
	};
	const struct scp_block *pool = &scp->shared;
	size_t pos = 0;
	unsigned int i;

	if (!pool->base || pool->size != 0x320000 ||
	    pool->start < 0x50000000 || pool->start >= 0x90000000 ||
	    !IS_ALIGNED(pool->start, SZ_16M) ||
	    pool->size > 0x90000000 - pool->start)
		return false;
	for (i = 0; i < SCP_BLOCKS; i++) {
		const struct scp_block *block = &scp->blocks[i];

		if (block->size != sizes[i] || block->size > pool->size - pos ||
		    block->start != pool->start + pos ||
		    block->base != pool->base + pos)
			return false;
		pos += block->size;
	}
	return true;
}

static bool sensor_mailbox_ok(const struct mt6877_scp *scp)
{
	const struct scp_pin *tx = &scp->tx[11], *rx = &scp->rx[12];

	return scp->legacy[0] == 11 && scp->legacy[2] == 12 &&
	       tx->id == 11 && tx->box == 2 && !tx->bit &&
	       tx->words == SCP_LEGACY_TX_WORDS && !tx->ack &&
	       rx->id == 12 && rx->box == 2 && rx->bit == 17 &&
	       rx->words == SCP_LEGACY_RX_WORDS && !rx->ack &&
	       scp->mbox[2].rx[17] == rx &&
	       scp->mbox[2].rx_mask == BIT(17);
}

static void sensor_snapshot(struct sensor_link *snapshot)
{
	unsigned long flags;

	spin_lock_irqsave(&reply_lock, flags);
	*snapshot = link_state;
	spin_unlock_irqrestore(&reply_lock, flags);
}

static int sensor_available(const struct sensor_link *session)
{
	struct mt6877_scp *scp = session->scp;

	if (!board_ok || !scp)
		return -ENODEV;
	if (!sensor_mailbox_ok(scp) || !sensor_layout_ok(scp))
		return -EINVAL;
	if (READ_ONCE(scp->state) != SCP_ONLINE)
		return -ESHUTDOWN;
	return session->blocked;
}

/* Always entered under query_lock. tx_lock excludes the restart path but
 * is released before waiting for the reply, so the SCP can still recover.
 */
static int sensor_request(const struct sensor_link *session, u8 handle,
			  u8 action, u8 *reply)
{
	struct mt6877_scp *scp = session->scp;
	unsigned long flags, waited;
	unsigned long timeout = msecs_to_jiffies(SENSOR_TIMEOUT_MS);
	int ret;

	if (!mutex_trylock(&scp->tx_lock))
		return -EBUSY;
	spin_lock_irqsave(&reply_lock, flags);
	if (link_state.epoch != session->epoch ||
	    READ_ONCE(scp->state) != SCP_ONLINE) {
		ret = -ESHUTDOWN;
		goto unlock;
	}
	if (link_state.blocked) {
		ret = link_state.blocked;
		goto unlock;
	}
	reinit_completion(&answer);
	link_state.pending = action;
	link_state.handle = handle;
	spin_unlock_irqrestore(&reply_lock, flags);

	ret = scp_sensor_send_locked(scp, handle, action);
	spin_lock_irqsave(&reply_lock, flags);
	if (ret) {
		if (!link_state.pending && action != SCP_SENSOR_INIT)
			sensor_block_locked(-EPROTO);
		link_state.pending = 0;
		if (ret != -EBUSY && ret != -ESHUTDOWN)
			sensor_block_locked(ret);
		goto unlock;
	}
	link_state.sent++;
	if (action == SCP_SENSOR_INIT && link_state.initialized &&
	    link_state.pending) {
		/* The SCP may have already sent INIT_DONE during clock sync. */
		link_state.pending = 0;
		complete(&answer);
	}
	spin_unlock_irqrestore(&reply_lock, flags);
	mutex_unlock(&scp->tx_lock);

	waited = wait_for_completion_timeout(&answer, timeout);
	spin_lock_irqsave(&reply_lock, flags);
	if (link_state.epoch != session->epoch) {
		ret = -ESHUTDOWN;
	} else if (READ_ONCE(scp->state) != SCP_ONLINE) {
		link_state.pending = 0;
		ret = -ESHUTDOWN;
	} else if (link_state.blocked) {
		ret = link_state.blocked;
	} else if (!waited || link_state.pending) {
		ret = -ETIMEDOUT;
		link_state.pending = 0;
		sensor_block_locked(ret);
	} else if (action == SCP_SENSOR_INIT) {
		link_state.announced = true;
	} else {
		memcpy(reply, link_state.reply, SCP_SENSOR_BYTES);
	}
	spin_unlock_irqrestore(&reply_lock, flags);
	return ret;
unlock:
	spin_unlock_irqrestore(&reply_lock, flags);
	mutex_unlock(&scp->tx_lock);
	return ret;
}

/* +8b6640..6678 returns 34 bytes beginning at +8. Only the first
 * 16-byte name is consumed by +8b6a58..6a64. Never trust a trailing NUL.
 */
static int sensor_decode_name(struct sensor_sample *sample, const u8 *reply)
{
	char name[SENSOR_NAME_LEN + 1] = { 0 };
	bool meaningful = false;
	unsigned int i;

	for (i = 0; i < SENSOR_NAME_LEN; i++) {
		u8 c = reply[8 + i];

		if (!c)
			break;
		if (c < 0x20 || c > 0x7e)
			return -EBADMSG;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		    (c >= '0' && c <= '9')) {
			meaningful = true;
			name[i] = c;
		} else {
			name[i] = (c == '.' || c == '-' || c == '+') ? c : '_';
		}
	}
	if (!meaningful || !strcasecmp(name, "null") ||
	    !strcasecmp(name, "none") || !strcasecmp(name, "unknown"))
		return -ENODATA;
	memcpy(sample->name, name, sizeof(name));
	return 0;
}

/* GET_DATA +8b61ec..62dc. Do not assign units or infer fresh data from a
 * successful transaction alone. An SCP time tag is not AP boottime.
 */
static int sensor_decode_data(struct sensor *sensor, const u8 *reply)
{
	struct sensor_sample *sample = &sensor->sample;
	u64 stamp = get_unaligned_le64(reply + 8);
	unsigned int i;

	if (!stamp || (stamp & BIT_ULL(63)))
		return -ENODATA;
	if (stamp <= sample->stamp)
		return -EAGAIN;

	for (i = 0; i < sensor->axes; i++)
		sample->raw[i] = (s32)get_unaligned_le32(reply + 16 + i * 4);
	/* +8b62c0 and +8b7e1c. Proximity's second word feeds HAL. */
	if (sensor->type == IIO_PROXIMITY)
		sample->raw[1] = (s32)get_unaligned_le32(reply + 20);
	sample->stamp = stamp;
	sample->received = ktime_get_boot_ns();
	sample->valid = true;
	return 0;
}

static bool sensor_fresh(const struct sensor_sample *sample, u64 now)
{
	return sample->valid && now - sample->received <= SENSOR_CACHE_NS;
}

/* A passive IIO consumer can never initiate SCP traffic. All three axes
 * originate in one transaction requested by root through the query file.
 */
static int sensor_read_raw(struct iio_dev *indio_dev,
			   const struct iio_chan_spec *chan,
			   int *val, int *val2, long mask)
{
	struct sensor *sensor = *(struct sensor **)iio_priv(indio_dev);
	struct sensor_sample *sample = &sensor->sample;
	struct sensor_link session;
	int ret = -ENODATA;

	if (mask != IIO_CHAN_INFO_RAW || chan->address >= sensor->axes)
		return -EINVAL;
	mutex_lock(&query_lock);
	sensor_snapshot(&session);
	if (sample->epoch == session.epoch && !sensor_available(&session) &&
	    sensor_fresh(sample, ktime_get_boot_ns())) {
		*val = sample->raw[chan->address];
		ret = IIO_VAL_INT;
	}
	mutex_unlock(&query_lock);
	return ret;
}

static const struct iio_info sensor_info = {
	.read_raw = sensor_read_raw,
};

static int sensor_register(struct sensor *sensor, struct mt6877_scp *scp)
{
	static const enum iio_modifier mods[] = {
		IIO_MOD_X, IIO_MOD_Y, IIO_MOD_Z,
	};
	struct iio_dev *indio_dev;
	unsigned int i;
	int ret;

	if (sensor->registered)
		return 0;
	indio_dev = iio_device_alloc(sizeof(struct sensor *));
	if (!indio_dev)
		return -ENOMEM;
	*(struct sensor **)iio_priv(indio_dev) = sensor;
	for (i = 0; i < sensor->axes; i++) {
		struct iio_chan_spec *chan = &sensor->channels[i];

		chan->type = sensor->type;
		chan->info_mask_separate = BIT(IIO_CHAN_INFO_RAW);
		chan->address = i;
		if (sensor->axes > 1) {
			chan->modified = 1;
			chan->channel2 = mods[i];
		}
	}
	/* The SCP controller is built in and suppresses bind/unbind. */
	indio_dev->dev.parent = scp->dev;
	indio_dev->name = sensor->iio_name;
	indio_dev->info = &sensor_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->num_channels = sensor->axes;
	indio_dev->channels = sensor->channels;
	ret = iio_device_register(indio_dev);
	if (ret)
		iio_device_free(indio_dev);
	else
		sensor->registered = true;
	return ret;
}

static int sensor_fetch(const struct sensor_link *session,
			struct sensor *sensor, bool identify_only)
{
	struct sensor_sample *sample = &sensor->sample;
	u8 reply[SCP_SENSOR_BYTES];
	int ret;

	if (sample->epoch != session->epoch) {
		memset(sample, 0, sizeof(*sample));
		sample->epoch = session->epoch;
	}
	if (!sample->name[0]) {
		sample->checked = true;
		sample->remote = 0;
		ret = sensor_request(session, sensor->handle,
				     SCP_SENSOR_INFO, reply);
		if (ret)
			goto out;
		sample->remote = (s8)reply[2];
		if (sample->remote) {
			ret = -EREMOTEIO;
			goto out;
		}
		ret = sensor_decode_name(sample, reply);
		if (ret)
			goto out;
		sample->error = 0;
	}
	if (identify_only)
		return 0;

	sample->valid = false;
	sample->remote = 0;
	ret = sensor_request(session, sensor->handle, SCP_SENSOR_DATA, reply);
	if (ret)
		goto out;
	sample->remote = (s8)reply[2];
	if (sample->remote) {
		ret = -EREMOTEIO;
		goto out;
	}
	ret = sensor_decode_data(sensor, reply);
	if (!ret)
		sample->iio_error = sensor_register(sensor, session->scp);
out:
	sample->error = ret;
	return ret;
}

static int sensor_query(const struct sensor_link *session, struct sensor *one)
{
	unsigned int i, found = 0;
	int ret;

	ret = sensor_available(session);
	if (ret)
		return ret;
	if (!session->announced) {
		ret = sensor_request(session, 0, SCP_SENSOR_INIT, NULL);
		if (ret)
			return ret;
	}
	if (one)
		return sensor_fetch(session, one, false);

	for (i = 0; i < ARRAY_SIZE(sensors); i++) {
		/* No Android pressure feature declaration on this board. */
		if (sensors[i].type == IIO_PRESSURE)
			continue;
		ret = sensor_fetch(session, &sensors[i], true);
		if (!ret)
			found++;
		else if (ret != -EREMOTEIO && ret != -ENODATA &&
			 ret != -EBADMSG)
			return ret;
	}
	return found ? 0 : -ENODATA;
}

static ssize_t query_store(struct kobject *kobj, struct kobj_attribute *attr,
			   const char *buf, size_t count)
{
	struct sensor *one = NULL;
	struct sensor_link session;
	unsigned long flags;
	unsigned int i;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || count > 10 || memchr(buf, '\0', count))
		return -EINVAL;
	if (!sysfs_streq(buf, "identify")) {
		for (i = 0; i < ARRAY_SIZE(sensors); i++) {
			if (sysfs_streq(buf, sensors[i].label)) {
				one = &sensors[i];
				break;
			}
		}
		if (!one)
			return -EINVAL;
	}
	if (!mutex_trylock(&query_lock))
		return -EBUSY;
	sensor_snapshot(&session);
	ret = sensor_query(&session, one);
	spin_lock_irqsave(&reply_lock, flags);
	if (link_state.epoch != session.epoch) {
		ret = -ESHUTDOWN;
	} else {
		if (!ret && READ_ONCE(session.scp->state) != SCP_ONLINE)
			ret = -ESHUTDOWN;
		if (!ret && link_state.blocked)
			ret = link_state.blocked;
		link_state.last = ret;
	}
	spin_unlock_irqrestore(&reply_lock, flags);
	mutex_unlock(&query_lock);
	if (ret)
		return ret;
	return count;
}

static const char *sensor_scp_state(struct mt6877_scp *scp)
{
	if (!scp)
		return "missing";
	switch (READ_ONCE(scp->state)) {
	case SCP_STOPPED: return "stopped";
	case SCP_BOOTING: return "booting";
	case SCP_SYNCING: return "syncing";
	case SCP_ONLINE: return "online";
	case SCP_RESETTING: return "resetting";
	case SCP_FAILED: return "failed";
	default: return "unknown";
	}
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	struct sensor_link session;
	struct mt6877_scp *scp;
	size_t pos;

	sensor_snapshot(&session);
	scp = session.scp;
	pos = scnprintf(buf, PAGE_SIZE,
			"scp=%s board=%s ipi=%s layout=%s dt=%s epoch=%u ",
			sensor_scp_state(scp), board_ok ? "ok" : "mismatch",
			!scp ? "absent" : sensor_mailbox_ok(scp) ?
			"ok" : "mismatch",
			!scp ? "absent" : sensor_layout_ok(scp) ?
			"ok" : "mismatch", scp_dt, session.epoch);
	pos += scnprintf(buf + pos, PAGE_SIZE - pos,
			 "announced=%u init_done=%u blocked=%d pending=%u ",
			 session.announced, session.initialized,
			 session.blocked, session.pending);
	pos += scnprintf(buf + pos, PAGE_SIZE - pos,
			 "sent=%u replies=%u signals=%u rejected=%u last=%d\n",
			 session.sent, session.replies, session.signals,
			 session.rejected, session.last);
	return pos;
}

static ssize_t results_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	struct sensor_link session;
	unsigned int i;
	size_t pos = 0;
	bool active;
	u64 now;

	mutex_lock(&query_lock);
	sensor_snapshot(&session);
	active = !sensor_available(&session);
	now = ktime_get_boot_ns();
	for (i = 0; i < ARRAY_SIZE(sensors); i++) {
		struct sensor *s = &sensors[i];
		struct sensor_sample *v = &s->sample;
		bool checked = v->checked && v->epoch == session.epoch;
		bool fresh = active && checked && sensor_fresh(v, now);

		pos += scnprintf(buf + pos, PAGE_SIZE - pos,
			"%s id=%u model=%s info=%s iio=%u sample=%s",
			s->label, s->handle,
			checked && v->name[0] ? v->name : "-",
			!checked ? "none" : v->name[0] ? "ok" : "failed",
			s->registered, fresh ? "ok" :
			checked && v->stamp ? "stale" : "none");
		pos += scnprintf(buf + pos, PAGE_SIZE - pos,
				 " hf_div=%u", s->hf_div);
		if (checked)
			pos += scnprintf(buf + pos, PAGE_SIZE - pos,
					 " err=%d remote=%d iio_err=%d",
					 v->error, v->remote, v->iio_error);
		if (fresh) {
			pos += scnprintf(buf + pos, PAGE_SIZE - pos,
					 " stamp=%llu raw=%d",
					 (unsigned long long)v->stamp,
					 v->raw[0]);
			if (s->axes == 3)
				pos += scnprintf(buf + pos, PAGE_SIZE - pos,
						 ",%d,%d", v->raw[1],
						 v->raw[2]);
			if (s->type == IIO_PROXIMITY)
				pos += scnprintf(buf + pos, PAGE_SIZE - pos,
						 " prox_event=%d", v->raw[1]);
		}
		pos += scnprintf(buf + pos, PAGE_SIZE - pos, "\n");
	}
	mutex_unlock(&query_lock);
	return pos;
}

static struct kobj_attribute status_attr = __ATTR_RO(status);
static struct kobj_attribute results_attr =
	__ATTR(results, 0400, results_show, NULL);
static struct kobj_attribute query_attr = __ATTR_WO(query);

static struct attribute *sensor_attrs[] = {
	&status_attr.attr,
	&results_attr.attr,
	&query_attr.attr,
	NULL,
};
static const struct attribute_group sensor_group = {
	.name = "bl8000_sensors",
	.attrs = sensor_attrs,
};

static int __init bl8000_sensors_init(void)
{
	struct device_node *node;

	node = of_find_node_by_path("/hct_device");
	board_ok = of_machine_is_compatible("mediatek,MT6877") && node &&
		   of_device_is_compatible(node, "mediatek,hct_devices");
	of_node_put(node);
	node = of_find_compatible_node(NULL, NULL, "mediatek,scp");
	if (node)
		scp_dt = of_device_is_available(node) ? "enabled" : "disabled";
	of_node_put(node);
	return sysfs_create_group(kernel_kobj, &sensor_group);
}
late_initcall(bl8000_sensors_init);
