/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_MRDUMP_H
#define __MT6877_MRDUMP_H

#include <linux/init.h>
#include <linux/io.h>
#include <linux/types.h>

struct pt_regs;

/* Reboot modes are distinct from the reboot-reason exception nibble. */
enum mrdump_mode {
	MRDUMP_OOPS = 1,
	MRDUMP_PANIC = 2,
	MRDUMP_WATCHDOG = 4,
	MRDUMP_MONITOR = 9,
};

#define MRDUMP_CBLOCK_ADDR	0x0011e000
#define MRDUMP_CBLOCK_SIZE	0x2000
#define MRDUMP_CTRL_BYTES	0x180
#define MRDUMP_REGS_BYTES	0x110
#define MRDUMP_REGS_SLOT	0x180
#define MRDUMP_CPU_LIMIT	8

#define MT6877_MINI_ADDR	0x48170000
#define MT6877_MINI_SIZE	0x10000

#ifdef CONFIG_MTK_AEE_IPANIC
bool __init mt6877_rr_has_mini_area(void);
#ifdef CONFIG_MTK_DFD_INTERNAL_DUMP
bool __init mt6877_rr_has_debug_area(void);
int __init mt6877_dfd_setup(void);
#endif
int __init mt6877_minirdump_init(void __iomem *ctrl, const u8 *symbols,
				  size_t symbols_size);
void mt6877_minirdump_record(const struct pt_regs *regs);
void mt6877_mrdump_fault(enum mrdump_mode reason, const struct pt_regs *regs);
#else
static inline void mt6877_mrdump_fault(enum mrdump_mode reason,
					const struct pt_regs *regs) {}
#endif

#endif
