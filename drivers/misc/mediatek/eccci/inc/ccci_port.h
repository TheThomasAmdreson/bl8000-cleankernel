/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2016 MediaTek Inc.
 */

#ifndef __CCCI_PORT_H__
#define __CCCI_PORT_H__

void ccci_port_md_status_notify(int md_id, unsigned int state);
void ccci_port_queue_status_notify(int md_id, int hif, int queue, int dir,
				   unsigned int state);
int ccci_port_recv_skb(int md_id, int hif, struct sk_buff *skb,
		       unsigned int type);
int ccci_port_send_msg_to_md(int md_id, int channel, unsigned int message,
			      unsigned int reserved, int blocking);
#endif
