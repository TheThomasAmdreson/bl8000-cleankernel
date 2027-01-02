/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_CCCI_HIF_H
#define BL8000_CCCI_HIF_H

#include <linux/clk.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/mt6877-md.h>
#include <linux/workqueue.h>
#include "ccci_hif_internal.h"

#if !defined(CONFIG_MACH_MT6877) || !defined(CCCI_PLATFORM_MT6877) || MD_GENERATION != 6297
#error "BL8000 HIF requires the MT6877 version of MD generation 6297"
#endif

#define BL_DMA_MASK	DMA_BIT_MASK(36)
#define BL_HIFS		(BIT(CCIF_HIF_ID) | BIT(DPMAIF_HIF_ID))
#define BL_PORTS	8

/* A bus address can be sent to the MD only after a successful DMA API
 * operation. Descriptor high fields are wider than the BL8000 bus.
 */
static inline bool bl_dma_range(dma_addr_t addr, size_t bytes)
{
	return bytes && addr <= BL_DMA_MASK && bytes - 1 <= BL_DMA_MASK - addr;
}

struct bl_hif_hw {
	struct platform_device *pdev;
	struct clk *clk[BL_PORTS];
	void __iomem *reg[4];
	void __iomem *side[3];
	struct regmap *infra;
	int irq[2];
	void *pending_wake[2];
	unsigned int clocks;
	bool bound;
};

extern struct ccci_hif_ops ccci_hif_ccif_ops;
extern struct ccci_hif_ops ccci_hif_dpmaif_ops;

int bl_ccif_prepare(struct bl_hif_hw *hw);
int bl_dpmaif_prepare(struct bl_hif_hw *hw);
int bl_hif_clocks(struct bl_hif_hw *hw, bool on);
int bl_hif_request_irq(int irq, irq_handler_t fn, void *data, const char *name);
void bl_hif_free_irq(struct bl_hif_hw *hw, unsigned int slot, void *data);
void bl_hif_fault(unsigned int id, int error);
bool bl_hif_running(unsigned int id);
int bl_hif_add(unsigned int id, void *controller, struct ccci_hif_ops *ops);
void bl_ccif_exception(unsigned int stage);
int bl_ccif_send_runtime(const void *data, unsigned int bytes);
void bl_dpmaif_traffic_stop(void);

#endif
