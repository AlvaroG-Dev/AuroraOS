// kernel/vma.c - indice de los mapeos (VMA) de un proceso.
//
// Los VMA siguen en una lista ordenada por direccion (vma->next, la que recorren
// /proc, fork...) y ademas en un arbol: Wine, V8 y Electron tienen miles, y cada
// fallo de pagina, mmap o munmap recorria la lista entera. Es un treap (arbol
// binario por direccion con prioridades al azar: profundidad ~2 log n) y cada nodo
// guarda el mayor hueco libre de su subarbol, asi que hallar sitio para un mmap
// tampoco depende del numero de mapeos.
//
// Escribe quien tiene mm_lock. Quien mira otro proceso (/proc, swap) usa
// vma_lock: enlazar y soltar lo cogen, de modo que un VMA no se libera debajo.

#include "heap.h"
#include "pf.h"
#include "process.h"
#include <stddef.h>

unsigned long vma_readers_lock(struct process *p) {
  return spin_lock_irqsave(&p->vma_lock);
}
void vma_readers_unlock(struct process *p, unsigned long flags) {
  spin_unlock_irqrestore(&p->vma_lock, flags);
}

static inline uint64_t gap_of(const vma_t *v) {
  return v->start - (v->prev ? v->prev->end : 0);
}
static inline uint64_t sub_gap(const vma_t *v) { return v ? v->max_gap : 0; }

static int gap_update(vma_t *v) {
  uint64_t g = gap_of(v);
  if (sub_gap(v->left) > g)
    g = v->left->max_gap;
  if (sub_gap(v->right) > g)
    g = v->right->max_gap;
  int changed = g != v->max_gap;
  v->max_gap = g;
  return changed;
}

static void gap_propagate(vma_t *v) {
  for (; v; v = v->parent)
    if (!gap_update(v))
      return;
}

static void link_child(struct process *p, vma_t *parent, vma_t *was, vma_t *now) {
  if (!parent)
    p->vma_root = now;
  else if (parent->left == was)
    parent->left = now;
  else
    parent->right = now;
  if (now)
    now->parent = parent;
}

// `c` sube a ocupar el sitio de su padre.
static void rotate_up(struct process *p, vma_t *c) {
  vma_t *par = c->parent;
  vma_t *g = par->parent;
  if (par->left == c) {
    par->left = c->right;
    if (c->right)
      c->right->parent = par;
    c->right = par;
  } else {
    par->right = c->left;
    if (c->left)
      c->left->parent = par;
    c->left = par;
  }
  link_child(p, g, par, c);
  par->parent = c;
  gap_update(par);
  gap_update(c);
}

static uint32_t treap_rand(void) {
  static uint32_t s = 0x9E3779B9u; // solo reparte: no importa si dos CPUs chocan
  uint32_t x = s;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  s = x;
  return x;
}

vma_t *vma_first(struct process *p, uint64_t addr) {
  vma_t *n = p->vma_root, *best = NULL;
  while (n) {
    if (addr < n->end) {
      best = n;
      n = n->left;
    } else {
      n = n->right;
    }
  }
  return best;
}

vma_t *vma_find(struct process *proc, uint64_t addr) {
  if (!proc)
    return NULL;
  // Casi todos los fallos seguidos caen en el mismo VMA (cargar una DLL,
  // recorrer un buffer): se prueba primero el ultimo encontrado.
  vma_t *c = proc->vma_cache;
  if (c && addr >= c->start && addr < c->end)
    return c;
  c = vma_first(proc, addr);
  if (!c || addr < c->start)
    return NULL;
  proc->vma_cache = c;
  return c;
}

void vma_link(struct process *p, vma_t *v) {
  unsigned long f = vma_readers_lock(p);
  vma_t *par = NULL, *prev = NULL, *next = NULL;
  vma_t **slot = &p->vma_root;
  while (*slot) {
    par = *slot;
    if (v->start < par->start) {
      next = par;
      slot = &par->left;
    } else {
      prev = par;
      slot = &par->right;
    }
  }
  v->left = v->right = NULL;
  v->parent = par;
  v->prio = treap_rand();
  v->prev = prev;
  v->next = next;
  if (prev)
    prev->next = v;
  else
    p->vma_list = v;
  if (next)
    next->prev = v;
  *slot = v;
  v->max_gap = gap_of(v);
  gap_propagate(par);
  if (next) // su hueco anterior ha menguado
    gap_propagate(next);
  while (v->parent && v->prio > v->parent->prio)
    rotate_up(p, v);
  vma_readers_unlock(p, f);
}

void vma_unlink(struct process *p, vma_t *v) {
  unsigned long f = vma_readers_lock(p);
  while (v->left || v->right) {
    vma_t *c = !v->left                         ? v->right
               : !v->right                      ? v->left
               : v->left->prio > v->right->prio ? v->left
                                                : v->right;
    rotate_up(p, c);
  }
  vma_t *par = v->parent;
  link_child(p, par, v, NULL);
  if (v->prev)
    v->prev->next = v->next;
  else
    p->vma_list = v->next;
  if (v->next)
    v->next->prev = v->prev;
  gap_propagate(par);
  if (v->next)
    gap_propagate(v->next);
  if (p->vma_cache == v)
    p->vma_cache = NULL;
  v->parent = v->next = v->prev = NULL;
  vma_readers_unlock(p, f);
}

void vma_set_range(struct process *p, vma_t *v, uint64_t start, uint64_t end) {
  unsigned long f = vma_readers_lock(p);
  v->start = start;
  v->end = end;
  gap_propagate(v);
  if (v->next)
    gap_propagate(v->next);
  vma_readers_unlock(p, f);
}

// Siguiente en orden con hueco anterior >= len, saltando subarboles sin sitio.
static vma_t *next_with_gap(vma_t *n, uint64_t len) {
  vma_t *t = n->right;
  for (;;) {
    if (sub_gap(t) >= len) {
      for (;;) { // el mas a la izquierda
        if (sub_gap(t->left) >= len)
          t = t->left;
        else if (gap_of(t) >= len)
          return t;
        else
          t = t->right;
      }
    }
    while (n->parent && n->parent->right == n)
      n = n->parent;
    n = n->parent;
    if (!n)
      return NULL;
    if (gap_of(n) >= len)
      return n;
    t = n->right;
  }
}

uint64_t vma_find_gap(struct process *p, uint64_t lo, uint64_t hi, uint64_t len) {
  if (hi <= lo || len > hi - lo)
    return 0;
  vma_t *v = vma_first(p, lo);
  if (!v || (v->start >= lo && v->start - lo >= len))
    return lo;
  vma_t *w = next_with_gap(v, len);
  uint64_t at;
  if (w) {
    at = w->prev->end;
  } else {
    for (v = p->vma_root; v->right; v = v->right)
      ;
    at = v->end;
  }
  return at <= hi - len ? at : 0;
}
