// SPDX-License-Identifier: GPL-2.0
/* BL8000-specific bridge for the verified Valhall Job Manager DDK. */

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>

#include <mali_kbase.h>
#include <backend/gpu/mali_kbase_pm_internal.h>
#include <uapi/gpu/arm/midgard/mali_kbase_ioctl.h>
#include "bl-gpu.h"
#include "bl-jm.h"

static struct kbase_device *device_jm;
static struct kbasep_pm_metrics previous;

int bl_jm_validate(struct platform_device *pdev)
{
	static const char * const names[] = { "GPU", "MMU", "JOB", "EVENT", "PWR" };
	struct device_node *node;
	struct resource *res;
	unsigned int i;
	u32 irq[15];
	bool valid;

	if (!bl_gpu_online_hw() || device_jm)
		return -EBUSY;
	node = of_find_node_by_path("/mali@13000000");
	valid = node && node == pdev->dev.of_node &&
		of_device_is_available(node) &&
		of_device_is_compatible(node, "mediatek,mali") &&
		of_device_is_compatible(node, "arm,mali-valhall") &&
		of_property_count_strings(node, "interrupt-names") == 5 &&
		of_property_count_u32_elems(node, "interrupts") == ARRAY_SIZE(irq) &&
		!of_property_read_u32_array(node, "interrupts", irq, ARRAY_SIZE(irq));
	of_node_put(node);
	if (!valid)
		return -ENODEV;
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x13000000 || resource_size(res) != SZ_16K)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		if (of_property_match_string(pdev->dev.of_node,
					     "interrupt-names", names[i]) != i ||
		    irq[3 * i] || irq[3 * i + 1] != 453 + i || irq[3 * i + 2] != 4)
			return -EINVAL;
	}
	for (i = 0; i < 3; i++) {
		res = platform_get_resource(pdev, IORESOURCE_IRQ, i);
		if (!res || !res->start || !res->name || strcmp(res->name, names[i]))
			return -ENXIO;
	}
	return 0;
}

/* All users of this pointer are serialized by the board owner. */
void bl_jm_set_device(struct kbase_device *kbdev)
{
	device_jm = kbdev;
	memset(&previous, 0, sizeof(previous));
}

int bl_gpu_jm_load(void)
{
	struct kbasep_pm_metrics diff;
	u64 total;

	if (!device_jm)
		return -ENODEV;
	kbase_pm_get_dvfs_metrics(device_jm, &previous, &diff);
	total = (u64)diff.time_busy + diff.time_idle;
	if (!total)
		return -EAGAIN;
	return div64_u64((u64)diff.time_busy * 100, total);
}

void bl_gpu_jm_wake(void)
{
	struct kbase_device *kbdev = device_jm;
	struct kbase_context *kctx;

	if (!kbdev)
		return;
	mutex_lock(&kbdev->kctx_list_lock);
	list_for_each_entry(kctx, &kbdev->kctx_list, kctx_list_link)
		wake_up_interruptible_all(&kctx->event_queue);
	mutex_unlock(&kbdev->kctx_list_lock);
}

bool bl_jm_authorized(void)
{
	return bl_gpu_permitted() &&
	       uid_eq(current_euid(), GLOBAL_ROOT_UID) && capable(CAP_SYS_ADMIN);
}

/* Only DDK rendering, buffer and explicit fence interfaces. No direct
 * hardware access, tuning, trace acquisition or profiling handles.
 */
bool bl_jm_render_ioctl(unsigned int cmd)
{
	switch (cmd) {
	case KBASE_IOCTL_VERSION_CHECK:
	case KBASE_IOCTL_VERSION_CHECK_RESERVED:
	case KBASE_IOCTL_SET_FLAGS:
	case KBASE_IOCTL_JOB_SUBMIT:
	case KBASE_IOCTL_GET_GPUPROPS:
	case KBASE_IOCTL_POST_TERM:
	case KBASE_IOCTL_MEM_ALLOC:
	case KBASE_IOCTL_MEM_QUERY:
	case KBASE_IOCTL_MEM_FREE:
	case KBASE_IOCTL_DISJOINT_QUERY:
	case KBASE_IOCTL_GET_DDK_VERSION:
	case KBASE_IOCTL_MEM_JIT_INIT_10_2:
	case KBASE_IOCTL_MEM_JIT_INIT_11_5:
	case KBASE_IOCTL_MEM_JIT_INIT:
	case KBASE_IOCTL_MEM_EXEC_INIT:
	case KBASE_IOCTL_MEM_SYNC:
	case KBASE_IOCTL_MEM_FIND_CPU_OFFSET:
	case KBASE_IOCTL_MEM_FIND_GPU_START_AND_OFFSET:
	case KBASE_IOCTL_GET_CONTEXT_ID:
	case KBASE_IOCTL_MEM_COMMIT:
	case KBASE_IOCTL_MEM_ALIAS:
	case KBASE_IOCTL_MEM_IMPORT:
	case KBASE_IOCTL_MEM_FLAGS_CHANGE:
	case KBASE_IOCTL_STREAM_CREATE:
	case KBASE_IOCTL_FENCE_VALIDATE:
	case KBASE_IOCTL_SOFT_EVENT_UPDATE:
	case KBASE_IOCTL_STICKY_RESOURCE_MAP:
	case KBASE_IOCTL_STICKY_RESOURCE_UNMAP:
	case KBASE_IOCTL_GET_CPU_GPU_TIMEINFO:
	case KBASE_IOCTL_CONTEXT_PRIORITY_CHECK:
	case KBASE_IOCTL_SET_LIMITED_CORE_COUNT:
		return true;
	default:
		return false;
	}
}
