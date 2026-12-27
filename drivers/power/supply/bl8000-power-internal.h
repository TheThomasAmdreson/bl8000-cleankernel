/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_POWER_INTERNAL_H
#define _BL8000_POWER_INTERNAL_H

#include <linux/types.h>

struct mt6360_pmu;
struct mt6360_bc12;
struct i2c_client;

struct bl8000_battery_reading {
	int uv, ua, decic;
	u64 time_ns;
};

struct bl8000_input_reading {
	int vbus_uv, ibus_ua, die_c, online;
	u32 epoch;
};

#ifdef CONFIG_BL8000_POWER
int bl8000_battery_snapshot(struct bl8000_battery_reading *out);
int bl8000_input_snapshot(struct mt6360_pmu *pmu,
			   struct bl8000_input_reading *out);
int bl8000_input_epoch(struct mt6360_pmu *pmu);
struct i2c_client *bl8000_divider_lock(void);
void bl8000_divider_unlock(struct i2c_client *client);
void bl8000_power_register(struct mt6360_bc12 *bc);
void bl8000_power_unregister(struct mt6360_bc12 *bc);
int bl8000_power_suspend_ready(struct mt6360_bc12 *bc);
int bl8000_power_suspend_event(struct mt6360_bc12 *bc);
void bl8000_power_resume_event(struct mt6360_bc12 *bc);
void bl8000_power_cable_changed(struct mt6360_bc12 *bc);
#ifdef CONFIG_BL8000_POWER_LAB
int bl8000_power_service_wdt(struct mt6360_bc12 *bc);
#endif
#endif
#endif
