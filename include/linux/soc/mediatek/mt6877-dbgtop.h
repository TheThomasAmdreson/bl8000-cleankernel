/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_DBGTOP_H
#define __MT6877_DBGTOP_H

#include <linux/init.h>
#include <linux/types.h>

int mtk_dbgtop_dram_reserved(bool enable);
int __init mt6877_dbgtop_enable_dfd(void);

#endif
