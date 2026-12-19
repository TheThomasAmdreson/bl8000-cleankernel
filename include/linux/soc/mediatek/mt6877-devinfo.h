/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_DEVINFO_H
#define __MT6877_DEVINFO_H

#include <linux/types.h>

/* BL8000 Image uses word indices. Invalid indices return ~0U. */
u32 devinfo_get_size(void);
u32 devinfo_ready(void);
u32 get_devinfo_with_index(unsigned int index);

#endif
