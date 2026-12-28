// kernel/vdso/vdso_defs.h
#ifndef KERNEL_VDSO_DEFS_H
#define KERNEL_VDSO_DEFS_H

#include <stdint.h>

// [C.1] Direcciones fijas del vDSO en el espacio de usuario.
// Justo debajo de USER_LIMIT (0x0000800000000000) y por encima
// del stack (0x00007FFFF0000000 + 8 MB de growth). El kernel
// mapea estas dos páginas en cada exec y pasa VDSO_VMA_BASE
// a userspace vía AT_SYSINFO_EHDR.
//
// El codigo del vDSO (vdso_user.c) usa VVAR_VMA_BASE como direccion fija.
#define VVAR_VMA_BASE 0x00007FFFFFFF0000ULL
#define VDSO_VMA_BASE 0x00007FFFFFFF1000ULL

// Origen del reloj (clock_mode).
#define VDSO_CLOCK_NONE 0 // sin reloj de pared: todo por syscall
#define VDSO_CLOCK_TICK 1 // mono_ns/real_ns, avanzan cada tick (1 ms)
#define VDSO_CLOCK_TSC 2  // ns = ns0 + ((tsc - tsc0) * mult >> 32)

// [C.1] Layout de la página compartida kernel↔userland. La escribe
// ktime_fill_vvar() (tick de la CPU 0 y clock_settime); el vDSO la lee en
// userspace. Acceso con seqlock:
//   - Writer: seq++ (queda impar), escribe campos, seq++ (par).
//   - Reader: lee seq, si impar reintenta; lee campos; relee seq
//     y comprueba que no cambió.
struct vdso_vvar {
  volatile uint32_t seq;        // seqlock par/impar
  volatile uint32_t clock_mode; // VDSO_CLOCK_*
  volatile uint64_t mono_ns;    // CLOCK_MONOTONIC en el ultimo tick (COARSE)
  volatile uint64_t real_ns;    // CLOCK_REALTIME en el ultimo tick (COARSE)
  uint64_t ticks_per_sec;       // 1000 (informativo)
  volatile uint64_t tsc0, ns0, mult;
  volatile int64_t real_off;    // CLOCK_REALTIME - CLOCK_MONOTONIC
};
_Static_assert(sizeof(struct vdso_vvar) <= 4096, "vvar fits in one page");

#endif