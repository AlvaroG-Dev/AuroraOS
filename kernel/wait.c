// kernel/wait.c
#include "wait.h"
#include "heap.h" // kmalloc, kfree
#include "klog.h"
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
}

void wait_queue_remove_locked(wait_queue_t *wq, task_t *t) {
  wait_queue_entry_t **pp = &wq->head;
  while (*pp) {
    if ((*pp)->task == t) {
      wait_queue_entry_t *victim = *pp;
      *pp = victim->next;
      wq->nr_waiting--;
      t->waiting_on = NULL;
      victim->task = NULL;
      victim->next = NULL;
      task_put(t);
      return;
    }
    pp = &(*pp)->next;
  }
}

// ---------------------------------------------------------------------------
// [FIX] Núcleo común con timeout. timeout_ticks == 0 => sin timeout.
// ---------------------------------------------------------------------------
//
// Devuelve:
//   >0  condición cumplida (ticks restantes, o 1 si no había timeout)
//    0   timeout
//   <0  interrumpida (-EINTR)
//
// El contador de ticks se obtiene de sched_get_ticks() (declarado en sched.h
// como extern). Lo incrementa el handler del LAPIC timer a 1000 Hz.
// ---------------------------------------------------------------------------
static long wait_common(wait_queue_t *wq, bool (*cond)(void *), void *arg,
                        bool interruptible, uint64_t timeout_ticks) {
  task_t *self = sched_current();
  if (!self)
    return -1;

  // Fast-path: si ya se cumple, no dormir.
  if (cond && cond(arg))
    return (timeout_ticks == 0) ? 1 : (long)timeout_ticks;

  uint64_t deadline = 0;
  if (timeout_ticks > 0)
    deadline = sched_get_ticks() + timeout_ticks;

  while (1) {
    // Un aviso anterior a esta evaluacion ya queda cubierto por ella.
    __atomic_store_n(&self->wake_pending, 0, __ATOMIC_SEQ_CST);

    // -----------------------------------------------------------------
    // 1. Evaluar la condición SIN wq->lock (modelo Linux:
    //    prepare_to_wait + test + schedule + finish_wait).
    //
    // Antes se evaluaba con wq->lock y con IRQs off, y cond() podía
    // coger otros locks (m_lock, g_pty_lock, ...). Eso formaba cadenas
    // AB-BA con IF=0 en múltiples CPUs → deadlock global. En Linux la
    // condición siempre se evalúa fuera del wq lock.
    // -----------------------------------------------------------------
    if (cond && cond(arg)) {
      if (timeout_ticks == 0)
        return 1;
      uint64_t now = sched_get_ticks();
      long remaining = (deadline > now) ? (long)(deadline - now) : 1;
      return remaining;
    }

    // -----------------------------------------------------------------
    // 2. Insertar en la cola y bloquear. wq->lock solo protege la
    //    cola, no la condición.
    // -----------------------------------------------------------------
    unsigned long flags = spin_lock_irqsave(&wq->lock);

    // Re-chequear dentro del lock para no perder un wake que ocurrió
    // entre el test de arriba y la inserción.
    if (cond && cond(arg)) {
      spin_unlock_irqrestore(&wq->lock, flags);
      if (timeout_ticks == 0)
        return 1;
      uint64_t now = sched_get_ticks();
      long remaining = (deadline > now) ? (long)(deadline - now) : 1;
      return remaining;
    }

    if (self->waiting_on == NULL) {
      self->wake_reason = 0;
      wait_queue_add_locked(wq, self);
      sched_set_blocked_deadline(self, deadline);

      // Pareja de wait_queue_wake_task(): publicar waiting_on y luego leer
      // wake_pending (el que despierta hace lo contrario). Si el aviso llego
      // antes de encolarnos, no nos dormimos y se vuelve a evaluar cond.
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      if (__atomic_load_n(&self->wake_pending, __ATOMIC_SEQ_CST)) {
        wait_queue_remove_locked(wq, self);
        sched_make_ready(self);
      }

      if (interruptible && self->proc) {
        uint64_t pend = signal_pending_of(self);
        uint64_t blk = self->sig_blocked;
        if ((pend & ~blk) != 0) {
          self->wake_reason = -EINTR;
          wait_queue_remove_locked(wq, self);
          sched_make_ready(self);
        }
      }
    }

    spin_unlock_irqrestore(&wq->lock, flags);

    sched_yield();

    __atomic_store_n(&self->wake_deadline, 0, __ATOMIC_RELEASE);

    // -----------------------------------------------------------------
    // 3. Despertamos. Distinguir por qué: condición cumplida, timeout,
    //    o señal.
    // -----------------------------------------------------------------
    if (cond && cond(arg)) {
      if (self->waiting_on == wq) {
        flags = spin_lock_irqsave(&wq->lock);
        wait_queue_remove_locked(wq, self);
        spin_unlock_irqrestore(&wq->lock, flags);
      }
      if (timeout_ticks == 0)
        return 1;
      uint64_t now = sched_get_ticks();
      long remaining = (deadline > now) ? (long)(deadline - now) : 1;
      return remaining;
    }

    if (interruptible && self->wake_reason == -EINTR) {
      uint64_t pend = signal_pending_of(self);
      uint64_t blk = self->sig_blocked;
      uint64_t deliverable = pend & ~blk;

      // [A.5] Filtrar señales que el proceso ignora. Si todas las
      // pendientes son SIG_IGN (o SIG_DFL con acción IGN), no hay
      // nada que entregar — seguimos durmiendo sin EINTR. Linux
      // hace lo mismo en do_signal(). Sin esto, un `pthread_kill`
      // con una señal ignorada despertaba read() con EINTR espurio.
      if (self->proc)
        deliverable = signal_filter_ignored_task(self, self->proc, deliverable);

      if (deliverable == 0) {
        self->wake_reason = 0;
      } else if ((deliverable & ~SIG_STOP_CONT_MASK) == 0 && self->proc) {
        uint64_t stops = deliverable & ~(1ULL << SIGCONT);
        uint64_t cont_only = deliverable & (1ULL << SIGCONT);

        if (stops != 0) {
          signal_dequeue_mask(self, stops);
          int stop_sig = __builtin_ctzll(stops);
          if (self->waiting_on == wq) {
            flags = spin_lock_irqsave(&wq->lock);
            wait_queue_remove_locked(wq, self);
            spin_unlock_irqrestore(&wq->lock, flags);
          }
          self->wake_reason = 0;
          process_stop_current(stop_sig);
          continue;
        }

        signal_dequeue_mask(self, cont_only);
        self->wake_reason = 0;
        continue;
      } else {
        if (self->waiting_on == wq) {
          flags = spin_lock_irqsave(&wq->lock);
          wait_queue_remove_locked(wq, self);
          spin_unlock_irqrestore(&wq->lock, flags);
        }
        return -EINTR;
      }
    }

    if (timeout_ticks > 0) {
      uint64_t now = sched_get_ticks();
      if (now >= deadline) {
        if (self->waiting_on == wq) {
          flags = spin_lock_irqsave(&wq->lock);
          wait_queue_remove_locked(wq, self);
          spin_unlock_irqrestore(&wq->lock, flags);
        }
        return 0;
      }
    }
  }
}

// [FIX] Implementación de la nueva API con timeout.
long wait_event_interruptible_timeout(wait_queue_t *wq, bool (*cond)(void *),
                                      void *arg, uint64_t timeout_ticks) {
  return wait_common(wq, cond, arg, true, timeout_ticks);
}

long wait_event_timeout(wait_queue_t *wq, bool (*cond)(void *), void *arg,
                        uint64_t timeout_ticks) {
  return wait_common(wq, cond, arg, false, timeout_ticks);
}

int wait_event_interruptible(wait_queue_t *wq, bool (*cond)(void *),
                             void *arg) {
  long r = wait_common(wq, cond, arg, true, 0);
  return (r < 0) ? (int)r : 0;
}

void wait_event(wait_queue_t *wq, bool (*cond)(void *), void *arg) {
  (void)wait_common(wq, cond, arg, false, 0);
}

// ---------------------------------------------------------------------------
// wake_up_all_locked y amigos (sin cambios)
// ---------------------------------------------------------------------------
// Despierta todos los waiters de `wq`. wq->lock debe estar cogido.
static void wake_all_waiters_locked(wait_queue_t *wq) {
  wait_queue_entry_t *e = wq->head;
  wq->head = NULL;
  wq->nr_waiting = 0;
  while (e) {
    wait_queue_entry_t *next = e->next;
    task_t *t = e->task;
    e->task = NULL;
    e->next = NULL;
    if (!t) {
      LOG_ERR("[WAIT] entrada sin tarea en wake_up_all");
      e = next;
      continue;
    }
    t->waiting_on = NULL;
    t->wake_reason = 0;
    sched_make_ready(t);
    task_put(t);
    e = next;
  }
}

// [epoll] Cascada a los suscriptores. Un nivel: los subscribers (ep->wq) no
// tienen subs propios. Incrementa además el contador por suscripción (EPOLLET).
static void wake_subscribers_locked(wait_queue_t *wq) {
  for (wait_queue_sub_t *s = wq->subs; s; s = s->next) {
    if (s->seq)
      __atomic_add_fetch(s->seq, 1, __ATOMIC_RELEASE);
    if (s->target && s->target != wq) {
      unsigned long f = spin_lock_irqsave(&s->target->lock);
      wake_all_waiters_locked(s->target);
      spin_unlock_irqrestore(&s->target->lock, f);
    }
  }
}

void wake_up_all_locked(wait_queue_t *wq) {
  wake_all_waiters_locked(wq);
  wake_subscribers_locked(wq);
}

void wake_up_all(wait_queue_t *wq) {
  unsigned long flags = spin_lock_irqsave(&wq->lock);
  wake_up_all_locked(wq);
  spin_unlock_irqrestore(&wq->lock, flags);
}

void wake_up_one(wait_queue_t *wq) {
  unsigned long flags = spin_lock_irqsave(&wq->lock);
  wake_up_one_locked(wq);
  spin_unlock_irqrestore(&wq->lock, flags);
}

void wake_up_interruptible_all(wait_queue_t *wq) {
  unsigned long flags = spin_lock_irqsave(&wq->lock);
  wait_queue_entry_t *e = wq->head;
  wq->head = NULL;
  wq->nr_waiting = 0;

  while (e) {
    wait_queue_entry_t *next = e->next;
    task_t *t = e->task;
    e->task = NULL;
    e->next = NULL;
    if (!t) {
      LOG_ERR("[WAIT] entrada sin tarea en wake_up_interruptible_all");
      e = next;
      continue;
    }
    t->waiting_on = NULL;
    t->wake_reason = -EINTR;
    sched_make_ready(t);
    task_put(t);
    e = next;
  }

  spin_unlock_irqrestore(&wq->lock, flags);
}

void wake_up_one_direct_locked(wait_queue_t *wq) {
  if (wq->head) {
    wait_queue_entry_t *e = wq->head;
    wq->head = e->next;
    wq->nr_waiting--;
    task_t *t = e->task;
    t->waiting_on = NULL;
    t->wake_reason = 0;
    e->task = NULL;
    e->next = NULL;
    sched_make_ready(t);
    task_put(t);
  }
}

void wake_up_one_locked(wait_queue_t *wq) {
  wake_up_one_direct_locked(wq);
  // [epoll] Cascada a suscriptores, incluso si no había waiter directo.
  wake_subscribers_locked(wq);
}

void wait_queue_wake_timeout_task(wait_queue_t *wq, task_t *task,
                                  uint64_t wait_seq) {
  if (!wq || !task)
    return;
  int removed = 0;
  unsigned long flags = spin_lock_irqsave(&wq->lock);
  if (task->waiting_on == wq &&
      __atomic_load_n(&task->wait_seq, __ATOMIC_ACQUIRE) == wait_seq &&
      task->state == TASK_BLOCKED) {
    wait_queue_entry_t **pp = &wq->head;
    while (*pp) {
      if ((*pp)->task == task) {
        wait_queue_entry_t *victim = *pp;
        *pp = victim->next;
        wq->nr_waiting--;
        task->waiting_on = NULL;
        victim->task = NULL;
        victim->next = NULL;
        removed = 1;
        break;
      }
      pp = &(*pp)->next;
    }
  }
  int match_wq = (task->waiting_on == wq);
  int st = (int)task->state;
  uint64_t seq_now = __atomic_load_n(&task->wait_seq, __ATOMIC_ACQUIRE);
  spin_unlock_irqrestore(&wq->lock, flags);
  if (removed) {
    sched_make_ready(task);
    task_put(task);
  } else if (seq_now == wait_seq) {
    // [DIAG] Plazo vencido que no desperto a nadie en la MISMA espera: si una
    // tarea se queda dormida para siempre, aqui queda el rastro. Si seq ya
    // avanzo, otro evento se adelanto y la tarea esta en una espera nueva
    // (lo normal: no se avisa, llenaba el log de hilos del kernel).
    static volatile int g_nomatch_logs;
    if (__atomic_fetch_add(&g_nomatch_logs, 1, __ATOMIC_RELAXED) < 40)
      LOG_WARN("[WAIT] timeout sin efecto: pid=%u state=%d en_cola=%d "
               "seq=%lu/%lu",
               task->proc ? task->proc->pid : 0, st, match_wq,
               (unsigned long)wait_seq, (unsigned long)seq_now);
  }
}

void wait_queue_wake_task(task_t *task) {
  if (!task)
    return;

  // [FIX despertar perdido] waiting_on se lee sin wq->lock. Si el que espera
  // ya evaluo su condicion (falsa) pero aun no se ha encolado, aqui se lee
  // NULL y el aviso se perdia: el padre en waitpid() se dormia para siempre
  // aunque el hijo ya fuese zombi (cuelgue de bash/wl-copy en
  // primary-icons.sh y clipboard-x11.sh). Dekker con wait_common: primero
  // wake_pending y luego leer waiting_on; alguno de los dos ve al otro.
  __atomic_store_n(&task->wake_pending, 1, __ATOMIC_SEQ_CST);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);

  wait_queue_t *wq = __atomic_load_n(&task->waiting_on, __ATOMIC_SEQ_CST);
  if (!wq)
    return;

  unsigned long flags = spin_lock_irqsave(&wq->lock);
  if (task->waiting_on == wq && task->state == TASK_BLOCKED) {
    wait_queue_entry_t **pp = &wq->head;
    while (*pp) {
      if ((*pp)->task == task) {
        wait_queue_entry_t *victim = *pp;
        *pp = victim->next;
        wq->nr_waiting--;
        task->waiting_on = NULL;
        task->wake_reason = 0;
        victim->task = NULL;
        victim->next = NULL;
        sched_make_ready(task);
        spin_unlock_irqrestore(&wq->lock, flags);
        task_put(task);
        return;
      }
      pp = &(*pp)->next;
    }
  }
  spin_unlock_irqrestore(&wq->lock, flags);
}

void wait_queue_interrupt_task(task_t *task) {
  if (!task)
    return;

  wait_queue_t *wq = task->waiting_on;
  if (!wq)
    return;

  unsigned long flags = spin_lock_irqsave(&wq->lock);
  if (task->waiting_on == wq && task->state == TASK_BLOCKED) {
    wait_queue_entry_t **pp = &wq->head;
    while (*pp) {
      if ((*pp)->task == task) {
        wait_queue_entry_t *victim = *pp;
        *pp = victim->next;
        wq->nr_waiting--;
        task->waiting_on = NULL;
        task->wake_reason = -EINTR;
        victim->task = NULL;
        victim->next = NULL;
        sched_make_ready(task);
        spin_unlock_irqrestore(&wq->lock, flags);
        task_put(task);
        return;
      }
      pp = &(*pp)->next;
    }
  }
  spin_unlock_irqrestore(&wq->lock, flags);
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
  s->target = sub;
  s->seq = seq;
  unsigned long flags = spin_lock_irqsave(&target->lock);
  s->next = target->subs;
  target->subs = s;
  spin_unlock_irqrestore(&target->lock, flags);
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