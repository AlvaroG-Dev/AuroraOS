/* SPDX-License-Identifier: GPL-2.0-only */
/* GPIO de un dispositivo ACPI (_CRS + _DSD), para los amplificadores: ver amps_gpio.c. */
#ifndef _LKPI_AMPS_GPIO_CONSUMER_H
#define _LKPI_AMPS_GPIO_CONSUMER_H
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/property.h>

struct gpio_desc;
struct gpio_descs {
	unsigned int ndescs;
	struct gpio_desc *desc[];
};
enum gpiod_flags {
	GPIOD_ASIS = 0, GPIOD_IN = 1, GPIOD_OUT_LOW = 3, GPIOD_OUT_HIGH = 7,
};
struct acpi_device;
struct acpi_gpio_params {
	unsigned int crs_entry_index;
	unsigned short line_index;
	bool active_low;
};
struct acpi_gpio_mapping {
	const char *name;
	const struct acpi_gpio_params *data;
	unsigned int size;
	unsigned int quirks;
};

struct gpio_desc *amps_gpiod_get(const struct fwnode_handle *fwnode, const char *con_id, int idx,
				 enum gpiod_flags flags);
int amps_gpiod_count(const struct fwnode_handle *fwnode, const char *con_id);
struct gpio_descs *gpiod_get_array_optional(struct device *dev, const char *con_id, enum gpiod_flags flags);
void gpiod_put_array(struct gpio_descs *descs);
void gpiod_put(struct gpio_desc *desc);
struct gpio_desc *devm_gpiod_get_index_optional(struct device *dev, const char *con_id, unsigned int idx,
						enum gpiod_flags flags);
void gpiod_set_value_cansleep(struct gpio_desc *desc, int value);
int gpiod_get_value_cansleep(const struct gpio_desc *desc);
int acpi_dev_add_driver_gpios(struct acpi_device *adev, const struct acpi_gpio_mapping *gpios);
void acpi_dev_remove_driver_gpios(struct acpi_device *adev);
int devm_acpi_dev_add_driver_gpios(struct device *dev, const struct acpi_gpio_mapping *gpios);

static inline struct gpio_desc *gpiod_get_index(struct device *dev, const char *con_id, unsigned int idx,
						enum gpiod_flags flags)
{
	return amps_gpiod_get(dev_fwnode(dev), con_id, idx, flags);
}
static inline struct gpio_desc *fwnode_gpiod_get_index(struct fwnode_handle *fwnode, const char *con_id, int idx,
						       enum gpiod_flags flags, const char *label)
{
	return amps_gpiod_get(fwnode, con_id, idx, flags);
}
static inline int gpiod_count(struct device *dev, const char *con_id)
{
	return amps_gpiod_count(dev_fwnode(dev), con_id);
}
/* SCL/SDA como GPIO para recuperar el bus: ningun PC lo declara */
static inline struct gpio_desc *devm_gpiod_get_optional(struct device *dev, const char *con_id,
							enum gpiod_flags flags) { return NULL; }
static inline void gpiod_set_value(struct gpio_desc *desc, int value) { gpiod_set_value_cansleep(desc, value); }
static inline int gpiod_get_value(const struct gpio_desc *desc) { return gpiod_get_value_cansleep(desc); }
static inline int gpiod_direction_output(struct gpio_desc *desc, int value)
{
	gpiod_set_value_cansleep(desc, value);
	return 0;
}
static inline int gpiod_set_consumer_name(struct gpio_desc *desc, const char *name) { return 0; }
#endif
