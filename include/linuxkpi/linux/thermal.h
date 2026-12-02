#pragma once
#include <linux/types.h>
#include <linux/err.h>
#include <linux/device.h>
/* Sin subsistema termico: los drivers que lo usan reciben un error al registrar y siguen sin el. */
struct thermal_cooling_device { struct device device; void *devdata; };
struct thermal_zone_device;
struct thermal_cooling_device_ops {
	int (*get_max_state)(struct thermal_cooling_device *, unsigned long *);
	int (*get_cur_state)(struct thermal_cooling_device *, unsigned long *);
	int (*set_cur_state)(struct thermal_cooling_device *, unsigned long);
};
static inline struct thermal_cooling_device *
thermal_cooling_device_register(const char *type, void *devdata, const struct thermal_cooling_device_ops *ops)
{ return ERR_PTR(-EOPNOTSUPP); }
static inline void thermal_cooling_device_unregister(struct thermal_cooling_device *cdev) { }
