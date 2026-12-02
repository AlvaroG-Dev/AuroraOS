#pragma once
/* Sin regmap: lo justo para compilar btintel (los accesos por regmap devuelven error). */
#include <linux/types.h>
#include <linux/err.h>
struct regmap;
struct regmap_bus {
	int (*write)(void *context, const void *data, size_t count);
	int (*read)(void *context, const void *reg_buf, size_t reg_size, void *val_buf, size_t val_size);
	int (*gather_write)(void *context, const void *reg, size_t reg_len, const void *val, size_t val_len);
	int reg_format_endian_default, val_format_endian_default;
	void (*free_context)(void *context);
	u32 max_raw_read, max_raw_write;
};
struct regmap_config {
	const char *name;
	int reg_bits, val_bits, reg_stride, pad_bits;
	unsigned int max_register;
	int reg_format_endian, val_format_endian;
};
enum regmap_endian { REGMAP_ENDIAN_DEFAULT = 0, REGMAP_ENDIAN_BIG, REGMAP_ENDIAN_LITTLE, REGMAP_ENDIAN_NATIVE };
static inline struct regmap *regmap_init(struct device *dev, const struct regmap_bus *bus, void *ctx,
					 const struct regmap_config *cfg)
{ return ERR_PTR(-EOPNOTSUPP); }
static inline void regmap_exit(struct regmap *map) { }
static inline int regmap_read(struct regmap *map, unsigned int reg, unsigned int *val) { return -EOPNOTSUPP; }
static inline int regmap_write(struct regmap *map, unsigned int reg, unsigned int val) { return -EOPNOTSUPP; }
