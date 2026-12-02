#ifndef LKPI_CRC_CCITT_H
#define LKPI_CRC_CCITT_H
#include <linux/types.h>
static inline u16 crc_ccitt(u16 crc, const u8 *buf, size_t len)
{
	while (len--) {
		int i;
		crc ^= *buf++;
		for (i = 0; i < 8; i++)
			crc = (crc & 1) ? (crc >> 1) ^ 0x8408 : crc >> 1;
	}
	return crc;
}
#endif
