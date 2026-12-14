// kernel/blkcow.h — capa de escritura en RAM (copy-on-write) sobre un disco.
#ifndef KERNEL_BLKCOW_H
#define KERNEL_BLKCOW_H
#include "block.h"

// Crea (o devuelve, si ya existe) "<src>cow": mismo tamano que src, lecturas del
// disco real salvo los trozos escritos, que viven en RAM. Nunca escribe en src.
// Tope: la mitad de la RAM libre en ese momento. NULL si falla.
block_device_t *blkcow_create(block_device_t *src);

// Paso a disco: ruta de un fichero en un FS escribible donde se expulsan los
// trozos antiguos cuando la RAM libre baja de la reserva. 0 o -errno.
int blkcow_set_spill(const char *path);
// 1 activo, 0 sin fichero, -1 sin capa COW. Rellena MiB en RAM / en disco.
int blkcow_spill_state(uint64_t *ram_mib, uint64_t *disk_mib);
size_t blkcow_reclaim(uint64_t min_free_pages);
#endif
