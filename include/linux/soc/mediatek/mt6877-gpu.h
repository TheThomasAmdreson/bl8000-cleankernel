/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_SOC_MEDIATEK_MT6877_GPU_H
#define __LINUX_SOC_MEDIATEK_MT6877_GPU_H

#include <linux/types.h>

/*
 * Contract between the BL8000 thermal/power owner and the GPU domain.
 * The owner publishes a snapshot after each complete 15-sensor LVTS pass.
 * All times are CLOCK_BOOTTIME nanoseconds. Never refresh a time on error.
 * No raw fuse, serial number, battery or calibration value is exported.
 */
#define BL_GPU_MAX_AGE_NS	500000000ULL
#define BL_GPU_FLOOR_KHZ	385000U
#define BL_GPU_BATT_CAP_KHZ	485000U
#define BL_GPU_TARGET_MC	75000
#define BL_GPU_MAX_OPPS		38

enum bl_gpu_thermal_reason {
	BL_TH_UNAVAILABLE,
	BL_TH_NORMAL,
	BL_TH_SENSOR,
	BL_TH_RANGE,
	BL_TH_STALE,
	BL_TH_UNBOUND,
	BL_TH_ADAPTIVE,
	BL_TH_WARM_START,
	BL_TH_STATIC,
	BL_TH_CPU_ERROR,
	BL_TH_CRITICAL,
	BL_TH_SLEEP,
};

struct bl8000_gpu_limits {
	u64 sample_ns;
	s32 gpu_mc;
	s32 hottest_mc;
	/* Zero means no active limit only when the corresponding flag is set. */
	u32 thermal_mw;
	u32 pbm_mw;
	/* Conservative upper bound across the enabled OPPs and temperature. */
	u32 leakage_mw;
	bool thermal_valid;
	bool pbm_valid;
	bool leakage_valid;
	bool battery_valid;
	bool low_battery;
	bool battery_oc;
	/* Assert on an unsafe supply, protection trip, shutdown or suspend. */
	bool inhibit;
	/* Snapshot metadata. CPU/GPU limits of zero mean no active cap. */
	enum bl_gpu_thermal_reason thermal_reason;
	u32 cpu_mw;
	int cpu_error;
	bool lbat_known;
	u8 lbat_level;
};

/*
 * Implemented by the cooling owner. Snapshot only, no sensor reads,
 * GPU callbacks or blocking locks. Return -EAGAIN if LVTS data is invalid.
 * Only fresh and valid, non-inhibited thermal state can admit GPU power.
 * Missing PBM, battery or leakage data restricts operation to the floor.
 * A finite budget without a leakage bound cannot be verified: reject it.
 */
int bl8000_gpu_get_limits(struct bl8000_gpu_limits *out);

/*
 * Implemented by GPU power management. Safe under the cooling lock:
 * queues reevaluation, never directly changes clocks or regulators.
 * Signal tightening, invalidation and withdrawal as well as recovery.
 */
void bl8000_gpu_limits_changed(void);

/* Snapshot of the validated power table. All indices descend in frequency.
 * Returns -ENODEV before the table exists. Dynamic values are for 100%
 * activity, before leakage. Report enabled only after full power-on.
 */
struct bl8000_gpu_load {
	u32 current_khz;
	u32 dynamic_mw;
	u32 minimum_mw;
	u32 maximum_mw;
	bool enabled;
};

int bl8000_gpu_load(struct bl8000_gpu_load *out);

/* One explicit, read-only inspection. No sample, calibration value,
 * register content or user command argument crosses this interface.
 */
struct bl_gpu_battery_state {
	int cache_error;
	bool high_irq_enabled;
	bool low_irq_enabled;
	bool thresholds_match;
};

#ifdef CONFIG_MT6359P_BL8000_BATTERY
struct device;
struct mt6359p_auxadc_bus;
int bl8000_gpu_battery_state(struct bl_gpu_battery_state *out);
int mt6359p_gpu_oc_state(struct device *pmic, struct mt6359p_auxadc_bus *bus,
			 struct bl_gpu_battery_state *out);
#endif

#endif
