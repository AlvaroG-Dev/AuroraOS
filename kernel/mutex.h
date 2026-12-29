#ifndef MUTEX_H
#define MUTEX_H

#include "spinlock.h"
#include "wait.h"

typedef struct mutex {
  wait_queue_t waiters;
  volatile int locked;       // 0 libre, 1 tomado, 2 reservado para `handoff`
  volatile uint32_t handoff; // tarea que ya perdio un turno: la siguiente
  // Diagnostico de cerrojos colgados: quien lo tiene y desde donde.
  volatile uint32_t owner_id;
  volatile uint64_t owner_ra;
} mutex_t;

uint32_t sched_current_id(void);
void mutex_stall_report(mutex_t *m);

static inline bool mutex_available(void *arg) {
  mutex_t *m = (mutex_t *)arg;
  return __atomic_load_n(&m->locked, __ATOMIC_ACQUIRE) == 0;
}

static inline void mutex_init(mutex_t *m) {
  wait_queue_init(&m->waiters);
  m->handoff = 0;
  __atomic_store_n(&m->locked, 0, __ATOMIC_RELEASE);
}

void mutex_lock_slow(mutex_t *m, uint64_t ra); // mutex.c

static inline void mutex_lock(mutex_t *m) {
  int expected = 0;
  uint64_t ra = (uint64_t)__builtin_return_address(0);
  if (!__atomic_compare_exchange_n(&m->locked, &expected, 1, false,
                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    mutex_lock_slow(m, ra);
    return;
  }
  m->owner_id = sched_current_id();
  m->owner_ra = ra;
}

static inline void mutex_unlock(mutex_t *m) {
  unsigned long flags = spin_lock_irqsave(&m->waiters.lock);
  uint32_t next = __atomic_load_n(&m->handoff, __ATOMIC_ACQUIRE);
  m->owner_id = 0;
  if (next) {
    // Reservado: nadie se cuela entre soltarlo y que `next` llegue a correr.
    __atomic_store_n(&m->locked, 2, __ATOMIC_RELEASE);
    wake_up_task_locked(&m->waiters, next);
  } else {
    __atomic_store_n(&m->locked, 0, __ATOMIC_RELEASE);
    wake_up_one_locked(&m->waiters);
  }
  spin_unlock_irqrestore(&m->waiters.lock, flags);
}

#endif
