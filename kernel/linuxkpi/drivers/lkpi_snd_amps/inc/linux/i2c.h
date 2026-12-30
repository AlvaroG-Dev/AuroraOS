/* SPDX-License-Identifier: GPL-2.0-only */
/* Lo que piden i2c-designware y los amplificadores y el I2C de LinuxKPI no trae. */
#ifndef _LKPI_AMPS_I2C_H
#define _LKPI_AMPS_I2C_H
#include_next <linux/i2c.h>
#include <linux/acpi.h>
#include <linux/swab.h>

#define I2C_MAX_STANDARD_MODE_FREQ	100000
#define I2C_MAX_FAST_MODE_FREQ		400000
#define I2C_MAX_FAST_MODE_PLUS_FREQ	1000000
#define I2C_MAX_TURBO_MODE_FREQ		1400000
#define I2C_MAX_HIGH_SPEED_MODE_FREQ	3400000
#define I2C_MAX_ULTRA_FAST_MODE_FREQ	5000000
#define I2C_AQ_NO_ZERO_LEN_READ		BIT(5)
#define I2C_AQ_NO_ZERO_LEN_WRITE	BIT(6)
#define I2C_AQ_NO_ZERO_LEN		(I2C_AQ_NO_ZERO_LEN_READ | I2C_AQ_NO_ZERO_LEN_WRITE)

struct i2c_timings {
	u32 bus_freq_hz;
	u32 scl_rise_ns, scl_fall_ns, scl_int_delay_ns, sda_fall_ns, sda_hold_ns;
	u32 digital_filter_width_ns, analog_filter_cutoff_freq_hz;
};
#include <linux/pinctrl/consumer.h>
struct gpio_desc;
struct i2c_bus_recovery_info {
	int (*recover_bus)(struct i2c_adapter *adap);
	void (*prepare_recovery)(struct i2c_adapter *adap);
	void (*unprepare_recovery)(struct i2c_adapter *adap);
	struct gpio_desc *scl_gpiod, *sda_gpiod;
	struct pinctrl *pinctrl;
};
static inline struct pinctrl *devm_pinctrl_get(struct device *dev) { return NULL; }
static inline int i2c_generic_scl_recovery(struct i2c_adapter *adap) { return -EOPNOTSUPP; }
static inline int i2c_recover_bus(struct i2c_adapter *adap) { return -EOPNOTSUPP; }
static inline void i2c_mark_adapter_suspended(struct i2c_adapter *adap) { }
static inline void i2c_mark_adapter_resumed(struct i2c_adapter *adap) { }
static inline bool i2c_detect_slave_mode(struct device *dev) { return false; }
static inline const char *i2c_freq_mode_string(u32 hz)
{
	return hz <= I2C_MAX_STANDARD_MODE_FREQ ? "Standard Mode" : hz <= I2C_MAX_FAST_MODE_FREQ ? "Fast Mode" :
	       hz <= I2C_MAX_FAST_MODE_PLUS_FREQ ? "Fast Mode Plus" : "High Speed Mode";
}
static inline void i2c_parse_fw_timings(struct device *dev, struct i2c_timings *t, bool use_defaults) { }
/* la velocidad del bus la pone amps_bus.c con la menor de las que pide cada dispositivo */
static inline u32 i2c_acpi_find_bus_speed(struct device *dev) { return 0; }
static inline s32 i2c_smbus_read_word_swapped(const struct i2c_client *client, u8 command)
{
	s32 v = i2c_smbus_read_word_data(client, command);

	return v < 0 ? v : swab16(v);
}
static inline s32 i2c_smbus_write_word_swapped(const struct i2c_client *client, u8 command, u16 value)
{
	return i2c_smbus_write_word_data(client, command, swab16(value));
}
static inline const struct i2c_device_id *i2c_client_get_device_id(const struct i2c_client *client)
{
	const struct i2c_driver *drv = to_i2c_driver(client->dev.driver);

	return i2c_match_id(drv->id_table, client);
}
#endif
