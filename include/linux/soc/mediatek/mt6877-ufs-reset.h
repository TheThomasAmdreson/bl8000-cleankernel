/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6877_UFS_RESET_H
#define MT6877_UFS_RESET_H

#include <linux/of_address.h>
#include <linux/string.h>

/* One verified TI-style SET/CLR bank on MT6877. The offsets below are
 * only used to validate DT, never as direct MMIO destinations.
 */
static inline bool mt6877_ufs_reset_bank(struct device_node *child)
{
	static const u32 layout[] = {
		0x130, 15, 0x134, 15, 0, 0, 0x1c,
		0x140,  7, 0x144,  7, 0, 0, 0x1c,
		0x150, 21, 0x154, 21, 0, 0, 0x1c,
	};
	u32 actual[ARRAY_SIZE(layout)], cells;
	struct resource res;

	if (!IS_ENABLED(CONFIG_MACH_MT6877) || !child || !child->parent ||
	    !of_machine_is_compatible("mediatek,MT6877") ||
	    !of_device_is_compatible(child, "ti,syscon-reset") ||
	    !of_device_is_compatible(child->parent,
				     "mediatek,mt6877-infracfg_ao") ||
	    !of_device_is_available(child) ||
	    !of_device_is_available(child->parent) ||
	    of_address_to_resource(child->parent, 0, &res) ||
	    res.start != 0x10001000 || resource_size(&res) != 0x1000 ||
	    of_property_read_u32(child, "#reset-cells", &cells) ||
	    cells != 1 || of_property_count_u32_elems(child, "ti,reset-bits")
				!= ARRAY_SIZE(layout))
		return false;

	return !of_property_read_u32_array(child, "ti,reset-bits", actual,
					  ARRAY_SIZE(actual)) &&
	       !memcmp(actual, layout, sizeof(layout));
}

#endif
