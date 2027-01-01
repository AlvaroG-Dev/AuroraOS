// kernel/cpu.c
#include "cpu.h"
#include "klog.h"

cpu_features_t g_cpu_features = {0};

// Estado FPU/SIMD que guardan las entradas al kernel (isr_stubs.asm y
// syscall_entry.asm). Por omision fxsave (512 B); cpu_simd_init() pasa a xsave
// cuando XCR0 incluye AVX, para no perder las mitades altas de YMM/ZMM.
volatile uint32_t fpu_use_xsave = 0;
volatile uint32_t fpu_xsave_lo = 0;
volatile uint32_t fpu_xsave_hi = 0;
volatile uint32_t fpu_area_size = 512 + 64; // fxsave + holgura de cabecera

// ============================================================================
// CPUID + SIMD
// ============================================================================

static int cpuid_bit(uint32_t leaf, uint32_t sub, int reg, int bit) {
  uint32_t a, b, c, d;
  cpuid(leaf, sub, &a, &b, &c, &d);
  uint32_t v = (reg == 0) ? a : (reg == 1) ? b : (reg == 2) ? c : d;
  return (v >> bit) & 1;
}

static void enable_avx_xcr0(int avx512) {
  uint64_t cr4;
  __asm__ volatile("movq %%cr4, %0" : "=r"(cr4));
  cr4 |= (1ULL << 18);
  __asm__ volatile("movq %0, %%cr4" : : "r"(cr4));

  uint32_t lo, hi;
  __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  lo |= 0x6;
  if (avx512)
    lo |= 0xE0;
  __asm__ volatile("xsetbv" : : "a"(lo), "d"(hi), "c"(0));
}

void cpu_simd_enable_ap(void) {
  if (fpu_use_xsave)
    enable_avx_xcr0((fpu_xsave_lo & 0xE0) == 0xE0);
}

void cpu_simd_init(void) {
  g_cpu_features.sse2 = cpuid_bit(1, 0, 3, 26);
  g_cpu_features.sse3 = cpuid_bit(1, 0, 2, 0);
  g_cpu_features.ssse3 = cpuid_bit(1, 0, 2, 9);
  g_cpu_features.sse41 = cpuid_bit(1, 0, 2, 19);
  g_cpu_features.sse42 = cpuid_bit(1, 0, 2, 20);
  g_cpu_features.avx = cpuid_bit(1, 0, 2, 28);
  g_cpu_features.fma = cpuid_bit(1, 0, 2, 12);

  int has_xsave = cpuid_bit(1, 0, 2, 26);

  g_cpu_features.avx2 = cpuid_bit(7, 0, 1, 5);
  g_cpu_features.avx512f = cpuid_bit(7, 0, 1, 16);
  g_cpu_features.avx512dq = cpuid_bit(7, 0, 1, 17);
  g_cpu_features.avx512bw = cpuid_bit(7, 0, 1, 30);
  g_cpu_features.avx512vl = cpuid_bit(7, 0, 1, 31);

  LOG_INFO("[CPU] SSE2=%d SSE3=%d SSSE3=%d SSE4.1=%d SSE4.2=%d",
           g_cpu_features.sse2, g_cpu_features.sse3, g_cpu_features.ssse3,
           g_cpu_features.sse41, g_cpu_features.sse42);
  LOG_INFO("[CPU] AVX=%d AVX2=%d FMA=%d XSAVE=%d", g_cpu_features.avx,
           g_cpu_features.avx2, g_cpu_features.fma, has_xsave);
  LOG_INFO("[CPU] AVX512F=%d BW=%d VL=%d DQ=%d", g_cpu_features.avx512f,
           g_cpu_features.avx512bw, g_cpu_features.avx512vl,
           g_cpu_features.avx512dq);

  if (!g_cpu_features.sse2) {
    LOG_PANIC("[CPU] SSE2 no detectado. x86_64 inválido.");
    return;
  }

  g_cpu_features.level = CPU_SIMD_SSE2;
  if (g_cpu_features.sse41)
    g_cpu_features.level = CPU_SIMD_SSE41;

  int can_avx = g_cpu_features.avx || g_cpu_features.avx2;

  if (can_avx && has_xsave) {
    int want_avx512 = g_cpu_features.avx512f && g_cpu_features.avx512bw &&
                      g_cpu_features.avx512vl && g_cpu_features.avx512dq;

    enable_avx_xcr0(want_avx512);

    int now_osxsave = cpuid_bit(1, 0, 2, 27);
    g_cpu_features.osxsave = now_osxsave;
    g_cpu_features.xsave_enabled = now_osxsave;
    g_cpu_features.avx512_enabled = want_avx512 && now_osxsave;

    if (now_osxsave) {
      // Tamano del area XSAVE para el XCR0 actual (CPUID.0D.0:EBX) y mascara.
      uint32_t xlo, xhi, a, b, c, d;
      __asm__ volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
      cpuid(0xD, 0, &a, &b, &c, &d);
      if (b >= 576 && b <= 8192) {
        unsigned long fl;
        __asm__ volatile("pushfq; popq %0; cli" : "=r"(fl)::"memory");
        fpu_xsave_lo = xlo;
        fpu_xsave_hi = xhi;
        if (b + 64 > fpu_area_size)
          fpu_area_size = b + 64; // +64: alineacion a 64 en la pila
        __sync_synchronize();
        fpu_use_xsave = 1;
        __asm__ volatile("pushq %0; popfq" ::"r"(fl) : "memory", "cc");
        LOG_INFO("[CPU] Estado FPU en entradas: XSAVE %u B (XCR0=0x%x)", b,
                 xlo);
      }
    }

    if (!now_osxsave) {
      LOG_ERR("[CPU] CR4.OSXSAVE no se aplicó. Dejando AVX deshabilitado.");
      g_cpu_features.avx = g_cpu_features.avx2 = 0;
      g_cpu_features.avx512f = g_cpu_features.avx512bw = 0;
      g_cpu_features.avx512vl = g_cpu_features.avx512dq = 0;
    } else {
      LOG_INFO("[CPU] XCR0 configurado: %s habilitado",
               want_avx512 ? "AVX-512 (SSE+AVX+AVX512)" : "SSE+AVX");
      if (g_cpu_features.avx2) {
        g_cpu_features.level = CPU_SIMD_AVX2;
        if (g_cpu_features.avx512_enabled)
          g_cpu_features.level = CPU_SIMD_AVX512;
      }
    }
  } else if (can_avx && !has_xsave) {
    LOG_WARN("[CPU] AVX en CPUID pero XSAVE=0. No se puede usar AVX.");
    g_cpu_features.avx = g_cpu_features.avx2 = 0;
    g_cpu_features.avx512f = g_cpu_features.avx512bw = 0;
    g_cpu_features.avx512vl = g_cpu_features.avx512dq = 0;
  }

  static const char *names[] = {"scalar", "sse2", "sse4.1", "avx2", "avx512"};
  LOG_INFO("[CPU] SIMD dispatch level: %s", names[g_cpu_features.level]);
}

// ============================================================================
// [Power Management]
// ============================================================================

#define MSR_PM_ENABLE 0x770
#define MSR_HWP_CAPABILITIES 0x771
#define MSR_HWP_REQUEST 0x774
#define MSR_IA32_PERF_STATUS 0x198
#define MSR_IA32_PERF_CTL 0x199
#define MSR_IA32_MISC_ENABLE 0x1A0

// ---------------------------------------------------------------------------
// cpu_dump_cpuid_diag — Dump de CPUID y MSRs de solo lectura.
//
// Solo se llama desde el BSP, una vez, para tener los valores crudos en
// el log. Los APs comparten el mismo silicio, así que su CPUID sería el
// mismo salvo APIC ID. No spamear.
// ---------------------------------------------------------------------------
static int cpu_is_intel(void) {
  uint32_t a, b, c, d;
  cpuid(0, 0, &a, &b, &c, &d);
  return b == 0x756e6547 && d == 0x49656e69 && c == 0x6c65746e;
}

void cpu_dump_cpuid_diag(void) {
  uint32_t eax, ebx, ecx, edx;

  cpuid(0, 0, &eax, &ebx, &ecx, &edx);
  uint32_t max_basic = eax;
  LOG_INFO("[CPUID] max basic leaf = 0x%x", max_basic);

  cpuid(1, 0, &eax, &ebx, &ecx, &edx);
  uint32_t apic_id = (ebx >> 24) & 0xFF;
  LOG_INFO("[CPUID] 1:EAX=0x%08x EBX=0x%08x ECX=0x%08x EDX=0x%08x", eax, ebx,
           ecx, edx);
  LOG_INFO("[CPUID]   APIC ID = %u", apic_id);

  if (max_basic >= 6) {
    cpuid(6, 0, &eax, &ebx, &ecx, &edx);
    LOG_INFO("[CPUID] 6:EAX=0x%08x EBX=0x%08x ECX=0x%08x EDX=0x%08x", eax, ebx,
             ecx, edx);
    LOG_INFO("[CPUID]   bit7  (HWP)          = %u", (eax >> 7) & 1);
    LOG_INFO("[CPUID]   bit13 (HW_FEEDBACK)  = %u", (eax >> 13) & 1);
    LOG_INFO("[CPUID]   bit22 (HWP_EPP)      = %u", (eax >> 22) & 1);
    LOG_INFO("[CPUID]   ECX[0] (APERF/MPERF) = %u", (ecx >> 0) & 1);
  } else {
    LOG_WARN("[CPUID] leaf 6 no soportado (max=%u)", max_basic);
  }

  if (max_basic >= 0x16) {
    cpuid(0x16, 0, &eax, &ebx, &ecx, &edx);
    LOG_INFO("[CPUID] 16:EAX=0x%08x EBX=0x%08x ECX=0x%08x EDX=0x%08x", eax, ebx,
             ecx, edx);
    LOG_INFO("[CPUID]   base=%u MHz max=%u MHz bus=%u MHz", eax & 0xFFFF,
             ebx & 0xFFFF, ecx & 0xFFFF);
  }

  if (!cpu_is_intel()) // en AMD estos MSR no existen (#GP)
    return;
  uint64_t misc = rdmsr(MSR_IA32_MISC_ENABLE);
  LOG_INFO("[MSR] IA32_MISC_ENABLE=0x%lx  EIST=%d  TURBO_DIS=%d",
           (unsigned long)misc, (int)((misc >> 16) & 1),
           (int)((misc >> 38) & 1));

  uint64_t status = rdmsr(MSR_IA32_PERF_STATUS);
  LOG_INFO("[MSR] IA32_PERF_STATUS=0x%lx  ratio=%u", (unsigned long)status,
           (unsigned)((status >> 8) & 0xFF));
  LOG_INFO("[MSR] IA32_PERF_CTL=0x%lx",
           (unsigned long)rdmsr(MSR_IA32_PERF_CTL));
}

// ---------------------------------------------------------------------------
// cpu_detect_pm — Detección temprana. Solo CPUID + lectura de MSR.
//
// Sin escrituras. Se puede llamar antes de tener heap, IDT, etc.
// ---------------------------------------------------------------------------
void cpu_detect_pm(void) {
  uint32_t eax, ebx, ecx, edx;
  uint32_t max_basic;

  cpuid(0, 0, &eax, &ebx, &ecx, &edx);
  max_basic = eax;

  // CPUID.6
  if (max_basic >= 6) {
    cpuid(6, 0, &eax, &ebx, &ecx, &edx);
    g_cpu_features.has_hwp = (eax >> 7) & 1;
    g_cpu_features.has_hwp_feedback = (eax >> 13) & 1;
    g_cpu_features.hwp_epp_supported = (eax >> 22) & 1;
    g_cpu_features.has_aperf_mperf = (ecx >> 0) & 1; // ← CLAVE
  } else {
    g_cpu_features.has_hwp = 0;
    g_cpu_features.has_hwp_feedback = 0;
    g_cpu_features.hwp_epp_supported = 0;
    g_cpu_features.has_aperf_mperf = 0;
  }

  // CPUID.16 — frecuencias nominales.
  if (max_basic >= 0x16) {
    cpuid(0x16, 0, &eax, &ebx, &ecx, &edx);
    g_cpu_features.pm_base_mhz = eax & 0xFFFF;
    g_cpu_features.pm_max_mhz = ebx & 0xFFFF;
    g_cpu_features.pm_bus_mhz = ecx & 0xFFFF;
  } else {
    g_cpu_features.pm_base_mhz = 0;
    g_cpu_features.pm_max_mhz = 0;
    g_cpu_features.pm_bus_mhz = 0;
  }

  // IA32_MISC_ENABLE: EIST. Solo Intel: en AMD leerlo da #GP.
  uint64_t misc = cpu_is_intel() ? rdmsr(MSR_IA32_MISC_ENABLE) : 0;
  g_cpu_features.has_eist = (misc >> 16) & 1;

  LOG_INFO("[PM] HWP=%d HWP_EPP=%d EIST=%d APERF=%d  base=%u max=%u bus=%u MHz",
           g_cpu_features.has_hwp, g_cpu_features.hwp_epp_supported,
           g_cpu_features.has_eist, g_cpu_features.has_aperf_mperf,
           g_cpu_features.pm_base_mhz, g_cpu_features.pm_max_mhz,
           g_cpu_features.pm_bus_mhz);
}

// ---------------------------------------------------------------------------
// cpu_apply_pm_policy — Aplica la política de rendimiento.
//
// Aquí SÍ escribimos MSRs. Requiere que la IDT esté cargada (para que un
// #GP en el wrmsr sea capturable) y que el heap esté inicializado (por si
// el log necesita más de lo que cabe en el ring).
//
// Prioridad:
//   1) HWP si está soportado. Es el método moderno, deja la CPU decidir.
//   2) Si no, forzar el ratio máximo con IA32_PERF_CTL (requiere EIST).
//   3) Si tampoco, dejar constancia y no tocar nada.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Intel sin HWP (Sandy Bridge a Skylake): la frecuencia se pide con
// IA32_PERF_CTL y es POR NUCLEO; el paquete va a la mas alta que pida alguien.
// Muchos portatiles arrancan con EIST apagado en IA32_MISC_ENABLE (la Portege
// R30-A): PERF_CTL no hace nada y la CPU se queda en la frecuencia base, sin
// turbo. Cada CPU lo aplica desde su tick (cpu_perf_tick) tras fijarse la
// politica: asi no importa en que orden arranquen.
// ---------------------------------------------------------------------------
#define MSR_PLATFORM_INFO 0xCE
#define MSR_APERF 0xE8 // ciclos a la frecuencia real (MPERF: a la nominal)
#define MSR_MPERF 0xE7
#define MSR_ENERGY_PERF_BIAS 0x1B0
#define MSR_TURBO_RATIO_LIMIT 0x1AD
#define MSR_POWER_CTL 0x1FC // bit 1: C1E
#define MISC_ENABLE_EIST (1ULL << 16)
#define MISC_ENABLE_EIST_LOCK (1ULL << 20)
#define MISC_ENABLE_TURBO_DIS (1ULL << 38)

static volatile int g_perf_ready; // 1 = las CPUs pueden aplicar su P-state
static int g_perf_epb, g_perf_turbo;
static struct {
  uint64_t aperf, mperf;
  uint32_t mhz;
  uint16_t ticks;
  uint8_t applied;
} __attribute__((aligned(64))) g_perf[MAX_CPUS];

int cpu_running_in_vm(void) {
  uint32_t a, b, c, d;
  cpuid(1, 0, &a, &b, &c, &d);
  return (c >> 31) & 1;
}

static int perf_ctl_supported(void) {
  uint32_t a, b, c, d;
  cpuid(0, 0, &a, &b, &c, &d);
  if (a < 6 || !cpu_is_intel())
    return 0;
  cpuid(1, 0, &a, &b, &c, &d);
  if (((a >> 8) & 0xF) != 6 || !(c & (1u << 7)) || (c >> 31))
    return 0;
  static const uint8_t models[] = {
      0x2A, 0x2D, 0x3A, 0x3E,             // Sandy/Ivy Bridge
      0x3C, 0x3F, 0x45, 0x46,             // Haswell
      0x3D, 0x47, 0x4F, 0x56, 0x4E, 0x5E, // Broadwell, Skylake
  };
  uint32_t model = ((a >> 4) & 0xF) | (((a >> 16) & 0xF) << 4);
  for (unsigned i = 0; i < sizeof(models); i++)
    if (models[i] == model) {
      cpuid(6, 0, &a, &b, &c, &d);
      g_perf_turbo = (a >> 1) & 1;
      g_perf_epb = (c >> 3) & 1;
      return 1;
    }
  return 0;
}

// En la propia CPU. Devuelve el ratio pedido (x100 MHz), o 0.
static uint32_t perf_ctl_apply(void) {
  uint64_t misc = rdmsr(MSR_IA32_MISC_ENABLE);
  if (!(misc & MISC_ENABLE_EIST)) {
    if (misc & MISC_ENABLE_EIST_LOCK)
      return 0;
    wrmsr(MSR_IA32_MISC_ENABLE, misc | MISC_ENABLE_EIST);
  }
  uint32_t ratio = (rdmsr(MSR_PLATFORM_INFO) >> 8) & 0xFF;
  if (g_perf_turbo && !(misc & MISC_ENABLE_TURBO_DIS)) {
    uint32_t t = rdmsr(MSR_TURBO_RATIO_LIMIT) & 0xFF;
    if (t > ratio)
      ratio = t;
  }
  if (!ratio)
    return 0;
  uint64_t ctl = rdmsr(MSR_IA32_PERF_CTL);
  ctl &= ~(0xFFFFULL | (1ULL << 32)); // bit 32: turbo desactivado
  wrmsr(MSR_IA32_PERF_CTL, ctl | ((uint64_t)ratio << 8));
  // En reposo (hlt) el nucleo baja solo a la frecuencia y tension minimas: pedir
  // el turbo no gasta bateria ni calienta mientras no haya trabajo.
  uint64_t pc = rdmsr(MSR_POWER_CTL);
  if (!(pc & 2))
    wrmsr(MSR_POWER_CTL, pc | 2);
  // Sesgo de energia: con "ahorro" la CPU tarda en subir de frecuencia.
  if (g_perf_epb) {
    uint64_t epb = rdmsr(MSR_ENERGY_PERF_BIAS);
    if ((epb & 0xF) > 6)
      wrmsr(MSR_ENERGY_PERF_BIAS, (epb & ~0xFULL) | 6);
  }
  return ratio;
}

// Desde el tick de cada CPU: aplica la politica una vez y, cada segundo, mide a
// que frecuencia ha ido de verdad mientras no dormia.
void cpu_perf_tick(int cpu) {
  if (!__atomic_load_n(&g_perf_ready, __ATOMIC_ACQUIRE))
    return;
  if (!g_perf[cpu].applied) {
    g_perf[cpu].applied = 1;
    if (g_cpu_features.pstate_forced == 2)
      perf_ctl_apply();
  }
  if (++g_perf[cpu].ticks < 1000)
    return;
  g_perf[cpu].ticks = 0;
  uint64_t a = rdmsr(MSR_APERF), m = rdmsr(MSR_MPERF);
  uint64_t da = a - g_perf[cpu].aperf, dm = m - g_perf[cpu].mperf;
  if (g_perf[cpu].mperf && dm > 1000 && da < (1ULL << 40))
    g_perf[cpu].mhz =
        (uint32_t)(da * (klog_get_tsc_freq() / 1000000ull) / dm);
  g_perf[cpu].aperf = a;
  g_perf[cpu].mperf = m;
}

// MHz medidos en el ultimo segundo, o 0 si no se sabe.
uint32_t cpu_cur_mhz(int cpu) {
  return cpu >= 0 && cpu < MAX_CPUS ? g_perf[cpu].mhz : 0;
}

static void cpu_apply_pm_policy_bsp(void);
void cpu_apply_pm_policy(void) {
  cpu_apply_pm_policy_bsp();
  if (g_cpu_features.has_aperf_mperf && !cpu_running_in_vm())
    __atomic_store_n(&g_perf_ready, 1, __ATOMIC_RELEASE);
}

static void cpu_apply_pm_policy_bsp(void) {
  if (g_cpu_features.has_hwp) {
    wrmsr(MSR_PM_ENABLE, 1);

    uint64_t pm_enable = rdmsr(MSR_PM_ENABLE);
    if ((pm_enable & 1) == 0) {
      LOG_ERR("[PM] IA32_PM_ENABLE no se aplicó (leído 0x%lx)",
              (unsigned long)pm_enable);
      g_cpu_features.has_hwp = 0;
    } else {
      uint64_t caps = rdmsr(MSR_HWP_CAPABILITIES);
      uint8_t highest = (caps >> 0) & 0xFF;
      uint8_t lowest = (caps >> 24) & 0xFF;

      g_cpu_features.hwp_highest = highest;
      g_cpu_features.hwp_lowest = lowest;

      LOG_INFO("[PM] HWP caps: highest=%u lowest=%u", highest, lowest);

      uint64_t req = ((uint64_t)lowest) | ((uint64_t)highest << 8) |
                     ((uint64_t)highest << 16);
      wrmsr(MSR_HWP_REQUEST, req);

      g_cpu_features.hwp_active = 1;
      LOG_INFO("[PM] HWP activado (min=%u max=%u)", lowest, highest);
      return;
    }
  }

  if (perf_ctl_supported()) {
    uint32_t ratio = perf_ctl_apply();
    if (ratio) {
      g_cpu_features.has_eist = 1;
      g_cpu_features.pstate_forced = 2; // el resto de CPUs, en cpu_perf_tick
      LOG_INFO("[PM] IA32_PERF_CTL: hasta %u MHz en todas las CPUs (base %u, "
               "turbo %s)",
               ratio * 100,
               (unsigned)((rdmsr(MSR_PLATFORM_INFO) >> 8) & 0xFF) * 100,
               g_perf_turbo ? "si" : "no");
      return;
    }
  }

  // Fallback: IA32_PERF_CTL
  if (g_cpu_features.pm_max_mhz > 0 && g_cpu_features.pm_bus_mhz > 0 &&
      g_cpu_features.has_eist) {
    uint32_t ratio = g_cpu_features.pm_max_mhz / g_cpu_features.pm_bus_mhz;
    if (ratio > 0 && ratio < 255) {
      uint64_t ctl = rdmsr(MSR_IA32_PERF_CTL);
      ctl = (ctl & ~0xFF00ULL) | ((uint64_t)ratio << 8);
      wrmsr(MSR_IA32_PERF_CTL, ctl);
      g_cpu_features.pstate_forced = 1;
      LOG_INFO("[PM] IA32_PERF_CTL ratio=%u (~%u MHz) forzado", ratio,
               ratio * g_cpu_features.pm_bus_mhz);
    }
  } else if (!g_cpu_features.has_eist) {
    LOG_WARN("[PM] EIST deshabilitado en la BIOS.");
  } else {
    // [FIX] No es un error, muchas laptops no exponen CPUID.16
    LOG_INFO("[PM] CPUID.16 no soportado. Delegando control a ACPI.");
  }
}

// ---------------------------------------------------------------------------
// cpu_hwp_init_ap — Versión reducida para APs.
//
// Se llama desde ap_entry DESPUÉS de idt_load(), para que cualquier #GP
// en un wrmsr sea capturable. Repite la política ya elegida por el BSP:
//   - Si g_cpu_features.hwp_active, activa HWP en este core.
//   - Si g_cpu_features.pstate_forced, aplica el mismo ratio.
//   - Si no hay política, no toca nada.
//
// No hace diagnóstico APERF/MPERF (ya lo hizo el BSP).
// ---------------------------------------------------------------------------
void cpu_hwp_init_ap(void) {
  if (g_cpu_features.hwp_active) {
    wrmsr(MSR_PM_ENABLE, 1);

    uint64_t caps = rdmsr(MSR_HWP_CAPABILITIES);

    // Layout correcto (ver cpu_apply_pm_policy).
    uint8_t highest = (caps >> 0) & 0xFF;
    uint8_t lowest = (caps >> 24) & 0xFF;

    uint64_t req = ((uint64_t)lowest) | ((uint64_t)highest << 8) |
                   ((uint64_t)highest << 16);
    wrmsr(MSR_HWP_REQUEST, req);
    return;
  }

  if (g_cpu_features.pstate_forced == 1 && g_cpu_features.pm_bus_mhz > 0 &&
      g_cpu_features.pm_max_mhz > 0) {
    uint32_t ratio = g_cpu_features.pm_max_mhz / g_cpu_features.pm_bus_mhz;
    if (ratio > 0 && ratio < 255) {
      uint64_t ctl = rdmsr(MSR_IA32_PERF_CTL);
      ctl = (ctl & ~0xFF00ULL) | ((uint64_t)ratio << 8);
      wrmsr(MSR_IA32_PERF_CTL, ctl);
    }
  }
}
// ============================================================================
// [SEC] CR4: SMEP / SMAP / UMIP (se detecta por CPUID; sin la caracteristica
// simplemente no se activa). Plan_Seguridad.md S2.
// ============================================================================
#include "cmdline.h"
#include "string.h"

#define CR4_UMIP (1ULL << 11)
#define CR4_SMEP (1ULL << 20)
#define CR4_SMAP (1ULL << 21)

static uint64_t g_cr4_hardening;

static uint64_t sec_read_cr4(void) {
  uint64_t v;
  __asm__ volatile("movq %%cr4, %0" : "=r"(v));
  return v;
}

void cpu_harden_bsp(void) {
  uint64_t cr4 = sec_read_cr4();
  uint32_t a, b, c, d;
  cpuid(0, 0, &a, &b, &c, &d);
  int umip_hw = 0;
  if (a >= 7) {
    cpuid(7, 0, &a, &b, &c, &d);
    umip_hw = (c >> 2) & 1;
  }
  // UMIP (sgdt/sidt/sldt/smsw/str prohibidos en ring 3): opt-in con sec.umip=1
  // porque aun no se emulan (Linux los emula con valores falsos); algun
  // programa antiguo o de Wine puede usarlos.
  char v[8] = {0};
  int want_umip = cmdline_get("sec.umip", v, sizeof(v)) == 1 && v[0] == '1';
  if (umip_hw && want_umip) {
    cr4 |= CR4_UMIP;
    __asm__ volatile("movq %0, %%cr4" : : "r"(cr4));
  }
  g_cr4_hardening = cr4 & (CR4_UMIP | CR4_SMEP | CR4_SMAP);
  LOG_INFO("[SEC] CPU0 CR4: SMEP=%d SMAP=%d UMIP=%d (UMIP hw=%d, sec.umip=%d)",
           !!(cr4 & CR4_SMEP), !!(cr4 & CR4_SMAP), !!(cr4 & CR4_UMIP), umip_hw,
           want_umip);
}

void cpu_harden_ap(int cpu) {
  uint64_t cr4 = sec_read_cr4() | g_cr4_hardening;
  __asm__ volatile("movq %0, %%cr4" : : "r"(cr4));
  cr4 = sec_read_cr4();
  LOG_INFO("[SEC] CPU%d CR4: SMEP=%d SMAP=%d UMIP=%d", cpu, !!(cr4 & CR4_SMEP),
           !!(cr4 & CR4_SMAP), !!(cr4 & CR4_UMIP));
}

#include "test.h"
static void sec_cr4_selftest(void) {
  uint64_t cr4 = sec_read_cr4();
  if (cpu_has_smep())
    TEST_ASSERT(cr4 & CR4_SMEP, "SMEP: CR4.SMEP activo en CPU con SMEP");
  else
    TEST_ASSERT(!(cr4 & CR4_SMEP), "SMEP: CR4.SMEP apagado sin soporte");
  if (cpu_has_smap())
    TEST_ASSERT(cr4 & CR4_SMAP, "SMAP: CR4.SMAP activo en CPU con SMAP");
  else
    TEST_ASSERT(!(cr4 & CR4_SMAP), "SMAP: CR4.SMAP apagado sin soporte");
  TEST_ASSERT(cpu_smap_enabled == !!(cr4 & CR4_SMAP),
              "SMAP: stac/clac parcheados si y solo si no hay SMAP");
}
REGISTER_TEST("security: CR4 SMEP/SMAP coherente con CPUID", sec_cr4_selftest);

#include "paging.h"
#include "memlayout.h"
// [SEC] W^X del kernel: permisos reales de las paginas de la imagen.
static void sec_wx_selftest(void) {
  extern uint8_t __text_start, __text_end, __rodata_start, __data_start;
  extern uint8_t _kernel_end;
  char wv[8] = {0};
  if (cmdline_get("sec.wx", wv, sizeof(wv)) == 1 && wv[0] == '0')
    return; // desactivado a proposito
  uint64_t t = (uint64_t)&__text_start + 0x1000;
  uint64_t tl = ((uint64_t)&__text_end - 0x1000) & ~0xFFFULL;
  uint64_t r = (uint64_t)&__rodata_start;
  uint64_t d = (uint64_t)&__data_start;
  uint64_t f;
  f = paging_kernel_leaf_flags(t);
  TEST_ASSERT((f & PTE_PRESENT) && !(f & PTE_WRITABLE) && !(f & PTE_NX),
              ".text: RX (flags %lx)", (unsigned long)f);
  f = paging_kernel_leaf_flags(tl);
  TEST_ASSERT(!(f & PTE_WRITABLE) && !(f & PTE_NX), ".text final: RX (%lx)",
              (unsigned long)f);
  f = paging_kernel_leaf_flags(r);
  TEST_ASSERT(!(f & PTE_WRITABLE) && (f & PTE_NX), ".rodata: RO+NX (%lx)",
              (unsigned long)f);
  f = paging_kernel_leaf_flags(d);
  TEST_ASSERT((f & PTE_WRITABLE) && (f & PTE_NX), ".data: RW+NX (%lx)",
              (unsigned long)f);
  f = paging_kernel_leaf_flags((uint64_t)&_kernel_end - 0x1000);
  TEST_ASSERT((f & PTE_NX), "bss: NX (%lx)", (unsigned long)f);
  // Alias en el mapa fisico directo: ni escribible ni ejecutable.
  f = paging_kernel_leaf_flags(PHYS_MAP_BASE + (t - KERNEL_VMA));
  TEST_ASSERT(!(f & PTE_WRITABLE) && (f & PTE_NX), "alias de .text: RO+NX (%lx)",
              (unsigned long)f);
  // Ninguna pagina de la imagen es a la vez escribible y ejecutable.
  int wx = 0;
  for (uint64_t va = (uint64_t)&__text_start & ~0xFFFULL; va < (uint64_t)&_kernel_end;
       va += 0x1000) {
    f = paging_kernel_leaf_flags(va);
    if ((f & PTE_PRESENT) && (f & PTE_WRITABLE) && !(f & PTE_NX))
      wx++;
  }
  TEST_ASSERT(wx == 0, "paginas W+X en la imagen: %d", wx);
}
REGISTER_TEST("security: W^X de la imagen del kernel", sec_wx_selftest);

#include "kur_loader.h"
// [SEC] W^X en modulos .kur cargados: ninguna pagina escribible y ejecutable.
static void sec_modwx_selftest(void) {
  char wv[8] = {0};
  if (cmdline_get("sec.modwx", wv, sizeof(wv)) == 1 && wv[0] == '0')
    return;
  int mods = 0, wx = 0;
  for (int i = 0; i < KUR_MAX_MODULES; i++) {
    struct kur_module *m = kur_loader_get(i);
    if (!m || !m->base_va)
      continue;
    mods++;
    for (uint64_t va = m->base_va; va < m->base_va + m->base_size; va += 0x1000) {
      uint64_t f = paging_kernel_leaf_flags(va);
      if ((f & PTE_PRESENT) && (f & PTE_WRITABLE) && !(f & PTE_NX))
        wx++;
    }
  }
  TEST_ASSERT(wx == 0, "%d paginas W+X en %d modulos .kur", wx, mods);
}
REGISTER_TEST("security: W^X de los modulos .kur", sec_modwx_selftest);
