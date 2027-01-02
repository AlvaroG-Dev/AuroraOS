// kernel/timerfd.c
//
// timerfd_create / timerfd_settime / timerfd_gettime sobre ktimer.h: resolucion
// de ns. El vencimiento se atiende en la IRQ del LAPIC, que despierta la wait
// queue del timerfd (lo que necesitan poll/epoll).
//
// Como en Linux, uno periodico no se rearma solo: lo hace quien lo lee, que
// recibe cuantos periodos han pasado. Un intervalo minusculo no puede inundar
// la CPU de interrupciones.

#include "timerfd.h"
#include "heap.h"
#include "klog.h"
#include "ktime.h"
#include "ktimer.h"
#include "mutex.h"
#include "process.h"
#include "sched.h"
#include "spinlock.h"
#include "string.h"
#include "uaccess.h"
#include "vfs.h"
#include "wait.h"
#include <stddef.h>
#include <stdint.h>

#define TFD_NONBLOCK 0x800
#define TFD_CLOEXEC 0x80000
#define TFD_TIMER_ABSTIME 1
#define TFD_TIMER_CANCEL_ON_SET 2
#ifndef ECANCELED
#define ECANCELED 125
#endif

struct k_ts {
  int64_t sec;
  int64_t nsec;
};
struct k_its {
  struct k_ts interval;
  struct k_ts value;
};

typedef struct tfd {
  ktimer_t timer;
  spinlock_t lock; // lo que sigue; tambien se coge en la IRQ
  int clockid;
  int flags;
  bool armed;
  bool expired;      // vencio y nadie lo ha leido: el ktimer no esta armado
  bool abs_real;     // instante absoluto del reloj de pared
  bool cancel_on_set;
  bool canceled;     // cambiaron el reloj (TFD_TIMER_CANCEL_ON_SET)
  uint64_t expiry;   // ktime_ns() absoluto
  uint64_t interval; // ns, 0 = una vez
  uint64_t count;    // expiraciones sin leer
  wait_queue_t wq;
  struct tfd *next;  // g_list
} tfd_t;

// Serializa settime, close y el cambio de hora (no la lectura ni la IRQ).
static mutex_t g_mutex;
static tfd_t *g_list;

static vfs_ops_t tfd_ops;

static inline bool clock_is_real(int id) { return id == 0 || id == 8; }

// IRQ del LAPIC.
static void tfd_fire(ktimer_t *kt) {
  tfd_t *t = (tfd_t *)((char *)kt - offsetof(tfd_t, timer));
  unsigned long fl = spin_lock_irqsave(&t->lock);
  if (t->armed && !t->expired) {
    t->expired = true;
    t->count++;
    if (!t->interval)
      t->armed = false;
    wake_up_all(&t->wq);
  }
  spin_unlock_irqrestore(&t->lock, fl);
}

// Con t->lock cogido: suma los periodos que han pasado desde que vencio y
// vuelve a armar el siguiente.
static void tfd_forward(tfd_t *t) {
  if (!t->expired || !t->armed)
    return;
  uint64_t now = ktime_ns(), n = 1;
  if (now > t->expiry)
    n += (now - t->expiry) / t->interval;
  t->count += n - 1;
  t->expiry += n * t->interval;
  t->expired = false;
  ktimer_start(&t->timer, t->expiry);
}

static int ts_to_ns(const struct k_ts *ts, uint64_t *ns) {
  if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000LL)
    return -EINVAL;
  *ns = ktime_from_ts(ts->sec, ts->nsec);
  return 0;
}

static void ns_to_ts(uint64_t ns, struct k_ts *ts) {
  ts->sec = (int64_t)(ns / 1000000000ULL);
  ts->nsec = (int64_t)(ns % 1000000000ULL);
}

// Con t->lock cogido.
static void tfd_get(tfd_t *t, struct k_its *out) {
  memset(out, 0, sizeof(*out));
  if (!t->armed)
    return;
  tfd_forward(t);
  uint64_t now = ktime_ns();
  ns_to_ts(t->expiry > now ? t->expiry - now : 1, &out->value);
  ns_to_ts(t->interval, &out->interval);
}

// Con g_mutex cogido. Al volver, ni la IRQ ni un lector pueden armarlo.
static void tfd_disarm(tfd_t *t) {
  unsigned long fl = spin_lock_irqsave(&t->lock);
  t->armed = false;
  t->expired = false;
  spin_unlock_irqrestore(&t->lock, fl);
  ktimer_cancel_sync(&t->timer);
}

// clock_settime/settimeofday: el reloj de pared ha saltado `delta` ns.
void timerfd_clock_was_set(int64_t delta) {
  mutex_lock(&g_mutex);
  for (tfd_t *t = g_list; t; t = t->next) {
    if (!clock_is_real(t->clockid))
      continue;
    unsigned long fl = spin_lock_irqsave(&t->lock);
    bool move = t->abs_real && t->armed && !t->expired;
    uint64_t exp = t->expiry;
    if (t->cancel_on_set) {
      t->canceled = true;
      wake_up_all(&t->wq);
    }
    spin_unlock_irqrestore(&t->lock, fl);
    if (!move)
      continue;
    tfd_disarm(t);
    int64_t e = (int64_t)exp - delta;
    fl = spin_lock_irqsave(&t->lock);
    t->armed = true;
    t->expiry = e > 0 ? (uint64_t)e : 0;
    ktimer_start(&t->timer, t->expiry);
    spin_unlock_irqrestore(&t->lock, fl);
  }
  mutex_unlock(&g_mutex);
}

// ---- ops -------------------------------------------------------------
static int tfd_close(vfs_node_t *node) {
  tfd_t *t = (tfd_t *)node->priv;
  if (!t)
    return 0;
  mutex_lock(&g_mutex);
  for (tfd_t **pp = &g_list; *pp; pp = &(*pp)->next)
    if (*pp == t) {
      *pp = t->next;
      break;
    }
  tfd_disarm(t);
  mutex_unlock(&g_mutex);
  node->priv = NULL;
  kfree(t);
  return 0;
}

static bool tfd_ready(void *a) {
  tfd_t *t = (tfd_t *)a;
  return __atomic_load_n(&t->count, __ATOMIC_ACQUIRE) != 0 ||
         __atomic_load_n(&t->canceled, __ATOMIC_ACQUIRE);
}

static int64_t tfd_read(vfs_node_t *node, uint64_t off, size_t sz, void *buf) {
  (void)off;
  tfd_t *t = (tfd_t *)node->priv;
  if (!t || sz < 8)
    return -EINVAL;
  for (;;) {
    unsigned long fl = spin_lock_irqsave(&t->lock);
    if (t->canceled) {
      t->canceled = false;
      t->count = 0;
      tfd_forward(t);
      t->count = 0;
      spin_unlock_irqrestore(&t->lock, fl);
      return -ECANCELED;
    }
    if (t->count) {
      tfd_forward(t);
      uint64_t c = t->count;
      t->count = 0;
      spin_unlock_irqrestore(&t->lock, fl);
      memcpy(buf, &c, 8);
      return 8;
    }
    spin_unlock_irqrestore(&t->lock, fl);
    if (t->flags & TFD_NONBLOCK)
      return -EAGAIN;
    int rc = wait_event_interruptible(&t->wq, tfd_ready, t);
    if (rc < 0)
      return rc;
  }
}

static int tfd_poll(vfs_node_t *node, short events) {
  tfd_t *t = (tfd_t *)node->priv;
  if (!t)
    return 0;
  return ((events & 1) && tfd_ready(t)) ? 1 : 0;
}

static wait_queue_t *tfd_poll_wq(vfs_node_t *node) {
  tfd_t *t = (tfd_t *)node->priv;
  return t ? &t->wq : NULL;
}

// fcntl(F_SETFL): O_NONBLOCK tambien despues de crearlo.
static int tfd_setfl(file_descriptor_t *f, int flags) {
  tfd_t *t = (tfd_t *)f->node->priv;
  if (flags & TFD_NONBLOCK)
    __atomic_fetch_or(&t->flags, TFD_NONBLOCK, __ATOMIC_RELAXED);
  else
    __atomic_fetch_and(&t->flags, ~TFD_NONBLOCK, __ATOMIC_RELAXED);
  return 0;
}

static vfs_ops_t tfd_ops = {
    .setfl = tfd_setfl,
    .read = tfd_read,
    .close = tfd_close,
    .poll = tfd_poll,
    .poll_wq = tfd_poll_wq,
};

// ---- syscalls --------------------------------------------------------
static tfd_t *tfd_from_fd(process_t *proc, int fd, file_descriptor_t **fout) {
  file_descriptor_t *f = vfs_fd_get_ref(proc, fd);
  if (!f)
    return NULL;
  if (!f->node || f->node->ops != &tfd_ops || !f->node->priv) {
    vfs_fd_put_ref(f);
    return NULL;
  }
  *fout = f;
  return (tfd_t *)f->node->priv;
}

int64_t k_timerfd_create(uint64_t clockid, uint64_t flags, uint64_t a3,
                         uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  // REALTIME, MONOTONIC, BOOTTIME y los *_ALARM (sin despertar el equipo).
  if (clockid != 0 && clockid != 1 && clockid != 7 && clockid != 8 &&
      clockid != 9)
    return -EINVAL;
  if (flags & ~(uint64_t)(TFD_NONBLOCK | TFD_CLOEXEC))
    return -EINVAL;

  tfd_t *t = (tfd_t *)kzalloc(sizeof(*t));
  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(*n));
  file_descriptor_t *f = (file_descriptor_t *)kzalloc(sizeof(*f));
  if (!t || !n || !f) {
    if (t)
      kfree(t);
    if (n)
      kfree(n);
    if (f)
      kfree(f);
    return -ENOMEM;
  }
  ktimer_init(&t->timer, tfd_fire);
  spin_init(&t->lock);
  wait_queue_init(&t->wq);
  t->clockid = (int)clockid;
  t->flags = (int)flags;

  const char *nm = "anon_inode:[timerfd]";
  size_t nl = strlen(nm);
  memcpy(n->name, nm, nl + 1);
  n->flags = VFS_FILE;
  n->ops = &tfd_ops;
  n->priv = t;
  n->mode = S_IFREG | 0600;
  n->ref_count = 1;
  f->node = n;
  f->flags = O_RDONLY | ((flags & TFD_NONBLOCK) ? 0x800 : 0);
  f->ref_count = 1;
  mutex_init(&f->lock);
  wait_queue_init(&f->read_wq);
  wait_queue_init(&f->write_wq);

  mutex_lock(&g_mutex);
  t->next = g_list;
  g_list = t;
  mutex_unlock(&g_mutex);
  int fd = vfs_fd_install_ref(proc, f, (flags & TFD_CLOEXEC) != 0);
  if (fd < 0) {
    vfs_node_free(n); // tfd_close
    kfree(f);
  }
  return fd;
}

int64_t k_timerfd_settime(uint64_t fd, uint64_t flags, uint64_t new_uptr,
                          uint64_t old_uptr, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (flags & ~(uint64_t)(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET))
    return -EINVAL;
  struct k_its nw;
  if (!new_uptr || !access_ok((void *)new_uptr, sizeof(nw)) ||
      copy_from_user(&nw, (void *)new_uptr, sizeof(nw)) < 0)
    return -EFAULT;
  uint64_t val, itv;
  if (ts_to_ns(&nw.value, &val) < 0 || ts_to_ns(&nw.interval, &itv) < 0)
    return -EINVAL;

  file_descriptor_t *f;
  tfd_t *t = tfd_from_fd(proc, (int)fd, &f);
  if (!t)
    return -EBADF;

  struct k_its old;
  mutex_lock(&g_mutex);
  unsigned long fl = spin_lock_irqsave(&t->lock);
  tfd_get(t, &old);
  spin_unlock_irqrestore(&t->lock, fl);
  tfd_disarm(t);

  bool abs = (flags & TFD_TIMER_ABSTIME) != 0;
  bool real = clock_is_real(t->clockid);
  uint64_t expiry = val;
  if (!abs) {
    expiry = ktime_after(val);
  } else if (real) {
    int64_t e = (int64_t)val - ktime_real_offset_ns();
    expiry = e > 0 ? (uint64_t)e : 0; // en el pasado: vence ya
  }
  fl = spin_lock_irqsave(&t->lock);
  t->count = 0;
  t->canceled = false;
  t->abs_real = abs && real;
  t->cancel_on_set = abs && real && (flags & TFD_TIMER_CANCEL_ON_SET);
  t->expiry = expiry;
  t->interval = itv;
  t->armed = val != 0;
  if (t->armed)
    ktimer_start(&t->timer, expiry);
  spin_unlock_irqrestore(&t->lock, fl);
  mutex_unlock(&g_mutex);
  vfs_fd_put_ref(f);

  if (old_uptr && (!access_ok((void *)old_uptr, sizeof(old)) ||
                   copy_to_user((void *)old_uptr, &old, sizeof(old)) < 0))
    return -EFAULT;
  return 0;
}

int64_t k_timerfd_gettime(uint64_t fd, uint64_t cur_uptr, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  file_descriptor_t *f;
  tfd_t *t = tfd_from_fd(proc, (int)fd, &f);
  if (!t)
    return -EBADF;
  struct k_its cur;
  unsigned long fl = spin_lock_irqsave(&t->lock);
  tfd_get(t, &cur);
  spin_unlock_irqrestore(&t->lock, fl);
  vfs_fd_put_ref(f);
  if (!cur_uptr || !access_ok((void *)cur_uptr, sizeof(cur)) ||
      copy_to_user((void *)cur_uptr, &cur, sizeof(cur)) < 0)
    return -EFAULT;
  return 0;
}

bool timerfd_node_is(const vfs_node_t *n) { return n->ops == &tfd_ops; }
