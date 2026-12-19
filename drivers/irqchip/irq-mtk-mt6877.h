/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __IRQ_MTK_MT6877_H
#define __IRQ_MTK_MT6877_H

struct device_node;

bool __init mt6877_gic_prepare(struct device_node *node);
int __init mt6877_gic_register(void);
void __init mt6877_gic_cancel(void);

#endif
