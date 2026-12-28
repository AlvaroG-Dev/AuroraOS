/* SPDX-License-Identifier: GPL-2.0-only */
/* Se incluye en todo lkpi_snd_amps.kur: lo que falta en LinuxKPI para regmap, cs_dsp y los drivers. */
#ifndef _LKPI_AMPS_PRELUDE_H
#define _LKPI_AMPS_PRELUDE_H
#include <linux/module.h>
#include <linux/export.h>
/* regmap, cs_dsp y compania son privados de este modulo */
#undef EXPORT_SYMBOL
#undef EXPORT_SYMBOL_GPL
#undef EXPORT_SYMBOL_NS
#undef EXPORT_SYMBOL_NS_GPL
#define EXPORT_SYMBOL(s)
#define EXPORT_SYMBOL_GPL(s)
#define EXPORT_SYMBOL_NS(s, n)
#define EXPORT_SYMBOL_NS_GPL(s, n)

#include <linux/bitmap.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/property.h>
#include <linux/unaligned.h>

#ifndef IRQF_TRIGGER_NONE
#define IRQF_TRIGGER_NONE	0
#define IRQF_TRIGGER_RISING	1
#define IRQF_TRIGGER_FALLING	2
#define IRQF_TRIGGER_HIGH	4
#define IRQF_TRIGGER_LOW	8
#endif
#define SPI_NAME_SIZE	32
struct spi_device_id {
	char name[SPI_NAME_SIZE];
	unsigned long driver_data;
};
static inline void put_unaligned_be24(u32 v, void *p)
{
	u8 *b = p;

	b[0] = v >> 16;
	b[1] = v >> 8;
	b[2] = v;
}
/* dst = src << shift, sobre `bits` bits (regcache) */
static inline void bitmap_shift_left(unsigned long *dst, const unsigned long *src, unsigned int shift,
				     unsigned int bits)
{
	int i;

	for (i = bits - 1; i >= 0; i--)
		if (i >= shift && test_bit(i - shift, src))
			__set_bit(i, dst);
		else
			__clear_bit(i, dst);
}
#ifndef PTR_IF
#define PTR_IF(cond, ptr) ((cond) ? (ptr) : NULL)
#endif
#ifndef dev_crit_ratelimited
#define dev_crit_ratelimited(dev, fmt, ...) dev_err_ratelimited(dev, fmt, ##__VA_ARGS__)
#endif
static inline unsigned int lock_system_sleep(void) { return 0; }
static inline void unlock_system_sleep(unsigned int flags) { }
static inline bool is_acpi_node(const struct fwnode_handle *fwnode) { return fwnode != NULL; }
static inline void device_set_node(struct device *dev, struct fwnode_handle *fwnode) { dev->fwnode = fwnode; }
static inline int guid_parse(const char *s, guid_t *g)
{
	static const u8 pos[16] = { 6, 4, 2, 0, 11, 9, 16, 14, 19, 21, 24, 26, 28, 30, 32, 34 };
	u8 *b = (u8 *)g;
	int i;

	for (i = 0; i < 16; i++) {
		int h = hex_to_bin(s[pos[i]]), l = hex_to_bin(s[pos[i] + 1]);

		if (h < 0 || l < 0)
			return -EINVAL;
		b[i] = h << 4 | l;
	}
	return 0;
}
#ifndef EXPORT_GPL_DEV_PM_OPS
#define EXPORT_GPL_DEV_PM_OPS(name) const struct dev_pm_ops name
#endif
struct reset_control;
static inline int reset_control_assert(struct reset_control *r) { return 0; }
static inline int reset_control_deassert(struct reset_control *r) { return 0; }
/* El modulo no se descarga con una peticion de firmware en vuelo. */
static inline void request_firmware_nowait_cancel(struct device *dev, void *context,
						  void (*cont)(const struct firmware *fw, void *context)) { }
static inline bool fwnode_property_read_bool(const struct fwnode_handle *fwnode, const char *propname)
{
	return fwnode_property_present(fwnode, propname);
}
#endif
