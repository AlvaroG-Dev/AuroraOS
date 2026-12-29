#ifndef MUTEX_H
#define MUTEX_H

#include "cpu.h"
#include "spinlock.h"
#include "wait.h"

// Estados de `locked`. Sin nadie esperando, tomarlo y soltarlo es una operacion
// atomica cada uno; solo si alguien espera (CONTENDED) se pasa por la cola.
#define MUTEX_FREE 0
#define MUTEX_LOCKED 1
#define MUTEX_RESERVED 2 // soltado, pero solo para la tarea `handoff`
#define MUTEX_CONTENDED 3

struct task;

typedef struct mutex {
  wait_queue_t waiters;
  volatile int locked;
  volatile uint32_t handoff; // tarea que ya perdio un turno: la siguiente
  // Quien lo tiene: para esperarlo girando si esta corriendo, y para el
  // diagnostico de cerrojos colgados.
  struct task *volatile owner;
  volatile uint64_t owner_ra;
} mutex_t;

uint32_t sched_current_id(void);
void mutex_stall_report(mutex_t *m);
void mutex_lock_slow(mutex_t *m, uint64_t ra); // mutex.c
void mutex_unlock_slow(mutex_t *m);
// Como mutex_lock, pero se rinde si *stop deja de ser 0 (quien lo cambie despierta
// a m->waiters) o pasan `ms`. 1 = tomado, 0 = rendido por *stop, -1 = plazo.
int mutex_lock_unless(mutex_t *m, volatile int *stop, uint32_t ms);

static inline void mutex_init(mutex_t *m) {
  wait_queue_init(&m->waiters);
  m->handoff = 0;
  m->owner = NULL;
  __atomic_store_n(&m->locked, MUTEX_FREE, __ATOMIC_RELEASE);
}

static inline bool mutex_trylock(mutex_t *m) {
  int expected = MUTEX_FREE;
  if (!__atomic_compare_exchange_n(&m->locked, &expected, MUTEX_LOCKED, false,
                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return false;
  m->owner = (struct task *)this_cpu_current_task();
  return true;
}

static inline void mutex_lock(mutex_t *m) {
  uint64_t ra = (uint64_t)__builtin_return_address(0);
  if (!mutex_trylock(m)) {
    mutex_lock_slow(m, ra);
    return;
  }
  m->owner_ra = ra;
}

static inline void mutex_unlock(mutex_t *m) {
  int expected = MUTEX_LOCKED;
  m->owner = NULL;
  if (!__atomic_compare_exchange_n(&m->locked, &expected, MUTEX_FREE, false,
                                   __ATOMIC_RELEASE, __ATOMIC_RELAXED))
    mutex_unlock_slow(m);
}

#endif
