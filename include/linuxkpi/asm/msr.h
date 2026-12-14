#ifndef LKPI_ASM_MSR_H
#define LKPI_ASM_MSR_H
#include <linux/types.h>
/* Solo rdtsc/rdmsr basicos para los drivers de red; las MSR reales las usan los de GPU via su propia cabecera. */
static inline u64 rdtsc(void) { u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((u64)hi << 32) | lo; }
#endif
