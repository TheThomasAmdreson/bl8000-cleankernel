/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6360_PORT_PD_H
#define MT6360_PORT_PD_H

/*
 * A bounded, sink-only SOP transport. The controller is the ONLY owner of
 * the I2C alert and the PHY. No raw sysfs packets or user-set rail values.
 * Packet fields use the in-tree 4.19 USB PD definitions and the MT6360
 * framing at Image +b31744..b320a0. Only a verified PE5 APDO may be used.
 */
#define BL_PD_TX_IRQ	(TCPC_ALERT_TX_SUCCESS | TCPC_ALERT_TX_DISCARDED | \
			 TCPC_ALERT_TX_FAILED)
#define BL_PD_RX_IRQ	(TCPC_ALERT_RX_BUF_OVF | TCPC_ALERT_RX_HARD_RST | \
			 TCPC_ALERT_RX_STATUS)
#define BL_PD_IRQ	(BL_PD_TX_IRQ | BL_PD_RX_IRQ)
#define BL_PD_RESET	0x89
#define BL_MIN_MV	6800U
#define BL_MAX_MV	11000U
#define BL_MIN_APDO_MA	1000U
#define BL_MAX_MA	3000U

struct bl_pd_frame {
	u16 hdr;
	u8 bytes[PD_MAX_PAYLOAD * 4];
};

struct bl_pd_caps {
	u32 fixed_ma;
	u32 min_mv, max_mv, max_ma;
	u32 first_ma, low, high, rated;
	u32 pdo[PD_MAX_PAYLOAD];
	u8 nr, rev;
	u8 apdo, advertised;
	const char *cap;
};

struct bl_pd {
	struct bl_pd_caps caps;
	struct bl_pd_frame prev;
	u8 tx_id, rev;
	bool rx_seen, tx_busy, rx_on, cc2;
	bool contracted, pps, high, reset, probe, probe_ok, pending_pps;
	const char *deny;
	u32 session, tx_count, rx_count;
	u32 mv, ma, req_mv, req_ma;
	u32 ceiling_mv;
	u64 tx_deadline, keepalive, session_end;
};

static u64 bl_now(void)
{
	return div_u64(ktime_get_boot_ns(), NSEC_PER_MSEC);
}

/* +b3b1d8..b3b238. Unknown voltage or current is not a zero reading.
 * Reject temperature warnings and current-limit operation (DT force_cv).
 */
static int bl_pd_status(const struct bl_pd_frame *f, u32 *mv, u32 *ma,
			u8 *flags)
{
	const u8 *p = f->bytes;
	u16 ext = get_unaligned_le16(p);
	u16 voltage = get_unaligned_le16(p + 2);

	if (!(f->hdr & PD_HEADER_EXT_HDR) ||
	    pd_header_type(f->hdr) != PD_EXT_PPS_STATUS ||
	    pd_header_cnt(f->hdr) != 2 ||
	    /* The RDO doesn't advertise unchunked messages. With two
	     * objects only chunk zero and four bytes of data are valid.
	     */
	    ext != (PD_EXT_HDR_CHUNKED | 4) ||
	    p[6] || p[7])
		return -EBADMSG;
	if (!voltage || voltage == 0xffff || p[4] == 0xff)
		return -ENODATA;
	if (p[5] & ~BIT(1))
		return -ERANGE;
	*mv = voltage * 20U;
	*ma = p[4] * 50U;
	*flags = p[5];
	return 0;
}

/* Never reuse an APDO index across a new advertisement. The first PDO
 * must be fixed vSafe5V. Reject out-of-order and ambiguous PPS entries.
 */
static int bl_pd_source_caps(const struct bl_pd_frame *f,
			     struct bl_pd_caps *caps)
{
	unsigned int i, n = pd_header_cnt(f->hdr);
	struct bl_pd_caps pick = {};
	u32 first, prev = 0;
	bool augmented = false;

	if ((f->hdr & PD_HEADER_EXT_HDR) ||
	    pd_header_type(f->hdr) != PD_DATA_SOURCE_CAP ||
	    !n || n > ARRAY_SIZE(pick.pdo))
		return -EPROTO;
	first = get_unaligned_le32(f->bytes);
	if (pdo_type(first) != PDO_TYPE_FIXED ||
	    pdo_fixed_voltage(first) != VSAFE5V ||
	    pdo_max_current(first) < 500 || pdo_max_current(first) > 5000)
		return -EPROTO;
	pick.fixed_ma = 500;
	pick.first_ma = pdo_max_current(first);
	/* Only Source_Capabilities, never arbitrary messages or identities.
	 * Keep the partner's wire order separate from the board limits.
	 */
	pick.rev = pd_header_rev(f->hdr);
	pick.nr = n;
	pick.pdo[0] = first;
	pick.cap = n == 1 ? "fixed-only" : "no-pps";
	for (i = 1; i < n; i++) {
		u32 p = get_unaligned_le32(f->bytes + i * 4);
		u32 lo, hi, curr;

		pick.pdo[i] = p;
		if (pdo_type(p) != PDO_TYPE_APDO) {
			if (augmented)
				return -EPROTO;
			continue;
		}
		augmented = true;
		if (pd_header_rev(f->hdr) != PD_REV30 ||
		    pdo_apdo_type(p) != APDO_TYPE_PPS)
			continue;
		lo = pdo_pps_apdo_min_voltage(p);
		hi = pdo_pps_apdo_max_voltage(p);
		curr = pdo_pps_apdo_max_current(p);
		if (!lo || lo > hi || !curr || curr > 5000 ||
		    (p & (BIT(26) | BIT(25) | BIT(16) | BIT(7))) ||
		    (prev && hi < pdo_pps_apdo_max_voltage(prev)) || p == prev)
			return -EPROTO;
		prev = p;
		pick.advertised++;
		if (!pick.apdo && !pick.rated) {
			pick.low = lo;
			pick.high = hi;
			pick.rated = curr;
			if (p & BIT(27))
				pick.cap = "power-limited";
			else if (first & PDO_FIXED_DUAL_ROLE)
				pick.cap = "dual-role";
			else if (first & PDO_FIXED_USB_COMM)
				pick.cap = "usb-comm";
			else if (lo > VSAFE5V)
				pick.cap = "no-5v";
			else
				pick.cap = "range";
		}
		/* No power-limited APDO or unverified computer charging. */
		if ((p & BIT(27)) ||
		    (first & (PDO_FIXED_DUAL_ROLE | PDO_FIXED_USB_COMM)) ||
		    lo > VSAFE5V || hi < BL_MAX_MV || curr < BL_MIN_APDO_MA ||
		    min(curr, BL_MAX_MA) <= pick.max_ma)
			continue;
		pick.apdo = i + 1;
		pick.low = lo;
		pick.high = hi;
		pick.rated = curr;
		pick.cap = "candidate";
		pick.min_mv = BL_MIN_MV;
		pick.max_mv = BL_MAX_MV;
		pick.max_ma = min(curr, BL_MAX_MA);
	}
	*caps = pick;
	return 0;
}

static int bl_pd_rdo(const struct bl_pd_caps *caps, bool pps, u32 mv,
		     u32 ma, u32 *rdo)
{
	if (!pps) {
		if (mv != VSAFE5V || ma != caps->fixed_ma || ma != 500)
			return -ERANGE;
		*rdo = RDO_FIXED(1, ma, ma, RDO_NO_SUSPEND);
		return 0;
	}

	if (caps->apdo < 2 || caps->apdo > PD_MAX_PAYLOAD ||
	    !caps->low || caps->low > VSAFE5V || caps->high < BL_MAX_MV ||
	    ma < BL_MIN_APDO_MA || ma > BL_MAX_MA || ma > caps->max_ma ||
	    mv % RDO_PROG_VOLT_MV_STEP || ma % RDO_PROG_CURR_MA_STEP)
		return -ERANGE;
	/* Only one point below the PE5 range. This is a source-status
	 * probe at 5 V, never permission for the divider to turn on.
	 */
	if (mv == VSAFE5V) {
		if (ma != BL_MIN_APDO_MA)
			return -ERANGE;
	} else if (mv < BL_MIN_MV || mv > BL_MAX_MV ||
		   mv < caps->min_mv || mv > caps->max_mv) {
		return -ERANGE;
	}
	*rdo = RDO_PROG((u32)caps->apdo, mv, ma, RDO_NO_SUSPEND);
	return 0;
}

/* No blind replay when the transport lost a write acknowledgment.
 * Only W1C and TRANSMIT are allowed here. Repeating RX_STATUS can release
 * a second, unread receive buffer. Latching a new TX twice is unsafe.
 */
static int bl_strobe(struct mt6360_tcpc *chip, u8 reg, u16 val)
{
	u8 buf[2];
	int ret;

	__pm_stay_awake(chip->io_ws);
	down(&chip->suspend_lock);
	if (reg == TCPC_ALERT) {
		put_unaligned_le16(val, buf);
		ret = i2c_smbus_write_i2c_block_data(chip->client, reg, 2, buf);
	} else if (reg == TCPC_TRANSMIT) {
		ret = i2c_smbus_write_byte_data(chip->client, reg, val);
	} else {
		ret = -EINVAL;
	}
	up(&chip->suspend_lock);
	__pm_relax(chip->io_ws);
	return ret;
}

static int bl_write_verify(struct mt6360_tcpc *chip, u8 reg, u8 value)
{
	int ret = mt6360_write8(chip, reg, value);

	if (ret)
		return ret;
	ret = mt6360_read8(chip, reg);
	return ret < 0 ? ret : ret == value ? 0 : -EIO;
}

static int bl_alert_mask(struct mt6360_tcpc *chip, bool pd)
{
	u16 mask = MT6360_SINK_ALERT_MASK | (pd ? BL_PD_IRQ : 0);
	int ret = mt6360_write16(chip, TCPC_ALERT_MASK, mask);

	if (ret)
		return ret;
	ret = mt6360_read16(chip, TCPC_ALERT_MASK);
	return ret < 0 ? ret : ret == mask ? 0 : -EIO;
}

static int bl_pd_enable(struct mt6360_tcpc *chip, struct bl_pd *pd)
{
	int ret;

	/* +b31760..b3179c: GoodCRC header revision is always 2.0 here.
	 * Outgoing SOP messages use the negotiated spec revision.
	 */
	pd->rx_on = true;
	ret = bl_write_verify(chip, TCPC_MSG_HDR_INFO,
			      PD_REV20 << TCPC_MSG_HDR_INFO_REV_SHIFT);
	if (!ret)
		ret = bl_write_verify(chip, MT6360_CLK_CTRL1, 0xca);
	if (!ret)
		ret = bl_write_verify(chip, MT6360_CLK_CTRL2, 0x54);
	if (!ret)
		ret = bl_strobe(chip, TCPC_ALERT, BL_PD_IRQ);
	if (!ret)
		ret = bl_alert_mask(chip, true);
	if (!ret)
		ret = bl_write_verify(chip, TCPC_RX_DETECT,
				      TCPC_RX_DETECT_SOP |
				      TCPC_RX_DETECT_HARD_RESET);
	return ret;
}

static int bl_pd_disable(struct mt6360_tcpc *chip, struct bl_pd *pd)
{
	int ret, err;

	if (!pd->rx_on)
		return 0;

	/* +b318bc..b31908, +b31ad4..b31bd8 and +b31edc..b32044.
	 * Best effort on every step, report the first failure. The protocol
	 * reset must be released even after a lost write acknowledgment.
	 */
	ret = bl_alert_mask(chip, false);
	err = bl_write_verify(chip, TCPC_RX_DETECT, 0);
	ret = ret ?: err;
	err = mt6360_update(chip, BL_PD_RESET, BIT(1), 0);
	ret = ret ?: err;
	usleep_range(1000, 1200);
	err = mt6360_update(chip, BL_PD_RESET, BIT(1), BIT(1));
	ret = ret ?: err;
	err = bl_strobe(chip, TCPC_ALERT, BL_PD_RX_IRQ);
	ret = ret ?: err;
	err = bl_strobe(chip, TCPC_ALERT, BL_PD_RX_IRQ);
	ret = ret ?: err;
	err = bl_write_verify(chip, MT6360_CLK_CTRL1, 0x88);
	ret = ret ?: err;
	err = bl_write_verify(chip, MT6360_CLK_CTRL2, 0x10);
	ret = ret ?: err;
	if (!ret) {
		pd->rx_on = false;
		pd->tx_busy = false;
	}
	return ret;
}

/* Copy header before the optional payload. Only SOP messages, no cable
 * packets. Alert release is performed by the caller after this copy.
 */
static int bl_pd_read(struct mt6360_tcpc *chip, struct bl_pd_frame *f)
{
	u8 pre[4];
	int ret = mt6360_read_device(chip, TCPC_RX_BYTE_CNT, pre, sizeof(pre));
	unsigned int bytes;

	if (ret)
		return ret;
	f->hdr = get_unaligned_le16(pre + 2);
	bytes = pd_header_cnt(f->hdr) * 4;
	if (pre[1] || pre[0] != bytes + 3 || bytes > sizeof(f->bytes))
		return -EBADMSG;
	if (!(f->hdr & PD_HEADER_PWR_ROLE) || !(f->hdr & PD_HEADER_DATA_ROLE) ||
	    pd_header_rev(f->hdr) < PD_REV20 ||
	    pd_header_rev(f->hdr) > PD_REV30)
		return -EPROTO;
	if (!bytes)
		return 0;
	return mt6360_read_device(chip, TCPC_RX_DATA, f->bytes, bytes);
}

/* A PMU decision can involve I2C transactions. Resample the same live
 * physical attachment after it, without waiting for another IRQ pass.
 */
static int bl_pd_check_peer(struct mt6360_tcpc *chip, struct bl_pd *pd,
			    bool tx_ok)
{
	struct mt6877_cc_sample cc = {};
	int ret, role;

	ret = mt6360_sample_cc(chip, &cc, &role);
	mt6360_cache_cc(chip, &cc, ret);
	if (ret)
		return ret;
	if (!cc.sink || !cc.vbus || cc.vsafe0v || cc.toggling ||
	    (u32)role != (MT6360_RD_BOTH |
			  (chip->rp_level << TCPC_ROLE_CTRL_RP_VAL_SHIFT)) ||
	    !!cc.cc1 != !pd->cc2 || !!cc.cc2 != pd->cc2 ||
	    (tx_ok && (pd->cc2 ? cc.cc2 : cc.cc1) != 3))
		return -ENOLINK;
	ret = mt6360_read16(chip, TCPC_ALERT);
	if (ret < 0 || (ret & (MT6360_SINK_ALERT_MASK | BL_PD_IRQ)))
		return ret < 0 ? ret : -ENOLINK;
	return 0;
}

static int bl_pd_transmit(struct mt6360_tcpc *chip, struct bl_pd *pd,
			   u8 type, const u32 *object)
{
	u8 tx[7];
	u8 rev = pd->rev;
	u64 before = bl_now();
	int ret;

	if (pd->tx_busy || !pd->rx_on || rev < PD_REV20 || rev > PD_REV30)
		return -EPROTO;
	tx[0] = object ? 6 : 2;
	put_unaligned_le16(PD_HEADER(type, TYPEC_SINK, TYPEC_DEVICE, rev,
				      pd->tx_id, !!object, false), tx + 1);
	if (object)
		put_unaligned_le32(*object, tx + 3);
	ret = mt6360_write_device(chip, TCPC_TX_BYTE_CNT, tx, tx[0] + 1);
	if (ret)
		return ret;
	if (!READ_ONCE(chip->ready) || before >= pd->session_end ||
	    bl_now() - before >= PD_T_TCPC_TX_TIMEOUT)
		return -ETIMEDOUT;
	if (object && type == PD_DATA_REQUEST && rdo_index(*object) == 1) {
		if (!pd->session || pd->pending_pps || pd->req_mv != VSAFE5V ||
		    pd->ceiling_mv < VSAFE5V || pd->req_ma != 500 ||
		    *object != RDO_FIXED(1, 500, 500, RDO_NO_SUSPEND))
			return -EACCES;
		ret = bl_pd_check_peer(chip, pd, pd->contracted);
		if (ret)
			return ret;
		if (bl_now() - before >= PD_T_SENDER_RESPONSE)
			return -ETIMEDOUT;
	} else if (object && type == PD_DATA_REQUEST) {

		/* One last check after writing the inert TX FIFO. The PMU
		 * validates the lease, fresh SOC and the exact operating
		 * point, including refreshes of an unchanged contract.
		 */
		if (!READ_ONCE(chip->ready) || !pd->session ||
		    pd->req_mv > pd->ceiling_mv ||
		    !pd->pending_pps || !pd->contracted ||
		    pd->caps.apdo != rdo_index(*object) ||
		    *object != RDO_PROG((u32)pd->caps.apdo, pd->req_mv,
					pd->req_ma, RDO_NO_SUSPEND))
			return -EACCES;
		if (pd->req_mv == VSAFE5V) {
			if (pd->req_ma != BL_MIN_APDO_MA ||
			    pd->probe || pd->probe_ok || pd->pps ||
			    !bl8000_sink_pps_probe_ready(pd->session)) {
				pd->deny = "probe-pmu";
				return -EACCES;
			}
		} else {
			if (!pd->probe_ok || pd->probe ||
			    !bl8000_sink_pps_ready(pd->session,
						   pd->req_mv, pd->req_ma)) {
				pd->deny = "pps-pmu";
				return -EACCES;
			}
		}
		ret = bl_pd_check_peer(chip, pd, true);
		if (ret)
			return ret;
		if (!READ_ONCE(chip->ready) || bl_now() >= pd->session_end ||
		    bl_now() - before >= PD_T_TCPC_TX_TIMEOUT)
			return -ETIMEDOUT;
		/* A lost TX acknowledgment requires rollback too. */
		pd->probe = pd->req_mv == VSAFE5V;
		pd->high = !pd->probe;
	}
	if (!READ_ONCE(chip->ready) || bl_now() >= pd->session_end)
		return -ETIMEDOUT;
	ret = bl_strobe(chip, TCPC_TRANSMIT, (rev == PD_REV30 ? 2 : 3) <<
			TCPC_TRANSMIT_RETRY_SHIFT);
	if (ret)
		return ret;
	pd->tx_count++;
	pd->tx_busy = true;
	pd->tx_deadline = bl_now() + PD_T_TCPC_TX_TIMEOUT;
	return 0;
}

static int bl_pd_tx_done(struct bl_pd *pd, int alert)
{
	if (!(alert & BL_PD_TX_IRQ))
		return 0;
	if (!pd->tx_busy || (alert & BL_PD_TX_IRQ) != TCPC_ALERT_TX_SUCCESS)
		return -EIO;
	pd->tx_busy = false;
	pd->tx_id = (pd->tx_id + 1) & PD_HEADER_ID_MASK;
	return 0;
}

/* Suppress a repeated message only if all bytes match. Reject a skipped
 * transaction instead of accepting an out-of-order PS_RDY.
 */
static int bl_pd_order(struct bl_pd *pd, const struct bl_pd_frame *f)
{
	u8 id = pd_header_msgid(f->hdr);
	u8 prev = pd_header_msgid(pd->prev.hdr);

	if (pd->rev && pd->rev != pd_header_rev(f->hdr))
		return -EPROTO;
	if (pd->rx_seen) {
		if (prev == id) {
			if (pd->prev.hdr != f->hdr ||
			    memcmp(pd->prev.bytes, f->bytes,
				   pd_header_cnt(f->hdr) * 4))
				return -EPROTO;
			return 0;
		}
		if (id != ((prev + 1) & PD_HEADER_ID_MASK))
			return -EPROTO;
	}
	pd->rev = pd_header_rev(f->hdr);
	pd->prev = *f;
	pd->rx_seen = true;
	pd->rx_count++;
	return 1;
}
#endif /* MT6360_PORT_PD_H */
