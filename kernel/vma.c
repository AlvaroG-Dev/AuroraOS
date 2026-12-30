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

static void tree_del(struct process *p, vma_t *v);
void vma_unlink(struct process *p, vma_t *v) {
  unsigned long f = vma_readers_lock(p);
  tree_del(p, v);
  vma_t *par = v->parent;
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

// `r` pasa a ser la parte de `v` desde `at`. Es el siguiente de v, asi que su
// sitio en el arbol se sabe sin buscarlo, y como no hay hueco entre los dos ni
// cambia el de despues, los max_gap de arriba tampoco cambian.
void vma_link_split(struct process *p, vma_t *v, vma_t *r, uint64_t at) {
  unsigned long f = vma_readers_lock(p);
  r->start = at;
  r->end = v->end;
  v->end = at;
  vma_t *n = v->next, *par;
  if (!v->right) {
    v->right = r;
    par = v;
  } else {
    n->left = r; // el siguiente de v es el menor de su rama derecha
    par = n;
  }
  r->left = r->right = NULL;
  r->parent = par;
  r->prev = v;
  r->next = n;
  v->next = r;
  if (n)
    n->prev = r;
  r->max_gap = 0;
  r->prio = treap_rand();
  while (r->parent && r->prio > r->parent->prio)
    rotate_up(p, r);
  vma_readers_unlock(p, f);
}

static void tree_del(struct process *p, vma_t *v) {
  while (v->left || v->right) {
    vma_t *c = !v->left                         ? v->right
               : !v->right                      ? v->left
               : v->left->prio > v->right->prio ? v->left
                                                : v->right;
    rotate_up(p, c);
  }
  link_child(p, v->parent, v, NULL);
}

// `v` absorbe al siguiente, que empieza donde el acaba. Tampoco mueve huecos.
void vma_absorb_next(struct process *p, vma_t *v) {
  unsigned long f = vma_readers_lock(p);
  vma_t *n = v->next;
  tree_del(p, n);
  v->end = n->end;
  v->next = n->next;
  if (n->next)
    n->next->prev = v;
  if (p->vma_cache == n)
    p->vma_cache = v;
  n->parent = n->next = n->prev = NULL;
  vma_readers_unlock(p, f);
}

// La frontera entre `v` y el siguiente, que se tocan, pasa a `at`.
void vma_move_edge(struct process *p, vma_t *v, uint64_t at) {
  unsigned long f = vma_readers_lock(p);
  v->end = at;
  v->next->start = at;
  vma_readers_unlock(p, f);
}

static void tree_split(vma_t *t, uint64_t key, vma_t **l, vma_t **r) {
  if (!t) {
    *l = *r = NULL;
    return;
  }
  if (t->start < key) {
    tree_split(t->right, key, &t->right, r);
    if (t->right)
      t->right->parent = t;
    *l = t;
  } else {
    tree_split(t->left, key, l, &t->left);
    if (t->left)
      t->left->parent = t;
    *r = t;
  }
  gap_update(t);
}
static vma_t *tree_join(vma_t *l, vma_t *r) {
  if (!l || !r)
    return l ? l : r;
  vma_t *t, *c;
  if (l->prio > r->prio) {
    t = l;
    c = t->right = tree_join(l->right, r);
  } else {
    t = r;
    c = t->left = tree_join(l, r->left);
  }
  c->parent = t;
  gap_update(t);
  return t;
}

// Quita de una vez los VMA de `a` a `b` (seguidos en la lista). Siguen unidos por
// ->next y b->next queda a NULL.
void vma_cut(struct process *p, vma_t *a, vma_t *b) {
  if (a == b) {
    vma_unlink(p, a);
    return;
  }
  unsigned long f = vma_readers_lock(p);
  vma_t *prev = a->prev, *next = b->next, *l, *m, *r;
  tree_split(p->vma_root, a->start, &l, &r);
  tree_split(r, b->end, &m, &r);
  if (prev)
    prev->next = next;
  else
    p->vma_list = next;
  if (next)
    next->prev = prev;
  b->next = NULL;
  p->vma_cache = NULL;
  p->vma_root = tree_join(l, r);
  if (p->vma_root)
    p->vma_root->parent = NULL;
  gap_propagate(next);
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
