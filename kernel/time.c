// kernel/time.c
#include "hangdump.h"
#include "nmi_wd.h"
#include "time.h"
#include "apic.h"
#include "cpu.h"
#include "klog.h"
#include "ktime.h"
#include "ktimer.h"
#include "panic.h"
#include "sched.h"
#include "vdso.h"

// ---------------------------------------------------------------------------
// tick_count: contador global de ticks. Lo incrementa el handler del
// timer. Es la base del scheduler preemptivo.
// ---------------------------------------------------------------------------
volatile uint64_t tick_count = 0;
volatile uint64_t lapic_ticks_per_cpu[MAX_CPUS] = {0};

// ---------------------------------------------------------------------------
// PIT (Programmable Interval Timer)
// ---------------------------------------------------------------------------
#define PIT_FREQ 1193182

static void pit_init_impl(void) {
  uint16_t divisor = PIT_FREQ / KERNEL_HZ;
  __asm__ volatile("outb %0, $0x43" : : "a"((uint8_t)0x36));
  __asm__ volatile("outb %0, $0x40" : : "a"((uint8_t)(divisor & 0xFF)));
  __asm__ volatile("outb %0, $0x40" : : "a"((uint8_t)((divisor >> 8) & 0xFF)));
  LOG_INFO("[PIT] Configurado a %u Hz", KERNEL_HZ);
}

void pit_init(void) { pit_init_impl(); }

// ---------------------------------------------------------------------------
// Tick común. Lo llama el handler de IRQ (PIT o LAPIC timer).
// ---------------------------------------------------------------------------
extern void compositor_notify_clock_tick(void);
extern void compositor_frame_tick(void);
extern void ahci_poll_ports(void);
extern void arp_timer_tick(void);
extern void tcp_timer_kick(void);
extern void ip_frag_timer_tick(void);
extern volatile uint64_t g_pf_per_pid[128];

static void time_program_next(void);

// Un milisegundo mas en el contador global (solo CPU 0). Lo que se dispara
// cada N ticks se mira aqui, tick a tick: si la CPU 0 estuvo sorda varios ms,
// se recorren todos y ninguno se salta.
static void tick_advance_one(void) {
  tick_count++;
  if (tick_count == 30ULL * KERNEL_HZ)
    klog_throttle_enable(); // pasado el arranque y las pruebas: presupuesto de logs
  compositor_frame_tick(); // ~62 fps mientras haya animaciones
  if (tick_count % KERNEL_HZ == 0)
    compositor_notify_clock_tick();
  if ((tick_count & 1023) == 0)
    arp_timer_tick(); // envejecimiento de ARP a 1 Hz
}

// Pone tick_count al dia con el reloj. Con TSC cuenta los ms que de verdad han
// pasado (antes, un tick perdido con las IRQ cortadas retrasaba el reloj para
// siempre); sin el, uno por interrupcion.
#define TICK_CATCHUP_MAX 1000
static uint64_t time_advance(void) {
  uint64_t before = tick_count;
  if (!ktime_hres()) {
    tick_advance_one();
  } else {
    uint64_t now = ktime_ns() / NSEC_PER_TICK;
    if (now > before + TICK_CATCHUP_MAX) // VM parada: no recorrer minutos
      tick_count = now - TICK_CATCHUP_MAX;
    while (tick_count < now)
      tick_advance_one();
  }
  vdso_update_clock();
  return before;
}

void time_tick(void) {
  int cpu = smp_processor_id();
  nmi_wd_tick_init();
  hangdump_tick();
  lapic_ticks_per_cpu[cpu]++;
  ktime_tick(cpu);

  uint64_t prev = 0;
  if (cpu == 0)
    prev = time_advance();
  // Plazos vencidos de esta CPU, con tick_count ya al dia. Y la siguiente
  // interrupcion, antes de nada que pueda cambiar de tarea.
  (void)ktimers_run(ktime_ns());
  time_program_next();

  // [FIX] El tick "global" (tick_count, wake_expired, ahci_poll) solo
  // desde CPU 0. El resto solo actualiza su contador y hace sched_tick.
  if (cpu == 0) {
    tcp_timer_kick();
    ip_frag_timer_tick();
    ahci_poll_ports();

    // [DIAG] Cerrojo de execve retenido > 10 s: vuelca quien lo tiene y las
    // tareas dormidas (direcciones simbolizables con addr2line sobre kernel.elf).
    if (tick_count / (5 * KERNEL_HZ) != prev / (5 * KERNEL_HZ)) {
      extern volatile uint64_t g_execve_since;
      extern volatile uint32_t g_execve_holder;
      extern void sched_dump_tasks(void);
      static int execve_dumps;
      uint64_t since = g_execve_since;
      if (since && tick_count - since > 10 * KERNEL_HZ && execve_dumps < 4) {
        execve_dumps++;
        LOG_WARN("[EXECVE-HOLD] pid=%u lleva %lu s con g_execve_lock",
                 g_execve_holder, (unsigned long)((tick_count - since) / KERNEL_HZ));
        sched_dump_tasks();
      }
    }
    // [DIAG] Dump periódico cada 5 s.
    if (tick_count / (5 * KERNEL_HZ) != prev / (5 * KERNEL_HZ)) {
      LOG_INFO("[TICKS] cpu0=%lu cpu1=%lu cpu2=%lu cpu3=%lu | reloj=%lu ms | "
               "MHz %u %u %u %u",
               lapic_ticks_per_cpu[0], lapic_ticks_per_cpu[1],
               lapic_ticks_per_cpu[2], lapic_ticks_per_cpu[3], tick_count,
               cpu_cur_mhz(0), cpu_cur_mhz(1), cpu_cur_mhz(2), cpu_cur_mhz(3));
    }
  }

  cpu_perf_tick(cpu);
  extern void sched_prof_tick(void);
  sched_prof_tick();
  sched_tick();
}

// ===========================================================================
// LAPIC timer con TSC-deadline
// ===========================================================================
//
// En vez de usar el contador del LAPIC (que en Alder Lake y otros CPUs
// híbridos puede depender del core clock y por tanto del P-state), usamos
// el TSC (invariant, siempre a la misma frecuencia) y el registro
// IA32_TSC_DEADLINE (MSR 0x6E0). El LAPIC dispara el vector cuando el
// TSC alcanza el valor escrito.
//
// Ventajas:
//   - Inmune al P-state.
//   - Precisión de nanosegundos.
//   - No necesita calibración: usa el TSC ya calibrado.
//
// Requisitos: CPUID.1:ECX[24] = 1 (TSC-deadline soportado).
// ===========================================================================

#define LAPIC_TIMER_VECTOR 48
#define MSR_IA32_TSC_DEADLINE 0x6E0
#define LAPIC_LVT_TSC_DEADLINE (1u << 18)

// Periodo del tick en nanosegundos. 1 ms = 1.000.000 ns.
#define TICK_PERIOD_NS (1000000000ULL / KERNEL_HZ)

static int cpu_has_tsc_deadline(void) {
  uint32_t eax, ebx, ecx, edx;
  cpuid(1, 0, &eax, &ebx, &ecx, &edx);
  return (ecx >> 24) & 1;
}

static uint32_t g_lapic_ticks_per_ms = 0;
static int g_tsc_deadline = 0;

// ---------------------------------------------------------------------------
// Siguiente interrupcion de cada CPU.
//
// El LAPIC se arma siempre de un disparo, para lo que llegue antes: el proximo
// tick de 1 ms (alineado al reloj, asi no acumula deriva) o el primer ktimer
// de la CPU. Un usleep(100) despierta a los 100 us y no en el tick siguiente.
// Los ticks de cada CPU van desfasados para no pelear por sched_lock a la vez.
//
// Sin reloj por TSC, solo hay ticks: periodicos con el contador del LAPIC, o
// de uno en uno con TSC-deadline.
// ---------------------------------------------------------------------------
#define TICK_SKEW_NS 61000ULL
static uint64_t g_next_tick[MAX_CPUS];  // ktime_ns del proximo tick
static uint64_t g_programmed[MAX_CPUS]; // ktime_ns de la IRQ armada
static int g_timer_on[MAX_CPUS];
static int g_periodic[MAX_CPUS]; // LAPIC en modo periodico

static void lapic_arm_ns(int cpu, uint64_t delta_ns) {
  if (g_tsc_deadline) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t now = ((uint64_t)hi << 32) | lo;
    uint64_t freq = klog_get_tsc_freq();
    wrmsr(MSR_IA32_TSC_DEADLINE,
          now + (delta_ns * (freq / 1000)) / 1000000ULL + 1);
    return;
  }
  uint64_t n = delta_ns * g_lapic_ticks_per_ms / 1000000ULL + 1;
  if (n > 0xFFFFFFFFULL)
    n = 0xFFFFFFFFULL;
  if (g_periodic[cpu]) {
    g_periodic[cpu] = 0;
    lapic_write(LAPIC_REG_LVT_TIMER,
                LAPIC_TIMER_MODE_ONESHOT | LAPIC_TIMER_VECTOR);
  }
  lapic_write(LAPIC_REG_TIMER_INIT, (uint32_t)n);
}

static void lapic_arm_periodic(int cpu) {
  if (g_tsc_deadline) {
    lapic_arm_ns(cpu, TICK_PERIOD_NS);
    return;
  }
  if (g_periodic[cpu])
    return;
  g_periodic[cpu] = 1;
  lapic_write(LAPIC_REG_LVT_TIMER,
              LAPIC_TIMER_MODE_PERIODIC | LAPIC_TIMER_VECTOR);
  lapic_write(LAPIC_REG_TIMER_INIT, g_lapic_ticks_per_ms);
}

static void time_arm_at(int cpu, uint64_t at) {
  uint64_t now = ktime_ns();
  g_programmed[cpu] = at;
  lapic_arm_ns(cpu, at > now ? at - now : 0);
}

// IRQ desactivadas.
static void time_program_next(void) {
  int cpu = smp_processor_id();
  if (!g_timer_on[cpu])
    return; // aun con el PIT
  if (!ktime_hres()) {
    lapic_arm_periodic(cpu);
    return;
  }
  uint64_t now = ktime_ns();
  if (now >= g_next_tick[cpu]) {
    uint64_t skew = (uint64_t)(cpu & 15) * TICK_SKEW_NS;
    g_next_tick[cpu] =
        ((now - skew) / TICK_PERIOD_NS + 1) * TICK_PERIOD_NS + skew;
  }
  uint64_t at = ktimers_next();
  if (at > g_next_tick[cpu])
    at = g_next_tick[cpu];
  time_arm_at(cpu, at);
}

void time_program_event(uint64_t expires_ns) {
  int cpu = smp_processor_id();
  if (g_timer_on[cpu] && ktime_hres() && expires_ns < g_programmed[cpu])
    time_arm_at(cpu, expires_ns);
}

// Calibración del modo periódico (fallback). Solo se usa si la CPU
// no tiene TSC-deadline (QEMU con CPU genérico, CPUs viejas).
static void lapic_timer_calibrate(void) {
  uint64_t tsc_freq = klog_get_tsc_freq();
  if (tsc_freq == 0) {
    LOG_ERR("[LAPIC-TIMER] TSC no calibrado, no se puede calibrar");
    return;
  }

  uint64_t tsc_cycles_10ms = (tsc_freq / 1000) * 10;

  lapic_write(LAPIC_REG_TIMER_DIV, LAPIC_TIMER_DIV_1);
  lapic_write(LAPIC_REG_LVT_TIMER,
              LAPIC_TIMER_MODE_ONESHOT | LAPIC_TIMER_VECTOR);
  lapic_write(LAPIC_REG_TIMER_INIT, 0xFFFFFFFF);

  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t tsc_start = ((uint64_t)hi << 32) | lo;
  uint64_t tsc_target = tsc_start + tsc_cycles_10ms;

  while (1) {
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t now = ((uint64_t)hi << 32) | lo;
    if (now >= tsc_target)
      break;
    __asm__ volatile("pause");
  }

  uint32_t current = lapic_read(LAPIC_REG_TIMER_CURRENT);
  uint32_t elapsed = 0xFFFFFFFF - current;

  lapic_write(LAPIC_REG_TIMER_INIT, 0);

  if (elapsed == 0) {
    LOG_ERR("[LAPIC-TIMER] Calibración falló: 0 ticks medidos");
    return;
  }

  g_lapic_ticks_per_ms = elapsed / 10;
  LOG_INFO("[LAPIC-TIMER] Calibrado: %u ticks/ms (LAPIC timer)",
           g_lapic_ticks_per_ms);
}

static void lapic_timer_setup_cpu(int cpu) {
  unsigned long fl;
  __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) : : "memory");
  lapic_write(LAPIC_REG_TIMER_DIV, g_tsc_deadline ? 0 : LAPIC_TIMER_DIV_1);
  lapic_write(LAPIC_REG_LVT_TIMER,
              (g_tsc_deadline ? LAPIC_LVT_TSC_DEADLINE
                              : LAPIC_TIMER_MODE_ONESHOT) |
                  LAPIC_TIMER_VECTOR);
  // El SDM pide ordenar la escritura (MMIO) del LVT antes del MSR.
  __asm__ volatile("mfence; lfence" : : : "memory");
  g_timer_on[cpu] = 1;
  time_program_next();
  __asm__ volatile("push %0; popfq" : : "r"(fl) : "memory", "cc");
}

void lapic_timer_init(void) {
  g_tsc_deadline = cpu_has_tsc_deadline();
  if (!g_tsc_deadline) {
    lapic_timer_calibrate();
    if (g_lapic_ticks_per_ms == 0) {
      LOG_ERR("[LAPIC-TIMER] Calibración falló, timer no inicializado");
      return;
    }
  }

  // Enmascarar la IRQ 0 del IOAPIC (el PIT deja de entregar ticks).
  extern void ioapic_mask_irq(uint8_t irq, int masked);
  ioapic_mask_irq(0, 1);
  ktime_init(klog_get_tsc_freq());
  lapic_timer_setup_cpu(smp_processor_id());
  LOG_INFO("[LAPIC-TIMER] %s, %s (tick de %u Hz); IRQ 0 (PIT) enmascarada",
           g_tsc_deadline ? "TSC-deadline" : "contador del LAPIC",
           ktime_hres() ? "alta resolucion" : "solo ticks", KERNEL_HZ);
}

void lapic_timer_init_ap(void) {
  if (!g_tsc_deadline && g_lapic_ticks_per_ms == 0)
    return;
  lapic_timer_setup_cpu(smp_processor_id());
}

void lapic_timer_handler(void) {
  if (ktime_hres()) {
    int cpu = smp_processor_id();
    uint64_t now = ktime_ns();
    if (now < g_next_tick[cpu]) {
      // Entre ticks: solo hay plazos que atender.
      (void)ktimers_run(now);
      time_program_next();
      sched_irq_resched();
      return;
    }
  }
  time_tick();
}

// ===========================================================================
// [DIAG] Comparación LAPIC vs PIT canal 2.
//
// El PIT es un oscilador de 1.193182 MHz independiente del TSC y del
// core clock. Sirve como referencia imparcial para saber si el LAPIC
// cambia de frecuencia con el P-state.
//
// Esta función NO modifica el comportamiento del timer: solo lee.
// Es seguro llamarla en cualquier momento, aunque tiene un timeout
// de seguridad de ~50M iteraciones (≈500 ms en CPU moderna).
//
// Devuelve los ticks del LAPIC (divisor 1) transcurridos en 10 ms.
// Devuelve 0 si el PIT no responde.
// ===========================================================================

#define PIT_CAL_PORT_CH2 0x42
#define PIT_CAL_PORT_CMD 0x43
#define PIT_CAL_PORT_61 0x61
#define PIT_CAL_COUNT 11932 // 11932 / 1193182 Hz ≈ 10.0 ms

static uint32_t lapic_measure_10ms_pit(void) {
  uint8_t p61;
  __asm__ volatile("inb %1, %0" : "=a"(p61) : "Nd"(PIT_CAL_PORT_61));

  // Gate del canal 2 apagado, altavoz apagado.
  uint8_t v = (uint8_t)(p61 & ~0x03);
  __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(PIT_CAL_PORT_61));

  // Canal 2, lobyte/hibyte, modo 0 (interrupt on terminal count), binario.
  __asm__ volatile("outb %0, %1"
                   :
                   : "a"((uint8_t)0xB0), "Nd"(PIT_CAL_PORT_CMD));
  __asm__ volatile("outb %0, %1"
                   :
                   : "a"((uint8_t)(PIT_CAL_COUNT & 0xFF)),
                     "Nd"(PIT_CAL_PORT_CH2));
  __asm__ volatile("outb %0, %1"
                   :
                   : "a"((uint8_t)(PIT_CAL_COUNT >> 8)),
                     "Nd"(PIT_CAL_PORT_CH2));

  // LAPIC timer: oneshot, enmascarado (no queremos que dispare).
  lapic_write(LAPIC_REG_TIMER_DIV, LAPIC_TIMER_DIV_1);
  lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | LAPIC_TIMER_VECTOR);

  // Arrancar ambos lo más juntos posible.
  __asm__ volatile("outb %0, %1"
                   :
                   : "a"((uint8_t)((p61 & ~0x02) | 0x01)),
                     "Nd"(PIT_CAL_PORT_61));
  lapic_write(LAPIC_REG_TIMER_INIT, 0xFFFFFFFF);

  // Esperar a que OUT2 (bit 5 de 0x61) pase a 1.
  uint64_t guard = 0;
  for (;;) {
    uint8_t cur;
    __asm__ volatile("inb %1, %0" : "=a"(cur) : "Nd"(PIT_CAL_PORT_61));
    if (cur & 0x20)
      break;
    if (++guard > 50000000ULL) {
      lapic_write(LAPIC_REG_TIMER_INIT, 0);
      __asm__ volatile("outb %0, %1" : : "a"(p61), "Nd"(PIT_CAL_PORT_61));
      return 0;
    }
  }

  uint32_t current = lapic_read(LAPIC_REG_TIMER_CURRENT);
  lapic_write(LAPIC_REG_TIMER_INIT, 0);
  __asm__ volatile("outb %0, %1" : : "a"(p61), "Nd"(PIT_CAL_PORT_61));

  return 0xFFFFFFFFu - current;
}

// Función pública de diagnóstico. Llama al test y loguea.
void time_diag_lapic_vs_pit(const char *tag) {
  uint32_t ticks = lapic_measure_10ms_pit();
  if (ticks == 0) {
    LOG_WARN("[DIAG] LAPIC vs PIT (%s): PIT no respondió", tag);
    return;
  }
  LOG_INFO("[DIAG] LAPIC vs PIT (%s): %u ticks/ms", tag, ticks / 10);
}