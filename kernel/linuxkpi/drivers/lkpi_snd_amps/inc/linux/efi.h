/* SPDX-License-Identifier: GPL-2.0-only */
/* GetVariable de verdad (kernel/efi_rt.c): ahi guarda el fabricante la calibracion de los altavoces.
 * Se compila con -fshort-wchar, como Linux: L"..." es UTF-16. */
#ifndef _LKPI_AMPS_EFI_H
#define _LKPI_AMPS_EFI_H
#include_next <linux/efi.h>
#define EFI_ERR(n)		((n) | (1UL << 63))
#define EFI_UNSUPPORTED		EFI_ERR(3)
#define EFI_BUFFER_TOO_SMALL	EFI_ERR(5)
#define EFI_NOT_FOUND		EFI_ERR(14)
#define EFI_ACCESS_DENIED	EFI_ERR(15)
#define EFI_SECURITY_VIOLATION	EFI_ERR(26)

int efi_rt_available(void);
unsigned long efi_rt_get_variable(const u16 *name, const void *guid, u32 *attr, unsigned long *size, void *data);
static inline efi_status_t amps_get_variable(efi_char16_t *name, efi_guid_t *guid, u32 *attr, unsigned long *size,
					     void *data)
{
	BUILD_BUG_ON(sizeof(efi_char16_t) != 2);
	return efi_rt_get_variable((const u16 *)name, guid, attr, size, data);
}
static struct lkpi_efi_s amps_efi __maybe_unused = { .get_variable = amps_get_variable };
#define efi amps_efi
#define efi_rt_services_supported(mask) (efi_rt_available() != 0)
#endif
