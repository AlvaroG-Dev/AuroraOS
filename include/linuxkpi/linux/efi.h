/* SPDX-License-Identifier: GPL-2.0-only */
/* Stub minimo de LinuxKPI (N2: lo justo para compilar kernel-open/ de NVIDIA). */
#ifndef _LKPI_LINUX_EFI_H
#define _LKPI_LINUX_EFI_H
#include <linux/types.h>
#include <linux/uuid.h>
#define EFI_BOOT 0
static inline bool efi_enabled(int facility) { return false; }
typedef unsigned long efi_status_t;
typedef __WCHAR_TYPE__ efi_char16_t;
typedef guid_t efi_guid_t;
#define EFI_SUCCESS 0UL
#define EFI_GUID(a,b,c,d0,d1,d2,d3,d4,d5,d6,d7) \
	GUID_INIT(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7)
#define EFI_RT_SUPPORTED_GET_VARIABLE 0x1
static inline bool efi_rt_services_supported(unsigned int mask) { return false; }
struct lkpi_efi_s {
	efi_status_t (*get_variable)(efi_char16_t *name, efi_guid_t *vendor, u32 *attr,
				     unsigned long *size, void *data);
};
static struct lkpi_efi_s efi __maybe_unused;
#endif
