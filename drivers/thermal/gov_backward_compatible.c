// SPDX-License-Identifier: GPL-2.0
/* Image +0xd7dce0, thermal_gov_backward_compatible +0x1e98798. */
#include <linux/thermal.h>

#include "thermal_core.h"

static int backward_compatible_throttle(struct thermal_zone_device *tz, int trip)
{
	struct thermal_instance *instance;
	int threshold, ret;

	if (trip == THERMAL_TRIPS_NONE) {
		threshold = tz->forced_passive;
	} else {
		ret = tz->ops->get_trip_temp(tz, trip, &threshold);
		if (ret)
			return ret;
	}

	mutex_lock(&tz->lock);
	list_for_each_entry(instance, &tz->thermal_instances, tz_node) {
		if (instance->trip != trip)
			continue;
		instance->target = tz->temperature >= threshold;
		mutex_lock(&instance->cdev->lock);
		instance->cdev->updated = false;
		mutex_unlock(&instance->cdev->lock);
		thermal_cdev_update(instance->cdev);
	}
	mutex_unlock(&tz->lock);
	return 0;
}

static struct thermal_governor thermal_gov_backward_compatible = {
	.name = "backward_compatible",
	.throttle = backward_compatible_throttle,
};

int thermal_gov_backward_compatible_register(void)
{
	return thermal_register_governor(&thermal_gov_backward_compatible);
}

void thermal_gov_backward_compatible_unregister(void)
{
	thermal_unregister_governor(&thermal_gov_backward_compatible);
}
