/* LinuxKPI: sin hwmon (tg3 no define CONFIG_TIGON3_HWMON). */
#ifndef LKPI_HWMON_H
#define LKPI_HWMON_H
#include <linux/err.h>
#include <linux/device.h>
struct attribute_group;
static inline struct device *devm_hwmon_device_register_with_groups(struct device *dev,
	const char *name, void *drvdata, const struct attribute_group **groups)
{ return NULL; }
#endif
