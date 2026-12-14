/* bootloader/include/kernel_boot_info.h */
#ifndef AURORA_KERNEL_BOOT_INFO_H
#define AURORA_KERNEL_BOOT_INFO_H

#include <stdint.h>

struct __attribute__((packed)) kernel_boot_info {
  uint64_t fb_base;
  uint64_t fb_size;
  uint32_t fb_width;
  uint32_t fb_height;
  uint32_t fb_pitch;
  uint32_t fb_bpp;
  uint64_t memmap;
  uint64_t memmap_size;
  uint64_t memmap_desc_size;
  uint32_t memmap_desc_ver;
  uint8_t acpi_rsdp[64];
  uint64_t initrd_base;
  uint64_t initrd_size;
  uint32_t splash_phase;      /* 0=off, 1=titulo, 2=spinner */
  uint32_t splash_elapsed_ms; /* Tiempo que lleva corriendo la splash */
  uint32_t edid_len;          /* 0 = sin EDID; 128 o 256 */
  uint8_t edid[256];          /* EDID del monitor (EFI_EDID_ACTIVE/DISCOVERED) */
  /* Linea de comandos del kernel: la clave cmdline= de aurora.conf, terminada
   * en NUL ("" si no hay). La lee kernel/cmdline.c. */
  char cmdline[256];
  /* Log persistente (persist_log.h): base fisica de la region de
   * PLOG_PAGES paginas reservada por el bootloader, o 0 si no hay. La
   * ranura 0 es el log actual y la 1 el del arranque anterior. */
  uint64_t plog_base;
  uint64_t plog_size;
  /* UEFI: puntero fisico a EFI_RUNTIME_SERVICES (ResetSystem para apagar y
   * reiniciar, kernel/efi_rt.c). 0 en BIOS. No se llama a
   * SetVirtualAddressMap: las regiones runtime siguen en su direccion fisica
   * y el kernel las mapea en identidad al usarlas. */
  uint64_t efi_runtime_services;
  /* Medio del que se cargaron kernel e initrd (lo rellenan los dos
   * bootloaders; el kernel lo casa con sus block devices en kernel/bootdev.c
   * para distinguir "el disco desde el que se arranco" de los demas).
   * Posiciones y tamanos en BYTES (cada firmware usa su tamano de bloque). */
  uint8_t boot_dev_type;    /* BOOTDEV_*  */
  uint8_t boot_dev_sigtype; /* 0 ninguna, 1 firma MBR, 2 GUID de particion GPT */
  uint16_t boot_dev_part;   /* numero de particion (desde 1) o 0 */
  uint32_t boot_bios_drive; /* BIOS: unidad INT 13h (0x80, 0xE0...); UEFI: 0 */
  uint32_t boot_dev_mbr_sig;/* firma de disco MBR (bytes 440..443), 0 si no hay */
  uint32_t boot_dev_pad;
  uint64_t boot_dev_start;  /* byte de inicio de la particion */
  uint64_t boot_dev_size;   /* bytes de la particion */
  uint8_t boot_dev_guid[16];/* GUID unico de la particion (GPT) */
};

#define BOOTDEV_UNKNOWN 0
#define BOOTDEV_HD 1 /* particion de un disco (USB, SATA, NVMe...) */
#define BOOTDEV_CD 2 /* unidad optica (El Torito) */

_Static_assert(
    sizeof(struct kernel_boot_info) == 736,
    "kernel_boot_info cambio de tamano: sincroniza con kernel/main.c");

#endif