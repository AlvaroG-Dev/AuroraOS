// kernel/lkpi_boot.h
#ifndef KERNEL_LKPI_BOOT_H
#define KERNEL_LKPI_BOOT_H

// Carga los .kur de `lkpi.load=` (linea del kernel). Devuelve cuantos cargo.
int lkpi_boot_load(void);

// ¿Cargo el arranque la capa (por lkpi.load= o por autodeteccion)? Si si, las
// pruebas que cargan/descargan la capa no deben ejecutarse.
int lkpi_boot_loaded(void);

// Texto de /proc/lkpi_boot: lista pedida y resultado de cada modulo, con las
// lineas [KUR] del fallo (el registro del kernel se llena y se pierden). kmalloc.
#include <stddef.h>
char *lkpi_boot_proc_text(size_t *len);

// Orden escrita en /proc/lkpi_boot: "load" carga los modulos que no iban en el initrd (la raiz ya
// esta montada) y espera a que terminen.
int lkpi_boot_command(const char *buf, size_t len);

#endif
