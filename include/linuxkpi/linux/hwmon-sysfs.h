/* LinuxKPI: hwmon sin sensores reales; lo justo para compilar los atributos. */
#ifndef LKPI_HWMON_SYSFS_H
#define LKPI_HWMON_SYSFS_H
#include <linux/device.h>
#include <linux/sysfs.h>
struct sensor_device_attribute {
	struct device_attribute dev_attr;
	int index;
};
#define to_sensor_dev_attr(_dev_attr) container_of(_dev_attr, struct sensor_device_attribute, dev_attr)
#define SENSOR_ATTR_RO(_name, _func, _index) \
	{ .dev_attr = __ATTR(_name, 0444, _func##_show, NULL), .index = _index }
#define SENSOR_DEVICE_ATTR_RO(_name, _func, _index) \
	struct sensor_device_attribute sensor_dev_attr_##_name = SENSOR_ATTR_RO(_name, _func, _index)
#define SENSOR_ATTR_RW(_name, _func, _index) \
	{ .dev_attr = __ATTR(_name, 0644, _func##_show, _func##_store), .index = _index }
#define SENSOR_DEVICE_ATTR_RW(_name, _func, _index) \
	struct sensor_device_attribute sensor_dev_attr_##_name = SENSOR_ATTR_RW(_name, _func, _index)
#endif
