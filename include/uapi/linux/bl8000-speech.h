/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_BL8000_SPEECH_H
#define _UAPI_LINUX_BL8000_SPEECH_H
#include <linux/ioctl.h>
#include <linux/types.h>

/* Exclusive MD1 speech control. No SMEM address, mmap or sample API. */
struct bl_voice_status {
	__u32 epoch;
	__u32 ap_ready;
	__u32 md_ready;
	__u32 md_version;
	__u32 usip_size;
	__u32 raw_size;
	__u32 max_payload;
	__u32 flags;
};

struct bl_voice_params {
	__u32 epoch;
	__u32 bytes;
	__u32 offset;   /* zero on entry, relative to the AP parameter area */
	__u32 reserved;
	__aligned_u64 data;
};

#define BL_VOICE_STATUS     _IOR(0xb8, 0x71, struct bl_voice_status)
#define BL_VOICE_INITIALIZE _IOR(0xb8, 0x72, struct bl_voice_status)
#define BL_VOICE_PARAMS     _IOWR(0xb8, 0x73, struct bl_voice_params)
#endif
