/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_N9_H
#define BL8000_N9_H

/* The country is the validated board value in Gen4m's big-endian
 * character order, never an Android region suffix or a command argument. */
u32 bl_n9_flags(u16 country, enum ENUM_BAND band, u8 number);
int bl_n9_submit(struct ADAPTER *ad, struct wiphy *w, u16 country,
		 const struct CMD_DOMAIN_ACTIVE_CHANNEL_LIST *active);

#endif
