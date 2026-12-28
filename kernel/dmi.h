// kernel/dmi.h — identificacion del equipo (SMBIOS/DMI).
#ifndef KERNEL_DMI_H
#define KERNEL_DMI_H

#include <stddef.h>
#include <stdint.h>

// Mismos numeros que `enum dmi_field` de Linux (include/linuxkpi/linux/dmi.h).
enum kdmi_field {
  KDMI_NONE, KDMI_BIOS_VENDOR, KDMI_BIOS_VERSION, KDMI_BIOS_DATE,
  KDMI_BIOS_RELEASE, KDMI_EC_FIRMWARE_RELEASE, KDMI_SYS_VENDOR,
  KDMI_PRODUCT_NAME, KDMI_PRODUCT_VERSION, KDMI_PRODUCT_SERIAL,
  KDMI_PRODUCT_UUID, KDMI_PRODUCT_SKU, KDMI_PRODUCT_FAMILY, KDMI_BOARD_VENDOR,
  KDMI_BOARD_NAME, KDMI_BOARD_VERSION, KDMI_BOARD_SERIAL, KDMI_BOARD_ASSET_TAG,
  KDMI_CHASSIS_VENDOR, KDMI_CHASSIS_TYPE, KDMI_CHASSIS_VERSION,
  KDMI_CHASSIS_SERIAL, KDMI_CHASSIS_ASSET_TAG, KDMI_FIELD_MAX
};

// Antes de paging_init(): apunta las regiones del mapa UEFI donde puede estar
// el punto de entrada, por si el cargador es antiguo y no pasa aur.smbios=.
void kdmi_collect(const void *memmap, uint64_t memmap_size, uint64_t desc_size);
// Tras paging_init() y el heap: localiza la tabla, la copia y publica
// /sys/class/dmi/id. `dmi=off` en la cmdline lo desactiva.
void kdmi_init(void);

// Cadena de un campo, o NULL si el firmware no la da.
const char *kdmi_get(int field);
// Copia de la tabla de estructuras (NULL si no hay).
const uint8_t *kdmi_table(size_t *len);

#endif
