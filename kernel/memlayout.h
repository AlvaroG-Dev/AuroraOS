// kernel/memlayout.h
#pragma once

// Este header también lo procesa cpp para el linker script.
#ifdef __LINKER__
#define VA(x) x
#else
#define VA(x) x##ULL
#endif

#define KERNEL_VMA VA(0xFFFFFFFF80000000)
#define KERNEL_IMAGE_BASE VA(0xFFFFFFFF81000000) // KERNEL_VMA + 16 MB

#define HEAP_VMA VA(0xFFFFFFFF90000000)
#define HEAP_REGION_SIZE VA(0x10000000) // 256 MB
#define HEAP_END (HEAP_VMA + HEAP_REGION_SIZE)

// SLAB: una entrada PML4 entera (512 GiB de VA, PML4 448), creada en
// paging_init para que la compartan todos los procesos. Las paginas de slabs
// vacios vuelven al PMM pero su VA no se reutiliza nunca (apunta a la pagina
// tombstone: un kfree tardio o un puntero viejo a una task_t no pisa un objeto
// nuevo). Con 256 MB en -2 GiB la VA se acababa tras ~1000 procesos cortos
// ("[SLAB] region SLAB agotada", ENOMEM en pipe/fork; Portege 2026-12-02).
#define SLAB_VMA VA(0xFFFFE00000000000)
#define SLAB_REGION_SIZE VA(0x8000000000) // 512 GiB
#define SLAB_END (SLAB_VMA + SLAB_REGION_SIZE)

#ifndef __LINKER__
_Static_assert(KERNEL_IMAGE_BASE < HEAP_VMA, "kernel por encima del heap");
_Static_assert(SLAB_END <= KERNEL_VMA, "slab solapa con el kernel");
_Static_assert(SLAB_VMA >= 0xFFFFD00000000000ULL + (64ULL << 30), "slab solapa con vmap");
_Static_assert(SLAB_END > SLAB_VMA, "slab desborda");
#endif