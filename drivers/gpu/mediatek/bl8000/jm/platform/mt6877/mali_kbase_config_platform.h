/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __BL8000_KBASE_PLATFORM_H
#define __BL8000_KBASE_PLATFORM_H

/*
 * The board owner holds the hardware continuously from synchronous
 * registration through device teardown. The JM backend still controls
 * shaders, tiler and L2. POWER_MANAGEMENT_CALLBACKS are optional in kbase
 * and their power_on return value reports a lost context, not an errno.
 */
#define POWER_MANAGEMENT_CALLBACKS	NULL
#define PLATFORM_FUNCS			NULL

#endif
