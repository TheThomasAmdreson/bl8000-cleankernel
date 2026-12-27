/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MT6877_SENSOR_STREAM_H
#define __MT6877_SENSOR_STREAM_H

/*
 * Private helpers for sensors.c. query_lock serializes an entire sample.
 * tx_lock excludes SCP restart during a send or a FIFO copy, never during
 * a response wait. reply_lock protects IRQ-side packet and FIFO metadata.
 */
static bool stream_live(const struct sensor_link *session)
{
	return link_state.scp == session->scp &&
	       link_state.epoch == session->epoch &&
	       READ_ONCE(session->scp->state) == SCP_ONLINE;
}

static int stream_configure(const struct sensor_link *session)
{
	struct stream_state *s = &link_state.stream;
	u8 reply[SCP_SENSOR_BYTES];
	unsigned long flags;
	int ret;

	if (session->stream.fifo_error)
		return session->stream.fifo_error;
	if (session->stream.ready)
		return 0;
	ret = sensor_request(session, 0, SCP_SENSOR_CONFIG, reply);
	if (!ret && reply[2])
		ret = -EREMOTEIO;
	spin_lock_irqsave(&reply_lock, flags);
	if (!stream_live(session)) {
		ret = -ESHUTDOWN;
	} else if (s->claimed) {
		if (s->fifo_error)
			ret = s->fifo_error;
		/* -EBUSY precedes submission. Never retry a lost response. */
		if (ret != -EBUSY)
			s->fifo_error = ret;
		s->ready = !ret;
	}
	spin_unlock_irqrestore(&reply_lock, flags);
	return ret;
}

/* +8bb3c0..b400. Retry only a busy transport with no doorbell sent. */
static int stream_send(const struct sensor_link *session, u8 handle, bool on,
		       u32 seq, u32 receipt)
{
	struct stream_state *s = &link_state.stream;
	struct mt6877_scp *scp = session->scp;
	unsigned long flags;
	unsigned int i;
	int ret = -EBUSY;

	for (i = 0; i < 20; i++) {
		bool sent = false;

		if (!mutex_trylock(&scp->tx_lock)) {
			usleep_range(100, 200);
			continue;
		}
		spin_lock_irqsave(&reply_lock, flags);
		if (!stream_live(session))
			ret = -ESHUTDOWN;
		else if (!s->ready || !sensor_mailbox_ok(scp) ||
			 !sensor_layout_ok(scp))
			ret = -EINVAL;
		else if (on && (s->active || s->fifo_error ||
				 link_state.blocked || s->rp != s->wp ||
				 s->frame_len || s->receipt))
			ret = -EBUSY;
		else
			ret = 0;
		spin_unlock_irqrestore(&reply_lock, flags);
		if (!ret)
			ret = scp_sensor_stream_locked(scp, handle, on,
						       seq, receipt, &sent);
		if (sent) {
			spin_lock_irqsave(&reply_lock, flags);
			if (link_state.epoch == session->epoch) {
				s->tx++;
				if (on)
					s->active = handle + 1;
				if (receipt)
					s->receipt = 0;
			}
			spin_unlock_irqrestore(&reply_lock, flags);
		}
		mutex_unlock(&scp->tx_lock);
		if (sent || ret != -EBUSY)
			return ret;
		usleep_range(100, 200);
	}
	return ret;
}

/* ID 2 returns the byte count after copying each ID 1 message. A failed
 * receipt must be retried before waiting for the next packet. A stale
 * packet never satisfies a later command, even when its content matches.
 */
static int stream_receipt(const struct sensor_link *session)
{
	unsigned long flags;
	u32 receipt;

	spin_lock_irqsave(&reply_lock, flags);
	receipt = link_state.stream.receipt;
	spin_unlock_irqrestore(&reply_lock, flags);
	if (!receipt)
		return 0;
	/* Mailbox dispatch wakes us just before the pin is acknowledged. */
	synchronize_irq(session->scp->mbox[2].irq);
	return stream_send(session, 0, false, 0, receipt);
}

static int stream_read_frame(const struct sensor_link *session, u8 *frame,
			     bool wait)
{
	struct stream_state *s = &link_state.stream;
	unsigned long flags, waited = 1;
	unsigned long timeout = msecs_to_jiffies(FRAME_WAIT_MS);
	int ret, n;

	ret = stream_receipt(session);
	if (ret)
		return ret;
	spin_lock_irqsave(&reply_lock, flags);
	if (wait && !s->frame_len && stream_live(session)) {
		reinit_completion(&frame_arrived);
		spin_unlock_irqrestore(&reply_lock, flags);
		waited = wait_for_completion_timeout(&frame_arrived, timeout);
		spin_lock_irqsave(&reply_lock, flags);
	}
	if (!stream_live(session)) {
		n = -ESHUTDOWN;
	} else if (s->frame_len) {
		n = s->frame_len;
		memcpy(frame, frame_bytes, n);
		s->frame_len = 0;
		s->receipt = n;
	} else {
		n = wait ? -ETIMEDOUT : 0;
	}
	spin_unlock_irqrestore(&reply_lock, flags);
	if (n <= 0)
		return n;
	ret = stream_receipt(session);
	if (ret)
		return ret;
	return waited ? n : -ETIMEDOUT;
}

/* +8baa08..aac4 and +8bac18..acdc. ACK (0), NAK (1), BUSY (2) and
 * the one-byte write result (+8ba270..a290). Handle a direct result as
 * well as ACK followed by a second frame. All replies need exact CRC,
 * sync, size and sequence; never accept an unrelated command's payload.
 */
static int stream_command(const struct sensor_link *session, u8 handle, bool on)
{
	u8 frame[SCP_SENSOR_PACKET];
	unsigned int count;
	bool ack = false;
	u32 seq, reason;
	int ret;

	/* Drain possible late replies from an interrupted command. */
	for (count = 0; count < 3; count++) {
		ret = stream_read_frame(session, frame, false);
		if (ret <= 0)
			break;
	}
	if (ret && on)
		return ret < 0 ? ret : -EPROTO;
	if (!++stream_seq)
		stream_seq++;
	seq = stream_seq;
	ret = stream_send(session, handle, on, seq, 0);
	if (ret)
		return ret;

	for (count = 0; count < 4; count++) {
		int n = stream_read_frame(session, frame, true);

		if (n < 0)
			return n;
		if (n < 14 || frame[0] != 0x31 || frame[9] + 14 != n ||
		    get_unaligned_le32(frame + n - 4) !=
		    scp_sensor_crc(frame, n - 4))
			return -EBADMSG;
		if (get_unaligned_le32(frame + 1) != seq)
			continue;
		reason = get_unaligned_le32(frame + 5);
		if (!reason && !ack) {
			ack = true;
			continue;
		}
		if (reason == 1 || reason == 2)
			return reason == 1 ? -EREMOTEIO : -EBUSY;
		if (reason != 0x1091 || frame[9] != 1)
			return -EPROTO;
		return frame[10] ? 0 : -EREMOTEIO;
	}
	return -EPROTO;
}

/* A nonzero owner is retained after an ambiguous disable, and blocks
 * all new reads/starts until an explicit stop succeeds or SCP restarts.
 */
static int stream_stop(const struct sensor_link *session)
{
	struct stream_state *s = &link_state.stream;
	unsigned long flags;
	u8 owner;
	int ret = 0;

	spin_lock_irqsave(&reply_lock, flags);
	owner = s->active;
	if (!stream_live(session))
		ret = -ESHUTDOWN;
	spin_unlock_irqrestore(&reply_lock, flags);
	if (ret || !owner)
		return ret;
	ret = stream_command(session, owner - 1, false);
	if (ret && ret != -ESHUTDOWN)
		ret = stream_command(session, owner - 1, false);
	spin_lock_irqsave(&reply_lock, flags);
	if (!stream_live(session)) {
		ret = -ESHUTDOWN;
	} else {
		s->stop_error = ret;
		if (!ret)
			s->active = 0;
	}
	spin_unlock_irqrestore(&reply_lock, flags);
	return ret;
}

/* +8b930c..93c8. At most 64 records per notification and 8 snapshots
 * per query. The 16-byte header and the final slack are never records.
 * Only the AP-owned read cursor is modified after SET_CONFIG.
 */
static int stream_read_fifo(const struct sensor_link *session,
			    struct sensor *sensor, bool discard)
{
	struct mt6877_scp *scp = session->scp;
	struct stream_state *s = &link_state.stream;
	void __iomem *base;
	unsigned long flags;
	u32 pos, end, span, num;
	unsigned int i;
	int ret;

	if (!mutex_trylock(&scp->tx_lock))
		return -EBUSY;
	spin_lock_irqsave(&reply_lock, flags);
	if (!stream_live(session)) {
		ret = -ESHUTDOWN;
		goto unlock;
	}
	if (!s->ready || !sensor_layout_ok(scp) ||
	    s->fifo_error || link_state.blocked) {
		ret = s->fifo_error ?: link_state.blocked ?: -EIO;
		goto unlock;
	}
	pos = s->rp;
	end = s->wp;
	base = scp->blocks[SCP_SENSOR_BLOCK].base;
	if (pos > FIFO_LIMIT || end > FIFO_LIMIT ||
	    pos % FIFO_RECORD || end % FIFO_RECORD ||
	    readl(base) != pos || readl(base + 8) != FIFO_LIMIT) {
		s->fifo_error = -EPROTO;
		ret = s->fifo_error;
		goto unlock;
	}
	span = end >= pos ? end - pos : FIFO_LIMIT - pos + end;
	num = span / FIFO_RECORD;
	if (num > 64) {
		s->fifo_error = -EOVERFLOW;
		ret = s->fifo_error;
		goto unlock;
	}
	spin_unlock_irqrestore(&reply_lock, flags);

	ret = -EAGAIN;
	/* Observe the data produced before the write-pointer interrupt. */
	mb();
	if (!discard) {
		for (i = 0; i < num; i++) {
			u8 record[FIFO_RECORD];

			if (pos == FIFO_LIMIT)
				pos = 0;
			memcpy_fromio(record, base + FIFO_HEADER + pos,
				      sizeof(record));
			pos += FIFO_RECORD;
			if (record[0] != sensor->handle || record[1])
				continue;
			if (!sensor_decode_data(sensor, record + 4, true)) {
				ret = 0;
				break;
			}
		}
	}
	spin_lock_irqsave(&reply_lock, flags);
	if (!stream_live(session)) {
		ret = -ESHUTDOWN;
	} else if (s->fifo_error || link_state.blocked) {
		ret = s->fifo_error ?: link_state.blocked;
	} else if (readl(base) != s->rp || readl(base + 8) != FIFO_LIMIT) {
		s->fifo_error = -EPROTO;
		ret = s->fifo_error;
	} else {
		if (s->rp != end) {
			/* Copy before allowing slot reuse. */
			mb();
			writel(end, base);
			s->rp = end;
		}
		if (discard)
			ret = 0;
	}
unlock:
	spin_unlock_irqrestore(&reply_lock, flags);
	mutex_unlock(&scp->tx_lock);
	return ret;
}

static int stream_wait(const struct sensor_link *session, struct sensor *sensor)
{
	struct stream_state *s = &link_state.stream;
	unsigned long until = jiffies + msecs_to_jiffies(PUSH_WAIT_MS);
	unsigned long flags, left;
	unsigned int i;

	for (i = 0; i < 8; i++) {
		unsigned long now;
		int ret;

		spin_lock_irqsave(&reply_lock, flags);
		if (!stream_live(session)) {
			spin_unlock_irqrestore(&reply_lock, flags);
			return -ESHUTDOWN;
		}
		if (!s->fifo_error && s->wp == s->rp) {
			reinit_completion(&push_arrived);
			spin_unlock_irqrestore(&reply_lock, flags);
			now = jiffies;
			if (time_after_eq(now, until))
				return -ETIMEDOUT;
			left = wait_for_completion_timeout(&push_arrived,
							   until - now);
			if (!left)
				return -ETIMEDOUT;
		} else {
			spin_unlock_irqrestore(&reply_lock, flags);
		}
		ret = stream_read_fifo(session, sensor, false);
		if (ret != -EAGAIN)
			return ret;
	}
	return -ENODATA;
}

/* Activate one sensor only after a complete disable/batch round trip.
 * No calibration, PLL change, sensor firmware replacement or reset.
 */
static int stream_capture(const struct sensor_link *session,
			  struct sensor *sensor)
{
	struct sensor_sample *sample = &sensor->sample;
	int ret, stop;

	ret = stream_configure(session);
	if (ret)
		return ret;
	ret = sensor_fetch(session, sensor, true);
	if (ret)
		return ret;
	sample->valid = false;
	sample->from_fifo = true;
	sample->stamp_state = NULL;
	sample->remote = 0;
	ret = stream_command(session, sensor->handle, false);
	if (ret)
		goto out;
	ret = stream_read_fifo(session, sensor, true);
	if (ret)
		goto out;
	ret = stream_command(session, sensor->handle, true);
	if (!ret)
		ret = stream_wait(session, sensor);
	stop = stream_stop(session);
	if (stop)
		ret = stop;
out:
	if (ret)
		sample->valid = false;
	else
		sample->iio_error = sensor_register(sensor, session->scp);
	sample->error = ret;
	return ret;
}
#endif
