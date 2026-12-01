#pragma once
#include <stdint.h>
#define PTE_WRITABLE 2
#define PTE_NOCACHE 16
#define PTE_NX (1ULL<<63)
void *mmio_map(uint64_t pa, uint64_t sz, uint64_t fl);
