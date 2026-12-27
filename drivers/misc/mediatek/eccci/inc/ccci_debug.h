/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2016 MediaTek Inc.
 */

#ifndef __CCCI_DEBUG_H__
#define __CCCI_DEBUG_H__

/* log tag defination */
#define CORE "cor"
#define BM "bfm"
#define FSM "fsm"
#define PORT "pot"
#define NET "net"
#define CHAR "chr"
#define IPC "ipc"
#define RPC "rpc"
#define SYS "sys"
#define SMEM "shm"
#define UDC "udc"
#define MISC "misc"

/* No Android private log, raw memory dump or subscriber payload in
 * printk. Only internal diagnostics, with the kernel rate limiter. */
#define CCCI_NORMAL_LOG(idx, tag, fmt, args...) \
	pr_debug_ratelimited("bl8000-md/" tag " " fmt, ##args)
#define CCCI_ERROR_LOG(idx, tag, fmt, args...) \
	pr_warn_ratelimited("bl8000-md/" tag " " fmt, ##args)
#endif
