// kernel/nmi_wd.c - vigilante de bloqueos duros.
//
// Con aur.nmiwd=1, cada CPU programa el contador de rendimiento 0 (ciclos de
// reloj sin parar, evento 0x3C) para desbordar cada ~0,5 s y entregar un NMI.
// Un NMI llega aunque la CPU tenga las interrupciones desactivadas, asi que
// detecta lo que el timer no puede: una CPU atascada con IF=0 (cerrojo
// muerto, espera de hardware). En cada NMI se anota el rip de esa CPU y se
// compara el contador de ticks de su timer: si no avanza en varios NMIs
// seguidos, hay bloqueo duro y se hace panic con el rip/pila de la CPU
// atascada y las muestras de las demas. Una CPU en reposo (hlt) no cuenta
// ciclos y no genera NMI: solo vigila CPUs ocupadas.
#include "nmi_wd.h"
#include "apic.h"
#include "cmdline.h"
#include "cpu.h"
#include "klog.h"
#include "ksyms.h"
#include "panic.h"

#define NMI_WD_MAXCPU 64
#define MSR_PERFEVTSEL0 0x186
#define MSR_PMC0 0xC1
#define MSR_GLOBAL_STATUS 0x38E
#define MSR_GLOBAL_CTRL 0x38F
#define MSR_GLOBAL_OVF_CTRL 0x390
#define NMI_PERIOD_CYCLES 1000000000LL /* ~0,3-0,5 s */
#define NMI_STUCK_LIMIT 5              /* NMIs sin ticks => bloqueo */

extern volatile uint64_t lapic_ticks_per_cpu[];

static int g_enabled = -1;
static uint8_t g_armed[NMI_WD_MAXCPU];
static uint64_t g_last_ticks[NMI_WD_MAXCPU];
static uint32_t g_stuck[NMI_WD_MAXCPU];
static uint64_t g_rip[NMI_WD_MAXCPU];
static uint64_t g_rsp[NMI_WD_MAXCPU];

static int pmu_ok(void) {
  uint32_t a, b, c, d;
  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0));
  if (a < 0xA)
    return 0;
  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0xA), "c"(0));
  return (a & 0xFF) >= 1 && ((a >> 8) & 0xFF) >= 1 && !(b & 1); /* ev. 0x3C disponible */
}

static void arm(void) {
  wrmsr(MSR_PERFEVTSEL0, 0);
  wrmsr(MSR_PMC0, (uint64_t)(-NMI_PERIOD_CYCLES));
  lapic_write(LAPIC_REG_LVT_PERF, LAPIC_LVT_DELIVERY_NMI);
  /* evento 0x3C (ciclos), USR|OS, INT (NMI al desbordar), EN */
  wrmsr(MSR_PERFEVTSEL0, 0x3CULL | (1ULL << 16) | (1ULL << 17) | (1ULL << 20) | (1ULL << 22));
}

void nmi_wd_tick_init(void) {
  int cpu = smp_processor_id();

  if (g_enabled == 0 || cpu >= NMI_WD_MAXCPU || g_armed[cpu])
    return;
  if (g_enabled < 0) {
    char v[8];
    g_enabled = cmdline_get("aur.nmiwd", v, sizeof(v)) && v[0] == '1' && pmu_ok();
    if (!g_enabled)
      return;
    LOG_INFO("[NMIWD] vigilante de bloqueos duros activo (NMI por PMU cada ~0,4 s)");
  }
  g_armed[cpu] = 1;
  g_last_ticks[cpu] = lapic_ticks_per_cpu[cpu];
  arm();
}

int nmi_wd_handle(registers_t *regs) {
  int cpu = smp_processor_id();

  if (g_enabled <= 0 || cpu >= NMI_WD_MAXCPU || !g_armed[cpu])
    return 0;
  if (!(rdmsr(MSR_GLOBAL_STATUS) & 1))
    return 0; /* no fue nuestro contador */
  wrmsr(MSR_GLOBAL_OVF_CTRL, 1);
  if (panic_in_progress()) { /* ya hay panic: no molestar mientras imprime */
    wrmsr(MSR_PERFEVTSEL0, 0);
    return 1;
  }
  wrmsr(MSR_PMC0, (uint64_t)(-NMI_PERIOD_CYCLES));
  lapic_write(LAPIC_REG_LVT_PERF, LAPIC_LVT_DELIVERY_NMI);

  g_rip[cpu] = regs->rip;
  g_rsp[cpu] = regs->rsp;
  uint64_t t = lapic_ticks_per_cpu[cpu];
  if (t != g_last_ticks[cpu]) {
    g_last_ticks[cpu] = t;
    g_stuck[cpu] = 0;
    return 1;
  }
  if (++g_stuck[cpu] >= NMI_STUCK_LIMIT)
    panic(regs, "NMI watchdog: CPU%d sin ticks de timer durante %u NMIs (bloqueo duro)", cpu,
          (unsigned)g_stuck[cpu]);
  return 1;
}

void nmi_wd_dump(void) {
  char sym[96];

  if (g_enabled <= 0)
    return;
  for (int c = 0; c < NMI_WD_MAXCPU; c++) {
    if (!g_armed[c] || !g_rip[c])
      continue;
    sym[0] = 0;
    kernel_symbolize(g_rip[c], sym, sizeof(sym));
    LOG_PANIC("==> cpu%d ultima muestra NMI: rip=0x%lx %s (tick %lu, atascada %u)", c,
              (unsigned long)g_rip[c], sym, (unsigned long)g_last_ticks[c], g_stuck[c]);
  }
}
