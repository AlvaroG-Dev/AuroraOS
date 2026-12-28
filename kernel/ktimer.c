// kernel/ktimer.c - ver ktimer.h
#include "ktimer.h"
#include "cpu.h"
#include "spinlock.h"
#include <stddef.h>

typedef struct {
  spinlock_t lock;
  ktimer_t *root;
  ktimer_t *volatile running;
} __attribute__((aligned(64))) ktimer_base_t;

static ktimer_base_t g_bases[MAX_CPUS];

// Une dos monticulos; a igual plazo gana `a`.
static ktimer_t *heap_merge(ktimer_t *a, ktimer_t *b) {
  if (!a)
    return b;
  if (!b)
    return a;
  if (b->expires < a->expires) {
    ktimer_t *x = a;
    a = b;
    b = x;
  }
  b->prev = a; // primer hijo: prev apunta al padre
  b->next = a->child;
  if (a->child)
    a->child->prev = b;
  a->child = b;
  a->next = a->prev = NULL;
  return a;
}

// Une una lista de hermanos en dos pasadas (sin recursion: corre en la IRQ).
static ktimer_t *heap_merge_list(ktimer_t *list) {
  ktimer_t *pairs = NULL;
  while (list) {
    ktimer_t *a = list, *b = a->next;
    list = b ? b->next : NULL;
    a->next = a->prev = NULL;
    if (b)
      b->next = b->prev = NULL;
    a = heap_merge(a, b);
    a->next = pairs;
    pairs = a;
  }
  ktimer_t *root = NULL;
  while (pairs) {
    ktimer_t *n = pairs->next;
    pairs->next = NULL;
    root = heap_merge(root, pairs);
    pairs = n;
  }
  return root;
}

static ktimer_t *heap_remove(ktimer_t *root, ktimer_t *t) {
  ktimer_t *sub = heap_merge_list(t->child);
  if (root == t) {
    root = sub;
  } else {
    if (t->prev->child == t)
      t->prev->child = t->next;
    else
      t->prev->next = t->next;
    if (t->next)
      t->next->prev = t->prev;
    root = heap_merge(root, sub);
  }
  t->child = t->next = t->prev = NULL;
  return root;
}

void ktimer_init(ktimer_t *t, void (*fn)(ktimer_t *)) {
  t->child = t->next = t->prev = NULL;
  t->expires = 0;
  t->fn = fn;
  t->cpu = 0;
  t->queued = 0;
}

int ktimer_cancel_sync(ktimer_t *t) {
  ktimer_base_t *b = &g_bases[t->cpu];
  int was = 0;

  if (__atomic_load_n(&t->queued, __ATOMIC_ACQUIRE)) {
    unsigned long fl = spin_lock_irqsave(&b->lock);
    if (t->queued) {
      b->root = heap_remove(b->root, t);
      t->queued = 0;
      was = 1;
    }
    spin_unlock_irqrestore(&b->lock, fl);
  }
  // ktimers_run publica running antes de queued = 0. Si es la base de esta
  // CPU, o ya acabo (corre entera dentro de la IRQ) o nos llama ella misma
  // para rearmarse: no hay nada que esperar.
  while (__atomic_load_n(&b->running, __ATOMIC_ACQUIRE) == t &&
         b != &g_bases[smp_processor_id()])
    __asm__ volatile("pause");
  return was;
}

void ktimer_start(ktimer_t *t, uint64_t expires_ns) {
  ktimer_cancel_sync(t);
  unsigned long fl;
  __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) : : "memory");
  int cpu = smp_processor_id();
  ktimer_base_t *b = &g_bases[cpu];
  unsigned long fl2 = spin_lock_irqsave(&b->lock);
  t->cpu = cpu;
  t->expires = expires_ns;
  t->child = t->next = t->prev = NULL;
  t->queued = 1;
  b->root = heap_merge(b->root, t);
  int first = b->root == t;
  spin_unlock_irqrestore(&b->lock, fl2);
  if (first)
    time_program_event(expires_ns);
  __asm__ volatile("push %0; popfq" : : "r"(fl) : "memory", "cc");
}

int ktimers_run(uint64_t now) {
  ktimer_base_t *b = &g_bases[smp_processor_id()];
  int n = 0;

  if (!__atomic_load_n(&b->root, __ATOMIC_RELAXED))
    return 0;
  unsigned long fl = spin_lock_irqsave(&b->lock);
  while (b->root && b->root->expires <= now) {
    ktimer_t *t = b->root;
    void (*fn)(ktimer_t *) = t->fn;
    b->root = heap_remove(t, t);
    __atomic_store_n(&b->running, t, __ATOMIC_RELEASE);
    __atomic_store_n(&t->queued, 0, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&b->lock, fl);
    fn(t);
    n++;
    fl = spin_lock_irqsave(&b->lock);
    __atomic_store_n(&b->running, NULL, __ATOMIC_RELEASE);
  }
  spin_unlock_irqrestore(&b->lock, fl);
  return n;
}

uint64_t ktimers_next(void) {
  ktimer_base_t *b = &g_bases[smp_processor_id()];
  uint64_t r = UINT64_MAX;
  unsigned long fl = spin_lock_irqsave(&b->lock);
  if (b->root)
    r = b->root->expires;
  spin_unlock_irqrestore(&b->lock, fl);
  return r;
}
