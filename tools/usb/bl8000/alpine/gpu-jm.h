/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_ALPINE_GPU_JM_H
#define BL8000_ALPINE_GPU_JM_H

#include <sys/ioctl.h>

/* musl defines its own ioctl encoders. Let the included Linux UAPI
 * provide the encoders in this translation unit without redefinitions.
 */
#if defined(_IOC) && !defined(_IOC_TYPECHECK)
#undef _IOC
#undef _IO
#undef _IOR
#undef _IOW
#undef _IOWR
#endif
#if defined(__GLIBC__)
#define JM_REQUEST(cmd) ((unsigned long)(cmd))
#else
/* Linux musl declares ioctl(int, int, ...). Keep all 32 request bits. */
#define JM_REQUEST(cmd) ((int)(unsigned int)(cmd))
#endif

#define MALI_USE_CSF 0
#include "../../../../drivers/gpu/mediatek/bl8000/jm/include/uapi/gpu/arm/midgard/mali_kbase_ioctl.h"

int gpu_frame_context(const char **step);

#endif
