#pragma once
#include <linux/types.h>
#include <linux/err.h>
struct mtd_info;
static inline struct mtd_info *get_mtd_device_nm(const char *n) { return ERR_PTR(-ENODEV); }
static inline void put_mtd_device(struct mtd_info *m) { }
static inline int mtd_read(struct mtd_info *m, long long from, size_t len, size_t *retlen, u_char *buf) { return -ENODEV; }
static inline bool mtd_is_bitflip(int err) { return false; }
static inline bool mtd_is_eccerr(int err) { return false; }
