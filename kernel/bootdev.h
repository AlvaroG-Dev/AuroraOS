// kernel/bootdev.h
//
// Medio del que se arranco AuroraOS. Los cargadores (UEFI/BIOS) dejan en
// kernel_boot_info la particion (inicio, tamano, firma MBR/GUID GPT) o la
// unidad optica de la que cargaron kernel e initrd; aqui se casa con los
// block devices ya registrados para distinguir "el disco de arranque" de los
// demas discos del equipo. Lo usan el montaje de /data (main.c) y aurora-boot
// (a traves de /proc/bootdev) para elegir la raiz.
#ifndef KERNEL_BOOTDEV_H
#define KERNEL_BOOTDEV_H

#include "block.h"
#include "../bootloader/include/kernel_boot_info.h"

// Guarda lo que informo el cargador (una vez, al principio de kmain).
void bootdev_init(const struct kernel_boot_info *k);

// Intenta casar el medio con los block devices actuales. Idempotente: tras
// un exito no hace nada. Devuelve 1 si el medio de arranque esta identificado.
int bootdev_resolve(void);

// 1 si el cargador informo de un medio (aunque aun no se haya casado).
int bootdev_reported(void);

// Disco entero (o unidad optica) y particion de arranque; NULL si no se
// conocen (la particion es NULL en un CD).
block_device_t *bootdev_disk(void);
block_device_t *bootdev_part(void);

// 1 si `b` (disco o particion) pertenece al disco de arranque.
int bootdev_on_boot_disk(block_device_t *b);

// Contenido de /proc/bootdev (kmalloc; lo libera el llamante). len = bytes.
char *bootdev_proc_text(size_t *len);

#endif
