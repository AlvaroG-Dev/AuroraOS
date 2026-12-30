// kernel/ipi.c
#include "ipi.h"
#include "apic.h"
#include "cpu.h"
#include "klog.h"
#include "sched.h"
#include "smp_boot.h"
#include "spinlock.h"

// ICR bits (Intel SDM Vol 3, 10.6.1).
#define ICR_DELIVERY_FIXED (0 << 8)
#define ICR_DEST_PHYSICAL (0 << 11)
#define ICR_LEVEL_ASSERT (1 << 14)
#define ICR_TRIGGER_EDGE (0 << 15)
#define ICR_DEST_ALL_EXCL_SELF (3 << 18)
#define ICR_DEST_ALL_INCL_SELF (2 << 18)
#define ICR_DELIVERY_PENDING (1 << 12)

// ---------------------------------------------------------------------------
// [H3] TLB shootdown.
//
// Protocolo (sin deadlock aunque el llamante tenga IRQs apagadas):
//
//   - Solo un shootdown a la vez, serializado por tlb_shootdown_lock
//     (spinlock PLANO, sin irqsave).
//   - tlb_addr es la dirección a invalidar (0 = flush completo).
//   - tlb_pending es una máscara: el bit i está a 1 mientras la CPU i
//     todavía no ha invalidado. El emisor la rellena con las CPUs
//     destino y espera a que llegue a 0.
//   - Una CPU atiende su bit desde tlb_service(), que se llama:
//       * desde el handler de la IPI (ipi_handler_tlb), y
//       * desde los bucles de espera del propio shootdown.
//     Esto último es lo que evita el deadlock: una CPU que gira
//     esperando tlb_shootdown_lock con IRQs apagadas ya no necesita
//     recibir la IPI para dar su ack; atiende la petición ella misma.
//
// tlb_service() es idempotente: si la IPI llega después de que la CPU ya
// atendió su bit por polling, no hace nada.
//
// Suposición: las CPUs online son los ids 0..ncpus-1 y ncpus <= 64.
// ---------------------------------------------------------------------------
static volatile uint64_t tlb_addr = 0;
// Peticion de tlb_flush_mm: tlb_mm != 0 => rango [tlb_start, tlb_end) de ese
// espacio (tlb_tables: se liberan tablas).
static volatile uint64_t tlb_mm, tlb_start, tlb_end;
static volatile int tlb_tables;
#define TLB_RANGE_PAGES 32 // a partir de aqui sale mas a cuenta recargar CR3
static uint64_t tlb_kernel_cr3;
static volatile uint64_t tlb_pending = 0;
static spinlock_t tlb_shootdown_lock;

static void icr_wait(void) {
  while (lapic_read(LAPIC_REG_ICR_LOW) & ICR_DELIVERY_PENDING) {
    __asm__ volatile("pause");
  }
}

void ipi_init(void) {
  spin_init(&tlb_shootdown_lock);
  tlb_addr = 0;
  tlb_pending = 0;
  LOG_INFO("[IPI] Subsistema de IPIs inicializado (vectores 0x%x, 0x%x, "
           "0x%x, 0x%x)",
           IPI_VECTOR_RESCHED, IPI_VECTOR_TLB, IPI_VECTOR_CALL,
           IPI_VECTOR_HALT);
}

void ipi_send(uint32_t apic_id, uint8_t vector) {
  icr_wait();
  lapic_write(LAPIC_REG_ICR_HIGH, (apic_id & 0xFF) << 24);
  lapic_write(LAPIC_REG_ICR_LOW, ICR_DELIVERY_FIXED | ICR_DEST_PHYSICAL |
                                     ICR_LEVEL_ASSERT | ICR_TRIGGER_EDGE |
                                     (uint32_t)vector);
}

void ipi_send_allbutself(uint8_t vector) {
  icr_wait();
  lapic_write(LAPIC_REG_ICR_HIGH, 0);
  lapic_write(LAPIC_REG_ICR_LOW, ICR_DELIVERY_FIXED | ICR_DEST_ALL_EXCL_SELF |
                                     ICR_LEVEL_ASSERT | ICR_TRIGGER_EDGE |
                                     (uint32_t)vector);
}

void ipi_send_all(uint8_t vector) {
  icr_wait();
  lapic_write(LAPIC_REG_ICR_HIGH, 0);
  lapic_write(LAPIC_REG_ICR_LOW, ICR_DELIVERY_FIXED | ICR_DEST_ALL_INCL_SELF |
                                     ICR_LEVEL_ASSERT | ICR_TRIGGER_EDGE |
                                     (uint32_t)vector);
}

void ipi_handler_resched(void) {
  lapic_eoi();
  sched_mark_need_resched();
}

// Invalida el TLB de la CPU actual. addr == 0 => flush completo de las
// entradas no globales (recargar CR3).
static inline void tlb_flush_local(uint64_t addr) {
  if (addr == 0) {
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
  } else {
    __asm__ volatile("invlpg (%0)" : : "r"(addr) : "memory");
  }
}

static inline void tlb_flush_local_range(uint64_t start, uint64_t end) {
  if ((end - start) / 4096 > TLB_RANGE_PAGES) {
    tlb_flush_local(0);
    return;
  }
  for (uint64_t a = start; a < end; a += 4096)
    __asm__ volatile("invlpg (%0)" : : "r"(a) : "memory");
}

static inline void tlb_load(cpu_local_t *c, uint64_t cr3) {
  __atomic_store_n(&c->cr3_next, cr3, __ATOMIC_RELEASE);
  write_cr3(cr3); // serializa: `next` ya es visible antes de llenar el TLB
  __atomic_store_n(&c->cr3_cur, cr3, __ATOMIC_RELEASE);
}

void tlb_switch(uint64_t next_cr3, int idle) {
  cpu_local_t *c = &cpu_local_data[smp_processor_id()];
  if (idle) {
    if (!tlb_kernel_cr3)
      tlb_kernel_cr3 = next_cr3;
    if (c->cr3_cur && c->cr3_cur != next_cr3)
      __atomic_store_n(&c->tlb_lazy, 1, __ATOMIC_RELEASE);
    return;
  }
  int dirty = 0;
  if (c->tlb_lazy) {
    // Orden con tlb_flush_mm: el deja dirty=1 y relee lazy; aqui lazy=0 y se
    // relee dirty. Uno de los dos ve al otro.
    __atomic_exchange_n(&c->tlb_lazy, 0, __ATOMIC_SEQ_CST);
    dirty = __atomic_exchange_n(&c->tlb_dirty, 0, __ATOMIC_SEQ_CST);
  }
  if (next_cr3 && (dirty || c->cr3_cur != next_cr3))
    tlb_load(c, next_cr3);
}

// Atiende la petición pendiente de ESTA CPU, si existe. Segura desde el
// handler de la IPI y desde bucles de espera con IRQs apagadas.
static void tlb_service(void) {
  uint64_t bit = 1ULL << smp_processor_id();
  if (!(__atomic_load_n(&tlb_pending, __ATOMIC_ACQUIRE) & bit))
    return;

  // El emisor escribe tlb_addr ANTES de publicar tlb_pending con
  // release, y nosotros hemos leído el bit con acquire: tlb_addr es
  // el valor de esta ronda.
  if (tlb_mm) {
    cpu_local_t *c = &cpu_local_data[smp_processor_id()];
    if (tlb_tables && c->tlb_lazy && c->cr3_cur == tlb_mm)
      tlb_load(c, tlb_kernel_cr3); // ociosa: soltar el espacio del todo
    else
      tlb_flush_local_range(tlb_start, tlb_end);
  } else {
    tlb_flush_local(tlb_addr);
  }

  // El ack (limpiar el bit) no puede publicarse antes que la
  // invalidación.
  __atomic_fetch_and(&tlb_pending, ~bit, __ATOMIC_RELEASE);
}

void ipi_handler_tlb(void) {
  lapic_eoi();
  tlb_service();
}

void ipi_halt_others(void) {
  if (smp_aps_ready() == 0)
    return;
  ipi_send_allbutself(IPI_VECTOR_HALT);
  // Margen para que los APs entren en el handler (~1 ms).
  for (int i = 0; i < 1000; i++)
    __asm__ volatile("outb %%al, $0x80" : : "a"(0));
}

// Publica la peticion, avisa a `targets` y espera sus acks. Expulsion cortada.
static void tlb_send(uint64_t targets, int ncpus, uint64_t mm, uint64_t start,
                     uint64_t end, int tables) {
  // Serializar shootdowns concurrentes. Mientras giramos atendemos las
  // peticiones ajenas: así otro CPU que sostiene el lock y espera
  // nuestro ack lo recibe aunque nosotros tengamos IRQs apagadas.
  while (__sync_lock_test_and_set(&tlb_shootdown_lock.locked, 1)) {
    tlb_service();
    __asm__ volatile("pause");
  }

  tlb_mm = mm;
  tlb_addr = mm ? 0 : start;
  tlb_start = start;
  tlb_end = end;
  tlb_tables = tables;
  __atomic_store_n(&tlb_pending, targets, __ATOMIC_SEQ_CST);
  uint64_t all = (ncpus >= 64 ? ~0ULL : (1ULL << ncpus) - 1) &
                 ~(1ULL << smp_processor_id());
  if (targets == all) {
    ipi_send_allbutself(IPI_VECTOR_TLB);
  } else {
    unsigned long f;
    for (uint64_t t = targets; t; t &= t - 1) {
      // El ICR son dos escrituras: que una IRQ no meta la suya en medio.
      __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) : : "memory");
      ipi_send((uint32_t)cpu_local_data[__builtin_ctzll(t)].lapic_id,
               IPI_VECTOR_TLB);
      __asm__ volatile("push %0; popfq" : : "r"(f) : "memory", "cc");
    }
  }

  // Esperar a que todas las CPUs destino hayan invalidado.
  uint64_t spins = 0;
  while (__atomic_load_n(&tlb_pending, __ATOMIC_ACQUIRE) != 0) {
    __asm__ volatile("pause");
    if (++spins == 400000000ULL) {
      LOG_ERR("[IPI] shootdown atascado: pending=0x%lx addr=0x%lx cpu=%d",
              (unsigned long)tlb_pending, (unsigned long)start,
              (int)smp_processor_id());
      spins = 0;
    }
  }

  __sync_lock_release(&tlb_shootdown_lock.locked);
}

static int tlb_ncpus(void) {
  int n = smp_boot_params ? smp_aps_ready() + 1 : 1;
  return n > MAX_CPUS ? MAX_CPUS : n;
}

void tlb_flush_mm(uint64_t pml4_phys, uint64_t start, uint64_t end,
                  int tables) {
  preempt_disable();
  int me = smp_processor_id();
  int ncpus = tlb_ncpus();
  uint64_t targets = 0;
  // Los PTE nuevos, visibles antes de mirar quien tiene cargado el espacio.
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  for (int i = 0; i < ncpus; i++) {
    cpu_local_t *c = &cpu_local_data[i];
    if (i == me)
      continue;
    if (__atomic_load_n(&c->cr3_cur, __ATOMIC_ACQUIRE) != pml4_phys &&
        __atomic_load_n(&c->cr3_next, __ATOMIC_ACQUIRE) != pml4_phys)
      continue;
    if (!tables && __atomic_load_n(&c->tlb_lazy, __ATOMIC_ACQUIRE)) {
      __atomic_exchange_n(&c->tlb_dirty, 1, __ATOMIC_SEQ_CST);
      if (__atomic_load_n(&c->tlb_lazy, __ATOMIC_SEQ_CST))
        continue; // lo recarga ella al volver
    }
    targets |= 1ULL << i;
  }
  if (read_cr3() == pml4_phys)
    tlb_flush_local_range(start, end);
  if (targets)
    tlb_send(targets, ncpus, pml4_phys, start, end, tables);
  preempt_enable();
}

void tlb_flush_mm_local(uint64_t pml4_phys, uint64_t start, uint64_t end) {
  if (read_cr3() == pml4_phys)
    tlb_flush_local_range(start, end);
}

void tlb_release_mm(uint64_t pml4_phys) {
  tlb_flush_mm(pml4_phys, 0, ~0xFFFULL, 1);
}

// [H3] TLB shootdown cross-CPU.
void ipi_tlb_shootdown(uint64_t addr) {
  // smp_processor_id() debe ser estable mientras dura el protocolo:
  // si la tarea migrase, calcularíamos mal la máscara de destinos.
  preempt_disable();

  // Invalidación local primero. Siempre, aunque no haya APs.
  tlb_flush_local(addr);

  // Cuántas CPUs online. Si solo estamos nosotros, hemos terminado.
  int ncpus = 1;
  if (smp_boot_params) {
    ncpus = smp_aps_ready() + 1;
    if (ncpus > MAX_CPUS)
      ncpus = MAX_CPUS;
  }
  if (ncpus <= 1) {
    preempt_enable();
    return;
  }

  uint64_t me = 1ULL << smp_processor_id();
  uint64_t targets = (ncpus >= 64 ? ~0ULL : (1ULL << ncpus) - 1) & ~me;

  tlb_send(targets, ncpus, 0, addr, 0, 0);
  preempt_enable();
}

void ipi_tlb_shootdown_all(void) { ipi_tlb_shootdown(0); }