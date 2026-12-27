/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __BL_GPU_JM_H
#define __BL_GPU_JM_H

#include <linux/types.h>

struct platform_device;
struct kbase_device;

int bl_jm_validate(struct platform_device *pdev);
void bl_jm_set_device(struct kbase_device *kbdev);
bool bl_jm_authorized(void);
bool bl_jm_render_ioctl(unsigned int cmd);

#endif
