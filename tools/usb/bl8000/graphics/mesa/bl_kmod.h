/* SPDX-License-Identifier: MIT */
#pragma once
#include "pan_kmod.h"
#include "bl_jm.h"

struct drm_panfrost_submit;
extern const struct pan_kmod_ops bl_kmod_ops;

static inline bool
bl_is_jm(const struct pan_kmod_dev *dev)
{
   return dev && dev->ops == &bl_kmod_ops;
}
void *bl_kmod_cpu(struct pan_kmod_bo *bo);
uint32_t bl_kmod_gem(const struct pan_kmod_bo *bo);
int bl_kmod_export(const struct pan_kmod_bo *bo);
int bl_kmod_submit(struct pan_kmod_dev *dev, const struct drm_panfrost_submit *job,
                   bool tiler);
