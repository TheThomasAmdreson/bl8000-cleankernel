/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2019 MediaTek Inc.
 * MD1 platform ABI adapted from ruby GPL ECCCI mt6853 for BL8000.
 */

#ifndef __MD_SYS1_PLATFORM_H__
#define __MD_SYS1_PLATFORM_H__

#include <linux/platform_device.h>
#include "ccci_platform.h"
#include "ccif_hif_platform.h"

struct ccci_dev_cfg;
struct mt6877_md_power;

struct md_pll_reg {
	void __iomem *md_top_clkSW;

	void __iomem *md_boot_stats_select;
	void __iomem *md_boot_stats;
};

struct ccci_plat_ops {
	void (*init)(struct ccci_modem *md);
	void (*md_dump_reg)(unsigned int md_index);
	void (*cldma_hw_rst)(unsigned char md_id);
	void (*set_clk_cg)(struct ccci_modem *md, unsigned int on);
	int (*remap_md_reg)(struct ccci_modem *md);
	void (*lock_cldma_clock_src)(int locked);
	void (*lock_modem_clock_src)(int locked);
	void (*dump_md_bootup_status)(struct ccci_modem *md);
	void (*get_md_bootup_status)(
		struct ccci_modem *md, unsigned int *buff, int length);
	void (*debug_reg)(struct ccci_modem *md);
	int (*pccif_send)(struct ccci_modem *md, int channel_id);
	void (*check_emi_state)(struct ccci_modem *md, int polling);
	int (*soft_power_off)(struct ccci_modem *md, unsigned int mode);
	int (*soft_power_on)(struct ccci_modem *md, unsigned int mode);
	int (*start_platform)(struct ccci_modem *md);
	int (*power_on)(struct ccci_modem *md);
	int (*let_md_go)(struct ccci_modem *md);
	int (*power_off)(struct ccci_modem *md, unsigned int timeout);
	int (*vcore_config)(unsigned int md_id, unsigned int hold_req);
};

struct md_hw_info {
	/* HW info - Register Address */
	unsigned long md_rgu_base;
	void __iomem *ap_topclkgen_base;
	unsigned long md_boot_slave_Vector;
	unsigned long md_boot_slave_Key;
	unsigned long md_boot_slave_En;
	unsigned long ap_ccif_base;
	unsigned long md_ccif_base;
	unsigned int sram_size;
	void __iomem *md_ccif4_base;
	void __iomem *md_ccif5_base;
	unsigned long spm_sleep_base;

	/* HW info - Interrupt ID */
	unsigned int ap_ccif_irq0_id;
	unsigned int ap_ccif_irq1_id;
	unsigned int md_wdt_irq_id;
	unsigned int ap2md_bus_timeout_irq_id;
	void __iomem *md_pcore_pccif_base;

	/* HW info - Interrupt flags */
	unsigned long ap_ccif_irq0_flags;
	unsigned long ap_ccif_irq1_flags;
	unsigned long md_wdt_irq_flags;
	void *hif_hw_info;

	/* HW info - plat function ops pointer */
	struct ccci_plat_ops *plat_ptr;
	/* HW info - plat value */
	struct ccci_plat_val *plat_val;
	unsigned int md_gen;
	struct mt6877_md_power *power;
};

int md_cd_get_modem_hw_info(struct platform_device *pdev,
			    struct ccci_dev_cfg *cfg, struct md_hw_info *hw);
int ccci_modem_remove(struct platform_device *dev);
void ccci_modem_shutdown(struct platform_device *dev);
int ccci_modem_suspend(struct platform_device *dev, pm_message_t state);
int ccci_modem_resume(struct platform_device *dev);
int ccci_modem_pm_suspend(struct device *dev);
int ccci_modem_pm_resume(struct device *dev);
int ccci_modem_pm_restore_noirq(struct device *dev);
void ccci_modem_restore_reg(struct ccci_modem *md);
int ccci_modem_plt_suspend(struct ccci_modem *md);
void ccci_modem_plt_resume(struct ccci_modem *md);
int ccci_modem_suspend_noirq(struct device *dev);
int ccci_modem_resume_noirq(struct device *dev);
bool mt6877_md_power_active(struct ccci_modem *md);
int mt6877_md_power_error(struct ccci_modem *md);
void mt6877_md_power_begin(struct ccci_modem *md);
int mt6877_md_power_report(struct ccci_modem *md, const char *path,
			    char *buf, size_t size);
/* Process context. The MD owner serializes HS1 against physical stop. */
int bl8000_md_dbm_init(struct ccci_modem *md);
int mt6877_md_runtime_ready(struct ccci_modem *md);

#endif
