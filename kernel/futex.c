// kernel/futex.c
//
// Futex: esperar a que cambie una palabra de 32 bits de memoria de usuario. Es
// la base de los mutex, condiciones, semaforos y joins de pthread.
//
// Como en Linux, una tabla fija de cubos con las esperas en curso. Cada espera
// (futex_q_t) vive en la pila de quien duerme, asi que no se reserva memoria ni
// queda nada que limpiar, y una tarea puede esperar en varios futex a la vez
// (futex_waitv).
#include "futex.h"
#include "heap.h"
#include "idt.h"
#include "klog.h"
#include "ktime.h"
#include "paging.h"
#include "pf.h"
#include "process.h"
#include "sched.h"
#include "signal.h"
#include "spinlock.h"
#include "uaccess.h"
#include "wait.h"
#include <stdbool.h>
#include <stddef.h>

#ifndef EDEADLK
#define EDEADLK 35
#endif

#define FUTEX_HASH_BITS 9
#define FUTEX_HASH_SIZE (1u << FUTEX_HASH_BITS)
#define FUTEX_MATCH_ANY 0xffffffffu

// Identidad de un futex: (direccion virtual, espacio de direcciones) o, en
// memoria compartida entre procesos, (direccion fisica, 0).
typedef struct {
  uint64_t addr;
  uint64_t ctx;
} futex_key_t;

struct futex_bucket;
typedef struct futex_q {
  struct futex_q *next;
  futex_key_t key;
  uint32_t bitset;
  task_t *task;
  // Cubo en el que esta; NULL = la han despertado. Lo ultimo que escribe el
  // que despierta: despues, esta memoria puede desaparecer.
  struct futex_bucket *bucket;
} futex_q_t;

typedef struct futex_bucket {
  spinlock_t lock;
  futex_q_t *head, **tail; // orden de llegada
} __attribute__((aligned(64))) futex_bucket_t;

static futex_bucket_t g_buckets[FUTEX_HASH_SIZE];

void futex_init(void) {
  for (unsigned i = 0; i < FUTEX_HASH_SIZE; i++) {
    spin_init(&g_buckets[i].lock);
    g_buckets[i].head = NULL;
    g_buckets[i].tail = &g_buckets[i].head;
  }
}

static futex_bucket_t *bucket_of(const futex_key_t *k) {
  uint64_t h = k->addr * 0x9E3779B97F4A7C15ULL;
  h ^= k->ctx * 0xC2B2AE3D27D4EB4FULL;
  h ^= h >> 32;
  return &g_buckets[(h * 0x9E3779B97F4A7C15ULL) >> (64 - FUTEX_HASH_BITS)];
}

static inline bool key_eq(const futex_key_t *a, const futex_key_t *b) {
  return a->addr == b->addr && a->ctx == b->ctx;
}

// `shared`: sin FUTEX_PRIVATE_FLAG. En memoria MAP_SHARED (shm, memfd) la clave
// es la pagina fisica, para que se vean procesos distintos (mutex y semaforos
// PTHREAD_PROCESS_SHARED). En memoria normal vale la direccion virtual: la
// fisica cambia con una copia por fork.
static int futex_get_key(uint64_t uaddr, bool shared, futex_key_t *k) {
  process_t *proc = mm_proc(process_current());
  if (!proc)
    return -EFAULT;
  if (uaddr & 3)
    return -EINVAL;
  if (!access_ok((void *)uaddr, 4))
    return -EFAULT;
  k->addr = uaddr;
  k->ctx = proc->pml4_phys;
  if (!shared)
    return 0;

  mm_lock(proc);
  vma_t *v = vma_find(proc, uaddr);
  bool obj = v && ((v->type == VMA_SHARED && !(v->pad & VMA_F_PRIVRO)) ||
                   v->type == VMA_DEV);
  uint64_t p0 = obj ? paging_get_phys_in((uint64_t *)phys_to_virt(proc->pml4_phys),
                                         uaddr & ~0xFFFULL)
                    : 0;
  mm_unlock(proc);
  if (!obj)
    return 0;
  for (int i = 0; i < 8; i++) {
    uint64_t phys = p0;
    if (i) {
      mm_lock(proc); // las tablas no se sueltan mientras se miran
      phys = paging_get_phys_in((uint64_t *)phys_to_virt(proc->pml4_phys),
                                uaddr & ~0xFFFULL);
      mm_unlock(proc);
    }
    if (phys) {
      k->addr = (phys & ~0xFFFULL) | (uaddr & 0xFFF);
      k->ctx = 0;
      return 0;
    }
    uint32_t v32; // aun sin pagina: tocarla la trae
    if (get_user_u32(&v32, (const uint32_t *)uaddr) < 0)
      return -EFAULT;
  }
  return -EFAULT;
}

// ---------------------------------------------------------------------------
// Memoria de usuario
// ---------------------------------------------------------------------------
extern long raw_cmpxchg_user_u32(uint32_t *uaddr, uint32_t old, uint32_t nv,
                                 uint32_t *cur);
extern registers_t *syscall_current_regs(void);

// 0 = cambiado; 1 = el valor no era `old` (*cur lo trae); <0 error.
static int futex_cas_user(uint64_t uaddr, uint32_t old, uint32_t nv,
                          uint32_t *cur) {
  if (!access_ok((void *)uaddr, 4) || (uaddr & 3))
    return -EFAULT;
  uint32_t c = 0;
  if (raw_cmpxchg_user_u32((uint32_t *)uaddr, old, nv, &c) != 0)
    return -EFAULT;
  *cur = c;
  return c == old ? 0 : 1;
}

// Lee la palabra con un cerrojo cogido: si la pagina no esta, falla en vez de
// traerla (podria dormir en mm_lock o en disco). El que llama suelta todo, la
// trae con get_user_u32() y repite.
static int read_nofault(uint32_t *v, uint64_t uaddr) {
  task_t *self = sched_current();
  self->pf_disabled++;
  __asm__ volatile("" ::: "memory");
  long r = get_user_u32(v, (const uint32_t *)uaddr);
  __asm__ volatile("" ::: "memory");
  self->pf_disabled--;
  return r < 0 ? -EFAULT : 0;
}

// ---------------------------------------------------------------------------
// Cola
// ---------------------------------------------------------------------------
// b->lock cogido.
static void q_append(futex_bucket_t *b, futex_q_t *q) {
  q->next = NULL;
  *b->tail = q;
  b->tail = &q->next;
}

// b->lock cogido. Quita *pp de la lista.
static void q_unlink(futex_bucket_t *b, futex_q_t **pp) {
  futex_q_t *q = *pp;
  *pp = q->next;
  if (!q->next)
    b->tail = pp;
}

// Quita la espera propia. Devuelve true si seguia en la cola (nadie la
// desperto). FUTEX_REQUEUE puede moverla de cubo entre medias.
static bool futex_unqueue(futex_q_t *q) {
  for (;;) {
    futex_bucket_t *b = __atomic_load_n(&q->bucket, __ATOMIC_ACQUIRE);
    if (!b)
      return false;
    unsigned long fl = spin_lock_irqsave(&b->lock);
    if (q->bucket != b) {
      spin_unlock_irqrestore(&b->lock, fl);
      continue;
    }
    for (futex_q_t **pp = &b->head; *pp; pp = &(*pp)->next) {
      if (*pp == q) {
        q_unlink(b, pp);
        break;
      }
    }
    q->bucket = NULL;
    spin_unlock_irqrestore(&b->lock, fl);
    return true;
  }
}

// Despierta por orden de llegada hasta `nr` esperas de `key` cuyo bitset cruce
// con `mask`. b->lock cogido.
static int futex_wake_locked(futex_bucket_t *b, const futex_key_t *key, int nr,
                             uint32_t mask) {
  int woken = 0;
  futex_q_t **pp = &b->head;
  while (*pp && woken < nr) {
    futex_q_t *q = *pp;
    if (!key_eq(&q->key, key) || !(q->bitset & mask)) {
      pp = &q->next;
      continue;
    }
    q_unlink(b, pp);
    task_t *t = q->task;
    task_get(t);
    __atomic_store_n(&q->bucket, NULL, __ATOMIC_RELEASE);
    // Aunque ya la hubiera despertado su plazo, vera que la sacamos de la cola
    // y devolvera 0: el aviso no se pierde.
    sched_make_ready(t);
    task_put(t);
    woken++;
  }
  return woken;
}

static int futex_wake_key(const futex_key_t *key, int nr, uint32_t mask) {
  futex_bucket_t *b = bucket_of(key);
  if (nr <= 0)
    nr = 1; // Linux: FUTEX_WAKE con 0 despierta a uno
  unsigned long fl = spin_lock_irqsave(&b->lock);
  int n = futex_wake_locked(b, key, nr, mask);
  spin_unlock_irqrestore(&b->lock, fl);
  return n;
}

static int64_t futex_do_wake(uint64_t uaddr, bool shared, int nr,
                             uint32_t mask) {
  futex_key_t k;
  int r = futex_get_key(uaddr, shared, &k);
  return r < 0 ? r : futex_wake_key(&k, nr, mask);
}

// ---------------------------------------------------------------------------
// Esperar
// ---------------------------------------------------------------------------
typedef struct {
  uint64_t uaddr;
  uint32_t val;
  uint32_t bitset;
  bool shared;
  futex_q_t q;
} futex_wait_t;

// Duerme hasta que despierten alguna de las `n` esperas. deadline_ns en
// ktime_ns() (0 = sin plazo). Devuelve el indice de la que desperto, o -EAGAIN
// (la palabra no valia `val`), -ETIMEDOUT, -EINTR, -EFAULT.
static int64_t futex_wait_multi(futex_wait_t *w, int n, uint64_t deadline_ns) {
  task_t *self = sched_current();
  if (!self)
    return -EINVAL;

  for (;;) {
    for (int i = 0; i < n; i++) {
      int r = futex_get_key(w[i].uaddr, w[i].shared, &w[i].q.key);
      if (r < 0)
        return r;
      w[i].q.task = self;
      w[i].q.bitset = w[i].bitset;
      w[i].q.bucket = NULL;
    }

    // BLOCKED antes de encolar la primera; sin expulsion hasta tenerlas todas:
    // un cambio de tarea a medias nos dejaria dormidos sin haberlas comprobado.
    preempt_disable();
    sched_set_blocked_deadline_ns(self, deadline_ns);
    int64_t err = 0;
    int queued = 0;
    for (; queued < n; queued++) {
      futex_q_t *q = &w[queued].q;
      futex_bucket_t *b = bucket_of(&q->key);
      unsigned long fl = spin_lock_irqsave(&b->lock);
      uint32_t cur;
      // La palabra se lee con el cubo cogido, y FUTEX_WAKE lo coge despues de
      // cambiarla: o vemos el valor nuevo, o el nos ve en la cola.
      if (read_nofault(&cur, w[queued].uaddr) < 0)
        err = -EFAULT;
      else if (cur != w[queued].val)
        err = -EAGAIN;
      if (!err) {
        q->bucket = b;
        q_append(b, q);
      }
      spin_unlock_irqrestore(&b->lock, fl);
      if (err)
        break;
    }
    bool sleep = !err && !wait_check_signals(self, true);
    if (!sleep) // antes de permitir la expulsion: ver wait_common
      sched_cancel_block();
    preempt_enable();
    if (sleep)
      sched_block();
    sched_cancel_block();

    int woken = -1;
    for (int i = 0; i < queued; i++)
      if (!futex_unqueue(&w[i].q) && woken < 0)
        woken = i;
    if (woken >= 0)
      return woken; // tambien si a la vez vencio el plazo o llego una senal
    if (err == -EFAULT) {
      uint32_t cur;
      if (get_user_u32(&cur, (const uint32_t *)w[queued].uaddr) < 0)
        return -EFAULT;
      continue; // ya esta la pagina: otra vez
    }
    if (err)
      return err;
    if (deadline_ns && ktime_ns() >= deadline_ns)
      return -ETIMEDOUT;
    if (wait_check_signals(self, false) < 0)
      return -EINTR;
    // Despertar sin motivo (senal ignorada, SIGCONT): repetir.
  }
}

static int64_t futex_do_wait(uint64_t uaddr, bool shared, uint32_t val,
                             uint32_t bitset, uint64_t deadline_ns) {
  futex_wait_t w = {
      .uaddr = uaddr, .val = val, .bitset = bitset, .shared = shared};
  int64_t r = futex_wait_multi(&w, 1, deadline_ns);
  return r > 0 ? 0 : r;
}

// ---------------------------------------------------------------------------
// FUTEX_(CMP_)REQUEUE: despierta `nr_wake` en uaddr y MUEVE hasta `nr_requeue`
// de los restantes a uaddr2 sin despertarlos (evita la estampida de un
// broadcast). Si cmp_val != NULL se compara *uaddr antes. CMP_REQUEUE devuelve
// despertados + movidos; REQUEUE, solo los despertados.
// ---------------------------------------------------------------------------
static int64_t futex_requeue(uint64_t uaddr, uint64_t uaddr2, bool shared,
                             int nr_wake, int nr_requeue,
                             const uint32_t *cmp_val) {
  if (nr_wake < 0 || nr_requeue < 0)
    return -EINVAL;
  for (;;) {
    futex_key_t k1, k2;
    int r = futex_get_key(uaddr, shared, &k1);
    if (r == 0)
      r = futex_get_key(uaddr2, shared, &k2);
    if (r < 0)
      return r;
    futex_bucket_t *b1 = bucket_of(&k1), *b2 = bucket_of(&k2);
    // Siempre en el mismo orden: dos requeue cruzados no se bloquean.
    futex_bucket_t *lo = b1 < b2 ? b1 : b2, *hi = b1 < b2 ? b2 : b1;
    unsigned long fl = spin_lock_irqsave(&lo->lock), fl2 = 0;
    if (hi != lo)
      fl2 = spin_lock_irqsave(&hi->lock);

    int64_t ret = 0, moved = 0;
    if (cmp_val) {
      uint32_t cur;
      if (read_nofault(&cur, uaddr) < 0)
        ret = -EFAULT;
      else if (cur != *cmp_val)
        ret = -EAGAIN;
    }
    if (ret == 0) {
      if (nr_wake)
        ret = futex_wake_locked(b1, &k1, nr_wake, FUTEX_MATCH_ANY);
      if (!key_eq(&k1, &k2)) {
        futex_q_t **pp = &b1->head;
        while (*pp && moved < nr_requeue) {
          futex_q_t *q = *pp;
          if (!key_eq(&q->key, &k1)) {
            pp = &q->next;
            continue;
          }
          q->key = k2;
          if (b1 != b2) {
            q_unlink(b1, pp);
            q_append(b2, q);
            __atomic_store_n(&q->bucket, b2, __ATOMIC_RELEASE);
          } else {
            pp = &q->next;
          }
          moved++;
        }
      }
    }
    if (hi != lo)
      spin_unlock_irqrestore(&hi->lock, fl2);
    spin_unlock_irqrestore(&lo->lock, fl);

    if (ret == -EFAULT) {
      uint32_t cur;
      if (get_user_u32(&cur, (const uint32_t *)uaddr) < 0)
        return -EFAULT;
      continue;
    }
    return ret < 0 ? ret : ret + (cmp_val ? moved : 0);
  }
}

// [CLONE_CHILD_CLEARTID] Al morir un hilo: la palabra ya vale 0.
void futex_wake_user(uint64_t uaddr, int nr_wake) {
  if (uaddr)
    (void)futex_do_wake(uaddr, true, nr_wake, FUTEX_MATCH_ANY);
}

// ---------------------------------------------------------------------------
// FUTEX_WAKE_OP: *uaddr2 = op(*uaddr2, oparg) y despierta a `nr_wake` en uaddr
// y, si cmp(valor_antiguo, cmparg) se cumple, a `nr_wake2` en uaddr2. `encoded`
// = op(4 bits) | cmp(4) | oparg(12) | cmparg(12) (uapi/linux/futex.h).
// La palabra se cambia con cmpxchg: atomico tambien frente a userland.
// ---------------------------------------------------------------------------
static int64_t futex_wake_op(uint64_t uaddr, uint64_t uaddr2, bool shared,
                             int nr_wake, int nr_wake2, uint32_t encoded) {
  int op = (int)((encoded >> 28) & 0xF);
  int cmp = (int)((encoded >> 24) & 0xF);
  int32_t oparg = (int32_t)(encoded << 8) >> 20; // 12 bits con signo
  int32_t cmparg = (int32_t)(encoded << 20) >> 20;
  if (op & 8) { // FUTEX_OP_OPARG_SHIFT
    oparg = (int32_t)(1u << (oparg & 31));
    op &= 7;
  }
  if (op > 4 || cmp > 5)
    return -ENOSYS;

  uint32_t old, seen;
  if (get_user_u32(&old, (const uint32_t *)uaddr2) < 0)
    return -EFAULT;
  for (;;) {
    uint32_t nv = 0, a = (uint32_t)oparg;
    switch (op) {
    case 0: nv = a; break;         // SET
    case 1: nv = old + a; break;   // ADD
    case 2: nv = old | a; break;   // OR
    case 3: nv = old & ~a; break;  // ANDN
    case 4: nv = old ^ a; break;   // XOR
    }
    int r = futex_cas_user(uaddr2, old, nv, &seen);
    if (r < 0)
      return r;
    if (r == 0)
      break;
    old = seen;
  }

  int32_t o = (int32_t)old;
  bool hit = false;
  switch (cmp) {
  case 0: hit = o == cmparg; break; // EQ
  case 1: hit = o != cmparg; break; // NE
  case 2: hit = o < cmparg; break;  // LT
  case 3: hit = o <= cmparg; break; // LE
  case 4: hit = o > cmparg; break;  // GT
  case 5: hit = o >= cmparg; break; // GE
  }
  int64_t woken = futex_do_wake(uaddr, shared, nr_wake, FUTEX_MATCH_ANY);
  if (woken >= 0 && hit) {
    int64_t w2 = futex_do_wake(uaddr2, shared, nr_wake2, FUTEX_MATCH_ANY);
    woken = w2 < 0 ? w2 : woken + w2;
  }
  return woken;
}

// ---------------------------------------------------------------------------
// Futex PI (LOCK_PI / UNLOCK_PI / TRYLOCK_PI / LOCK_PI2).
//
// glibc los usa para los mutex PTHREAD_PRIO_INHERIT (Mesa, Wine...). La
// palabra vale TID del dueno | FUTEX_WAITERS | FUTEX_OWNER_DIED. Sin ellos
// (antes: -ENOSYS) el que soltaba un mutex con esperadores no despertaba a
// nadie y los demas hilos se quedaban esperando para siempre.
//
// Sin herencia de prioridad (el planificador no la tiene): LOCK_PI marca
// FUTEX_WAITERS y duerme en la cola del futex; UNLOCK_PI deja la palabra a 0
// y despierta a todos, que vuelven a competir (el que pierde vuelve a marcar
// FUTEX_WAITERS antes de dormir, asi nadie se queda sin despertar).
// ---------------------------------------------------------------------------
#define FUTEX_PI_WAITERS 0x80000000u
#define FUTEX_PI_OWNER_DIED 0x40000000u
#define FUTEX_PI_TID_MASK 0x3fffffffu

static int64_t futex_lock_pi(uint64_t uaddr, bool shared, uint64_t deadline_ns,
                             int trylock) {
  task_t *self = sched_current();
  if (!self)
    return -EINVAL;
  uint32_t tid = task_tid(self) & FUTEX_PI_TID_MASK;
  for (;;) {
    uint32_t v;
    if (get_user_u32(&v, (const uint32_t *)uaddr) < 0)
      return -EFAULT;
    if ((v & FUTEX_PI_TID_MASK) == 0) {
      uint32_t nv = tid | (v & (FUTEX_PI_WAITERS | FUTEX_PI_OWNER_DIED));
      uint32_t c;
      int r = futex_cas_user(uaddr, v, nv, &c);
      if (r < 0)
        return r;
      if (r == 0)
        return 0;
      continue;
    }
    if ((v & FUTEX_PI_TID_MASK) == tid)
      return -EDEADLK;
    if (trylock)
      return -EAGAIN;
    if (!(v & FUTEX_PI_WAITERS)) {
      uint32_t c;
      int r = futex_cas_user(uaddr, v, v | FUTEX_PI_WAITERS, &c);
      if (r < 0)
        return r;
      if (r == 1)
        continue;
      v |= FUTEX_PI_WAITERS;
    }
    // Espera hasta que la palabra cambie (UNLOCK_PI despierta).
    int64_t w = futex_do_wait(uaddr, shared, v, FUTEX_MATCH_ANY, deadline_ns);
    if (w == -ETIMEDOUT)
      return -ETIMEDOUT;
    if (w == -EINTR) {
      // Linux reinicia LOCK_PI tras el manejador (nunca devuelve EINTR:
      // glibc lo trataria como error fatal). Rebobinamos la syscall: al
      // volver del manejador se ejecuta otra vez con los mismos argumentos.
      registers_t *regs = syscall_current_regs();
      if (regs) {
        regs->rip -= 2;
        return 202; /* SYS_futex: rax para repetir la syscall */
      }
      return -EINTR;
    }
    if (w == -EFAULT)
      return -EFAULT;
    // 0 o -EAGAIN (la palabra ya habia cambiado): reintentar.
  }
}

static int64_t futex_unlock_pi(uint64_t uaddr, bool shared) {
  task_t *self = sched_current();
  if (!self)
    return -EINVAL;
  uint32_t tid = task_tid(self) & FUTEX_PI_TID_MASK;
  for (;;) {
    uint32_t v;
    if (get_user_u32(&v, (const uint32_t *)uaddr) < 0)
      return -EFAULT;
    if ((v & FUTEX_PI_TID_MASK) != tid)
      return -EPERM;
    uint32_t c;
    int r = futex_cas_user(uaddr, v, 0, &c);
    if (r < 0)
      return r;
    if (r == 0)
      break;
  }
  (void)futex_do_wake(uaddr, shared, 0x7fffffff, FUTEX_MATCH_ANY);
  return 0;
}

// ---------------------------------------------------------------------------
// Mutex robustos (PTHREAD_MUTEX_ROBUST): si un hilo muere con mutex cogidos, el
// kernel recorre la lista que glibc dejo en userland, marca cada uno con
// FUTEX_OWNER_DIED y despierta a un esperador, que recibe EOWNERDEAD. Sin esto
// se quedaban cogidos para siempre.
// ---------------------------------------------------------------------------
#define ROBUST_LIST_LIMIT 2048

struct robust_head {
  uint64_t next;
  int64_t futex_offset;
  uint64_t op_pending;
};

static void futex_owner_died(uint64_t uaddr, bool pi, bool pending) {
  if ((uaddr & 3) || !access_ok((void *)uaddr, 4))
    return;
  uint32_t tid = task_tid(sched_current()) & FUTEX_PI_TID_MASK;
  uint32_t v;
  if (get_user_u32(&v, (const uint32_t *)uaddr) < 0)
    return;
  for (;;) {
    // Murio soltandolo: la palabra ya es 0, pero quiza no llego al FUTEX_WAKE.
    if (pending && !pi && v == 0) {
      (void)futex_do_wake(uaddr, true, 1, FUTEX_MATCH_ANY);
      return;
    }
    if ((v & FUTEX_PI_TID_MASK) != tid)
      return;
    uint32_t seen;
    int r = futex_cas_user(uaddr, v,
                           (v & FUTEX_PI_WAITERS) | FUTEX_PI_OWNER_DIED, &seen);
    if (r < 0)
      return;
    if (r == 0)
      break;
    v = seen;
  }
  if (v & FUTEX_PI_WAITERS)
    (void)futex_do_wake(uaddr, true, pi ? 0x7fffffff : 1, FUTEX_MATCH_ANY);
}

void futex_exit_robust(void) {
  task_t *self = sched_current();
  if (!self || !self->robust_list)
    return;
  uint64_t head = self->robust_list;
  self->robust_list = 0;
  struct robust_head h;
  if (copy_from_user(&h, (void *)head, sizeof(h)) < 0)
    return;
  uint64_t pend = h.op_pending & ~1ULL;
  uint64_t e = h.next;
  for (int i = 0; i < ROBUST_LIST_LIMIT && (e & ~1ULL) != head; i++) {
    uint64_t cur = e & ~1ULL, next;
    if (!cur || copy_from_user(&next, (void *)cur, sizeof(next)) < 0)
      break;
    if (cur != pend)
      futex_owner_died(cur + (uint64_t)h.futex_offset, e & 1, false);
    e = next;
  }
  if (pend)
    futex_owner_died(pend + (uint64_t)h.futex_offset, h.op_pending & 1, true);
}

// ---------------------------------------------------------------------------
// Syscalls
// ---------------------------------------------------------------------------
// Lee un timespec de usuario como plazo en ktime_ns(). Nunca devuelve 0 (que es
// "sin plazo"): un instante ya pasado queda en 1.
enum { TO_REL, TO_ABS_MONO, TO_ABS_REAL };
static int64_t read_deadline(uint64_t uptr, int kind, uint64_t *out) {
  struct {
    int64_t sec, nsec;
  } ts;
  if (!access_ok((void *)uptr, sizeof(ts)) ||
      copy_from_user(&ts, (void *)uptr, sizeof(ts)) < 0)
    return -EFAULT;
  if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000LL)
    return -EINVAL;
  uint64_t ns = ktime_from_ts(ts.sec, ts.nsec);
  if (kind == TO_REL) {
    ns = ktime_after(ns);
  } else if (kind == TO_ABS_REAL) {
    int64_t d = (int64_t)ns - ktime_real_offset_ns();
    ns = d > 0 ? (uint64_t)d : 0;
  }
  *out = ns ? ns : 1;
  return 0;
}

int64_t sys_futex(uint64_t uaddr, uint64_t op, uint64_t val,
                  uint64_t timeout_uptr, uint64_t uaddr2, uint64_t val3) {
  uint32_t cmd = (uint32_t)op & 0x7F;
  bool shared = !(op & FUTEX_PRIVATE_FLAG);
  bool realtime = (op & FUTEX_CLOCK_REALTIME) != 0;
  // En las que no esperan, el cuarto argumento es un entero (val2).
  int val2 = (int)(uint32_t)timeout_uptr;
  uint64_t deadline = 0;
  int64_t r;

  if (timeout_uptr) {
    r = 0;
    if (cmd == FUTEX_WAIT)
      r = read_deadline(timeout_uptr, TO_REL, &deadline);
    else if (cmd == FUTEX_WAIT_BITSET || cmd == FUTEX_LOCK_PI2)
      r = read_deadline(timeout_uptr, realtime ? TO_ABS_REAL : TO_ABS_MONO,
                        &deadline);
    else if (cmd == FUTEX_LOCK_PI) // siempre CLOCK_REALTIME
      r = read_deadline(timeout_uptr, TO_ABS_REAL, &deadline);
    if (r < 0)
      return r;
  }

  switch (cmd) {
  case FUTEX_WAIT:
    return futex_do_wait(uaddr, shared, (uint32_t)val, FUTEX_MATCH_ANY,
                         deadline);
  case FUTEX_WAIT_BITSET:
    if ((uint32_t)val3 == 0)
      return -EINVAL;
    return futex_do_wait(uaddr, shared, (uint32_t)val, (uint32_t)val3,
                         deadline);
  case FUTEX_WAKE:
    return futex_do_wake(uaddr, shared, (int)(uint32_t)val, FUTEX_MATCH_ANY);
  case FUTEX_WAKE_BITSET:
    if ((uint32_t)val3 == 0)
      return -EINVAL;
    return futex_do_wake(uaddr, shared, (int)(uint32_t)val, (uint32_t)val3);
  case FUTEX_WAKE_OP:
    return futex_wake_op(uaddr, uaddr2, shared, (int)(uint32_t)val, val2,
                         (uint32_t)val3);
  case FUTEX_REQUEUE:
    return futex_requeue(uaddr, uaddr2, shared, (int)(uint32_t)val, val2, NULL);
  case FUTEX_CMP_REQUEUE: {
    uint32_t cmp = (uint32_t)val3;
    return futex_requeue(uaddr, uaddr2, shared, (int)(uint32_t)val, val2, &cmp);
  }
  case FUTEX_LOCK_PI:
  case FUTEX_LOCK_PI2:
    return futex_lock_pi(uaddr, shared, deadline, 0);
  case FUTEX_TRYLOCK_PI:
    return futex_lock_pi(uaddr, shared, 0, 1);
  case FUTEX_UNLOCK_PI:
    return futex_unlock_pi(uaddr, shared);
  default:
    return -ENOSYS;
  }
}

// futex_waitv(2): espera en hasta 128 futex a la vez (fsync de Wine/Proton).
// Devuelve el indice del que desperto.
#define FUTEX2_SIZE_MASK 0x03u
#define FUTEX2_SIZE_U32 0x02u
#define FUTEX2_PRIVATE FUTEX_PRIVATE_FLAG
#define FUTEX_WAITV_MAX 128
struct k_futex_waitv {
  uint64_t val;
  uint64_t uaddr;
  uint32_t flags;
  uint32_t reserved;
};

int64_t sys_futex_waitv(uint64_t waiters, uint64_t nr, uint64_t flags,
                        uint64_t timeout_uptr, uint64_t clockid) {
  if (flags || !waiters || nr == 0 || nr > FUTEX_WAITV_MAX)
    return -EINVAL;
  uint64_t deadline = 0;
  if (timeout_uptr) {
    if ((int)clockid != 0 && (int)clockid != 1)
      return -EINVAL;
    int64_t r = read_deadline(
        timeout_uptr, (int)clockid == 0 ? TO_ABS_REAL : TO_ABS_MONO, &deadline);
    if (r < 0)
      return r;
  }
  futex_wait_t *w = (futex_wait_t *)kzalloc(nr * sizeof(*w));
  if (!w)
    return -ENOMEM;
  int64_t r = 0;
  for (uint64_t i = 0; i < nr; i++) {
    struct k_futex_waitv u;
    if (copy_from_user(&u, (uint8_t *)waiters + i * sizeof(u), sizeof(u)) < 0) {
      r = -EFAULT;
      break;
    }
    if (u.reserved || (u.flags & ~(FUTEX2_SIZE_MASK | FUTEX2_PRIVATE)) ||
        (u.flags & FUTEX2_SIZE_MASK) != FUTEX2_SIZE_U32) {
      r = -EINVAL;
      break;
    }
    w[i].uaddr = u.uaddr;
    w[i].val = (uint32_t)u.val;
    w[i].bitset = FUTEX_MATCH_ANY;
    w[i].shared = !(u.flags & FUTEX2_PRIVATE);
  }
  if (r == 0)
    r = futex_wait_multi(w, (int)nr, deadline);
  kfree(w);
  return r;
}
