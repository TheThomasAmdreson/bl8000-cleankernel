/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __BL8000_GPU_PRIVATE_H
#define __BL8000_GPU_PRIVATE_H

#include <linux/clk.h>
#include <linux/device.h>
#include <linux/regulator/consumer.h>
#include <linux/soc/mediatek/mt6877-gpu.h>
#include <linux/spinlock.h>

#define BL_GPU_FLOOR_IDX	(BL_GPU_MAX_OPPS - 1)
#define BL_GPU_SHADERS		0x00050005U

struct bl_gpu_opp {
	u32 khz;
	u32 core_uv;
	u32 sram_uv;
	u32 divider;
	u32 aging_uv;
};

struct bl_gpu_policy {
	const struct bl_gpu_opp *opp;
	unsigned int table_id;
	unsigned int top;
	/* Paired boot rails cannot raise VGPU above their entry voltage. */
	unsigned int rail_top;
	unsigned int prev_util;
	u64 valid_until;
};

enum bl_gpu_clk {
	BL_MUX, BL_MAIN, BL_SUB, BL_PLL4, BL_GATE, BL_PG0, BL_PG1, BL_PG2,
	BL_PG3, BL_PG4, BL_PG5, BL_NR_CLK
};

struct bl_gpu_hw {
	struct device *dev;
	/* Owned by owner_lock. Keep the last power-up step across unwind. */
	const char *power_step;
	const char *rail_entry;
	const char *rail_return;
	const struct bl_gpu_opp *paired;
	unsigned int pair_start, pair_at, pair_next;
	bool pair_written, rail_fault;
	struct clk *clk[BL_NR_CLK];
	struct clk *old_parent;
	struct clk *sub_mux;
	struct clk *old_sub;
	struct clk *park_26m;
	struct regulator *core;
	struct regulator *sram;
	struct notifier_block core_nb;
	struct notifier_block sram_nb;
	void __iomem *top;
	void __iomem *pll;
	void __iomem *mfg;
	void __iomem *spm;
	void __iomem *infra;
	spinlock_t parking;
	u32 old_pcw;
	u32 old_sel;
	u32 old_cg[4];
	u32 idle_query;
	u32 idle_sel;
	unsigned int old_core_uv;
	unsigned int old_sram_uv;
	unsigned int nr_pg;
	unsigned int idx;
	unsigned long clocks;
	bool core_on;
	bool sram_on;
	bool core_notify;
	bool sram_notify;
	bool vote_core;
	bool vote_sram;
	bool saved_cg;
	bool saved_idle;
	bool have_pcw;
	bool rates_owned;
	bool parent_saved;
	bool fault;
};

int bl_gpu_policy_init(struct bl_gpu_policy *policy);
u32 bl_gpu_dynamic_mw(const struct bl_gpu_opp *opp);
int bl_gpu_limit(struct bl_gpu_policy *policy, bool dynamic, unsigned int *cap);
int bl_gpu_next(struct bl_gpu_policy *policy, int old, int load, int cap);
int bl_gpu_resources(struct bl_gpu_hw *hw, struct device *dev);
int bl_gpu_power_up(struct bl_gpu_hw *hw, struct bl_gpu_policy *policy);
int bl_gpu_restore_permit(void);
void bl_gpu_rail_fault(void);
int bl_gpu_power_down(struct bl_gpu_hw *hw);
int bl_gpu_change(struct bl_gpu_hw *hw, const struct bl_gpu_opp *table,
		  unsigned int idx);
int bl_gpu_health(struct bl_gpu_hw *hw, const struct bl_gpu_opp *opp);
void bl_gpu_park_lock(struct bl_gpu_hw *hw, unsigned long *flags);
void bl_gpu_park_unlock(struct bl_gpu_hw *hw, unsigned long *flags);
int bl_gpu_park(struct bl_gpu_hw *hw, int source);

/* Built-in JM bridge, never exported to other modules. */
#ifdef CONFIG_BL8000_GPU_JM
int bl_gpu_jm_attach(void);
void bl_gpu_jm_detach(void);
void bl_gpu_jm_wake(void);
int bl_gpu_jm_load(void);
#endif

struct bl_gpu_hw *bl_gpu_online_hw(void);
bool bl_gpu_permitted(void);
u32 bl_gpu_max_khz(void);
int bl_gpu_check_raise(unsigned int idx);
int bl_gpu_user_get(void);
void bl_gpu_user_put(void);
void bl_gpu_fault(void);
void bl_gpu_wa_fault(int error);

#endif
