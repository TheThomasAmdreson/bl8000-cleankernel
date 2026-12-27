/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __EXT4_BL8000_NV_H
#define __EXT4_BL8000_NV_H
#ifdef CONFIG_BL8000_NVDATA_RO
extern struct file_system_type bl8000_nv_type;
int bl8000_nv_fill_super(struct super_block *sb);
#endif
#endif
