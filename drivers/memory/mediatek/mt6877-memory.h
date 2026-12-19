/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MT6877_MEMORY_H
#define __MT6877_MEMORY_H

#include <linux/io.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>

#define MT6877_MAX_CHANNELS	2
#define MT6877_MAX_RANKS	2

struct mt6877_geometry {
	u32 channels;
	u32 ranks;
	u64 rank_bytes[MT6877_MAX_RANKS];
};

struct mt6877_window {
	void __iomem *base;
	resource_size_t size;
};

/* The same resources are visible through other SoC controller nodes. */
static inline int mt6877_map_window(struct device *dev, struct device_node *np,
				     unsigned int index, struct mt6877_window *w)
{
	struct resource res;
	int ret;

	ret = of_address_to_resource(np, index, &res);
	if (ret)
		return ret;
	w->size = resource_size(&res);
	if (w->size < sizeof(u32))
		return -EINVAL;
	w->base = devm_ioremap(dev, res.start, w->size);
	return w->base ? 0 : -ENOMEM;
}

static inline bool mt6877_offset_valid(const struct mt6877_window *w, u64 offset)
{
	return IS_ALIGNED(offset, sizeof(u32)) && offset <= w->size - sizeof(u32);
}

static inline int mt6877_read_counts(struct device_node *np,
				      struct mt6877_geometry *geometry)
{
	int ret;

	ret = of_property_read_u32(np, "ch_cnt", &geometry->channels);
	if (ret)
		return ret;
	ret = of_property_read_u32(np, "rk_cnt", &geometry->ranks);
	if (ret)
		return ret;
	if (!geometry->channels || geometry->channels > MT6877_MAX_CHANNELS ||
	    !geometry->ranks || geometry->ranks > MT6877_MAX_RANKS)
		return -EINVAL;
	return 0;
}

const struct mt6877_geometry *mt6877_dramc_geometry(void);

#endif
