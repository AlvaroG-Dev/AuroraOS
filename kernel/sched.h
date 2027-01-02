// kernel/sched.h
#pragma once
#include "idt.h"
#include "ktimer.h"
#include "wait.h"
#include <stddef.h>
#include <stdint.h>

struct wait_queue;
struct process;
struct kthread; // [KTHREAD] forward-decl para el back-pointer de task_t

typedef enum {
  TASK_READY = 0,
  TASK_RUNNING = 1,
  TASK_BLOCKED = 2,
  TASK_STOPPED = 3,
  TASK_DEAD = 4,
} task_state_t;

#define IPC_MAX_PAYLOAD 64
#define IPC_MAILBOX_SIZE 16

typedef struct ipc_msg {
  uint32_t sender;
  uint32_t receiver;
  uint32_t type;
  uint32_t size;
  uint8_t data[IPC_MAX_PAYLOAD];
} ipc_msg_t;

typedef struct ipc_mailbox {
  ipc_msg_t messages[IPC_MAILBOX_SIZE];
  uint8_t head;
  uint8_t tail;
  uint8_t count;
  struct wait_queue wq;
} ipc_mailbox_t;

typedef struct task {
  uint64_t rsp;
  uint64_t *stack;
  uint32_t id;
  task_state_t state;
  uint64_t fpu_state;
  uint64_t cr3;
  uint8_t fpu_raw[512 + 16];
  // Buzon de IPC: se crea la primera vez que la tarea envia o recibe (ipc.c)
  // y se libera con la tarea. Antes iba dentro (~1,3 KB en cada task_t).
  ipc_mailbox_t *mailbox;
  int is_idle;
  struct task *next;

  struct process *proc;

  struct wait_queue *waiting_on;
  int wake_reason;

  volatile int preempt_count;
  volatile int refcount;

  volatile int need_resched;
  int cpu_affinity;
  volatile int on_cpu;
  wait_queue_entry_t wait_entry;
  volatile uint64_t wait_seq;
  uint64_t wake_deadline; // plazo en curso, en ktime_ns() (0 = sin plazo)
  volatile int yield_requested; // sin uso (switch.asm fija los offsets de abajo)

  uint64_t fs_base;
  // Base de %gs de userland (arch_prctl ARCH_SET_GS: Wine guarda ahí el TEB).
  // En el kernel vive en MSR_KERNEL_GS_BASE (swapgs al entrar/salir);
  // task_switch la guarda y la carga.
  uint64_t gs_base;
  // Selector de %fs al salir de la CPU (0 o el TLS de 32 bits de WoW64) y las
  // entradas TLS de la GDT de esta tarea (set_thread_area). switch.asm guarda
  // y recarga fs_sel; gdt_load_tls() copia tls_desc a la GDT de la CPU.
  uint16_t fs_sel;
  uint16_t fs_pad[3];
  uint64_t tls_desc[3];
  // sigaltstack(2) es del hilo (Wine da a cada hilo su pila de señales).
  uint64_t ss_sp;
  uint64_t ss_size;
  int32_t ss_flags; // SS_DISABLE (2) | SS_AUTODISARM (1<<31)
  // Excepción de CPU que provoca la señal en curso (trapno/err/cr2 en
  // sigcontext y si_code/si_addr en siginfo: Wine distingue así un fallo
  // de página de lectura/escritura/ejecución, un #GP, un int3...).
  int32_t fault_valid;
  uint64_t fault_trapno;
  uint64_t fault_err;
  uint64_t fault_addr;
  int32_t fault_code;
  registers_t *syscall_regs;

  uint32_t *clear_child_tid;

  // rseq(2): area registrada por este hilo (0 = ninguna) y contador de
  // conmutaciones (el kernel actualiza cpu_id y aborta la seccion critica
  // en el primer retorno a userland tras una).
  uint64_t rseq_ptr;
  uint32_t rseq_len, rseq_sig;
  uint32_t rseq_sw, rseq_seen;

  // [KTHREAD] Back-pointer al handle cuando esta task fue creada vía
  // kthread_create/run. NULL para tareas nativas del kernel y para
  // procesos de usuario. kthread_stop lo pone a NULL antes de liberar
  // el handle, así que un task_t reapeado nunca deja un puntero vivo.
  struct kthread *kthread;

  // Aviso de wait_queue_wake_task() que llego cuando la tarea aun no estaba
  // en ninguna cola (entre evaluar la condicion y encolarse). wait_common lo
  // consume tras encolarse y no se duerme. Ver wait_queue_wake_task().
  volatile int wake_pending;

  // Senales por hilo (como Linux): la mascara es de cada hilo; las
  // pendientes del proceso estan en process_t y aqui solo las dirigidas a
  // este hilo (tkill/tgkill, SIGEV_THREAD_ID). tid 0 = hilo principal (su
  // tid es el pid del proceso); los demas hilos sacan el suyo del contador
  // de pids (task_tid()).
  uint32_t tid;
  uint64_t sig_blocked;
  uint64_t sig_pending;
  uint64_t sig_saved_mask; // mascara previa a sigsuspend
  uint64_t sig_waiting;    // las que espera en sigtimedwait (si no, 0)
  int sig_suspend_active;
  uint32_t *set_child_tid; // CLONE_CHILD_SETTID de fork: lo escribe el hijo al arrancar
  uint64_t robust_list;  // set_robust_list(2): cabeza en userland (0 = ninguna)

  // Plazo de la espera en curso (sched_set_blocked_deadline_ns). Lo arma la
  // propia tarea y lo desarma al volver de sched_block()/sched_yield().
  ktimer_t sleep_timer;
  volatile int sleep_timer_on;

  // Despertada de una espera y aun sin correr: el planificador la elige antes
  // que a las que solo agotaron su quantum.
  int wake_boost;
  // > 0: un fallo de pagina en un acceso a userland no se resuelve (podria
  // dormir), el acceso devuelve error. Para leer con un cerrojo cogido.
  int pf_disabled;
  // CPU consumida, en ns: total hasta la ultima vez que salio de una CPU, e
  // instante en que entro (CLOCK_THREAD_CPUTIME_ID).
  uint64_t run_ns;
  uint64_t run_start_ns;
  // Parte ya gastada de su turno cuando un despertar la expulso a medias.
  uint64_t slice_ns;
  struct task *boost_next, *boost_prev; // cola de recien despertadas
  // Fallos de pagina seguidos: donde caeria el siguiente si recorre memoria en
  // orden, y cuantas paginas se le dieron en el ultimo (pf.c).
  uint64_t pf_next;
  uint32_t pf_win;
  uint32_t pf_spur_n; // fallos por TLB viejo seguidos en pf_spur_addr
  uint64_t pf_spur_addr;
  struct task *all_prev;          // lista de todas (la otra punta es `next`)
  struct task *rq_next, *rq_prev; // cola de listas; muerta: lista de entierro
  int on_rq;
  int last_cpu; // ultima en la que corrio (-1 = ninguna): su cache
  uint64_t charge_ns;           // hasta cuando esta apuntado en run_ns
  uint64_t tick_user, tick_sys; // ticks en usuario y en syscalls (reparto)
  // Entregando un paquete por `lo`: los que salgan mientras, a la cola (loopback.c).
  struct skb *lo_head, *lo_tail;
  int lo_busy;
  // Tiempo esperando lecturas de disco (block.c); lo resta el aviso PF-SLOW (pf.c).
  int io_depth;
  uint64_t io_ns;
  uint8_t io_idle; // ioprio_set(IOPRIO_CLASS_IDLE): ver bdev_idle_gate
} task_t;

void sched_init(void);
// La tarea actual deja el espacio de su proceso y sigue con el del kernel.
void sched_drop_mm(void);
task_t *sched_create_task(void (*fn)(void));

// [KTHREAD] Igual que sched_create_task pero NO inserta la tarea en la
// runqueue. El llamante debe llamar a sched_publish_task(t) cuando el
// resto de la inicialización (incluido t->kthread) haya terminado.
task_t *sched_create_kernel_task_stopped(void (*fn)(void));

task_t *sched_create_user_task_stopped(void (*fn)(void),
                                       uint64_t user_stack_top, uint64_t cr3);

void sched_tick(void);
void sched_yield(void);
// Duerme si la tarea sigue BLOCKED. Si ya la han despertado, vuelve enseguida
// (sched_yield la mandaba igualmente a la cola, o a esperar al siguiente tick).
void sched_block(void);
// sched_yield(2) de userland: solo cede si hay otra tarea lista.
void sched_yield_user(void);
// Fin de una IRQ que pudo despertar a alguien: cambia de tarea si hace falta.
void sched_irq_resched(void);
// La tarea actual renuncia a dormirse: vuelve a RUNNING, sin plazo.
void sched_cancel_block(void);
task_t *sched_current(void);
task_t *sched_find_task(uint32_t task_id);

// Hilo secundario (tid != 0) con ese tid, con referencia. NULL si no hay.
task_t *sched_find_tid_get(uint32_t tid);
// Hilo de `proc` que debe atender una senal de proceso `sigbit`: `prefer`
// (el principal) si vive y no la bloquea; si no, otro hilo vivo que no la
// bloquee. Con referencia; NULL si todos la bloquean.
task_t *sched_signal_target_get(struct process *proc, task_t *prefer,
                                uint64_t sigbit);
// Un hilo vivo de `proc` distinto de `except` que aun no tenga `sigbit` en
// sus pendientes propias, con referencia (para recorrerlos marcandolos).
// Queda algun hilo de `proc` distinto de `except` sin terminar del todo (vivo o
// todavia en una CPU)?
int sched_has_other_threads(struct process *proc, task_t *except);
task_t *sched_next_thread_get(struct process *proc, task_t *except,
                              uint64_t sigbit);

// Bytes que quedan en la pila de kernel de la tarea actual (el total si aun corre en la de arranque).
size_t sched_stack_left(void);
uint64_t sched_get_ticks(void);
// CPU gastada por la tarea actual y por su proceso, en ns, al dia.
void sched_self_run_ns(uint64_t *task_ns, uint64_t *proc_ns);
// Tiempo de una CPU en usuario, en syscalls y ociosa, en ns.
void sched_cpu_times(int cpu, uint64_t *user, uint64_t *sys, uint64_t *idle);
// Reparte `ns` entre usuario y sistema segun los ticks vistos en cada uno.
void cputime_split(uint64_t ns, uint64_t tick_user, uint64_t tick_sys,
                   uint64_t *user, uint64_t *sys);

// BLOCKED -> READY. Devuelve 0 si no estaba dormida (otro se adelanto), 1 si
// hay una CPU ociosa avisada para ella, 2 si todas estan ocupadas.
int sched_make_ready(task_t *t);
void sched_mark_need_resched(void);
void sched_preempt_point(void);
void sched_publish_task(task_t *t);

void sched_stop_task(task_t *t);
void sched_cont_task(task_t *t);

task_t *sched_create_forked_user_task(registers_t *parent_regs, uint64_t cr3);
void sched_inherit_fpu(task_t *child, const registers_t *entry_regs);

// Marca la tarea BLOCKED con plazo opcional (0 = sin plazo), en ktime_ns() o
// en ticks (sched_get_ticks()). Vencido, vuelve a READY; no la saca de ninguna
// wait queue: eso lo hace ella al despertar.
void sched_set_blocked_deadline_ns(task_t *t, uint64_t deadline_ns);
void sched_set_blocked_deadline(task_t *t, uint64_t deadline);
uint64_t sched_tick_to_ns(uint64_t tick);

task_t *sched_create_forked_user_task_ex(registers_t *regs, uint64_t cr3,
                                         uint64_t rsp_override);

void preempt_disable(void);
void preempt_enable(void);
int preempt_count(void);
int sched_preempt_fix(int expected, const char *what);

void task_get(task_t *t);
void task_put(task_t *t);

struct spinlock;
extern void task_switch(task_t *old_task, task_t *new_task, void *lock);
void task_entry_wrapper(void (*fn)(void));
void task_die_hlt(void);

// [LinuxKPI RCU] Ticks de la CPU `cpu` que llegaron con preempt_count == 0
// (estados quiescentes). 0 si la CPU nunca ha tenido un tick.
uint64_t sched_rcu_qs_count(int cpu);

__attribute__((noreturn)) void sched_start(task_t *task);

void smp_init(void);
void smp_dump(void);
void sched_start_ap(void);
void smp_set_bsp_lapic_id(uint32_t lapic_id);

void __sched_canary_arm(void);
void __sched_canary_check(void);

_Static_assert(offsetof(task_t, rsp) == 0x00, "switch.asm: rsp @ 0x00");
_Static_assert(offsetof(task_t, fpu_state) == 0x18, "switch.asm");
_Static_assert(offsetof(task_t, cr3) == 0x20, "switch.asm");
_Static_assert(offsetof(task_t, on_cpu) == 0x274, "switch.asm TASK_OFF_ON_CPU");
_Static_assert(offsetof(spinlock_t, locked) == 0 &&
                   sizeof(((spinlock_t *)0)->locked) == 4,
               "switch.asm libera el lock con mov dword [rdx], 0");

_Static_assert(offsetof(task_t, fpu_raw) + sizeof(((task_t *)0)->fpu_raw) +
                       15 <=
                   sizeof(task_t),
               "fpu_raw demasiado cerca del final de task_t");
_Static_assert(offsetof(task_t, fs_base) == 0x2A0, "switch.asm: fs_base");
_Static_assert(offsetof(task_t, gs_base) == 0x2A8, "switch.asm: gs_base");
_Static_assert(offsetof(task_t, fs_sel) == 0x2B0, "switch.asm: fs_sel");
// sched_task_ptr_valid() exige que las task_t salgan del SLAB (<= 2048 bytes,
// SLAB_MAX_SIZE). Si crece por encima, kmalloc la sirve del heap grande y
// sched_kick_idle_cpu() deja de despertar CPUs ociosas.
_Static_assert(sizeof(task_t) <= 2048, "task_t debe caber en el SLAB");
// Ticks (1 ms) que cada CPU ha pasado ejecutando algo / en idle.
uint64_t sched_cpu_busy_ticks(int cpu);
uint64_t sched_cpu_idle_ticks(int cpu);
