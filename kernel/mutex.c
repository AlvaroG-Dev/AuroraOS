// kernel/mutex.c - camino lento de mutex_t (mutex.h).
//
// Un mutex que se suelta y se vuelve a coger sin parar (el mm_lock de un proceso
// con muchos hilos fallando paginas) lo ganaba casi siempre quien ya estaba
// corriendo: el que se despertaba para cogerlo lo encontraba ocupado y volvia al
// final de la cola. Con 50 hilos, alguno esperaba decenas de segundos. Ahora,
// como en Linux, el que se despierta y no lo consigue pide que se lo reserven, y
// el siguiente mutex_unlock() se lo entrega a el.

#include "mutex.h"
#include "ktime.h"
#include "sched.h"
#include "smp_boot.h"

typedef struct {
  mutex_t *m;
  uint32_t id;
  int looks;
  volatile int *stop;
} mutex_wait_t;

static bool mutex_mine(void *arg) {
  mutex_wait_t *w = (mutex_wait_t *)arg;
  // Miradas 1 y 2: antes de dormir. Desde la 3 ya nos despertaron y llegamos
  // tarde: a pedirlo. Antes de leer `locked`, para no perder un unlock.
  if (++w->looks > 2 && w->id) {
    uint32_t none = 0;
    (void)__atomic_compare_exchange_n(&w->m->handoff, &none, w->id, false,
                                      __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
  }
  // Dormir solo tras dejarlo en CONTENDED: asi quien lo suelte mira la cola,
  // donde ya estamos.
  int l = __atomic_load_n(&w->m->locked, __ATOMIC_SEQ_CST);
  while (l == MUTEX_LOCKED &&
         !__atomic_compare_exchange_n(&w->m->locked, &l, MUTEX_CONTENDED, false,
                                      __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
    ;
  if (w->stop && __atomic_load_n(w->stop, __ATOMIC_SEQ_CST))
    return true;
  if (l == MUTEX_LOCKED)
    return false; // recien marcado
  return l == MUTEX_FREE ||
         (l == MUTEX_RESERVED && w->id &&
          __atomic_load_n(&w->m->handoff, __ATOMIC_ACQUIRE) == w->id);
}

// Lo habitual es que se tenga unos microsegundos: mientras el dueño siga
// corriendo en otra CPU sale mas barato esperar que dormirse y despertar (dos
// cambios de tarea y una IPI). Como mucho MUTEX_SPIN_NS y solo si nadie lo tiene
// pedido. Un task_t liberado sigue siendo memoria del SLAB: leer on_cpu es seguro.
#define MUTEX_SPIN_NS 30000
static int mutex_spin(mutex_t *m) {
  task_t *me = sched_current();
  if (!me || smp_online_cpus() < 2)
    return 0;
  uint64_t end = 0;
  for (uint32_t n = 0;; n++) {
    int l = __atomic_load_n(&m->locked, __ATOMIC_RELAXED);
    if (l == MUTEX_FREE) {
      if (mutex_trylock(m))
        return 1;
    } else if (l != MUTEX_LOCKED) {
      return 0; // ya hay cola: a ella
    }
    task_t *o = m->owner;
    if ((o && !__atomic_load_n(&o->on_cpu, __ATOMIC_RELAXED)) ||
        me->need_resched || m->handoff)
      return 0;
    if ((n & 15) == 0) {
      uint64_t now = ktime_ns();
      if (!end)
        end = now + MUTEX_SPIN_NS;
      else if (now >= end)
        return 0;
    }
    __asm__ volatile("pause");
  }
}

// Un intento de tomarlo estando en la cola. Se toma como CONTENDED: puede haber mas.
static int mutex_grab(mutex_t *m, uint32_t id, uint64_t ra) {
  int expected = MUTEX_FREE;
  int got = __atomic_compare_exchange_n(&m->locked, &expected, MUTEX_CONTENDED,
                                        false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
  uint32_t h = __atomic_load_n(&m->handoff, __ATOMIC_ACQUIRE);
  if (!got && id && h == id && expected == MUTEX_RESERVED) {
    // solo puede ser mio
    __atomic_store_n(&m->locked, MUTEX_CONTENDED, __ATOMIC_RELAXED);
    got = 1;
  }
  if (!got)
    return 0;
  if (id && h == id)
    __atomic_store_n(&m->handoff, 0, __ATOMIC_RELEASE);
  m->owner = sched_current();
  m->owner_ra = ra;
  return 1;
}

int mutex_lock_unless(mutex_t *m, volatile int *stop, uint32_t ms) {
  if (mutex_trylock(m))
    return 1;
  uint64_t end = ktime_ns() + (uint64_t)ms * 1000000;
  mutex_wait_t w = {m, sched_current_id(), 0, stop};
  for (;;) {
    if (mutex_grab(m, w.id, 0))
      return 1;
    int st = __atomic_load_n(stop, __ATOMIC_SEQ_CST);
    if (st || ktime_ns() >= end) {
      // Quitar la reserva, si la pedimos; si ya nos lo entregaron, es nuestro.
      unsigned long flags = spin_lock_irqsave(&m->waiters.lock);
      int own = w.id && m->handoff == w.id && m->locked == MUTEX_RESERVED;
      if (!own && w.id && m->handoff == w.id)
        __atomic_store_n(&m->handoff, 0, __ATOMIC_SEQ_CST);
      spin_unlock_irqrestore(&m->waiters.lock, flags);
      if (own)
        continue;
      return st ? 0 : -1;
    }
    (void)wait_event_timeout(&m->waiters, mutex_mine, &w, 1000);
  }
}

void mutex_lock_slow(mutex_t *m, uint64_t ra) {
  if (mutex_spin(m)) {
    m->owner_ra = ra;
    return;
  }
  mutex_wait_t w = {m, sched_current_id(), 0, NULL};
  for (;;) {
    if (mutex_grab(m, w.id, ra))
      return;
    // Espera con plazo: si pasa de 10 s se informa de quien lo tiene.
    if (wait_event_timeout(&m->waiters, mutex_mine, &w, 10000) == 0 &&
        !mutex_mine(&w))
      mutex_stall_report(m);
  }
}

void mutex_unlock_slow(mutex_t *m) {
  unsigned long flags = spin_lock_irqsave(&m->waiters.lock);
  uint32_t next = __atomic_load_n(&m->handoff, __ATOMIC_SEQ_CST);
  if (next) {
    // Reservado: nadie se cuela entre soltarlo y que `next` llegue a correr.
    __atomic_store_n(&m->locked, MUTEX_RESERVED, __ATOMIC_SEQ_CST);
    wake_up_task_locked(&m->waiters, next);
  } else {
    __atomic_store_n(&m->locked, MUTEX_FREE, __ATOMIC_SEQ_CST);
    wake_up_one_locked(&m->waiters);
  }
  spin_unlock_irqrestore(&m->waiters.lock, flags);
}
