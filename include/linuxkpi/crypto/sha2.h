/* SPDX-License-Identifier: GPL-2.0 */
/* SHA-256 de un solo golpe (sha256() de lib/crypto): lo implementa lkpi_usbcore. */
#ifndef _CRYPTO_SHA2_H
#define _CRYPTO_SHA2_H
#include <linux/types.h>
#define SHA256_DIGEST_SIZE 32
#define SHA256_BLOCK_SIZE 64
void sha256(const u8 *data, size_t len, u8 out[SHA256_DIGEST_SIZE]);
#endif
