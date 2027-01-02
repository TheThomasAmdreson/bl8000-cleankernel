// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2016 MediaTek Inc.
 * System RX=2/TX=3. BL8000 +919e10..919e40 and +8d9ebc.
 */
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/timekeeping.h>
#include "modem_sys.h"
#include "ccci_fsm_scp.h"
#include "bl8000-lk.h"
#include "../../../../power/supply/bl8000-power-internal.h"

/* Image +91a494, +91a7c8, +91a83c and +8cc958. The callback is
 * installed even without EINTs. Reject a different board topology. */
static int swtp_request(void)
{
	static const char *const keys[] = {
		"mediatek, swtp-eint", "mediatek, swtp1-eint", "mediatek, swtp2-eint",
		"mediatek, swtp3-eint", "mediatek, swtp4-eint",
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(keys); i++) {
		struct device_node *np = of_find_compatible_node(NULL, NULL, keys[i]);

		if (np) {
			of_node_put(np);
			return -ENODEV;
		}
	}
	return ccci_port_send_msg_to_md(MD_SYS1, CCCI_SYSTEM_TX,
					MD_SW_MD1_TX_POWER, 1, 0);
}

/* Only the two existing board responses may be requested after HS2.
 * Recheck live battery data / topology on every actual reply. */
int bl8000_md_system_reply(unsigned int request)
{
	struct bl8000_battery_reading bat;
	u64 now;
	int ret, i;

	if (request == MD_SW_MD1_TX_POWER_REQ)
		return swtp_request();
	if (request != MD_GET_BATTERY_INFO)
		return -EINVAL;
	for (i = 0; i < 5; i++) {
		ret = bl8000_battery_snapshot(&bat);
		if (ret != -EBUSY)
			break;
		usleep_range(10000, 20000);
	}
	if (ret)
		return ret;
	now = ktime_get_boot_ns();
	if (!bat.time_ns || bat.time_ns > now ||
	    now - bat.time_ns > 2 * NSEC_PER_SEC || bat.uv <= 0)
		return -ESTALE;
	return ccci_port_send_msg_to_md(MD_SYS1, CCCI_SYSTEM_TX,
		MD_GET_BATTERY_INFO, bat.uv / 1000, 1);
}

int bl8000_md_system(struct sk_buff *skb)
{
	const struct ccci_header *h = (const struct ccci_header *)skb->data;
	struct ccci_per_md *p;

	switch (h->data[1]) {
	case MD_WDT_MONITOR:
		return 0;
	case MD_SW_MD1_TX_POWER_REQ:
	case MD_GET_BATTERY_INFO:
		return bl8000_md_system_reply(h->data[1]);
	case MD_SIM_TYPE:
		p = ccci_get_per_md_data(MD_SYS1);
		if (!p)
			return -ENODEV;
		/* Opaque MD notification. Never use it as per-slot CPIN. */
		WRITE_ONCE(p->sim_type, h->reserved);
		return 0;
	case CCISM_SHM_INIT_ACK:
		if (!bl8000_md_scp_available() ||
		    ccci_fsm_get_md_state(0) != READY)
			return -EPROTO;
		return bl8000_md_scp_ack(h->reserved);
	default:
		/* Neither the five SWTP EINT nodes nor a SAR table selector
		 * were found on this board. Do not guess transmitter limits. */
		return -EOPNOTSUPP;
	}
}
