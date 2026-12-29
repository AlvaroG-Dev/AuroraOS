// kernel/wait.h
#ifndef KERNEL_WAIT_H
#define KERNEL_WAIT_H

#include "spinlock.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct task;

typedef struct wait_queue_entry {
  struct task *task;
  struct wait_queue_entry *next;
} wait_queue_entry_t;

struct wait_queue_sub {
  struct wait_queue *target;
  // Opcional: contador que se incrementa (atómico) en cada despertar de la wq
  // observada. Permite a epoll implementar EPOLLET por entrada.
  uint32_t *seq;
  struct wait_queue_sub *next;
};
typedef struct wait_queue_sub wait_queue_sub_t;

typedef struct wait_queue {
  spinlock_t lock;
  wait_queue_entry_t *head;
  int nr_waiting;
  // [epoll] Wqs suscritas a esta. Cuando esta wq se despierta, también
  // se despiertan todas las suscritas. Un solo nivel (no recursivo).
  struct wait_queue_sub *subs;
} wait_queue_t;

#define WAIT_QUEUE_INIT(name)                                                  \
  {.lock = {.locked = 0}, .head = NULL, .nr_waiting = 0}

void wait_queue_init(wait_queue_t *wq);

// Esperas, con el modelo de Linux (prepare_to_wait / condicion / schedule):
// la tarea se encola y se marca BLOCKED, y SOLO entonces evalua cond(arg), sin
// ningun cerrojo cogido y con las IRQ activas. cond puede coger spinlocks y
// despertar cualquier cola, incluida `wq`. No debe dormir.
//
// Devuelven:
//   >0  cond() se cumplio
//    0  vencio el plazo sin cumplirse
//   <0  -EINTR: senal entregable (solo las interruptibles)

// Plazo absoluto en ktime_ns(); 0 = sin plazo.
int wait_event_interruptible_until(wait_queue_t *wq, bool (*cond)(void *),
                                   void *arg, uint64_t deadline_ns);
int wait_event_until(wait_queue_t *wq, bool (*cond)(void *), void *arg,
                     uint64_t deadline_ns);
// Duerme hasta `deadline_ns` (0 = hasta una senal). 0 o -EINTR.
int sleep_until_interruptible(uint64_t deadline_ns);

// timeout_ticks relativo (1 tick = 1 ms); 0 = esperar indefinidamente. Si se
// cumple, devuelven los ticks que quedaban (>= 1).
long wait_event_interruptible_timeout(wait_queue_t *wq, bool (*cond)(void *),
                                      void *arg, uint64_t timeout_ticks);
long wait_event_timeout(wait_queue_t *wq, bool (*cond)(void *), void *arg,
                        uint64_t timeout_ticks);

int wait_event_interruptible(wait_queue_t *wq, bool (*cond)(void *), void *arg);
void wait_event(wait_queue_t *wq, bool (*cond)(void *), void *arg);

void wake_up_all(wait_queue_t *wq);
void wake_up_all_locked(wait_queue_t *wq);
void wake_up_one(wait_queue_t *wq);
void wake_up_one_direct_locked(wait_queue_t *wq);
void wake_up_interruptible_all(wait_queue_t *wq);

// [NUEVO] Versión de wake_up_one que asume wq->lock ya cogido.
void wake_up_one_locked(wait_queue_t *wq);
// Solo a la tarea `id`, si esta en la cola (si no, volvera a mirar ella sola).
void wake_up_task_locked(wait_queue_t *wq, uint32_t id);

// Despiertan a una tarea concreta este en la cola que este, sin tocar la cola
// (puede ser una variable de la pila de la tarea): ella misma se quita.
// _wake_task: aviso de que su condicion pudo cambiar; si aun no se ha dormido,
// no llegara a hacerlo sin volver a mirarla. _interrupt_task: tiene senales.
void wait_queue_wake_task(struct task *task);
void wait_queue_interrupt_task(struct task *task);

// [futex] Añade t a wq y toma una referencia. wq->lock debe estar cogido.
// El llamante debe llamar a sched_set_blocked_deadline() antes de soltar
// el lock, para que la transición a BLOCKED sea atómica con la inserción, y
// dormir con sched_block(). Al volver puede seguir en la cola (plazo o señal):
// wait_queue_finish() la quita.
void wait_queue_add_locked(wait_queue_t *wq, struct task *t);

// [futex] Quita t de wq. wq->lock debe estar cogido.
void wait_queue_remove_locked(wait_queue_t *wq, struct task *t);

// Fin de la espera: la tarea actual deja de estar BLOCKED, sin plazo y fuera de
// cualquier cola. Devuelve 1 si aun estaba encolada (nadie la desperto por la
// cola).
int wait_queue_finish(void);

// Senales de la tarea actual en una espera interruptible: 0 = ninguna;
// -EINTR = hay una entregable; 1 = ignorada o de parada, ya atendida. Con
// `peek` solo dice si hay algo que mirar (0/1), sin efectos.
int wait_check_signals(struct task *self, bool peek);

// [epoll] Suscribe `sub` a `target`: cuando `target` se despierte,
// `sub` también. Devuelve 0 o negativo. `target != sub`.
// Con el enlace `s` en memoria de quien llama (pila de poll, entrada de epoll):
// no reserva nada ni puede fallar. Hay que soltarlo antes de liberarla.
void wait_queue_sub_attach(wait_queue_t *target, wait_queue_sub_t *s,
                           wait_queue_t *sub, uint32_t *seq);
void wait_queue_sub_detach(wait_queue_t *target, wait_queue_sub_t *s);
int wait_queue_subscribe(wait_queue_t *target, wait_queue_t *sub);
void wait_queue_unsubscribe(wait_queue_t *target, wait_queue_t *sub);
// Variantes con contador de despertares por suscripción. La baja se hace por
// (sub, seq), de modo que varias entradas epoll sobre la misma wq no se pisan.
int wait_queue_subscribe_seq(wait_queue_t *target, wait_queue_t *sub,
                             uint32_t *seq);
void wait_queue_unsubscribe_seq(wait_queue_t *target, wait_queue_t *sub,
                                uint32_t *seq);

#endif
