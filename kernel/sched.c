// kernel/sched.c
// Scheduler preemptivo Round-Robin con soporte SMP

#include "sched.h"
#include "ksyms.h"
#include "cpu.h"
#include "gdt.h"
#include "heap.h"
#include "idt.h"
#include "ipi.h"
#include "klog.h"
#include "ktime.h"
#include "panic.h"
#include "process.h"
#include "serial.h"
#include "spinlock.h"
#include "string.h"
#include <stddef.h>

extern void task_trampoline(void);
extern void user_trampoline(void);
extern void process_account_tick(task_t *t);

// ---------------------------------------------------------------------------
// Estado per-CPU
// ---------------------------------------------------------------------------
cpu_local_t cpu_local_data[MAX_CPUS] = {{0}};

_Static_assert(offsetof(cpu_local_t, cpu_id) == CPU_LOCAL_CPU_ID_OFFSET,
               "CPU_LOCAL_CPU_ID_OFFSET desincronizado con cpu_local_t");

#define TASK_STACK_SIZE (32 * 1024)
#define SCHED_INTERVAL 10

// Quantum (ticks de 1 ms) de la tarea que corre, segun su nice (setpriority):
// nice 0 = 10 ms (como siempre); -20 = 30 ms; +19 = 2 ms. Con round-robin el
// reparto de CPU entre tareas listas es proporcional al quantum.
static inline uint32_t sched_quantum(const task_t *t) {
  if (!t || !t->proc)
    return SCHED_INTERVAL;
  int n = t->proc->nice_val;
  if (n == 0)
    return SCHED_INTERVAL;
  if (n > 0)
    return SCHED_INTERVAL - (uint32_t)((n * 8) / 19);
  return SCHED_INTERVAL + (uint32_t)(-n);
}

static spinlock_t sched_lock;
static task_t *task_list_head = NULL;
static task_t *idle_tasks[MAX_CPUS] = {NULL};
static uint32_t next_id = 0;
static uint64_t kernel_cr3 = 0;

static unsigned long sched_lock_irqsave(void) {
  unsigned long flags;
  __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
  while (__sync_lock_test_and_set(&sched_lock.locked, 1)) {
    while (sched_lock.locked) {
      __asm__ volatile("pause");
    }
  }
  return flags;
}

static void sched_unlock_irqrestore(unsigned long flags) {
  __sync_lock_release(&sched_lock.locked);
  __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory");
}

static void idle_loop(void) {
  while (1) {
    // La comprobacion y el hlt van con las IRQ cortadas: un aviso que llegue
    // entre los dos queda pendiente y saca del hlt (sti deja pasar una
    // instruccion). Antes se perdia hasta el siguiente tick.
    __asm__ volatile("cli");
    task_t *cur = sched_current();
    if (cur &&
        __atomic_exchange_n((int *)&cur->need_resched, 0, __ATOMIC_ACQ_REL)) {
      __asm__ volatile("sti");
      sched_yield();
      continue;
    }
    __asm__ volatile("sti; hlt");
  }
}

// ---------------------------------------------------------------------------
// SMP: Fase 0/3/4
// ---------------------------------------------------------------------------
void smp_init(void) {
  for (int i = 0; i < MAX_CPUS; i++) {
    cpu_local_data[i].cpu_id = i;
    if (i > 0) {
      cpu_local_data[i].kernel_stack = 0;
      cpu_local_data[i].user_rsp = 0;
      cpu_local_data[i].lapic_id = 0;
      cpu_local_data[i].current_task = NULL;
      cpu_local_data[i].ticks_since_resched = 0;
    }
  }

  wrmsr(MSR_GS_BASE, (uint64_t)&cpu_local_data[0]);
  wrmsr(MSR_KERNEL_GS_BASE, 0);

  LOG_DEBUG("[SMP] cpu_local_data[0] inicializado, %%gs -> %p",
            (void *)&cpu_local_data[0]);
}

void smp_set_bsp_lapic_id(uint32_t lapic_id) {
  cpu_local_data[0].lapic_id = lapic_id;
}

void smp_dump(void) {
  LOG_DEBUG("[SMP] Estado per-CPU:");
  for (int i = 0; i < MAX_CPUS; i++) {
    cpu_local_t *c = &cpu_local_data[i];
    LOG_DEBUG("  cpu[%d]: cpu_id=%d lapic_id=%d kernel_stack=%p "
              "user_rsp=%p current_task=%p ticks_since_resched=%lu",
              i, c->cpu_id, c->lapic_id, (void *)c->kernel_stack,
              (void *)c->user_rsp, c->current_task,
              (unsigned long)c->ticks_since_resched);
  }
}

// ---------------------------------------------------------------------------
// Refcounting y Preemption
// ---------------------------------------------------------------------------
void task_get(task_t *t) {
  if (t) {
    __sync_fetch_and_add(&t->refcount, 1);
  }
}

void task_put(task_t *t) {
  if (!t)
    return;
  if (__sync_sub_and_fetch(&t->refcount, 1) == 0) {
    if (t->mailbox) {
      kfree(t->mailbox);
      t->mailbox = NULL;
    }
    if (t->stack) {
      kfree(t->stack);
      t->stack = NULL;
    }
    kfree(t);
  }
}

void preempt_disable(void) {
  task_t *cur = sched_current();
  if (cur) {
    cur->preempt_count++;
  }
  __asm__ volatile("" ::: "memory");
}

void preempt_enable(void) {
  task_t *cur = sched_current();
  if (cur && cur->preempt_count > 0) {
    cur->preempt_count--;
  }
  __asm__ volatile("" ::: "memory");
}

// Restaura preempt_count al valor esperado tras llamar a codigo ajeno (init de
// modulos, probe, syscalls, trabajos diferidos). Un preempt_disable() sin su
// enable deja a la tarea sin poder ser expulsada para siempre: la CPU queda
// fuera de servicio y RCU se atasca. Devuelve la diferencia corregida.
void (*sched_preempt_leak_hook)(const char *what, int now, int expected);

int sched_preempt_fix(int expected, const char *what) {
  task_t *cur = sched_current();
  if (!cur)
    return 0;
  int now = cur->preempt_count;
  if (now == expected)
    return 0;
  static uint32_t reports;
  if (reports < 64) {
    reports++;
    LOG_WARN("[PREEMPT] %s dejo preempt_count=%d (esperado %d): corregido", what,
             now, expected);
  }
  if (sched_preempt_leak_hook)
    sched_preempt_leak_hook(what, now, expected);
  cur->preempt_count = expected;
  return now - expected;
}

int preempt_count(void) {
  task_t *cur = sched_current();
  return cur ? cur->preempt_count : 0;
}

// ---------------------------------------------------------------------------
// Inicialización común de tarea
//   - id atómico (se llama desde cualquier CPU, p. ej. spawn en una syscall)
//   - inicializa la entrada de wait queue embebida
// ---------------------------------------------------------------------------
static void sleep_timer_fn(ktimer_t *kt);

static void task_init_common(task_t *task, uint64_t *sp, uint64_t cr3) {
  task->rsp = (uint64_t)sp;
  task->id = __sync_fetch_and_add(&next_id, 1);
  task->state = TASK_READY;
  task->cr3 = cr3;
  task->is_idle = 0;
  task->proc = NULL;
  task->waiting_on = NULL;
  task->wake_reason = 0;
  task->preempt_count = 0;
  task->next = task;
  task->refcount = 1;
  task->need_resched = 0;
  task->cpu_affinity = -1;
  task->on_cpu = 0;
  task->syscall_regs = NULL;

  task->fs_base = 0;
  task->gs_base = 0;
  task->fs_sel = 0;
  task->tls_desc[0] = task->tls_desc[1] = task->tls_desc[2] = 0;
  task->ss_sp = 0;
  task->ss_size = 0;
  task->ss_flags = 2; // SS_DISABLE
  task->fault_valid = 0;
  task->clear_child_tid = NULL;
  task->set_child_tid = NULL;
  task->rseq_ptr = 0;
  task->rseq_len = task->rseq_sig = 0;
  task->rseq_sw = task->rseq_seen = 0;

  // [KTHREAD] tareas nativas no son kthreads
  task->kthread = NULL;
  task->wake_pending = 0;
  task->tid = 0;
  task->sig_blocked = 0;
  task->sig_pending = 0;
  task->sig_saved_mask = 0;
  task->sig_waiting = 0;
  task->sig_suspend_active = 0;

  task->wake_deadline = 0;
  task->yield_requested = 0;
  ktimer_init(&task->sleep_timer, sleep_timer_fn);
  task->sleep_timer_on = 0;
  task->wake_boost = 0;
  task->boost_next = task->boost_prev = NULL;
  task->pf_disabled = 0;
  task->run_ns = 0;
  task->run_start_ns = 0;
  task->slice_ns = 0;
  task->robust_list = 0;

  task->wait_entry.task = NULL;
  task->wait_entry.next = NULL;
  task->wait_seq = 0;

  task->mailbox = NULL; // lo crea ipc.c al usarlo

  task->fpu_state = ((uint64_t)task->fpu_raw + 15) & ~0xFULL;
  __asm__ volatile("fninit; fxsave64 (%0)" : : "r"(task->fpu_state) : "memory");
}

// ---------------------------------------------------------------------------
// Insertar una tarea en la lista circular (con spinlock)
// ---------------------------------------------------------------------------
static void task_list_insert(task_t *task) {
  unsigned long flags = spin_lock_irqsave(&sched_lock);

  if (!task_list_head) {
    task_list_head = task;
    task->next = task;
  } else {
    task_t *tail = task_list_head;
    while (tail->next != task_list_head)
      tail = tail->next;
    task->next = task_list_head;
    tail->next = task;
  }

  spin_unlock_irqrestore(&sched_lock, flags);
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
void sched_init(void) {
  __asm__ volatile("mov %%cr3, %0" : "=r"(kernel_cr3));
  spin_init(&sched_lock);

  // Crear una tarea idle para cada CPU
  for (int i = 0; i < MAX_CPUS; i++) {
    task_t *idle = (task_t *)kmalloc(sizeof(task_t));
    if (!idle) {
      LOG_PANIC("[SCHED] Fallo al crear idle task %d", i);
    }
    uint8_t *stack = (uint8_t *)kmalloc(TASK_STACK_SIZE);
    if (!stack) {
      LOG_PANIC("[SCHED] Fallo al crear stack para idle task %d", i);
    }
    uint64_t *sp =
        (uint64_t *)(((uint64_t)(stack + TASK_STACK_SIZE)) & ~0xFULL);
    *(--sp) = (uint64_t)task_trampoline;
    *(--sp) = 0;
    *(--sp) = 0;
    *(--sp) = (uint64_t)idle_loop;
    *(--sp) = 0;
    *(--sp) = 0;
    *(--sp) = 0;

    task_init_common(idle, sp, kernel_cr3);
    idle->stack = (uint64_t *)stack;
    idle->is_idle = 1;
    idle->state = TASK_READY;
    idle->next = NULL;
    // La idle de cada CPU solo puede correr en su CPU.
    idle->cpu_affinity = i;
    idle_tasks[i] = idle;
  }

  __atomic_store_n((task_t *volatile *)&this_cpu(current_task), idle_tasks[0],
                   __ATOMIC_RELEASE);

  LOG_INFO("[SCHED] Scheduler + SSE/FPU SMP inicializado (idle tasks creadas)");
}

// ---------------------------------------------------------------------------
// Creación de tareas
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// [KTHREAD] Crea una tarea de kernel SIN publicarla. El llamante debe
// llamar a sched_publish_task(t) cuando haya terminado de configurarla
// (por ejemplo, tras fijar t->kthread en kthread_create).
// ---------------------------------------------------------------------------
task_t *sched_create_kernel_task_stopped(void (*fn)(void)) {
  task_t *task = (task_t *)kmalloc(sizeof(task_t));
  if (!task)
    return NULL;

  uint8_t *stack = (uint8_t *)kmalloc(TASK_STACK_SIZE);
  if (!stack) {
    kfree(task);
    return NULL;
  }

  uint64_t *sp = (uint64_t *)(((uint64_t)(stack + TASK_STACK_SIZE)) & ~0xFULL);
  *(--sp) = (uint64_t)task_trampoline;
  *(--sp) = 0;
  *(--sp) = 0;
  *(--sp) = (uint64_t)fn;
  *(--sp) = 0;
  *(--sp) = 0;
  *(--sp) = 0;

  task_init_common(task, sp, kernel_cr3);
  task->stack = (uint64_t *)stack;
  return task;
}

task_t *sched_create_task(void (*fn)(void)) {
  task_t *task = sched_create_kernel_task_stopped(fn);
  if (task)
    task_list_insert(task);
  return task;
}

// ---------------------------------------------------------------------------
// Reap de tareas muertas (llamado con sched_lock cogido)
//
// Solo cambia el nivel de log: LOG_INFO -> LOG_TRACE. Escribir por el
// serial con sched_lock cogido e IRQs off bloquea a TODAS las CPUs que
// esperen el lock durante milisegundos.
// Solo se liberan tareas con on_cpu == 0 (otra CPU ya no las usa).
// ---------------------------------------------------------------------------
// Por CPU: tarea que un despertar expulso con el turno a medias. Lo termina antes
// de que la rueda avance. Bajo sched_lock.
static task_t *g_resume[MAX_CPUS];

static inline void boost_clear(task_t *t);
static void resume_forget(task_t *t) {
  boost_clear(t);
  for (int i = 0; i < MAX_CPUS; i++)
    if (g_resume[i] == t)
      g_resume[i] = NULL;
}

static void reap_dead_tasks(void) {
  if (!task_list_head)
    return;

  task_t *cur = sched_current();

  if (task_list_head->next == task_list_head) {
    if (task_list_head->state == TASK_DEAD && !task_list_head->is_idle &&
        task_list_head != cur &&
        __atomic_load_n(&task_list_head->on_cpu, __ATOMIC_ACQUIRE) == 0) {
      task_t *dead = task_list_head;
      task_list_head = NULL;
      LOG_TRACE("[SCHED] Limpiando última tarea zombie ID=%u (refcount=%d)",
                dead->id, dead->refcount);
      resume_forget(dead);
      task_put(dead);
    }
    return;
  }

  task_t *prev = task_list_head;
  for (int i = 0; i < 32 && task_list_head; i++) {
    task_t *target = prev->next;
    if (!target)
      break;

    if (target->state == TASK_DEAD && !target->is_idle && target != cur &&
        __atomic_load_n(&target->on_cpu, __ATOMIC_ACQUIRE) == 0) {
      if (target->next == target) {
        task_list_head = NULL;
        resume_forget(target);
        task_put(target);
        break;
      }
      prev->next = target->next;
      if (target == task_list_head) {
        task_list_head = prev->next;
      }
      LOG_TRACE("[SCHED] Limpiando tarea zombie ID=%u (refcount=%d)",
                target->id, target->refcount);
      resume_forget(target);
      task_put(target);
    } else {
      prev = prev->next;
      if (prev == task_list_head)
        break;
    }
  }
}

// ---------------------------------------------------------------------------
// Invariantes (+ nuevo: una tarea que se va a ejecutar no puede seguir
// ejecutándose en otra CPU)
// ---------------------------------------------------------------------------
static void sched_check_invariants(task_t *t) {
  if (!t)
    return;
  if (t->state == TASK_BLOCKED && t->waiting_on == NULL) {
    LOG_PANIC("sched: task %u BLOCKED sin waiting_on", t->id);
  }
  // READY con waiting_on es normal: un plazo o una senal la despierta y ella
  // misma se quita de la cola al volver a correr.
  if (t->refcount <= 0) {
    LOG_PANIC("sched: task %u con refcount=%d invalido", t->id, t->refcount);
  }
  if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
    LOG_PANIC("sched: task %u elegida con on_cpu=1 (sigue en otra CPU)", t->id);
  }
}

// ---------------------------------------------------------------------------
// Tick
//
//  1) El selector ignora tareas con on_cpu == 1. Antes, una tarea que se
//     estaba durmiendo en la CPU A (ya BLOCKED, aún ejecutando en su pila)
//     podía ser marcada READY por un waker en la CPU B y elegida por la CPU
//     C con su rsp antiguo: dos CPUs sobre la misma pila de kernel.
//  2) Si la tarea actual fue despertada mientras aún corría (state == READY)
//     y no hay otra que ejecutar, se normaliza a RUNNING y sigue: no se
//     pierde el wake-up y no hace falta dormirla.
//  3) [FIX sched_yield] Si la tarea actual pidió ceder explícitamente
//     (yield_requested) y no hay otra READY, se cede al idle del CPU.
//     Sin esto, sched_yield no cede cuando todas las demás tareas están
//     en otros CPUs, y la tarea actual se queda en un busy-loop.
// ---------------------------------------------------------------------------
// [LinuxKPI RCU] Estados quiescentes por CPU. Un tick (o un sched_yield)
// que llega con la expulsion activa en la tarea actual no puede estar dentro
// de una seccion rcu_read_lock() de la capa (que es preempt_disable): el
// contador de esa CPU avanza y synchronize_rcu() espera a verlo avanzar en
// todas. Solo lo escribe su propia CPU.
static volatile uint64_t g_rcu_qs_count[MAX_CPUS];

uint64_t sched_rcu_qs_count(int cpu) {
  if (cpu < 0 || cpu >= MAX_CPUS)
    return 0;
  return __atomic_load_n(&g_rcu_qs_count[cpu], __ATOMIC_ACQUIRE);
}

static volatile uint64_t g_cpu_busy_ticks[MAX_CPUS];
static volatile uint64_t g_cpu_idle_ticks[MAX_CPUS];

uint64_t sched_cpu_busy_ticks(int cpu) {
  if (cpu < 0 || cpu >= MAX_CPUS)
    return 0;
  return __atomic_load_n(&g_cpu_busy_ticks[cpu], __ATOMIC_RELAXED);
}

uint64_t sched_cpu_idle_ticks(int cpu) {
  if (cpu < 0 || cpu >= MAX_CPUS)
    return 0;
  return __atomic_load_n(&g_cpu_idle_ticks[cpu], __ATOMIC_RELAXED);
}

// [DIAG] Detector de tarea que no suelta la CPU: si en cada tick la misma tarea
// lleva la expulsion desactivada (preempt_count > 0) durante unos 3 s, la CPU
// esta atascada en un bucle (o con la cuenta filtrada) y nada mas corre alli.
// Imprime quien es, en que modo estaba y la cadena de retornos por rbp.
// Lo llama el tick del LAPIC con el marco de la interrupcion.
static struct {
  task_t *t;
  uint32_t n;
} g_spin_watch[MAX_CPUS];

void sched_spin_check(registers_t *regs) {
  int cpu = smp_processor_id();
  task_t *c = (task_t *)this_cpu_current_task();

  if (cpu < 0 || cpu >= MAX_CPUS)
    return;
  if (!c || c->is_idle || c->preempt_count <= 0) {
    g_spin_watch[cpu].t = NULL;
    g_spin_watch[cpu].n = 0;
    return;
  }
  if (g_spin_watch[cpu].t != c) {
    g_spin_watch[cpu].t = c;
    g_spin_watch[cpu].n = 0;
  }
  uint32_t n = ++g_spin_watch[cpu].n;
  if (n != 3000 && (n < 3000 || (n % 30000) != 0))
    return;

  uint64_t ra[10];
  int k = 0;
  uint64_t rbp = regs->rbp;
  for (; k < 10; k++) {
    if (rbp < 0xffff800000000000ULL || (rbp & 7))
      break;
    uint64_t *f = (uint64_t *)rbp;
    ra[k] = f[1];
    rbp = f[0];
  }
  for (int i = k; i < 10; i++)
    ra[i] = 0;
  extern char __text_start;
  LOG_WARN("[SPIN] CPU %d: tarea id=%u '%s' con preempt_count=%d lleva %u ms sin soltar la CPU; "
           "cs=%lx rip=%lx rsp=%lx text=%lx",
           cpu, c->id, c->proc ? c->proc->name : "(kernel)", c->preempt_count, n,
           (unsigned long)regs->cs, (unsigned long)regs->rip,
           (unsigned long)regs->rsp, (unsigned long)&__text_start);
  LOG_WARN("[SPIN]   cadena: %lx %lx %lx %lx %lx %lx %lx %lx %lx %lx",
           ra[0], ra[1], ra[2], ra[3], ra[4], ra[5], ra[6], ra[7], ra[8], ra[9]);
}

uint64_t g_prof_sys_ticks[512];

// Histograma de RIP del kernel en cada tick (solo CPUs que no estan en idle):
// /proc/aurora-prof lo muestra como "kr <ticks> <funcion+off>".
struct prof_rip { uint64_t key; uint64_t cnt; };
struct prof_rip g_prof_rip[1024];
void sched_prof_rip(const registers_t *regs) {
  if (!regs || (regs->cs & 3) != 0)
    return; // modo usuario
  task_t *curr = (task_t *)this_cpu_current_task();
  if (!curr || curr->is_idle)
    return;
  uint64_t key = regs->rip >> 6;
  uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ULL) >> 54) & 1023;
  for (int n = 0; n < 1024; n++, h = (h + 1) & 1023) {
    uint64_t k = __atomic_load_n(&g_prof_rip[h].key, __ATOMIC_ACQUIRE);
    if (k == 0) {
      uint64_t exp = 0;
      if (!__atomic_compare_exchange_n(&g_prof_rip[h].key, &exp, key, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        k = exp;
      else
        k = key;
    }
    if (k == key) {
      __atomic_fetch_add(&g_prof_rip[h].cnt, 1, __ATOMIC_RELAXED);
      return;
    }
  }
}
uint64_t g_prof_ticks_user, g_prof_ticks_sys, g_prof_ticks_idle, g_prof_ticks_kthread;

// Perfil (/proc/aurora-prof): solo desde el tick del temporizador (no desde
// sched_yield, que tambien llama a sched_tick al bloquearse).
void sched_prof_tick(void) {
  task_t *curr = sched_current();
  if (!curr)
    return;
  // Ticks de procesos en modo usuario frente a
  // dentro de una syscall. Los fallos de pagina cuentan como usuario.
  if (curr->proc && !curr->is_idle) {
    if (curr->syscall_regs) {
      __atomic_fetch_add(&g_prof_ticks_sys, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&g_prof_sys_ticks[curr->syscall_regs->rax & 511], 1,
                         __ATOMIC_RELAXED);
    }
    else
      __atomic_fetch_add(&g_prof_ticks_user, 1, __ATOMIC_RELAXED);
  } else if (curr->is_idle) {
    __atomic_fetch_add(&g_prof_ticks_idle, 1, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&g_prof_ticks_kthread, 1, __ATOMIC_RELAXED);
  }

}

static void sched_note_qs(const task_t *curr) {
  if (curr->preempt_count == 0) {
    int qcpu = smp_processor_id();
    __atomic_store_n(&g_rcu_qs_count[qcpu], g_rcu_qs_count[qcpu] + 1,
                     __ATOMIC_RELEASE);
  }
}

// Como entra la tarea actual al planificador.
enum {
  SCHED_TICK,  // tick: cambia si agoto su quantum o hay need_resched
  SCHED_YIELD, // cede: a otra lista o, si no hay, al idle hasta la proxima IRQ
  SCHED_BLOCK, // duerme si sigue BLOCKED; si ya la despertaron, sigue
  SCHED_YIELD_USER, // cede solo si hay otra lista
};
static void sched_switch(int how);

// Contabilidad: solo desde el tick de verdad. sched_yield() pasaba por aqui y
// cada bloqueo contaba como 1 ms de CPU (tiempos de proceso, ITIMER_PROF y
// carga inflados en quien duerme mucho).
void sched_tick(void) {
  task_t *curr = (task_t *)this_cpu_current_task();
  if (!curr)
    return;

  // Carga por CPU para el monitor de rendimiento (solo escribe su CPU).
  {
    int ccpu = smp_processor_id();
    volatile uint64_t *c =
        curr->is_idle ? &g_cpu_idle_ticks[ccpu] : &g_cpu_busy_ticks[ccpu];
    __atomic_store_n(c, *c + 1, __ATOMIC_RELAXED);
  }

  sched_note_qs(curr);

  process_account_tick(curr);
  this_cpu(ticks_since_resched)++;

  // [BLOCK-ASYNC POLL] Cada ~10 ms (100 Hz) en el BSP, revisar si algún
  // bio async se ha quedado colgado por IRQ perdida. Ahci y ATA DMA
  // necesitan este rescate: si el IRQ handler no se ejecuta (por storm,
  // enmascaramiento, hardware sin IRQ), el bio quedaría colgado.
  //
  // El coste del poll es mínimo (unas pocas lecturas MMIO por canal)
  // y solo actúa sobre canales con bio en vuelo.
  //
  // Se hace SOLO en el BSP porque el IRQ del AHCI está ruteado al BSP
  // y el polling del ATA DMA sigue la misma política.
  if (smp_processor_id() == 0 && (sched_get_ticks() % 10) == 0) {
    extern void ahci_poll_ports(void);
    extern void ata_dma_poll_ports(void);
    ahci_poll_ports();
    ata_dma_poll_ports();
  }

  sched_switch(SCHED_TICK);
}

// ---------------------------------------------------------------------------
// Eleccion de la siguiente tarea (sched_lock cogido).
//
// Primero las recien despertadas (wake_boost): quien vuelve de un sleep, un
// futex o un poll corre ya, no tras un quantum de cada tarea lista. Para que
// no dejen sin CPU a las que solo calculan, tras WAKE_STREAK seguidas en una
// CPU le toca a la rueda normal.
//
// Y ese turno tiene que servir: con miles de despertares por segundo, cada plazo
// que vencia expulsaba en el acto a la que calculaba y la mandaba al final de la
// rueda. Avanzaba microsegundos por vuelta, y si tenia un cerrojo (mm, un
// fichero) arrastraba a todo el proceso. Ahora, agotada la racha, corre al menos
// WAKE_PROTECT_NS sin que un despertar la expulse, y conserva lo que le quede
// de turno (g_resume).
// ---------------------------------------------------------------------------
#define WAKE_STREAK 4
#define WAKE_PROTECT_NS 1000000ull
static uint64_t g_protect_until[MAX_CPUS]; // cada CPU, solo la suya
static int g_nr_boost; // bajo sched_lock
static uint8_t g_boost_streak[MAX_CPUS];

// Recien despertadas, en orden de llegada: buscandolas por la lista general
// ganaba siempre la mas cercana a la cabeza y las demas no corrian nunca.
static task_t *g_boost_head, *g_boost_tail;

static inline void boost_set(task_t *t) {
  if (t->wake_boost || t->is_idle)
    return;
  t->wake_boost = 1;
  g_nr_boost++;
  t->boost_next = NULL;
  t->boost_prev = g_boost_tail;
  if (g_boost_tail)
    g_boost_tail->boost_next = t;
  else
    g_boost_head = t;
  g_boost_tail = t;
}

static inline void boost_clear(task_t *t) {
  if (!t->wake_boost)
    return;
  t->wake_boost = 0;
  g_nr_boost--;
  if (t->boost_prev)
    t->boost_prev->boost_next = t->boost_next;
  else
    g_boost_head = t->boost_next;
  if (t->boost_next)
    t->boost_next->boost_prev = t->boost_prev;
  else
    g_boost_tail = t->boost_prev;
  t->boost_next = t->boost_prev = NULL;
}

static task_t *resume_take(int cpu) {
  task_t *t = g_resume[cpu];
  g_resume[cpu] = NULL;
  if (t && t->state == TASK_READY &&
      __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) == 0 &&
      (t->cpu_affinity < 0 || t->cpu_affinity == cpu))
    return t;
  return NULL; // ya la eligio otra CPU, o se durmio
}

// READY y fuera de cualquier CPU, para `cpu`. *busy: lista, pero aun saliendo de
// otra CPU.
static inline int task_pickable(const task_t *p, int cpu, int *busy) {
  if (p->state != TASK_READY || p->is_idle ||
      (p->cpu_affinity >= 0 && p->cpu_affinity != cpu))
    return 0;
  if (__atomic_load_n(&p->on_cpu, __ATOMIC_ACQUIRE) != 0) {
    *busy = 1;
    return 0;
  }
  return 1;
}

static task_t *sched_pick(int cpu, int *busy) {
  *busy = 0;
  if (!task_list_head)
    return NULL;

  if (g_boost_streak[cpu] < WAKE_STREAK) {
    for (task_t *p = g_boost_head; p; p = p->boost_next)
      if (task_pickable(p, cpu, busy)) {
        g_boost_streak[cpu]++;
        return p; // la rueda no avanza: no era su turno
      }
  }

  g_boost_streak[cpu] = 0;
  task_t *r = resume_take(cpu);
  if (r)
    return r;
  task_t *p = task_list_head, *start = p;
  do {
    if (task_pickable(p, cpu, busy)) {
      task_list_head = p->next;
      return p;
    }
    p = p->next;
  } while (p && p != start);
  return NULL;
}

static void sched_switch(int how) {
  task_t *curr = (task_t *)this_cpu_current_task();
  if (!curr)
    return;

  int force =
      __atomic_exchange_n((int *)&curr->need_resched, 0, __ATOMIC_ACQ_REL);

  if (how == SCHED_TICK && !force &&
      this_cpu(ticks_since_resched) < sched_quantum(curr))
    return;

  // Turno protegido (ver WAKE_STREAK): el aviso queda para la proxima IRQ.
  if (how == SCHED_TICK && force && !curr->is_idle &&
      curr->state == TASK_RUNNING &&
      ktime_ns() < g_protect_until[smp_processor_id()]) {
    __atomic_store_n((int *)&curr->need_resched, 1, __ATOMIC_RELEASE);
    return;
  }

  if (curr->preempt_count > 0) {
    if (force || how == SCHED_TICK) // pendiente para el proximo tick
      __atomic_store_n((int *)&curr->need_resched, 1, __ATOMIC_RELEASE);
    return;
  }

  unsigned long flags = sched_lock_irqsave();

  reap_dead_tasks();

  int cpu = smp_processor_id();

  // Despertada antes de llegar a dormirse (o nunca se bloqueo): que siga.
  if (how == SCHED_BLOCK &&
      (curr->state == TASK_READY || curr->state == TASK_RUNNING)) {
    curr->state = TASK_RUNNING;
    boost_clear(curr);
    if (force)
      __atomic_store_n((int *)&curr->need_resched, 1, __ATOMIC_RELEASE);
    sched_unlock_irqrestore(flags);
    return;
  }
  int expired = this_cpu(ticks_since_resched) >= sched_quantum(curr);
  this_cpu(ticks_since_resched) = 0;

  int busy = 0;
  task_t *next = sched_pick(cpu, &busy);
  g_protect_until[cpu] = 0;

  if (!next) {
    if (curr->is_idle) {
      // Hay una tarea lista que otra CPU aun esta soltando: volver a mirar, no
      // dormir hasta el siguiente tick.
      if (busy)
        __atomic_store_n((int *)&curr->need_resched, 1, __ATOMIC_RELEASE);
      sched_unlock_irqrestore(flags);
      return;
    }
    if (curr->state == TASK_BLOCKED || curr->state == TASK_STOPPED ||
        curr->state == TASK_DEAD ||
        (how == SCHED_YIELD && curr->state == TASK_RUNNING)) {
      next = idle_tasks[cpu];
      if (busy)
        __atomic_store_n((int *)&next->need_resched, 1, __ATOMIC_RELEASE);
    } else {
      curr->state = TASK_RUNNING;
      boost_clear(curr);
      sched_unlock_irqrestore(flags);
      return;
    }
  }

  if (next == curr) {
    if (curr->state == TASK_READY)
      curr->state = TASK_RUNNING;
    boost_clear(curr);
    sched_unlock_irqrestore(flags);
    return;
  }

  sched_check_invariants(next);

  task_t *old = curr;
  if (old->state == TASK_RUNNING && !old->is_idle) {
    old->state = TASK_READY;
  }
  next->state = TASK_RUNNING;
  if (!next->wake_boost && !next->is_idle && g_nr_boost > 0)
    g_protect_until[cpu] = ktime_ns() + WAKE_PROTECT_NS;
  boost_clear(next);
  __atomic_store_n((task_t *volatile *)&this_cpu(current_task), next,
                   __ATOMIC_RELEASE);

  if (next->stack) {
    uint64_t kstack = (uint64_t)((uint8_t *)next->stack + TASK_STACK_SIZE);
    tss_set_rsp0(kstack);
    this_cpu(kernel_stack) = kstack;
  }

  // [RUSAGE] voluntario = la tarea se bloquea/duerme; involuntario = expulsada.
  if (old->proc && !old->is_idle) {
    if (old->state == TASK_READY)
      __atomic_fetch_add(&old->proc->ru_nivcsw, 1, __ATOMIC_RELAXED);
    else
      __atomic_fetch_add(&old->proc->ru_nvcsw, 1, __ATOMIC_RELAXED);
  }
  uint64_t now_ns = ktime_ns();
  uint64_t ran = now_ns > old->run_start_ns ? now_ns - old->run_start_ns : 0;
  // Expulsada por un despertar con turno por gastar: lo acabara en esta CPU.
  if (how == SCHED_TICK && force && !expired && old->state == TASK_READY &&
      !old->is_idle) {
    old->slice_ns += ran;
    if (!g_resume[cpu])
      g_resume[cpu] = old;
  } else {
    old->slice_ns = 0;
  }
  this_cpu(ticks_since_resched) = next->slice_ns / 1000000;
  if (ran) {
    __atomic_store_n(&old->run_ns, old->run_ns + ran, __ATOMIC_RELAXED);
    if (old->proc)
      __atomic_fetch_add(&old->proc->run_ns, ran, __ATOMIC_RELAXED);
  }
  next->run_start_ns = now_ns;
  old->rseq_sw++; // rseq: la tarea sale de la CPU (preemption/migracion)
  gdt_load_tls(next); // TLS de 32 bits (set_thread_area) de next en esta GDT
  task_switch(old, next, &sched_lock);

  __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory");
}

// Desarma el plazo de la espera que acaba de terminar. Tras volver, su funcion
// no esta corriendo en ninguna CPU.
static void sleep_timer_stop(task_t *cur) {
  if (cur && cur->sleep_timer_on) {
    ktimer_cancel_sync(&cur->sleep_timer);
    cur->sleep_timer_on = 0;
    cur->wake_deadline = 0;
  }
}

static void sched_leave(int how) {
  task_t *cur = sched_current();
  if (cur)
    sched_note_qs(cur);
  sched_switch(how);
  sleep_timer_stop(cur);
}

// Si no hay otra tarea lista, una tarea RUNNING cede al idle hasta la proxima
// IRQ: los bucles de espera del kernel que llaman a sched_yield() dependen de
// ello para no girar al 100 %.
void sched_yield(void) { sched_leave(SCHED_YIELD); }

void sched_block(void) { sched_leave(SCHED_BLOCK); }

void sched_yield_user(void) { sched_leave(SCHED_YIELD_USER); }

void sched_irq_resched(void) {
  task_t *cur = sched_current();
  // La idle mira need_resched al salir del hlt.
  if (cur && cur->need_resched && !cur->is_idle)
    sched_switch(SCHED_TICK);
}

void sched_cancel_block(void) {
  task_t *cur = sched_current();
  if (!cur)
    return;
  // RUNNING solo lo cambia la propia tarea; los demas estados, con sched_lock.
  if (__atomic_load_n((int *)&cur->state, __ATOMIC_ACQUIRE) != TASK_RUNNING) {
    unsigned long flags = sched_lock_irqsave();
    if (cur->state != TASK_DEAD)
      cur->state = TASK_RUNNING;
    boost_clear(cur);
    sched_unlock_irqrestore(flags);
  }
  sleep_timer_stop(cur);
}

// [FIX] Una sola lectura de %gs:current_task (ver this_cpu_current_task):
// con this_cpu() una tarea expulsada entre el cpu_id y el current_task podia
// obtener la tarea de su CPU anterior, y p. ej. preempt_disable() subia el
// contador de otra tarea.
task_t *sched_current(void) { return (task_t *)this_cpu_current_task(); }

// ---------------------------------------------------------------------------
// [SMP 4.4] Marcar need_resched en la tarea actual.
// ---------------------------------------------------------------------------
void sched_mark_need_resched(void) {
  task_t *cur = sched_current();
  if (cur) {
    __atomic_store_n((int *)&cur->need_resched, 1, __ATOMIC_RELEASE);
  }
}

// ---------------------------------------------------------------------------
// Plazos de las esperas. Cada tarea lleva su ktimer: despierta en el ns pedido
// (mas lo que tarde la IRQ), no en un tick, y sin recorrer la lista de tareas.
// ---------------------------------------------------------------------------
static void sleep_timer_fn(ktimer_t *kt) {
  // La tarea no puede desaparecer: para salir de su espera pasa por
  // ktimer_cancel_sync(), que espera a que esto acabe.
  task_t *t =
      (task_t *)((uint8_t *)kt - __builtin_offsetof(task_t, sleep_timer));
  if (sched_make_ready(t) == 2)
    sched_mark_need_resched(); // sin CPU ociosa: que esta la atienda ya
}

// Un plazo en ticks se cumple cuando tick_count llega a `tick`. La CPU 0 lo
// actualiza al empezar ese ms; el margen evita despertar en otra CPU un poco
// antes, ver el tick anterior y volver a dormirse.
#define TICK_SETTLE_NS 20000ULL
uint64_t sched_tick_to_ns(uint64_t tick) {
  if (tick >= (UINT64_MAX - TICK_SETTLE_NS) / NSEC_PER_TICK)
    return KTIME_FOREVER;
  uint64_t ns = tick * NSEC_PER_TICK + TICK_SETTLE_NS;
  uint64_t now = ktime_ns();
  if (ns <= now && sched_get_ticks() < tick)
    ns = now + 5 * TICK_SETTLE_NS; // CPU 0 con retraso
  return ns;
}

void sched_set_blocked_deadline_ns(task_t *t, uint64_t deadline_ns) {
  if (t->sleep_timer_on) {
    ktimer_cancel_sync(&t->sleep_timer);
    t->sleep_timer_on = 0;
  }
  // Con las IRQ cortadas hasta armar el timer: expulsada entre medias se
  // quedaria dormida sin plazo, y si venciera antes de BLOCKED se perderia.
  unsigned long flags = sched_lock_irqsave();
  t->state = TASK_BLOCKED;
  t->wake_deadline = deadline_ns;
  __sync_lock_release(&sched_lock.locked);
  if (deadline_ns && deadline_ns != KTIME_FOREVER) {
    t->sleep_timer_on = 1;
    ktimer_start(&t->sleep_timer, deadline_ns);
  }
  __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");
}

void sched_set_blocked_deadline(task_t *t, uint64_t deadline) {
  sched_set_blocked_deadline_ns(t, deadline ? sched_tick_to_ns(deadline) : 0);
}

// ===========================================================================
// Lectura atómica del current_task de otra CPU.
//
// El campo se escribe desde la propia CPU en sched_tick/sched_start/
// sched_start_ap. En x86-64 una escritura de 8 bytes alineados es atómica,
// pero necesitamos la barrera de adquisición para que un lector en otra
// CPU observe el task_t completo antes de tocar sus campos (state,
// is_idle, need_resched).
// ===========================================================================
static inline task_t *sched_read_current(int cpu) {
  if (cpu < 0 || cpu >= MAX_CPUS)
    return NULL;
  return (task_t *)__atomic_load_n(
      (task_t *volatile *)&cpu_local_data[cpu].current_task, __ATOMIC_ACQUIRE);
}

// ===========================================================================
// [HARDENING] Validar que un task_t vive dentro del rango del SLAB.
//
// Las task_t se allocan con kmalloc(sizeof(task_t)) en sched_init y
// sched_create_task. sizeof(task_t) > 512 B (por fpu_raw), así que caen
// en la cache slab-1024. Cualquier puntero fuera de [SLAB_VMA, slab_top)
// indica lectura stale de current_task o corrupción.
//
// La validación NO arregla el race si existe, pero convierte una escritura
// silenciosa a memoria arbitraria en un LOG_WARN visible.
// ===========================================================================
static int sched_task_ptr_valid(const task_t *t) {
  if (!t)
    return 0;
  extern uint64_t slab_vma_start(void);
  extern uint64_t slab_vma_end(void);
  uint64_t lo = slab_vma_start();
  uint64_t hi = slab_vma_end();
  if (lo == 0 || hi <= lo)
    return 1; // SLAB no inicializado todavía, aceptar
  uintptr_t p = (uintptr_t)t;
  return p >= (uintptr_t)lo && p < (uintptr_t)hi;
}

// ---------------------------------------------------------------------------
// [SMP 4.4] Despierta (IPI) a una CPU idle para que ejecute 't'.
//
// [FIX] Todas las lecturas de per_cpu(current_task, cpu) usan
// sched_read_current() (carga atómica con barrera de adquisición) y
// validan el puntero antes de escribir. Además, se toma sched_lock
// durante TODO el bucle, no solo durante la parte final, para que
// task_switch no cambie current_task en medio.
// ---------------------------------------------------------------------------
// Devuelve 1 si alguna CPU ociosa queda avisada.
static int sched_kick_idle_cpu(task_t *t) {
  int me = smp_processor_id();

  uint32_t dest_lapic = 0;
  int send_ipi = 0;
  int found = 0;

  unsigned long flags = spin_lock_irqsave(&sched_lock);

  // --- Caso 1: t tiene afinidad fija ---
  if (t->cpu_affinity >= 0) {
    int cpu = t->cpu_affinity;

    if (cpu == me) {
      task_t *cur = sched_read_current(me);
      if (cur && cur->is_idle && sched_task_ptr_valid(cur)) {
        __atomic_store_n((int *)&cur->need_resched, 1, __ATOMIC_RELEASE);
        found = 1;
      }
    } else if (cpu >= 0 && cpu < (int)MAX_CPUS) {
      task_t *cur = sched_read_current(cpu);
      if (cur && cur->is_idle && sched_task_ptr_valid(cur)) {
        __atomic_store_n((int *)&cur->need_resched, 1, __ATOMIC_RELEASE);
        found = 1;
        dest_lapic = per_cpu(lapic_id, cpu);

        if (dest_lapic != (uint32_t)per_cpu(lapic_id, me))
          send_ipi = 1;
      } else if (cur && !sched_task_ptr_valid(cur)) {
        LOG_WARN("[SCHED] kick_idle: current_task[%d]=%p fuera de SLAB", cpu,
                 (void *)cur);
      }
    }

    spin_unlock_irqrestore(&sched_lock, flags);

    if (send_ipi)
      ipi_send(dest_lapic, IPI_VECTOR_RESCHED);

    return found;
  }

  // --- Caso 2: sin afinidad, cualquier CPU ociosa ---
  // Primero esta misma: si interrumpimos a su idle, atenderla aqui ahorra la
  // IPI y conserva la cache. Solo si no la han avisado ya para otra tarea.
  task_t *mine = sched_read_current(me);
  if (mine && mine->is_idle && !mine->need_resched &&
      sched_task_ptr_valid(mine)) {
    __atomic_store_n((int *)&mine->need_resched, 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&sched_lock, flags);
    return 1;
  }

  static volatile unsigned next_cpu = 0;
  unsigned start = __sync_fetch_and_add(&next_cpu, 1) % MAX_CPUS;
  int target = -1;

  for (unsigned i = 0; i < MAX_CPUS; i++) {
    int cpu = (int)((start + i) % MAX_CPUS);
    if (cpu == me)
      continue;

    task_t *cur = sched_read_current(cpu);
    if (!cur || !cur->is_idle)
      continue;

    if (!sched_task_ptr_valid(cur)) {
      LOG_WARN("[SCHED] kick_idle: current_task[%d]=%p fuera de SLAB", cpu,
               (void *)cur);
      continue;
    }
    // Mejor una sin avisar: dos despertares seguidos iban a la misma y el
    // segundo esperaba a que el primero acabara.
    if (!cur->need_resched) {
      target = cpu;
      break;
    }
    if (target < 0)
      target = cpu;
  }

  if (target >= 0) {
    task_t *cur = sched_read_current(target);
    __atomic_store_n((int *)&cur->need_resched, 1, __ATOMIC_RELEASE);
    found = 1;
    dest_lapic = per_cpu(lapic_id, target);
    send_ipi = dest_lapic != (uint32_t)per_cpu(lapic_id, me);
  } else if (mine && mine->is_idle && sched_task_ptr_valid(mine)) {
    found = 1; // ya avisada
  }

  spin_unlock_irqrestore(&sched_lock, flags);

  if (send_ipi)
    ipi_send(dest_lapic, IPI_VECTOR_RESCHED);
  return found;
}

// ---------------------------------------------------------------------------
// [SMP 4.4] sched_make_ready: solo la transición BLOCKED -> READY (bajo
// sched_lock) y el aviso a una CPU idle si la tarea estaba dormida.
// No resucita tareas DEAD ni RUNNING.
// ---------------------------------------------------------------------------
int sched_make_ready(task_t *t) {
  if (!t)
    return 0;

  unsigned long flags = sched_lock_irqsave();
  int was_blocked = (t->state == TASK_BLOCKED);
  if (was_blocked) {
    t->state = TASK_READY;
    boost_set(t);
  }
  sched_unlock_irqrestore(flags);

  if (!was_blocked)
    return 0;
  return sched_kick_idle_cpu(t) ? 1 : 2;
}

// ---------------------------------------------------------------------------
// [JOB CONTROL] Stop / continue.
//
// sched_stop_task: READY/RUNNING -> STOPPED. No toca la runqueue: la
// tarea sigue enlazada pero el selector del tick exige TASK_READY.
//
// sched_cont_task: STOPPED -> READY. Kickeamos una idle CPU para que
// la elija en el siguiente tick.
// ---------------------------------------------------------------------------
void sched_stop_task(task_t *t) {
  if (!t)
    return;
  unsigned long flags = spin_lock_irqsave(&sched_lock);
  if (t->state == TASK_RUNNING || t->state == TASK_READY) {
    t->state = TASK_STOPPED;
  }
  spin_unlock_irqrestore(&sched_lock, flags);
}

void sched_cont_task(task_t *t) {
  if (!t)
    return;
  unsigned long flags = spin_lock_irqsave(&sched_lock);
  int was_stopped = (t->state == TASK_STOPPED);
  if (was_stopped)
    t->state = TASK_READY;
  spin_unlock_irqrestore(&sched_lock, flags);
  if (was_stopped)
    sched_kick_idle_cpu(t);
}

// ---------------------------------------------------------------------------
// Tareas de usuario
// ---------------------------------------------------------------------------
task_t *sched_create_user_task_stopped(void (*fn)(void),
                                       uint64_t user_stack_top, uint64_t cr3) {
  task_t *task = (task_t *)kmalloc(sizeof(task_t));
  if (!task)
    return NULL;

  uint8_t *kstack = (uint8_t *)kmalloc(TASK_STACK_SIZE);
  if (!kstack) {
    kfree(task);
    return NULL;
  }

  uint64_t *sp = (uint64_t *)(((uint64_t)(kstack + TASK_STACK_SIZE)) & ~0xFULL);

  *(--sp) = USER_DS_RING3;
  *(--sp) = user_stack_top;
  *(--sp) = 0x202;
  *(--sp) = USER_CS_RING3;
  *(--sp) = (uint64_t)fn;
  *(--sp) = (uint64_t)user_trampoline;

  *(--sp) = 0;
  *(--sp) = 0;
  *(--sp) = 0;
  *(--sp) = 0;
  *(--sp) = 0;
  *(--sp) = 0;

  task_init_common(task, sp, cr3);
  task->stack = (uint64_t *)kstack;
  // NO se inserta en la runqueue. El caller hará sched_make_ready.
  return task;
}

// ---------------------------------------------------------------------------
// [fork] Tarea de usuario que retoma en el mismo punto que el padre.
//
// El stack de kernel que construimos aquí debe casar con:
//   - task_jump_to (asm): pop r15, r14, r13, r12, rbp, rbx, ret
//   - user_fork_return (asm): pop r11, r10, r9, r8, rax, rcx, rdx, rsi,
//     rdi, iretq
//
// Por eso el layout desde [task->rsp] es:
//   [sp+0]  = r15 (del padre)
//   [sp+8]  = r14
//   [sp+16] = r13
//   [sp+24] = r12
//   [sp+32] = rbp
//   [sp+40] = rbx
//   [sp+48] = &user_fork_return        ← ret de task_jump_to
//   [sp+56] = r11
//   [sp+64] = r10
//   [sp+72] = r9
//   [sp+80] = r8
//   [sp+88] = rax = 0                  ← el hijo ve fork()=0
//   [sp+96] = rcx
//   [sp+104]= rdx
//   [sp+112]= rsi
//   [sp+120]= rdi
//   [sp+128]= rip                      ← iretq frame
//   [sp+136]= cs (0x1B)
//   [sp+144]= rflags
//   [sp+152]= rsp
//   [sp+160]= ss (0x23)
// ---------------------------------------------------------------------------
extern void user_fork_return(void);

task_t *sched_create_forked_user_task_ex(registers_t *regs, uint64_t cr3,
                                         uint64_t rsp_override) {
  if (!regs)
    return NULL;

  task_t *task = (task_t *)kmalloc(sizeof(task_t));
  if (!task)
    return NULL;

  uint8_t *kstack = (uint8_t *)kmalloc(TASK_STACK_SIZE);
  if (!kstack) {
    kfree(task);
    return NULL;
  }

  uint64_t *sp = (uint64_t *)(((uint64_t)(kstack + TASK_STACK_SIZE)) & ~0xFULL);

  // iretq frame (lo consume iretq al final de user_fork_return).
  *(--sp) = USER_DS_RING3;                           // SS
  *(--sp) = rsp_override ? rsp_override : regs->rsp; // ← cambio     // RSP
  *(--sp) = regs->rflags;                            // RFLAGS
  *(--sp) = USER_CS_RING3;                           // CS
  *(--sp) = regs->rip;                               // RIP

  // Registros consumidos por user_fork_return.
  *(--sp) = regs->rdi;
  *(--sp) = regs->rsi;
  *(--sp) = regs->rdx;
  *(--sp) = regs->rcx;
  *(--sp) = 0; // rax = 0 para el hijo
  *(--sp) = regs->r8;
  *(--sp) = regs->r9;
  *(--sp) = regs->r10;
  *(--sp) = regs->r11;

  // Retorno de task_jump_to.
  *(--sp) = (uint64_t)user_fork_return;

  // Registros que task_jump_to restaura por su cuenta.
  *(--sp) = regs->rbx;
  *(--sp) = regs->rbp;
  *(--sp) = regs->r12;
  *(--sp) = regs->r13;
  *(--sp) = regs->r14;
  *(--sp) = regs->r15;

  task_init_common(task, sp, cr3);
  task->stack = (uint64_t *)kstack;
  // La herencia de XMM/MXCSR/x87 la hace sched_inherit_fpu() con el registers_t
  // ORIGINAL de la entrada al kernel: `regs` puede ser una copia local (fork),
  // y el area FPU se localiza por el slot justo debajo del frame real.
  return task;
}

// El hijo hereda XMM/MXCSR/x87 del padre (los carga task_switch/jump_to desde
// fpu_state al primer cambio de contexto). `entry_regs` debe ser el frame que
// dejo la entrada al kernel (syscall/ISR), no una copia.
void sched_inherit_fpu(task_t *child, const registers_t *entry_regs) {
  void *parent = fpu_regs_area(entry_regs);
  if (child && parent)
    memcpy((void *)child->fpu_state, parent, 512);
}

task_t *sched_create_forked_user_task(registers_t *regs, uint64_t cr3) {
  return sched_create_forked_user_task_ex(regs, cr3, 0);
}

// ---------------------------------------------------------------------------
// Búsqueda
// ---------------------------------------------------------------------------
task_t *sched_find_task(uint32_t task_id) {
  unsigned long flags = spin_lock_irqsave(&sched_lock);
  if (!task_list_head) {
    spin_unlock_irqrestore(&sched_lock, flags);
    return NULL;
  }
  task_t *curr = task_list_head;
  do {
    if (curr->id == task_id && curr->state != TASK_DEAD) {
      spin_unlock_irqrestore(&sched_lock, flags);
      return curr;
    }
    curr = curr->next;
  } while (curr && curr != task_list_head);

  spin_unlock_irqrestore(&sched_lock, flags);
  return NULL;
}

task_t *sched_find_tid_get(uint32_t tid) {
  if (tid == 0)
    return NULL;
  unsigned long flags = spin_lock_irqsave(&sched_lock);
  task_t *found = NULL;
  task_t *curr = task_list_head;
  if (curr) {
    do {
      if (curr->tid == tid && curr->proc && curr->state != TASK_DEAD) {
        task_get(curr);
        found = curr;
        break;
      }
      curr = curr->next;
    } while (curr && curr != task_list_head);
  }
  spin_unlock_irqrestore(&sched_lock, flags);
  return found;
}

task_t *sched_signal_target_get(struct process *proc, task_t *prefer,
                                uint64_t sigbit) {
  if (!proc)
    return NULL;
  unsigned long flags = spin_lock_irqsave(&sched_lock);
  task_t *found = NULL;
  if (prefer && prefer->proc == proc && prefer->state != TASK_DEAD &&
      !(__atomic_load_n(&prefer->sig_blocked, __ATOMIC_ACQUIRE) & sigbit)) {
    found = prefer;
  } else if (task_list_head) {
    task_t *curr = task_list_head;
    do {
      if (curr->proc == proc && curr->state != TASK_DEAD &&
          !(__atomic_load_n(&curr->sig_blocked, __ATOMIC_ACQUIRE) & sigbit)) {
        found = curr;
        break;
      }
      curr = curr->next;
    } while (curr && curr != task_list_head);
  }
  if (found)
    task_get(found);
  spin_unlock_irqrestore(&sched_lock, flags);
  return found;
}

task_t *sched_next_thread_get(struct process *proc, task_t *except,
                              uint64_t sigbit) {
  if (!proc)
    return NULL;
  unsigned long flags = spin_lock_irqsave(&sched_lock);
  task_t *found = NULL;
  task_t *curr = task_list_head;
  if (curr) {
    do {
      if (curr->proc == proc && curr != except && curr->state != TASK_DEAD &&
          !(__atomic_load_n(&curr->sig_pending, __ATOMIC_ACQUIRE) & sigbit)) {
        task_get(curr);
        found = curr;
        break;
      }
      curr = curr->next;
    } while (curr && curr != task_list_head);
  }
  spin_unlock_irqrestore(&sched_lock, flags);
  return found;
}

/*
 * Busca una tarea y adquiere una referencia mientras sched_lock sigue
 * protegido. Esto evita que el reaper pueda liberar el task entre la
 * búsqueda y el primer acceso del llamante.
 *
 * El llamante debe hacer task_put() cuando termine de usar la referencia.
 */
task_t *sched_find_task_get(uint32_t task_id) {
  unsigned long flags = spin_lock_irqsave(&sched_lock);
  if (!task_list_head) {
    spin_unlock_irqrestore(&sched_lock, flags);
    return NULL;
  }

  task_t *curr = task_list_head;
  do {
    if (curr->id == task_id && curr->state != TASK_DEAD) {
      task_get(curr);
      spin_unlock_irqrestore(&sched_lock, flags);
      return curr;
    }
    curr = curr->next;
  } while (curr && curr != task_list_head);

  spin_unlock_irqrestore(&sched_lock, flags);
  return NULL;
}

// ---------------------------------------------------------------------------
// task_die_hlt
//
// Se llama desde el handler de #PF cuando matamos la tarea actual. La
// tarea está marcada TASK_DEAD pero sigue corriendo en esta CPU. Debemos
// ceder para que el scheduler (en cualquier CPU) pueda reapearla.
// ---------------------------------------------------------------------------
void task_die_hlt(void) {
  while (1) {
    sched_yield();
    __asm__ volatile("sti; hlt");
  }
}

// ---------------------------------------------------------------------------
// sched_start (BSP)
// ---------------------------------------------------------------------------
extern void task_jump_to(task_t *task);

__attribute__((noreturn)) void sched_start(task_t *task) {
  if (!task) {
    LOG_PANIC("[SCHED] sched_start: task == NULL");
  }
  if (task->state != TASK_READY) {
    LOG_PANIC("[SCHED] sched_start: task %u no está READY (state=%d)", task->id,
              task->state);
  }

  if (task->stack) {
    uint64_t kstack = (uint64_t)((uint8_t *)task->stack + TASK_STACK_SIZE);
    tss_set_rsp0(kstack);
    this_cpu(kernel_stack) = kstack;
  }

  task->state = TASK_RUNNING;
  task->on_cpu = 1;
  __atomic_store_n((task_t *volatile *)&this_cpu(current_task), task,
                   __ATOMIC_RELEASE);

  task_jump_to(task);
  __builtin_unreachable();
}

// ---------------------------------------------------------------------------
// sched_start_ap (AP)
// ---------------------------------------------------------------------------
__attribute__((noreturn)) void sched_start_ap(void) {
  int cpu = smp_processor_id();
  task_t *idle = idle_tasks[cpu];
  if (!idle) {
    LOG_PANIC("[SCHED] sched_start_ap: idle_task[%d] == NULL", cpu);
  }

  idle->state = TASK_RUNNING;
  idle->on_cpu = 1;
  __atomic_store_n((task_t *volatile *)&this_cpu(current_task), idle,
                   __ATOMIC_RELEASE);

  uint64_t kstack = (uint64_t)((uint8_t *)idle->stack + TASK_STACK_SIZE);
  tss_set_rsp0(kstack);
  this_cpu(kernel_stack) = kstack;

  LOG_INFO("[AP] CPU %d inició scheduler SMP (idle task ID=%u)", cpu, idle->id);

  task_jump_to(idle);
  __builtin_unreachable();
}

void task_entry_wrapper(void (*fn)(void)) {
  fn();
  __asm__ volatile("cli");
  task_t *cur = sched_current();
  if (cur) {
    cur->state = TASK_DEAD;
  }
  sched_yield();
  while (1) {
    __asm__ volatile("hlt");
  }
}

// ---------------------------------------------------------------------------
// [Fase A] Publica una tarea recién creada (sched_create_*_stopped) en la
// runqueue y avisa a una CPU idle. Ahora sí despierta a alguien.
// ---------------------------------------------------------------------------
void sched_publish_task(task_t *t) {
  if (!t)
    return;
  task_list_insert(t);
  sched_kick_idle_cpu(t);
}

extern volatile uint64_t tick_count;
size_t sched_stack_left(void) {
  task_t *t = sched_current();
  uint64_t sp = (uint64_t)__builtin_frame_address(0);
  uint64_t base = t ? (uint64_t)t->stack : 0;
  if (!base || sp < base || sp > base + TASK_STACK_SIZE)
    return TASK_STACK_SIZE; // pila de arranque: sin limite conocido
  return (size_t)(sp - base);
}

uint64_t sched_get_ticks(void) { return tick_count; }

void __sched_canary_arm(void) {
  task_t *me = sched_current();
  if (!me || !me->stack)
    return;
  uint8_t *base = (uint8_t *)me->stack;
  for (int i = 0; i < 128; i++)
    base[i] = 0xAA;
}

void __sched_canary_check(void) {
  task_t *me = sched_current();
  if (!me || !me->stack)
    return;
  uint8_t *base = (uint8_t *)me->stack;
  for (int i = 0; i < 128; i++) {
    if (base[i] != 0xAA) {
      LOG_PANIC("[CANARY] stack task %u roto en byte %d (0x%02x)", me->id, i,
                base[i]);
    }
  }
}

// Diagnostico: `tasks` en /dev/kmsg vuelca las tareas no ejecutandose con una
// cadena de direcciones de codigo del kernel hallada en su pila (donde duermen).
void sched_dump_tasks(void) {
  unsigned long flags = spin_lock_irqsave(&sched_lock);
  task_t *t = task_list_head;
  int n = 0;
  if (t) {
    do {
      if (t->state != TASK_DEAD) { /* incluye RUNNING: el que tiene un cerrojo suele estar ahi */
        uint64_t ra[6] = {0, 0, 0, 0, 0, 0};
        int k = 0;
        uint64_t sp = t->rsp;
        if (sp >= 0xffff800000000000ULL && !(sp & 7)) {
          for (int i = 0; i < 160 && k < 6; i++) {
            uint64_t w = ((uint64_t *)sp)[i];
            if (w >= 0xffffffff81000000ULL && w < 0xffffffff81250000ULL)
              ra[k++] = w;
          }
        }
        LOG_INFO("[TASKS] id=%u tid=%u pid=%u '%s' st=%d wq=%lx : %lx %lx %lx %lx %lx %lx",
                 t->id, t->tid, t->proc ? t->proc->pid : 0u,
                 t->proc ? t->proc->name : "(kthread)", (int)t->state,
                 (unsigned long)t->waiting_on, ra[0], ra[1], ra[2], ra[3],
                 ra[4], ra[5]);
        if (t->proc) { // nombres de funcion de las 4 primeras direcciones (sin ELF)
          char s0[48] = "", s1[48] = "", s2[48] = "", s3[48] = "";
          if (ra[0]) kernel_symbolize(ra[0], s0, sizeof(s0));
          if (ra[1]) kernel_symbolize(ra[1], s1, sizeof(s1));
          if (ra[2]) kernel_symbolize(ra[2], s2, sizeof(s2));
          if (ra[3]) kernel_symbolize(ra[3], s3, sizeof(s3));
          LOG_INFO("[TASKS]   pid=%u tid=%u: %s < %s < %s < %s", t->proc->pid,
                   t->tid, s0, s1, s2, s3);
        }
        n++;
      }
      t = t->next;
    } while (t && t != task_list_head);
  }
  spin_unlock_irqrestore(&sched_lock, flags);
  LOG_INFO("[TASKS] fin (%d tareas)", n);
}


// --- Diagnostico de cerrojos colgados (mutex_lock espera > 10 s) ---
uint32_t sched_current_id(void) {
  task_t *t = sched_current();
  return t ? t->id : 0;
}

static void dump_task_chain(task_t *t, const char *tag) {
  uint64_t ra[6] = {0, 0, 0, 0, 0, 0};
  int k = 0;
  uint64_t sp = t->rsp;
  if (t->state != TASK_RUNNING && sp >= 0xffff800000000000ULL && !(sp & 7)) {
    for (int i = 0; i < 160 && k < 6; i++) {
      uint64_t w = ((uint64_t *)sp)[i];
      if (w >= 0xffffffff81000000ULL && w < 0xffffffff81250000ULL)
        ra[k++] = w;
    }
  }
  LOG_WARN("[MUTEX-STALL] %s id=%u pid=%u '%s' st=%d wq=%lx : %lx %lx %lx %lx %lx %lx",
           tag, t->id, t->proc ? t->proc->pid : 0u,
           t->proc ? t->proc->name : "(kthread)", (int)t->state,
           (unsigned long)t->waiting_on, ra[0], ra[1], ra[2], ra[3], ra[4], ra[5]);
}

void mutex_stall_report(mutex_t *m) {
  static volatile int reports;
  if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) >= 6)
    return;
  uint32_t oid = m->owner_id;
  task_t *me = sched_current();
  LOG_WARN("[MUTEX-STALL] m=%lx espera id=%u > 10 s; dueno id=%u tomado desde %lx",
           (unsigned long)m, me ? me->id : 0u, oid, (unsigned long)m->owner_ra);
  unsigned long flags = spin_lock_irqsave(&sched_lock);
  int found = 0;
  task_t *t = task_list_head;
  if (t) {
    do {
      if (oid && t->id == oid && t->state != TASK_DEAD) {
        dump_task_chain(t, "DUENO");
        found = 1;
      }
      t = t->next;
    } while (t && t != task_list_head);
  }
  spin_unlock_irqrestore(&sched_lock, flags);
  if (!found)
    LOG_WARN("[MUTEX-STALL] el dueno id=%u ya no existe (cerrojo perdido) o es 0", oid);
}

/* Volcado de todas las tareas para hangdump.c (aur.hangdump=1): estado, cola de
 * espera, plazo y las direcciones de codigo del kernel halladas al principio de
 * su pila (no hay lock: es un diagnostico de un sistema que ya no avanza). */
void sched_hang_dump(void) {
  extern int kernel_symbolize(uint64_t, char *, size_t);
  static const char *st[] = {"READY", "RUN", "BLOCK", "STOP", "DEAD"};
  int n = 0;
  for (task_t *t = task_list_head; t && n < 400; t = t->next, n++) {
    if (n && t == task_list_head)
      break;
    if (t->is_idle)
      continue;
    int s = (int)t->state;
    if (s == TASK_DEAD)
      continue;
    const char *nm = t->proc ? t->proc->name : "(kthread)";
    LOG_PANIC("[HANG] t%u pid%d %s %s wq=%lx dl=%lu pre=%d cpu%d on=%d", t->id,
              t->proc ? (int)t->proc->pid : 0, nm,
              (s >= 0 && s <= 4) ? st[s] : "?", (unsigned long)t->waiting_on,
              (unsigned long)t->wake_deadline, (int)t->preempt_count,
              (int)t->cpu_affinity, (int)t->on_cpu);
    if (s == TASK_RUNNING && t->on_cpu)
      continue; /* su pila esta en uso: la ve el vigilante NMI */
    uint64_t *sp = (uint64_t *)t->rsp;
    uint64_t lo = (uint64_t)t->stack;
    if (!sp || (uint64_t)sp < lo || (uint64_t)sp >= lo + TASK_STACK_SIZE ||
        ((uint64_t)sp & 7))
      continue;
    int shown = 0;
    char sym[96];
    for (int i = 0; i < 160 && (uint64_t)(sp + i) < lo + TASK_STACK_SIZE &&
                    shown < 6;
         i++) {
      if (sp[i] >= 0xffffffff80000000ULL && kernel_symbolize(sp[i], sym, sizeof(sym))) {
        LOG_PANIC("[HANG]    %s", sym);
        shown++;
      }
    }
  }
}
