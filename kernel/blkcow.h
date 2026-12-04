// kernel/blkcow.h — capa de escritura en RAM (copy-on-write) sobre un disco.
#ifndef KERNEL_BLKCOW_H
#define KERNEL_BLKCOW_H
#include "block.h"

// Crea (o devuelve, si ya existe) "<src>cow": mismo tamano que src, lecturas del
// disco real salvo los trozos escritos, que viven en RAM. Nunca escribe en src.
// Tope: la mitad de la RAM libre en ese momento. NULL si falla.
block_device_t *blkcow_create(block_device_t *src);
#endif
