#ifndef LKPI_BCD_H
#define LKPI_BCD_H
#include <linux/types.h>
static inline unsigned bcd2bin(unsigned char val) { return (val & 0x0f) + (val >> 4) * 10; }
static inline unsigned char bin2bcd(unsigned val) { return ((val / 10) << 4) + val % 10; }
#define bcd2bin(v) bcd2bin(v)
#endif
