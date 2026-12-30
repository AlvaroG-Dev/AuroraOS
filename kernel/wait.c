// kernel/wait.c
#include "wait.h"
#include "heap.h" // kmalloc, kfree
#include "klog.h"
#include "ktime.h"
#include "process.h"
#include "sched.h"
#include "signal.h"
#include "uaccess.h" // EINVAL, ENOMEM, etc.
#include <stddef.h>

#define EINTR 4

// [FIX JOB] Señales que el wait debe procesar internamente, sin
// devolver EINTR. Linux hace lo mismo: nanosleep/pause/read no
// retornan EINTR por SIGSTOP/SIGTSTP/SIGTTIN/SIGTTOU/SIGCONT.
//
//   - Las cuatro de parada: el wait pasa a TASK_STOPPED y solo sale
//     cuando llega SIGCONT (que lo reactiva).
//   - SIGCONT: no-op si no estaba stopped, y si lo estaba ya lo
//     reanudó process_signal_pid_ex. En ambos casos, el wait debe
//     seguir durmiendo sin devolver EINTR.
#define SIG_STOP_CONT_MASK                                                     \
  ((1ULL << SIGSTOP) | (1ULL << SIGTSTP) | (1ULL << SIGTTIN) |                 \
   (1ULL << SIGTTOU) | (1ULL << SIGCONT))

void wait_queue_init(wait_queue_t *wq) {
  spin_init(&wq->lock);
  wq->head = NULL;
  wq->nr_waiting = 0;
  wq->subs = NULL;
}

// --- helpers, llamar con wq->lock cogido ---
// La entrada de cada tarea vive dentro de task_t. Así bloquear una tarea
// nunca depende de una asignación dinámica que pueda fallar justo antes
// de publicar TASK_BLOCKED.
void wait_queue_add_locked(wait_queue_t *wq, task_t *t) {
  wait_queue_entry_t *e = &t->wait_entry;

  e->task = t;
  __atomic_fetch_add(&t->wait_seq, 1, __ATOMIC_ACQ_REL);
  // FIFO (como Linux): wake_one despierta al que lleva mas esperando. Antes
  // se insertaba en cabeza (LIFO) y un mutex/semaforo/cond con varios hilos
  // dejaba sin servir al mas antiguo.
  e->next = NULL;
  wait_queue_entry_t **pp = &wq->head;
  while (*pp)
    pp = &(*pp)->next;
  *pp = e;
  wq->nr_waiting++;
  t->waiting_on = wq;
  task_get(t);
  // Pareja de queue_idle(): encolarse y DESPUES mirar la condicion.
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

// Saca la entrada `e`, que ya no esta enlazada, y suelta a su tarea. El que
// espera mira waiting_on sin cerrojo: es lo ultimo que se escribe.
static task_t *entry_release(wait_queue_entry_t *e) {
  task_t *t = e->task;
  e->task = NULL;
  e->next = NULL;
  if (t)
    __atomic_store_n(&t->waiting_on, NULL, __ATOMIC_RELEASE);
  return t;
}

void wait_queue_remove_locked(wait_queue_t *wq, task_t *t) {
  wait_queue_entry_t **pp = &wq->head;
  while (*pp) {
    if ((*pp)->task == t) {
      wait_queue_entry_t *victim = *pp;
      *pp = victim->next;
      wq->nr_waiting--;
      entry_release(victim);
      task_put(t);
      return;
    }
    pp = &(*pp)->next;
  }
}

int wait_queue_finish(void) {
  task_t *self = sched_current();
  if (!self)
    return 0;
  sched_cancel_block();
  for (;;) {
    wait_queue_t *wq = __atomic_load_n(&self->waiting_on, __ATOMIC_ACQUIRE);
    if (!wq)
      return 0;
    // La cola no puede desaparecer mientras sigamos en ella. FUTEX_REQUEUE
    // puede habernos movido a otra: se comprueba con el cerrojo cogido.
    unsigned long flags = spin_lock_irqsave(&wq->lock);
    if (self->waiting_on == wq) {
      wait_queue_remove_locked(wq, self);
      spin_unlock_irqrestore(&wq->lock, flags);
      return 1;
    }
    spin_unlock_irqrestore(&wq->lock, flags);
  }
}

int wait_check_signals(task_t *self, bool peek) {
  if (!self->proc)
    return 0;
  uint64_t pend = signal_pending_of(self) & ~self->sig_blocked;
  if (pend == 0)
    return 0;
  if (peek)
    return 1;

  // [A.5] Las que el proceso ignora no interrumpen: se descartan, como hace
  // Linux al enviarlas. Pendientes, cada espera volvia sin llegar a dormir.
  uint64_t deliverable = signal_filter_ignored_task(self, self->proc, pend);
  if (pend & ~deliverable)
    signal_dequeue_mask(self, pend & ~deliverable);
  if (deliverable == 0)
    return 1;
  if (deliverable & ~SIG_STOP_CONT_MASK)
    return -EINTR;

  uint64_t stops = deliverable & ~(1ULL << SIGCONT);
  if (stops) {
    signal_dequeue_mask(self, stops);
    process_stop_current(__builtin_ctzll(stops));
  } else {
    signal_dequeue_mask(self, deliverable);
  }
  return 1;
}

// ---------------------------------------------------------------------------
// Nucleo comun. deadline_ns == 0 => sin plazo.
//
// Antes cond() se evaluaba con wq->lock cogido y las IRQ cortadas, y eso
// obligaba a que ninguna condicion tocase nunca nada que despertara esa cola ni
// un cerrojo que otro cogiera antes que ella (fence de la GPU, epoll):
// bloqueos mutuos que dejaban el equipo colgado del todo. Ahora:
//
//   - Primero encolada y BLOCKED, luego cond: el que cambie la condicion
//     despues la encuentra en la cola y la pasa a READY; si la cambio antes,
//     cond ya lo ve. No se pierde ningun aviso.
//   - Quien despierta por plazo o por senal solo cambia el estado de la tarea.
//     Nunca toca la cola, que puede estar en la pila de quien espera.
// ---------------------------------------------------------------------------
static int wait_once(wait_queue_t *wq, bool (*cond)(void *), void *arg,
                     bool interruptible, uint64_t deadline_ns) {
  task_t *self = sched_current();
  if (!self)
    return -1;

  if (cond && cond(arg))
    return 1;

  for (;;) {
    // Si la condicion de otra espera duerme aqui dentro, la de fuera queda
    // anulada (se vuelve a evaluar): una tarea solo tiene una entrada.
    if (self->waiting_on)
      (void)wait_queue_finish();

    // Un aviso anterior a esta evaluacion ya queda cubierto por ella.
    __atomic_store_n(&self->wake_pending, 0, __ATOMIC_SEQ_CST);

    // Sin expulsion hasta decidir: con BLOCKED, un cambio de tarea en mitad de
    // cond la dejaria dormida aunque ya se cumpla.
    preempt_disable();
    unsigned long flags = spin_lock_irqsave(&wq->lock);
    wait_queue_add_locked(wq, self);
    sched_set_blocked_deadline_ns(self, deadline_ns);
    spin_unlock_irqrestore(&wq->lock, flags);

    bool ok = cond && cond(arg);
    bool stay = ok || __atomic_load_n(&self->wake_pending, __ATOMIC_SEQ_CST) ||
                (interruptible && wait_check_signals(self, true));
    // Volver a RUNNING antes de permitir la expulsion: un tick aqui en medio
    // nos dejaba dormidos con la condicion ya cumplida, y nadie avisa otra vez.
    if (stay)
      sched_cancel_block();
    preempt_enable();

    if (!stay)
      sched_block();
    (void)wait_queue_finish();

    if (ok || (cond && cond(arg)))
      return 1;
    if (interruptible && wait_check_signals(self, false) < 0)
      return -EINTR;
    if (deadline_ns && ktime_ns() >= deadline_ns)
      return 0;
  }
}

// La cola suele vivir en la pila de quien espera o en un objeto que libera al
// volver. Quien avisa puede estar aun dentro de wake_up_*(), con wq->lock
// cogido, aunque ya se vea la condicion cumplida: hay que esperar a que suelte.
// Si no, su unlock escribe en memoria que ya es de otro.
static int wait_common(wait_queue_t *wq, bool (*cond)(void *), void *arg,
                       bool interruptible, uint64_t deadline_ns) {
  int r = wait_once(wq, cond, arg, interruptible, deadline_ns);
  unsigned long flags = spin_lock_irqsave(&wq->lock);
  spin_unlock_irqrestore(&wq->lock, flags);
  return r;
}

int wait_event_interruptible_until(wait_queue_t *wq, bool (*cond)(void *),
                                   void *arg, uint64_t deadline_ns) {
  return wait_common(wq, cond, arg, true, deadline_ns);
}

int wait_event_until(wait_queue_t *wq, bool (*cond)(void *), void *arg,
                     uint64_t deadline_ns) {
  return wait_common(wq, cond, arg, false, deadline_ns);
}

int sleep_until_interruptible(uint64_t deadline_ns) {
  wait_queue_t wq;
  if (deadline_ns && ktime_ns() >= deadline_ns)
    return 0;
  wait_queue_init(&wq);
  return wait_common(&wq, NULL, NULL, true, deadline_ns) < 0 ? -EINTR : 0;
}

static long wait_ticks(wait_queue_t *wq, bool (*cond)(void *), void *arg,
                       bool interruptible, uint64_t timeout_ticks) {
  if (timeout_ticks == 0)
    return wait_common(wq, cond, arg, interruptible, 0);
  uint64_t rel = timeout_ticks > UINT64_MAX / NSEC_PER_TICK
                     ? UINT64_MAX
                     : timeout_ticks * NSEC_PER_TICK;
  uint64_t deadline = ktime_after(rel);
  int r = wait_common(wq, cond, arg, interruptible, deadline);
  if (r <= 0)
    return r;
  uint64_t now = ktime_ns();
  uint64_t left = now < deadline ? (deadline - now) / NSEC_PER_TICK : 0;
  if (left > INT64_MAX)
    left = INT64_MAX;
  return left ? (long)left : 1;
}

long wait_event_interruptible_timeout(wait_queue_t *wq, bool (*cond)(void *),
                                      void *arg, uint64_t timeout_ticks) {
  return wait_ticks(wq, cond, arg, true, timeout_ticks);
}

long wait_event_timeout(wait_queue_t *wq, bool (*cond)(void *), void *arg,
                        uint64_t timeout_ticks) {
  return wait_ticks(wq, cond, arg, false, timeout_ticks);
}

int wait_event_interruptible(wait_queue_t *wq, bool (*cond)(void *),
                             void *arg) {
  int r = wait_common(wq, cond, arg, true, 0);
  return (r < 0) ? r : 0;
}

void wait_event(wait_queue_t *wq, bool (*cond)(void *), void *arg) {
  (void)wait_common(wq, cond, arg, false, 0);
}

// ---------------------------------------------------------------------------
// Despertar por la cola
// ---------------------------------------------------------------------------
// Despierta todos los waiters de `wq`. wq->lock debe estar cogido.
static void wake_all_waiters_locked(wait_queue_t *wq) {
  wait_queue_entry_t *e = wq->head;
  wq->head = NULL;
  wq->nr_waiting = 0;
  while (e) {
    wait_queue_entry_t *next = e->next;
    task_t *t = entry_release(e);
    if (t) {
      sched_make_ready(t);
      task_put(t);
    }
    e = next;
  }
}

// [epoll] Cascada a los suscriptores, y a los de estos: poll() sobre un epoll,
// o epoll dentro de epoll (epoll_ctl impide los ciclos y limita el anidado).
// Incrementa además el contador por suscripción (EPOLLET).
static void wake_subscribers_locked(wait_queue_t *wq) {
  for (wait_queue_sub_t *s = wq->subs; s; s = s->next) {
    if (s->seq)
      __atomic_add_fetch(s->seq, 1, __ATOMIC_RELEASE);
    if (s->target && s->target != wq) {
      unsigned long f = spin_lock_irqsave(&s->target->lock);
      wake_all_waiters_locked(s->target);
      wake_subscribers_locked(s->target);
      spin_unlock_irqrestore(&s->target->lock, f);
    }
  }
}

void wake_up_all_locked(wait_queue_t *wq) {
  wake_all_waiters_locked(wq);
  wake_subscribers_locked(wq);
}

// Quien avisa cambia antes la condicion; quien espera se encola antes de mirarla.
// Con una barrera en cada lado, o le vemos en la cola o el ve la condicion: si no
// hay nadie, avisar no cuesta el cerrojo (cada read y write de un pipe avisa).
static inline bool queue_idle(wait_queue_t *wq) {
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  return !__atomic_load_n(&wq->head, __ATOMIC_RELAXED) &&
         !__atomic_load_n(&wq->subs, __ATOMIC_RELAXED);
}

void wake_up_all(wait_queue_t *wq) {
  if (queue_idle(wq))
    return;
  unsigned long flags = spin_lock_irqsave(&wq->lock);
  wake_up_all_locked(wq);
  spin_unlock_irqrestore(&wq->lock, flags);
}

void wake_up_one(wait_queue_t *wq) {
  if (queue_idle(wq))
    return;
  unsigned long flags = spin_lock_irqsave(&wq->lock);
  wake_up_one_locked(wq);
  spin_unlock_irqrestore(&wq->lock, flags);
}

// Despierta a todos para que vuelvan a mirar su condicion y sus senales.
void wake_up_interruptible_all(wait_queue_t *wq) {
  unsigned long flags = spin_lock_irqsave(&wq->lock);
  wake_all_waiters_locked(wq);
  spin_unlock_irqrestore(&wq->lock, flags);
}

// Al mas antiguo que siga dormido. Uno que ya desperto por plazo o senal puede
// irse sin mirar: darle a el el aviso lo perderia para los demas (Linux hace lo
// mismo en autoremove_wake_function).
void wake_up_one_direct_locked(wait_queue_t *wq) {
  wait_queue_entry_t **pp = &wq->head;
  while (*pp) {
    wait_queue_entry_t *e = *pp;
    task_t *t = e->task;
    if (t && sched_make_ready(t)) {
      *pp = e->next;
      wq->nr_waiting--;
      entry_release(e);
      task_put(t);
      return;
    }
    pp = &e->next;
  }
}

void wake_up_task_locked(wait_queue_t *wq, uint32_t id) {
  for (wait_queue_entry_t **pp = &wq->head; *pp; pp = &(*pp)->next) {
    wait_queue_entry_t *e = *pp;
    if (!e->task || e->task->id != id)
      continue;
    *pp = e->next;
    wq->nr_waiting--;
    task_t *t = entry_release(e);
    sched_make_ready(t);
    task_put(t);
    return;
  }
}

void wake_up_one_locked(wait_queue_t *wq) {
  wake_up_one_direct_locked(wq);
  // [epoll] Cascada a suscriptores, incluso si no había waiter directo.
  wake_subscribers_locked(wq);
}

void wait_queue_wake_task(task_t *task) {
  if (!task)
    return;
  // Pareja de wait_common: ella se marca BLOCKED y luego lee wake_pending;
  // aqui se escribe wake_pending y luego se mira si esta BLOCKED.
  __atomic_store_n(&task->wake_pending, 1, __ATOMIC_SEQ_CST);
  (void)sched_make_ready(task);
}

void wait_queue_interrupt_task(task_t *task) {
  // wait_common mira las senales pendientes tras marcarse BLOCKED: basta con
  // que quien llama ya las haya publicado.
  (void)sched_make_ready(task);
}

void wait_queue_sub_attach(wait_queue_t *target, wait_queue_sub_t *s,
                           wait_queue_t *sub, uint32_t *seq) {
  s->target = sub;
  s->seq = seq;
  unsigned long flags = spin_lock_irqsave(&target->lock);
  s->next = target->subs;
  target->subs = s;
  spin_unlock_irqrestore(&target->lock, flags);
  __atomic_thread_fence(__ATOMIC_SEQ_CST); // ver queue_idle()
}

void wait_queue_sub_detach(wait_queue_t *target, wait_queue_sub_t *s) {
  unsigned long flags = spin_lock_irqsave(&target->lock);
  for (wait_queue_sub_t **pp = &target->subs; *pp; pp = &(*pp)->next) {
    if (*pp == s) {
      *pp = s->next;
      break;
    }
  }
  spin_unlock_irqrestore(&target->lock, flags);
}

int wait_queue_subscribe(wait_queue_t *target, wait_queue_t *sub) {
  return wait_queue_subscribe_seq(target, sub, NULL);
}

void wait_queue_unsubscribe(wait_queue_t *target, wait_queue_t *sub) {
  wait_queue_unsubscribe_seq(target, sub, NULL);
}

int wait_queue_subscribe_seq(wait_queue_t *target, wait_queue_t *sub,
                             uint32_t *seq) {
  if (!target || !sub || target == sub)
    return -EINVAL;
  wait_queue_sub_t *s = (wait_queue_sub_t *)kmalloc(sizeof(*s));
  if (!s)
    return -ENOMEM;
  wait_queue_sub_attach(target, s, sub, seq);
  return 0;
}

// Tras volver, ningún despertar volverá a tocar `seq` (la cascada corre bajo
// target->lock), así que el llamante puede liberar su memoria.
void wait_queue_unsubscribe_seq(wait_queue_t *target, wait_queue_t *sub,
                                uint32_t *seq) {
  if (!target || !sub)
    return;
  unsigned long flags = spin_lock_irqsave(&target->lock);
  wait_queue_sub_t **pp = &target->subs;
  while (*pp) {
    if ((*pp)->target == sub && (*pp)->seq == seq) {
      wait_queue_sub_t *v = *pp;
      *pp = v->next;
      kfree(v);
      break;
    }
    pp = &(*pp)->next;
  }
  spin_unlock_irqrestore(&target->lock, flags);
}