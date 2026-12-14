#pragma once
/* Sin NVMEM: las lecturas de EEPROM por NVMEM fallan con -ENOENT. */
#include <linux/err.h>
struct nvmem_cell;
static inline struct nvmem_cell *of_nvmem_cell_get(struct device_node *np, const char *id) { return ERR_PTR(-ENOENT); }
static inline void *nvmem_cell_read(struct nvmem_cell *c, size_t *len) { return ERR_PTR(-ENOENT); }
static inline void nvmem_cell_put(struct nvmem_cell *c) { }
static inline struct nvmem_cell *devm_nvmem_cell_get(struct device *dev, const char *id) { return ERR_PTR(-ENOENT); }
