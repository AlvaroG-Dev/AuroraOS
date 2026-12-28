// kernel/vdso/vdso_user.c
//
// vDSO de Aurora: funciones que glibc llama en userspace en lugar de la
// syscall, si las encuentra en el ELF de AT_SYSINFO_EHDR. Lee la hora del TSC
// con los parametros de la pagina vvar (nanosegundos, sin entrar al kernel).
//
// Sin datos globales, GOT ni relocaciones: la pagina vvar esta en una
// direccion fija (VVAR_VMA_BASE) y el kernel copia el blob tal cual.
#include "vdso_defs.h"

#define EXPORT __attribute__((visibility("default")))
#define NSEC 1000000000ULL

struct ts {
  int64_t sec, nsec;
};
struct tv {
  int64_t sec, usec;
};
struct tz {
  int32_t west, dst;
};

static inline long sys3(long n, long a, long b, long c) {
  long r;
  __asm__ volatile("syscall"
                   : "=a"(r)
                   : "a"(n), "D"(a), "S"(b), "d"(c)
                   : "rcx", "r11", "memory");
  return r;
}

static inline const struct vdso_vvar *vvar(void) {
  return (const struct vdso_vvar *)VVAR_VMA_BASE;
}

enum { MONO, REAL, MONO_COARSE, REAL_COARSE };

// 1 y *ns, o 0 si no hay reloj en la pagina.
static inline int read_clock(int what, uint64_t *ns) {
  const struct vdso_vvar *v = vvar();
  for (;;) {
    uint32_t s = __atomic_load_n(&v->seq, __ATOMIC_ACQUIRE);
    if (s & 1) {
      __asm__ volatile("pause");
      continue;
    }
    uint32_t mode = v->clock_mode;
    if (mode == VDSO_CLOCK_NONE)
      return 0;
    uint64_t r;
    if (what == REAL_COARSE || (what == REAL && mode == VDSO_CLOCK_TICK)) {
      r = v->real_ns;
    } else if (what == MONO_COARSE || mode == VDSO_CLOCK_TICK) {
      r = v->mono_ns;
    } else {
      uint32_t lo, hi;
      __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
      int64_t d = (int64_t)((((uint64_t)hi << 32) | lo) - v->tsc0);
      r = v->ns0;
      if (d > 0)
        r += (uint64_t)(((unsigned __int128)(uint64_t)d * v->mult) >> 32);
      if (what == REAL)
        r += (uint64_t)v->real_off;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&v->seq, __ATOMIC_RELAXED) == s) {
      *ns = r;
      return 1;
    }
  }
}

EXPORT int __vdso_clock_gettime(int clk, struct ts *tp) {
  int what;
  uint64_t ns;
  switch (clk) {
  case 0: // REALTIME
    what = REAL;
    break;
  case 1: // MONOTONIC
  case 4: // MONOTONIC_RAW
  case 7: // BOOTTIME
    what = MONO;
    break;
  case 5: // REALTIME_COARSE
    what = REAL_COARSE;
    break;
  case 6: // MONOTONIC_COARSE
    what = MONO_COARSE;
    break;
  default:
    return (int)sys3(228, clk, (long)tp, 0);
  }
  if (!read_clock(what, &ns))
    return (int)sys3(228, clk, (long)tp, 0);
  tp->sec = (int64_t)(ns / NSEC);
  tp->nsec = (int64_t)(ns % NSEC);
  return 0;
}

EXPORT int __vdso_gettimeofday(struct tv *tv, struct tz *tz) {
  uint64_t ns;
  if (!read_clock(REAL, &ns))
    return (int)sys3(96, (long)tv, (long)tz, 0);
  if (tv) {
    tv->sec = (int64_t)(ns / NSEC);
    tv->usec = (int64_t)(ns % NSEC / 1000);
  }
  if (tz)
    tz->west = tz->dst = 0;
  return 0;
}

EXPORT int64_t __vdso_time(int64_t *t) {
  uint64_t ns;
  if (!read_clock(REAL_COARSE, &ns))
    return sys3(201, (long)t, 0, 0);
  int64_t s = (int64_t)(ns / NSEC);
  if (t)
    *t = s;
  return s;
}

// La vvar no tiene el numero de CPU (es la misma pagina para todas): el stub
// que habia contestaba siempre 0, y quien reparte datos por CPU lo creia.
EXPORT int __vdso_getcpu(unsigned *cpu, unsigned *node, void *unused) {
  return (int)sys3(309, (long)cpu, (long)node, (long)unused);
}
