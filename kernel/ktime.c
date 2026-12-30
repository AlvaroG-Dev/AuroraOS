// kernel/ktime.c - ver ktime.h
#include "ktime.h"
#include "acpi.h"
#include "cpu.h"
#include "klog.h"
#include "spinlock.h"
#include "time.h"
#include "vdso.h"
#include "vdso/vdso_defs.h"
#include <stddef.h>

// ns = ns0 + ((tsc - tsc0) * mult >> 32). Escriben ktime_init (antes de haber
// otras CPUs), el tick de la CPU 0 y ktime_set_real_ns, siempre con g_wlock;
// los lectores reintentan si g_seq cambia.
static volatile uint32_t g_seq;
static spinlock_t g_wlock;
static volatile int g_hres;
static uint64_t g_tsc0, g_ns0, g_mult, g_freq;
static volatile int64_t g_real_off;

// lfence: el TSC no se lee antes que lo que va delante en el programa.
static inline uint64_t rdtsc_ordered(void) {
  uint32_t lo, hi;
  __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
  return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t cyc_to_ns(uint64_t tsc, uint64_t tsc0, uint64_t ns0,
                                 uint64_t mult) {
  // Otra CPU pudo mover la base unos ciclos por delante de este TSC.
  if ((int64_t)(tsc - tsc0) < 0)
    return ns0;
  return ns0 + (uint64_t)(((unsigned __int128)(tsc - tsc0) * mult) >> 32);
}

static inline uint64_t ns_mult(uint64_t hz) {
  return (uint64_t)(((unsigned __int128)1000000000ULL << 32) / hz);
}

int ktime_hres(void) { return g_hres; }

uint64_t ktime_ns(void) {
  for (;;) {
    uint32_t s = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
    if (!(s & 1)) {
      uint64_t ns;
      if (g_hres)
        ns = cyc_to_ns(rdtsc_ordered(), g_tsc0, g_ns0, g_mult);
      else
        ns = tick_count * NSEC_PER_TICK;
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      if (__atomic_load_n(&g_seq, __ATOMIC_RELAXED) == s)
        return ns;
    }
    __asm__ volatile("pause");
  }
}

static unsigned long write_begin(void) {
  unsigned long fl = spin_lock_irqsave(&g_wlock);
  __atomic_store_n(&g_seq, g_seq + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return fl;
}

static void write_end(unsigned long fl) {
  __atomic_store_n(&g_seq, g_seq + 1, __ATOMIC_RELEASE);
  spin_unlock_irqrestore(&g_wlock, fl);
}

int64_t ktime_real_offset_ns(void) {
  return __atomic_load_n(&g_real_off, __ATOMIC_RELAXED);
}

int64_t ktime_real_ns(void) {
  return (int64_t)ktime_ns() + ktime_real_offset_ns();
}

void ktime_set_real_ns(int64_t real_ns) {
  __atomic_store_n(&g_real_off, real_ns - (int64_t)ktime_ns(),
                   __ATOMIC_RELAXED);
  vdso_update_clock();
}

// a * b / c con intermedio de 128 bits, saturado (el kernel no enlaza libgcc).
static uint64_t mul_div(uint64_t a, uint64_t b, uint64_t c) {
  unsigned __int128 p = (unsigned __int128)a * b;
  uint64_t hi = (uint64_t)(p >> 64), lo = (uint64_t)p;
  if (hi >= c)
    return UINT64_MAX;
  __asm__("divq %2" : "+a"(lo), "+d"(hi) : "r"(c) : "cc");
  return lo;
}

uint64_t ktime_after(uint64_t rel_ns) {
  uint64_t now = ktime_ns();
  return rel_ns >= KTIME_FOREVER - now ? KTIME_FOREVER : now + rel_ns;
}

uint64_t ktime_from_ts(int64_t sec, int64_t nsec) {
  // Tope como KTIME_MAX de Linux (~292 anos): cabe en int64_t.
  if (sec >= INT64_MAX / 1000000000LL)
    return INT64_MAX;
  return (uint64_t)sec * 1000000000ULL + (uint64_t)nsec;
}

// ---------------------------------------------------------------------------
// Arranque
// ---------------------------------------------------------------------------
// Un TSC que cambia con el P-state o se para en C-states no sirve de reloj.
// "Invariante" lo dice CPUID.80000007H:EDX[8]; los hipervisores no siempre lo
// anuncian (QEMU TCG no lo hace), pero alli el TSC lo da el anfitrion.
static int tsc_usable(void) {
  uint32_t a, b, c, d;
  cpuid(1, 0, &a, &b, &c, &d);
  if (c & (1u << 31))
    return 1;
  cpuid(0x80000000u, 0, &a, &b, &c, &d);
  if (a < 0x80000007u)
    return 0;
  cpuid(0x80000007u, 0, &a, &b, &c, &d);
  return (d >> 8) & 1;
}

static int g_freq_exact; // CPUID.15H con cristal: no hace falta afinar

void ktime_init(uint64_t tsc_hz) {
  if (g_hres || tsc_hz == 0)
    return;
  if (!tsc_usable()) {
    LOG_WARN("[KTIME] TSC no invariante: reloj por ticks de 1 ms");
    return;
  }
  uint32_t a, b, c, d;
  cpuid(0, 0, &a, &b, &c, &d);
  if (a >= 0x15) {
    cpuid(0x15, 0, &a, &b, &c, &d);
    if (a && b && c) {
      uint64_t hz = (uint64_t)c * b / a;
      g_freq_exact = hz / 1000 == tsc_hz / 1000;
    }
  }
  unsigned long fl = write_begin();
  g_freq = tsc_hz;
  g_mult = ns_mult(tsc_hz);
  // Continua donde iba tick_count (que ya pudo contar plazos).
  g_ns0 = tick_count * NSEC_PER_TICK;
  g_tsc0 = rdtsc_ordered();
  g_hres = 1;
  write_end(fl);
  LOG_INFO("[KTIME] reloj por TSC a %lu kHz%s", (unsigned long)(tsc_hz / 1000),
           g_freq_exact ? " (CPUID)" : "");
}

// Cambia la frecuencia sin salto: la nueva recta parte del valor actual.
static void ktime_set_freq(uint64_t hz) {
  unsigned long fl = write_begin();
  uint64_t tsc = rdtsc_ordered();
  g_ns0 = cyc_to_ns(tsc, g_tsc0, g_ns0, g_mult);
  g_tsc0 = tsc;
  g_freq = hz;
  g_mult = ns_mult(hz);
  write_end(fl);
  klog_set_tsc_freq(hz);
}

static void ktime_mark_unstable(const char *why) {
  unsigned long fl = write_begin();
  int was = g_hres;
  g_hres = 0;
  // Sin retroceder: el siguiente tick entero.
  uint64_t t = cyc_to_ns(rdtsc_ordered(), g_tsc0, g_ns0, g_mult) / NSEC_PER_TICK + 1;
  if (was && t > tick_count)
    tick_count = t;
  write_end(fl);
  if (was)
    LOG_WARN("[KTIME] TSC no fiable (%s): reloj por ticks de 1 ms", why);
}

// ---------------------------------------------------------------------------
// Ajuste fino con el PM timer (3,579545 MHz, cristal propio). La calibracion
// de arranque cuenta 50 ms de PIT por interrupciones y puede errar un 0,5 %:
// minutos al dia. Como Linux (tsc_refine_calibration_work), se mide despues un
// intervalo largo, sin parar el arranque.
// ---------------------------------------------------------------------------
#define PMTMR_HZ 3579545ULL
#define PMTMR_MASK 0xFFFFFFu // 24 bits: da la vuelta cada 4,68 s
#define REFINE_MS 3000

static inline uint32_t pm_inl(uint16_t port) {
  uint32_t v;
  __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}

// Pareja (TSC, PM) con la menor incertidumbre de varios intentos.
static uint64_t pm_sample(uint16_t port, uint64_t *tsc) {
  uint64_t best = UINT64_MAX, pm = 0;
  for (int i = 0; i < 5; i++) {
    uint64_t t0 = rdtsc_ordered();
    uint32_t v = pm_inl(port) & PMTMR_MASK;
    uint64_t t1 = rdtsc_ordered();
    if (t1 - t0 < best) {
      best = t1 - t0;
      pm = v;
      *tsc = t0 + (t1 - t0) / 2;
    }
  }
  return pm;
}

int ktime_pm_sample(uint64_t *tsc, uint64_t *pm) {
  uint16_t port = (uint16_t)acpi_get_fadt()->pm_tmr_blk;
  if (!port)
    return 0;
  *pm = pm_sample(port, tsc);
  return 1;
}

uint64_t ktime_pm_tsc_hz(uint64_t tsc_a, uint64_t pm_a, uint64_t tsc_b,
                         uint64_t pm_b) {
  uint64_t dpm = (pm_b - pm_a) & PMTMR_MASK;
  if (dpm < PMTMR_HZ / 200 || tsc_b <= tsc_a) // menos de 5 ms: no vale
    return 0;
  return mul_div(tsc_b - tsc_a, PMTMR_HZ, dpm);
}

static void ktime_refine(void) {
  static int state; // 0 sin empezar, 1 midiendo, 2 hecho
  static uint64_t tsc_a, pm_a, tick_a;
  if (state == 2)
    return;
  uint16_t port = (uint16_t)acpi_get_fadt()->pm_tmr_blk;
  if (g_freq_exact || (state == 0 && tick_count > 20000)) {
    state = 2;
    return;
  }
  if (!port)
    return; // ACPI aun sin leer
  if (state == 0) {
    pm_a = pm_sample(port, &tsc_a);
    tick_a = tick_count;
    state = 1;
    return;
  }
  if (tick_count - tick_a < REFINE_MS)
    return;
  state = 2;
  uint64_t tsc_b, pm_b = pm_sample(port, &tsc_b);
  uint64_t dpm = (pm_b - pm_a) & PMTMR_MASK;
  uint64_t old = g_freq;
  // Entre REFINE_MS y una vuelta del contador; si el tick se retraso mas, la
  // medida no vale.
  if (tick_count - tick_a > REFINE_MS + 1000 ||
      dpm < PMTMR_HZ * REFINE_MS / 1000 * 95 / 100) {
    LOG_WARN("[KTIME] PM timer no valido para afinar el TSC (dpm=%lu)",
             (unsigned long)dpm);
    return;
  }
  uint64_t hz = mul_div(tsc_b - tsc_a, PMTMR_HZ, dpm);
  uint64_t diff = hz > old ? hz - old : old - hz;
  if (diff > old / 50) { // > 2 %: algo va mal, no fiarse
    LOG_WARN("[KTIME] afinado descartado: %lu kHz frente a %lu kHz",
             (unsigned long)(hz / 1000), (unsigned long)(old / 1000));
    return;
  }
  ktime_set_freq(hz);
  LOG_INFO("[KTIME] TSC afinado con el PM timer: %lu.%03lu MHz (antes %lu.%03lu)",
           (unsigned long)(hz / 1000000), (unsigned long)(hz / 1000 % 1000),
           (unsigned long)(old / 1000000), (unsigned long)(old / 1000 % 1000));
}

// ---------------------------------------------------------------------------
// TSC a la par entre CPUs. Cada CPU publica el suyo en cada tick; leido antes
// que el propio, el publicado por otra CPU nunca puede ser mayor.
// ---------------------------------------------------------------------------
#define WARP_CHECK_TICKS 5000
static volatile uint64_t g_pub_tsc[MAX_CPUS];
static uint32_t g_warp_n[MAX_CPUS];

static void warp_check(int cpu) {
  if (g_warp_n[cpu] >= WARP_CHECK_TICKS)
    return;
  g_warp_n[cpu]++;
  uint64_t max = 0;
  for (int i = 0; i < MAX_CPUS; i++) {
    uint64_t v = __atomic_load_n(&g_pub_tsc[i], __ATOMIC_ACQUIRE);
    if (i != cpu && v > max)
      max = v;
  }
  uint64_t now = rdtsc_ordered();
  __atomic_store_n(&g_pub_tsc[cpu], now, __ATOMIC_RELEASE);
  if (max > now && max - now > g_freq / 1000000) // > 1 us
    ktime_mark_unstable("las CPUs no van a la par");
}

void ktime_tick(int cpu) {
  if (!g_hres || cpu < 0 || cpu >= MAX_CPUS)
    return;
  warp_check(cpu);
  if (cpu == 0)
    ktime_refine();
}

void ktime_fill_vvar(struct vdso_vvar *v) {
  // La CPU 0 y ktime_set_real_ns pueden coincidir: se serializan aqui, y los
  // dos contadores (el de aqui y el de la pagina) avanzan juntos.
  unsigned long fl = spin_lock_irqsave(&g_wlock);
  int64_t off = g_real_off;
  uint64_t mono = g_hres ? cyc_to_ns(rdtsc_ordered(), g_tsc0, g_ns0, g_mult)
                         : tick_count * NSEC_PER_TICK;
  __atomic_store_n(&v->seq, v->seq + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  v->clock_mode = off > 0 ? (g_hres ? VDSO_CLOCK_TSC : VDSO_CLOCK_TICK)
                          : VDSO_CLOCK_NONE;
  v->mono_ns = mono;
  v->real_ns = mono + (uint64_t)off;
  v->tsc0 = g_tsc0;
  v->ns0 = g_ns0;
  v->mult = g_mult;
  v->real_off = off;
  __atomic_store_n(&v->seq, v->seq + 1, __ATOMIC_RELEASE);
  spin_unlock_irqrestore(&g_wlock, fl);
}
