#pragma once
/*
 * regmap minimo de LinuxKPI: solo mapas por funciones (reg_read/reg_write) con cache
 * opcional (lo que usa HDA: sound/hda/core/regmap.c). Los mapas con regmap_bus
 * (I2C/SPI/MMIO) no estan: regmap_init con bus devuelve -EOPNOTSUPP (btintel).
 */
#include <linux/types.h>
#include <linux/err.h>
#include <linux/device.h>
struct regmap;
struct regmap_bus {
	int (*write)(void *context, const void *data, size_t count);
	int (*read)(void *context, const void *reg_buf, size_t reg_size, void *val_buf, size_t val_size);
	int (*gather_write)(void *context, const void *reg, size_t reg_len, const void *val, size_t val_len);
	int reg_format_endian_default, val_format_endian_default;
	void (*free_context)(void *context);
	u32 max_raw_read, max_raw_write;
};
enum regcache_type { REGCACHE_NONE, REGCACHE_RBTREE, REGCACHE_FLAT, REGCACHE_MAPLE };
struct regmap_config {
	const char *name;
	int reg_bits, val_bits, reg_stride, pad_bits;
	unsigned int max_register;
	bool (*writeable_reg)(struct device *dev, unsigned int reg);
	bool (*readable_reg)(struct device *dev, unsigned int reg);
	bool (*volatile_reg)(struct device *dev, unsigned int reg);
	bool (*precious_reg)(struct device *dev, unsigned int reg);
	int (*reg_read)(void *context, unsigned int reg, unsigned int *val);
	int (*reg_write)(void *context, unsigned int reg, unsigned int val);
	bool disable_locking;
	bool use_single_read, use_single_write;
	enum regcache_type cache_type;
	int reg_format_endian, val_format_endian;
};
enum regmap_endian { REGMAP_ENDIAN_DEFAULT = 0, REGMAP_ENDIAN_BIG, REGMAP_ENDIAN_LITTLE, REGMAP_ENDIAN_NATIVE };
struct regmap *lkpi_regmap_init(struct device *dev, const struct regmap_bus *bus, void *ctx,
				const struct regmap_config *cfg);
#define regmap_init(dev, bus, ctx, cfg) lkpi_regmap_init(dev, bus, ctx, cfg)
void regmap_exit(struct regmap *map);
int regmap_read(struct regmap *map, unsigned int reg, unsigned int *val);
int regmap_write(struct regmap *map, unsigned int reg, unsigned int val);
int regmap_update_bits_base(struct regmap *map, unsigned int reg, unsigned int mask, unsigned int val,
			    bool *change, bool async, bool force);
static inline int regmap_update_bits(struct regmap *map, unsigned int reg, unsigned int mask, unsigned int val)
{ return regmap_update_bits_base(map, reg, mask, val, NULL, false, false); }
static inline int regmap_update_bits_check(struct regmap *map, unsigned int reg, unsigned int mask,
					   unsigned int val, bool *change)
{ return regmap_update_bits_base(map, reg, mask, val, change, false, false); }
static inline int regmap_set_bits(struct regmap *map, unsigned int reg, unsigned int bits)
{ return regmap_update_bits_base(map, reg, bits, bits, NULL, false, false); }
static inline int regmap_clear_bits(struct regmap *map, unsigned int reg, unsigned int bits)
{ return regmap_update_bits_base(map, reg, bits, 0, NULL, false, false); }
bool regcache_reg_cached(struct regmap *map, unsigned int reg);
int regcache_sync(struct regmap *map);
void regcache_mark_dirty(struct regmap *map);
void regcache_cache_only(struct regmap *map, bool enable);
void regcache_cache_bypass(struct regmap *map, bool enable);
