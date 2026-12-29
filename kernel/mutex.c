// kernel/mutex.c - camino lento de mutex_t (mutex.h).
//
// Un mutex que se suelta y se vuelve a coger sin parar (el mm_lock de un proceso
// con muchos hilos fallando paginas) lo ganaba casi siempre quien ya estaba
// corriendo: el que se despertaba para cogerlo lo encontraba ocupado y volvia al
// final de la cola. Con 50 hilos, alguno esperaba decenas de segundos. Ahora,
// como en Linux, el que se despierta y no lo consigue pide que se lo reserven, y
// el siguiente mutex_unlock() se lo entrega a el.

#include "mutex.h"
#include "sched.h"

typedef struct {
  mutex_t *m;
  uint32_t id;
  int looks;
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
  int l = __atomic_load_n(&w->m->locked, __ATOMIC_SEQ_CST);
  return l == 0 ||
         (l == 2 && w->id &&
          __atomic_load_n(&w->m->handoff, __ATOMIC_ACQUIRE) == w->id);
}

void mutex_lock_slow(mutex_t *m, uint64_t ra) {
  mutex_wait_t w = {m, sched_current_id(), 0};
  for (;;) {
    int expected = 0;
    int got = __atomic_compare_exchange_n(&m->locked, &expected, 1, false,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    uint32_t h = __atomic_load_n(&m->handoff, __ATOMIC_ACQUIRE);
    if (!got && w.id && h == w.id && expected == 2) {
      __atomic_store_n(&m->locked, 1, __ATOMIC_RELAXED); // solo puede ser mio
      got = 1;
    }
    if (got) {
      if (w.id && h == w.id)
        __atomic_store_n(&m->handoff, 0, __ATOMIC_RELEASE);
      m->owner_id = w.id;
      m->owner_ra = ra;
      return;
    }
    // Espera con plazo: si pasa de 10 s se informa de quien lo tiene.
    if (wait_event_timeout(&m->waiters, mutex_mine, &w, 10000) == 0 &&
        !mutex_mine(&w))
      mutex_stall_report(m);
  }
}
