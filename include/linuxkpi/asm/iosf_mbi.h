/* SPDX-License-Identifier: GPL-2.0-only */
/* Intel IOSF sideband (solo Atom Bay Trail/Cherry Trail): no hay. */
#ifndef _LKPI_ASM_IOSF_MBI_H
#define _LKPI_ASM_IOSF_MBI_H
#include <linux/types.h>
#include <linux/errno.h>
#define MBI_CR_READ 0x06
#define MBI_CR_WRITE 0x07
static inline int iosf_mbi_read(u8 port, u8 opcode, u32 offset, u32 *mdr) { return -ENODEV; }
static inline int iosf_mbi_write(u8 port, u8 opcode, u32 offset, u32 mdr) { return -ENODEV; }
static inline int iosf_mbi_modify(u8 port, u8 opcode, u32 offset, u32 mdr, u32 mask) { return -ENODEV; }
static inline bool iosf_mbi_available(void) { return false; }
#endif
