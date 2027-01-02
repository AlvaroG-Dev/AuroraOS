// kernel/epoll.c
//
// epoll + eventfd con wake real vía wait_queue_t::subs.
//
// epoll subscribe su propia wq (ep->wq) a la wq natural de cada fd
// observado (node->ops->poll_wq, o fallback a fd->read_wq). Cuando
// la wq del fd se despierta (pipe, pty, tty, eventfd, signalfd), la
// cascada en wake_up_all_locked despierta ep->wq, y epoll_wait
// re-evalúa el estado de todos los fds.
//
// Semántica: level-triggered por defecto. EPOLLET se implementa por entrada
// con un contador de despertares de la wq observada (wake_seq): una entrada
// ET solo se reporta si hay estado listo Y la wq se despertó desde el último
// reporte. EPOLLONESHOT desarma la entrada tras reportarla (EPOLL_CTL_MOD la
// rearma). EPOLLEXCLUSIVE se valida pero despierta a todos los waiters
// (thundering herd inocuo). Wakeup inmediato, sin polling periódico.

#include "epoll.h"
#include "heap.h"
#include "klog.h"
#include "ktime.h"
#include "mutex.h"
#include "net/inet_socket.h"
#include "pipe.h"
#include "process.h"
#include "sched.h"
#include "signal.h"
#include "spinlock.h"
#include "string.h"
#include "syscall.h"
#include "timerfd.h"
#include "uaccess.h"
#include "unix_socket.h"
#include "vfs.h"
#include "wait.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ============ constantes ============
#define EPOLLIN 0x001u
#define EPOLLPRI 0x002u
#define EPOLLOUT 0x004u
#define EPOLLERR 0x008u
#define EPOLLHUP 0x010u
#define EPOLLNVAL 0x020u
#define EPOLLRDHUP 0x2000u
#define EPOLLEXCLUSIVE (1u << 28)
#define EPOLLWAKEUP (1u << 29)
#define EPOLLONESHOT (1u << 30)
#define EPOLLET (1u << 31)

// Bits permitidos junto a EPOLLEXCLUSIVE (como en Linux).
#define EPOLL_EXCL_ALLOWED                                                     \
  (EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLWAKEUP | EPOLLET |          \
   EPOLLEXCLUSIVE)

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

#define EPOLL_CLOEXEC 0x80000u

#define EFD_SEMAPHORE 1
#define EFD_NONBLOCK 0x800
#define EFD_CLOEXEC 0x80000

// Red de seguridad: volver a mirar aunque nadie avise. Mas corta si se observa
// un fence de la GPU (ver do_poll_common).
#define EPOLL_NET_NS 1000000000ULL
uint64_t poll_fence_net_ns(uint64_t waited_ns);
#define EPOLL_FULL_NS 10000000ULL // repaso completo, ver epoll_entry_quiet
extern wait_queue_t *drm_syncobj_wq(void);

#define EPOLL_MAX_NEST 5 // como Linux

// ============ estructuras ============
typedef struct epoll_entry {
  int fd;
  uint32_t events;
  uint64_t data;
  file_descriptor_t *target;   // con referencia (contada tambien en ep_refs)
  wait_queue_t *subscribed_wq; // wq a la que estamos suscritos
  wait_queue_sub_t sub;        // enlace en ella
  uint32_t wake_seq;           // despertares de subscribed_wq (atómico)
  uint32_t seen_seq;           // wake_seq en el último reporte ET
  uint32_t quiet_seq;          // wake_seq cuando se vio sin eventos
  bool quiet;                  // quiet_seq vale
  bool own_wq;                 // la cola es la de su nodo: avisa de verdad
  bool sure;                   // y lo hace en todos los casos: ver REPASO_*
  bool disabled;               // EPOLLONESHOT ya disparado
  struct epoll_entry *next;
} epoll_entry_t;

typedef struct epoll_instance {
  spinlock_t lock;
  wait_queue_t wq;
  epoll_entry_t *entries;
  int nr_fence; // entradas que observan un fence de la GPU
  uint64_t full_ns; // ultimo repaso de todas las entradas
  struct epoll_instance *next; // g_epolls
} epoll_t;

// Todas las instancias. El cerrojo protege tambien ep_refs de los ficheros y
// los cambios en las listas de entradas (que ademas exigen ep->lock).
// Orden: g_ep_lock -> ep->lock -> wq->lock.
static vfs_ops_t eventfd_node_ops;
static spinlock_t g_ep_lock;
static epoll_t *g_epolls;

typedef struct eventfd_ctx {
  spinlock_t lock;
  wait_queue_t wq; // única wq (read+write); el poll_wq la expone
  uint64_t counter;
  int flags;
} eventfd_ctx_t;

// ============ entradas ============
// Con g_ep_lock y ep->lock. Desenlaza *pp y la deja en `dead`: soltar el fichero
// puede cerrarlo (y dormir), asi que se hace luego, sin cerrojos.
static void epoll_unlink(epoll_t *ep, epoll_entry_t **pp, epoll_entry_t **dead) {
  epoll_entry_t *e = *pp;
  *pp = e->next;
  wait_queue_sub_detach(e->subscribed_wq, &e->sub);
  if (e->subscribed_wq == drm_syncobj_wq())
    ep->nr_fence--;
  __atomic_sub_fetch(&e->target->ep_refs, 1, __ATOMIC_ACQ_REL);
  e->next = *dead;
  *dead = e;
}

static void epoll_free_entries(epoll_entry_t *dead) {
  while (dead) {
    epoll_entry_t *n = dead->next;
    vfs_fd_put_ref(dead->target);
    kfree(dead);
    dead = n;
  }
}

// Suelta una referencia de un fichero observado por algun epoll. Si solo quedan
// las de epoll, el usuario ya lo cerro: se quita de todos, como en Linux. Antes
// seguia abierto (el otro extremo de un pipe o socket no veia el cierre) y al
// reutilizarse el numero, EPOLL_CTL_ADD fallaba con EEXIST.
// false: ya no lo observa nadie; soltar por la via normal.
bool epoll_file_put(file_descriptor_t *f) {
  epoll_entry_t *dead = NULL;
  unsigned long fl = spin_lock_irqsave(&g_ep_lock);
  int er = f->ep_refs;
  if (er == 0) {
    spin_unlock_irqrestore(&g_ep_lock, fl);
    return false;
  }
  if (__atomic_sub_fetch(&f->ref_count, 1, __ATOMIC_ACQ_REL) == er) {
    for (epoll_t *ep = g_epolls; ep && er; ep = ep->next) {
      unsigned long fl2 = spin_lock_irqsave(&ep->lock);
      for (epoll_entry_t **pp = &ep->entries; *pp;) {
        if ((*pp)->target == f) {
          epoll_unlink(ep, pp, &dead);
          er--;
        } else {
          pp = &(*pp)->next;
        }
      }
      spin_unlock_irqrestore(&ep->lock, fl2);
    }
  }
  spin_unlock_irqrestore(&g_ep_lock, fl);
  epoll_free_entries(dead);
  return true;
}

static uint32_t epoll_entry_eval(struct epoll_entry *e, bool consume);

// ============ epoll node ops ============
static int epoll_node_close(vfs_node_t *node) {
  epoll_t *ep = (epoll_t *)node->priv;
  if (!ep)
    return 0;
  epoll_entry_t *dead = NULL;
  unsigned long fl = spin_lock_irqsave(&g_ep_lock);
  for (epoll_t **pp = &g_epolls; *pp; pp = &(*pp)->next)
    if (*pp == ep) {
      *pp = ep->next;
      break;
    }
  unsigned long fl2 = spin_lock_irqsave(&ep->lock);
  while (ep->entries)
    epoll_unlink(ep, &ep->entries, &dead);
  spin_unlock_irqrestore(&ep->lock, fl2);
  spin_unlock_irqrestore(&g_ep_lock, fl);
  epoll_free_entries(dead);
  kfree(ep);
  node->priv = NULL;
  return 0;
}

// Un fd de epoll es "legible" cuando alguna de sus entradas tiene eventos
// pendientes (poll/select/epoll anidado sobre un epoll). Sin esto el VFS lo
// daba por siempre listo y GLib (que vigila /proc/self/mountinfo con un epoll
// dentro de su bucle principal) giraba al 100 % de CPU sin dormir nunca.
static int epoll_node_poll(vfs_node_t *node, short events) {
  epoll_t *ep = (epoll_t *)node->priv;
  if (!ep || !(events & 1))
    return 0;
  int rev = 0;
  unsigned long flags = spin_lock_irqsave(&ep->lock);
  for (epoll_entry_t *e = ep->entries; e; e = e->next) {
    if (epoll_entry_eval(e, false)) {
      rev = 1;
      break;
    }
  }
  spin_unlock_irqrestore(&ep->lock, flags);
  return rev;
}

static wait_queue_t *epoll_node_poll_wq(vfs_node_t *node) {
  epoll_t *ep = (epoll_t *)node->priv;
  return ep ? &ep->wq : NULL;
}

static vfs_ops_t epoll_node_ops = {
    .close = epoll_node_close,
    .poll = epoll_node_poll,
    .poll_wq = epoll_node_poll_wq,
};

// ============ epoll_create / epoll_create1 ============
static int64_t epoll_create_internal(int flags) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  int free_fd = -1;
  for (int i = 0; i < MAX_PROCESS_FDS; i++) {
    if (!proc->fds[i]) {
      free_fd = i;
      break;
    }
  }
  if (free_fd < 0)
    return -EMFILE;

  epoll_t *ep = (epoll_t *)kzalloc(sizeof(epoll_t));
  if (!ep)
    return -ENOMEM;
  spin_init(&ep->lock);
  wait_queue_init(&ep->wq);
  ep->entries = NULL;

  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
  if (!n) {
    kfree(ep);
    return -ENOMEM;
  }
  const char *nm = "anon_inode:[eventpoll]";
  size_t nl = strlen(nm);
  if (nl >= sizeof(n->name))
    nl = sizeof(n->name) - 1;
  memcpy(n->name, nm, nl);
  n->name[nl] = '\0';
  n->flags = VFS_FILE;
  n->ops = &epoll_node_ops;
  n->priv = ep;
  n->mode = S_IFREG | 0600;
  n->ref_count = 1;

  file_descriptor_t *fd =
      (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
  if (!fd) {
    vfs_node_free(n);
    return -ENOMEM;
  }
  fd->node = n;
  fd->flags = O_RDWR;
  fd->ref_count = 1;
  mutex_init(&fd->lock);
  wait_queue_init(&fd->read_wq);
  wait_queue_init(&fd->write_wq);

  unsigned long fl = spin_lock_irqsave(&g_ep_lock);
  ep->next = g_epolls;
  g_epolls = ep;
  spin_unlock_irqrestore(&g_ep_lock, fl);

  // El fd se instala bajo fd_lock: dos hilos creando fds a la vez recibian
  // el mismo numero (cierre doble -> EBADF; Chromium/perfetto abortaba).
  free_fd = vfs_fd_install_ref(proc, fd, (flags & EPOLL_CLOEXEC) ? 1 : 0);
  if (free_fd < 0) {
    vfs_node_free(n);
    kfree(fd);
    return free_fd;
  }
  return (int64_t)free_fd;
}

int64_t k_epoll_create(uint64_t size, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if ((int32_t)size <= 0)
    return -EINVAL;
  return epoll_create_internal(0);
}

int64_t k_epoll_create1(uint64_t flags, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (flags & ~(uint64_t)EPOLL_CLOEXEC)
    return -EINVAL;
  return epoll_create_internal((int)flags);
}

// ============ epoll_ctl ============
// Rearma una entrada: la próxima evaluación reporta si hay estado listo.
static void epoll_entry_arm(epoll_entry_t *e) {
  e->seen_seq = __atomic_load_n(&e->wake_seq, __ATOMIC_ACQUIRE) - 1;
  e->disabled = false;
  e->quiet = false;
}

// Ya se vio sin eventos y su cola no ha avisado desde entonces: no hay que volver
// a preguntarle (Linux lleva por lo mismo una lista de listos). Un nodo que cambie
// sin avisar lo cubre el repaso completo: antes de cada espera, al vencer un
// plazo y cada EPOLL_FULL_NS.
// Tuberias, sockets, eventfd y timerfd avisan siempre: esos solo los repasa el vencimiento
// de una espera, y dormir no cuesta mas por tener muchos abiertos.
enum { REPASO_NO, REPASO_DUDOSOS, REPASO_TODOS };
static inline bool epoll_entry_quiet(epoll_entry_t *e, int full) {
  return full < (e->sure ? REPASO_TODOS : REPASO_DUDOSOS) && e->quiet &&
         __atomic_load_n(&e->wake_seq, __ATOMIC_ACQUIRE) == e->quiet_seq;
}

// Evalúa una entrada y devuelve los eventos a reportar (0 = nada). Con
// consume=true aplica los efectos de haber reportado (ET / ONESHOT).
// Llamar con ep->lock cogido.
uint64_t g_prof_ep_cyc, g_prof_ep_cnt; // /proc/aurora-prof
static uint32_t epoll_entry_eval(epoll_entry_t *e, bool consume) {
  if (e->disabled || !e->target || !e->target->node)
    return 0;
  uint32_t seq = __atomic_load_n(&e->wake_seq, __ATOMIC_ACQUIRE);
  if ((e->events & EPOLLET) && seq == e->seen_seq)
    return 0;
  short req = 0;
  if (e->events & EPOLLIN)
    req |= 1;
  if (e->events & EPOLLOUT)
    req |= 4;
  if (e->events & EPOLLPRI)
    req |= 2;
  req |= (short)(e->events & EPOLLRDHUP);
  int rev = vfs_node_poll(e->target->node, req);
  if (rev == 0) {
    e->quiet_seq = seq;
    e->quiet = e->own_wq;
    return 0;
  }
  e->quiet = false;
  uint32_t reported = 0;
  if ((rev & 1) && (e->events & EPOLLIN))
    reported |= EPOLLIN;
  if ((rev & 4) && (e->events & EPOLLOUT))
    reported |= EPOLLOUT;
  if ((rev & 2) && (e->events & EPOLLPRI))
    reported |= EPOLLPRI;
  // ERR y HUP se reportan siempre, aunque no se hayan pedido.
  if (rev & 8)
    reported |= EPOLLERR;
  if (rev & 16)
    reported |= EPOLLHUP;
  reported |= (uint32_t)rev & e->events & EPOLLRDHUP;
  if (reported == 0)
    return 0;
  if (consume) {
    if (e->events & EPOLLET)
      e->seen_seq = seq;
    if (e->events & EPOLLONESHOT)
      e->disabled = true;
  }
  return reported;
}

// Como Linux, la entrada es la pareja (numero de fd, fichero): el mismo numero
// con otro fichero detras es otra.
static epoll_entry_t **epoll_find(epoll_t *ep, int fd, file_descriptor_t *f) {
  epoll_entry_t **pp = &ep->entries;
  while (*pp && ((*pp)->fd != fd || (*pp)->target != f))
    pp = &(*pp)->next;
  return pp;
}

static epoll_t *epoll_of(file_descriptor_t *f) {
  return f->node && f->node->ops == &epoll_node_ops ? (epoll_t *)f->node->priv
                                                    : NULL;
}

// Con g_ep_lock. Niveles de epoll por debajo de `ep`, o -1 si por ahi se llega a
// `top` (ciclo) o es demasiado hondo.
static int epoll_depth(epoll_t *ep, epoll_t *top, int level) {
  if (ep == top || level > EPOLL_MAX_NEST)
    return -1;
  int max = 0;
  for (epoll_entry_t *e = ep->entries; e; e = e->next) {
    epoll_t *in = epoll_of(e->target);
    int d = in ? epoll_depth(in, top, level + 1) : -2;
    if (d == -1)
      return -1;
    if (d + 1 > max)
      max = d + 1;
  }
  return max;
}

// Referencia al fichero de un fd de epoll; soltar con vfs_fd_put_ref.
static int epoll_get(int fd, file_descriptor_t **out, epoll_t **ep) {
  file_descriptor_t *f = vfs_fd_get_ref(process_current(), fd);
  if (!f)
    return -EBADF;
  *ep = epoll_of(f);
  if (!*ep) {
    vfs_fd_put_ref(f);
    return -EINVAL;
  }
  *out = f;
  return 0;
}

static bool epoll_node_sure(const vfs_node_t *n) {
  return unix_node_is(n) || inet_node_is(n) || vfs_node_is_pipe(n) ||
         n->ops == &eventfd_node_ops || timerfd_node_is(n);
}

static int epoll_add(epoll_t *ep, int fd, file_descriptor_t *target,
                     const struct k_epoll_event *uev) {
  if ((uev->events & EPOLLEXCLUSIVE) &&
      ((uev->events & ~EPOLL_EXCL_ALLOWED) || epoll_of(target)))
    return -EINVAL;
  epoll_entry_t *e = (epoll_entry_t *)kzalloc(sizeof(*e));
  if (!e)
    return -ENOMEM;
  e->fd = fd;
  e->events = uev->events;
  e->data = uev->data;
  e->target = target;
  epoll_entry_arm(e);
  // Preferimos poll_wq (contrato explícito); si el nodo no la implementa, la
  // read_wq del propio fd (mismo criterio que do_poll_common).
  wait_queue_t *wq = NULL;
  if (target->node && target->node->ops && target->node->ops->poll_wq)
    wq = target->node->ops->poll_wq(target->node);
  e->subscribed_wq = wq ? wq : &target->read_wq;
  e->own_wq = wq != NULL;
  e->sure = wq && epoll_node_sure(target->node);

  int rc = 0;
  unsigned long fl = spin_lock_irqsave(&g_ep_lock);
  epoll_t *in = epoll_of(target);
  if (in && epoll_depth(in, ep, 1) < 0)
    rc = -ELOOP;
  unsigned long fl2 = spin_lock_irqsave(&ep->lock);
  epoll_entry_t **pp = &ep->entries;
  for (; rc == 0 && *pp; pp = &(*pp)->next)
    if ((*pp)->fd == fd && (*pp)->target == target)
      rc = -EEXIST;
  if (rc == 0) {
    __atomic_add_fetch(&target->ref_count, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&target->ep_refs, 1, __ATOMIC_ACQ_REL);
    wait_queue_sub_attach(e->subscribed_wq, &e->sub, &ep->wq, &e->wake_seq);
    if (e->subscribed_wq == drm_syncobj_wq())
      ep->nr_fence++;
    e->next = NULL;
    *pp = e;
  }
  spin_unlock_irqrestore(&ep->lock, fl2);
  spin_unlock_irqrestore(&g_ep_lock, fl);
  if (rc < 0)
    kfree(e);
  return rc;
}

static int epoll_del(epoll_t *ep, int fd, file_descriptor_t *target) {
  epoll_entry_t *dead = NULL;
  unsigned long fl = spin_lock_irqsave(&g_ep_lock);
  unsigned long fl2 = spin_lock_irqsave(&ep->lock);
  epoll_entry_t **pp = epoll_find(ep, fd, target);
  if (*pp)
    epoll_unlink(ep, pp, &dead);
  spin_unlock_irqrestore(&ep->lock, fl2);
  spin_unlock_irqrestore(&g_ep_lock, fl);
  if (!dead)
    return -ENOENT;
  epoll_free_entries(dead);
  return 0;
}

static int epoll_mod(epoll_t *ep, int fd, file_descriptor_t *target,
                     const struct k_epoll_event *uev) {
  if (uev->events & EPOLLEXCLUSIVE)
    return -EINVAL; // solo válido en EPOLL_CTL_ADD
  int rc = 0;
  unsigned long fl = spin_lock_irqsave(&ep->lock);
  epoll_entry_t *e = *epoll_find(ep, fd, target);
  if (!e) {
    rc = -ENOENT;
  } else if (e->events & EPOLLEXCLUSIVE) {
    rc = -EINVAL;
  } else {
    e->events = uev->events;
    e->data = uev->data;
    epoll_entry_arm(e);
  }
  spin_unlock_irqrestore(&ep->lock, fl);
  return rc;
}

int64_t k_epoll_ctl(uint64_t epfd, uint64_t op, uint64_t fd,
                    uint64_t event_uptr, uint64_t a5) {
  (void)a5;
  int op32 = (int)op;
  struct k_epoll_event uev = {0};
  if (op32 != EPOLL_CTL_DEL &&
      (!event_uptr || !access_ok((void *)event_uptr, sizeof(uev)) ||
       copy_from_user(&uev, (void *)event_uptr, sizeof(uev)) < 0))
    return -EFAULT;

  file_descriptor_t *ef, *target;
  epoll_t *ep;
  int rc = epoll_get((int)epfd, &ef, &ep);
  if (rc < 0)
    return rc;
  target = vfs_fd_get_ref(process_current(), (int)fd);
  if (!target)
    rc = -EBADF;
  else if (target == ef)
    rc = -EINVAL; // epoll observandose a si mismo
  else if (op32 == EPOLL_CTL_ADD)
    rc = epoll_add(ep, (int)fd, target, &uev);
  else if (op32 == EPOLL_CTL_DEL)
    rc = epoll_del(ep, (int)fd, target);
  else if (op32 == EPOLL_CTL_MOD)
    rc = epoll_mod(ep, (int)fd, target, &uev);
  else
    rc = -EINVAL;
  if (rc == 0 && op32 != EPOLL_CTL_DEL)
    wake_up_all(&ep->wq);
  if (target)
    vfs_fd_put_ref(target);
  vfs_fd_put_ref(ef);
  return rc;
}

// ============ epoll_wait ============
struct epoll_wait_ctx {
  epoll_t *ep;
  int full;
};

// Para /proc/aurora-prof: una vez por repaso, no por entrada.
static inline void epoll_prof(uint64_t t0, uint64_t n) {
  __atomic_fetch_add(&g_prof_ep_cyc, __builtin_ia32_rdtsc() - t0,
                     __ATOMIC_RELAXED);
  __atomic_fetch_add(&g_prof_ep_cnt, n, __ATOMIC_RELAXED);
}

static bool epoll_any_ready(void *arg) {
  struct epoll_wait_ctx *w = (struct epoll_wait_ctx *)arg;
  epoll_t *ep = w->ep;
  int full = w->full;
  bool ready = false;
  uint64_t t0 = __builtin_ia32_rdtsc(), n = 0;
  w->full = REPASO_NO;
  unsigned long flags = spin_lock_irqsave(&ep->lock);
  for (epoll_entry_t *e = ep->entries; e; e = e->next) {
    if (epoll_entry_quiet(e, full))
      continue;
    n++;
    if (epoll_entry_eval(e, false) != 0) {
      ready = true;
      break;
    }
  }
  spin_unlock_irqrestore(&ep->lock, flags);
  epoll_prof(t0, n);
  return ready;
}

static int epoll_collect(epoll_t *ep, struct k_epoll_event *out, int max,
                         int full) {
  int n = 0;
  uint64_t t0 = __builtin_ia32_rdtsc(), seen = 0, now = ktime_ns();
  unsigned long flags = spin_lock_irqsave(&ep->lock);
  if (!full && now - ep->full_ns >= EPOLL_FULL_NS)
    full = REPASO_DUDOSOS;
  if (full)
    ep->full_ns = now;
  epoll_entry_t **pp = &ep->entries;
  for (; *pp && n < max; pp = &(*pp)->next) {
    if (epoll_entry_quiet(*pp, full))
      continue;
    seen++;
    uint32_t reported = epoll_entry_eval(*pp, true);
    if (reported == 0)
      continue;
    out[n].events = reported;
    out[n].data = (*pp)->data;
    n++;
  }
  // No cabian mas: la proxima vez se empieza por donde se quedo, para que unos
  // fds muy activos no tapen a los demas.
  if (*pp && pp != &ep->entries) {
    epoll_entry_t *first = *pp, *last = first;
    while (last->next)
      last = last->next;
    last->next = ep->entries;
    *pp = NULL;
    ep->entries = first;
  }
  spin_unlock_irqrestore(&ep->lock, flags);
  epoll_prof(t0, seen);
  return n;
}

#define EPOLL_STACK_EVENTS 32

// deadline: ktime_ns(), 0 = sin plazo.
static int64_t do_epoll_wait(int epfd, uint64_t events_uptr, int maxev,
                             uint64_t deadline) {
  if (maxev <= 0)
    return -EINVAL;
  if (maxev > 1024)
    maxev = 1024;
  if (!access_ok((void *)events_uptr,
                 (size_t)maxev * sizeof(struct k_epoll_event)))
    return -EFAULT;
  file_descriptor_t *ef;
  epoll_t *ep;
  int rc = epoll_get(epfd, &ef, &ep);
  if (rc < 0)
    return rc;

  struct k_epoll_event small[EPOLL_STACK_EVENTS], *kout = small;
  if (maxev > EPOLL_STACK_EVENTS) {
    kout = (struct k_epoll_event *)kmalloc((size_t)maxev * sizeof(*kout));
    if (!kout) {
      vfs_fd_put_ref(ef);
      return -ENOMEM;
    }
  }

  int64_t ret;
  uint64_t start = ktime_ns();
  int full = REPASO_NO;
  bool slept = false;
  for (;;) {
    int n = epoll_collect(ep, kout, maxev, full);
    if (n > 0) {
      ret = copy_to_user((void *)events_uptr, kout,
                         (size_t)n * sizeof(*kout)) < 0
                ? -EFAULT
                : n;
      break;
    }
    uint64_t now = ktime_ns();
    if (deadline && now >= deadline) {
      ret = 0;
      // Sin haber esperado (plazo 0) basta con lo que han avisado las colas:
      // epoll_collect ya mira a todos cada EPOLL_FULL_NS.
      if (full || !slept)
        break;
      full = REPASO_TODOS; // ultima mirada, a todos
      continue;
    }
    // Duerme en ep->wq hasta que un fd observado avise (cascada desde su
    // poll_wq) o venza el plazo.
    uint64_t until = now + (ep->nr_fence ? poll_fence_net_ns(now - start)
                                         : EPOLL_NET_NS);
    if (deadline && deadline < until)
      until = deadline;
    struct epoll_wait_ctx w = {ep, REPASO_DUDOSOS};
    int r = wait_event_interruptible_until(&ep->wq, epoll_any_ready, &w, until);
    if (r < 0) {
      ret = -EINTR;
      break;
    }
    full = r == 0 ? REPASO_TODOS : REPASO_NO;
    slept = true;
  }
  if (kout != small)
    kfree(kout);
  vfs_fd_put_ref(ef);
  return ret;
}

static uint64_t epoll_ms_deadline(uint64_t timeout) {
  int32_t ms = (int32_t)timeout;
  return ms < 0 ? 0 : ktime_after((uint64_t)ms * 1000000ULL);
}

int64_t k_epoll_wait(uint64_t epfd, uint64_t events_uptr, uint64_t maxevents,
                     uint64_t timeout, uint64_t a5) {
  (void)a5;
  return do_epoll_wait((int)epfd, events_uptr, (int)maxevents,
                       epoll_ms_deadline(timeout));
}

// ============ epoll_pwait / epoll_pwait2 ============
static int64_t epoll_pwait_until(uint64_t epfd, uint64_t events_uptr,
                                 uint64_t maxevents, uint64_t deadline,
                                 uint64_t sigmask_uptr) {
  // Sexto argumento: sigsetsize.
  registers_t *regs = syscall_current_regs();
  int64_t rc = sigmask_push(sigmask_uptr, regs ? regs->r9 : 8);
  if (rc < 0)
    return rc;
  rc = do_epoll_wait((int)epfd, events_uptr, (int)maxevents, deadline);
  sigmask_pop(rc);
  return rc;
}

int64_t k_epoll_pwait(uint64_t epfd, uint64_t events_uptr, uint64_t maxevents,
                      uint64_t timeout, uint64_t sigmask_uptr) {
  return epoll_pwait_until(epfd, events_uptr, maxevents,
                           epoll_ms_deadline(timeout), sigmask_uptr);
}

int64_t k_epoll_pwait2(uint64_t epfd, uint64_t events_uptr, uint64_t maxevents,
                       uint64_t ts_ptr, uint64_t sigmask_uptr) {
  uint64_t deadline = 0;
  if (ts_ptr) {
    struct {
      int64_t sec;
      int64_t nsec;
    } ts;
    if (!access_ok((void *)ts_ptr, sizeof(ts)) ||
        copy_from_user(&ts, (void *)ts_ptr, sizeof(ts)) < 0)
      return -EFAULT;
    if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000LL)
      return -EINVAL;
    deadline = ktime_after(ktime_from_ts(ts.sec, ts.nsec));
  }
  return epoll_pwait_until(epfd, events_uptr, maxevents, deadline,
                           sigmask_uptr);
}

// ============ eventfd ============
static bool eventfd_has_data(void *arg) {
  eventfd_ctx_t *ctx = (eventfd_ctx_t *)arg;
  return __atomic_load_n(&ctx->counter, __ATOMIC_ACQUIRE) > 0;
}

static bool eventfd_has_space(void *arg) {
  eventfd_ctx_t *ctx = (eventfd_ctx_t *)arg;
  return __atomic_load_n(&ctx->counter, __ATOMIC_ACQUIRE) <
         0xfffffffffffffffeULL;
}

static int64_t eventfd_read_op(vfs_node_t *node, uint64_t off, size_t sz,
                               void *buf) {
  (void)off;
  if (sz < 8)
    return -EINVAL;
  eventfd_ctx_t *ctx = (eventfd_ctx_t *)node->priv;
  if (!ctx)
    return -EINVAL;

  uint64_t v;
  for (;;) {
    // Se vuelve a mirar con el cerrojo: otro lector pudo adelantarse, y en modo
    // semaforo el contador daba la vuelta a 2^64 - 1.
    unsigned long flags = spin_lock_irqsave(&ctx->lock);
    v = ctx->counter;
    if (v) {
      if (ctx->flags & EFD_SEMAPHORE)
        v = 1;
      ctx->counter -= v;
    }
    spin_unlock_irqrestore(&ctx->lock, flags);
    if (v)
      break;
    if (ctx->flags & EFD_NONBLOCK)
      return -EAGAIN;
    int rc = wait_event_interruptible(&ctx->wq, eventfd_has_data, ctx);
    if (rc < 0)
      return rc;
  }

  // buf ya viene del kernel (vfs_read_for_proc copió el chunk). No
  // hacemos copy_to_user aquí: escribimos directo al buffer de kernel.
  memcpy(buf, &v, 8);
  wake_up_all(&ctx->wq);
  return 8;
}

static int64_t eventfd_write_op(vfs_node_t *node, uint64_t off, size_t sz,
                                const void *buf) {
  (void)off;
  if (sz < 8)
    return -EINVAL;
  eventfd_ctx_t *ctx = (eventfd_ctx_t *)node->priv;
  if (!ctx)
    return -EINVAL;

  uint64_t v;
  // buf ya viene del kernel (vfs_write_for_proc copió el chunk).
  memcpy(&v, buf, 8);
  if (v == 0xffffffffffffffffULL)
    return -EINVAL;

  for (;;) {
    unsigned long flags = spin_lock_irqsave(&ctx->lock);
    uint64_t c = ctx->counter;
    if (c <= 0xfffffffffffffffeULL - v) {
      ctx->counter = c + v;
      spin_unlock_irqrestore(&ctx->lock, flags);
      break;
    }
    spin_unlock_irqrestore(&ctx->lock, flags);
    if (ctx->flags & EFD_NONBLOCK)
      return -EAGAIN;
    int rc = wait_event_interruptible(&ctx->wq, eventfd_has_space, ctx);
    if (rc < 0)
      return rc;
  }
  wake_up_all(&ctx->wq);
  return 8;
}

static int eventfd_poll_op(vfs_node_t *node, short events) {
  eventfd_ctx_t *ctx = (eventfd_ctx_t *)node->priv;
  int rev = 0;
  uint64_t c = __atomic_load_n(&ctx->counter, __ATOMIC_ACQUIRE);
  if ((events & 1) && c > 0)
    rev |= 1;
  if ((events & 4) && c < 0xfffffffffffffffeULL)
    rev |= 4;
  return rev;
}

static wait_queue_t *eventfd_poll_wq_op(vfs_node_t *node) {
  eventfd_ctx_t *ctx = (eventfd_ctx_t *)node->priv;
  return ctx ? &ctx->wq : NULL;
}

static int eventfd_close_op(vfs_node_t *node) {
  eventfd_ctx_t *ctx = (eventfd_ctx_t *)node->priv;
  if (ctx)
    kfree(ctx);
  node->priv = NULL;
  return 0;
}

// fcntl(F_SETFL): O_NONBLOCK tambien despues de crearlo.
static int eventfd_setfl_op(file_descriptor_t *f, int flags) {
  eventfd_ctx_t *ctx = (eventfd_ctx_t *)f->node->priv;
  if (flags & EFD_NONBLOCK)
    __atomic_fetch_or(&ctx->flags, EFD_NONBLOCK, __ATOMIC_RELAXED);
  else
    __atomic_fetch_and(&ctx->flags, ~EFD_NONBLOCK, __ATOMIC_RELAXED);
  return 0;
}

static vfs_ops_t eventfd_node_ops = {
    .setfl = eventfd_setfl_op,
    .read = eventfd_read_op,
    .write = eventfd_write_op,
    .poll = eventfd_poll_op,
    .poll_wq = eventfd_poll_wq_op,
    .close = eventfd_close_op,
};

static int64_t eventfd_create_internal(uint64_t initval, int flags) {
  if (flags & ~(EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC))
    return -EINVAL;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  int free_fd = -1;
  for (int i = 0; i < MAX_PROCESS_FDS; i++) {
    if (!proc->fds[i]) {
      free_fd = i;
      break;
    }
  }
  if (free_fd < 0)
    return -EMFILE;

  eventfd_ctx_t *ctx = (eventfd_ctx_t *)kzalloc(sizeof(*ctx));
  if (!ctx)
    return -ENOMEM;
  spin_init(&ctx->lock);
  wait_queue_init(&ctx->wq);
  ctx->counter = initval;
  ctx->flags = flags;

  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
  if (!n) {
    kfree(ctx);
    return -ENOMEM;
  }
  const char *nm = "anon_inode:[eventfd]";
  size_t nl = strlen(nm);
  if (nl >= sizeof(n->name))
    nl = sizeof(n->name) - 1;
  memcpy(n->name, nm, nl);
  n->name[nl] = '\0';
  n->flags = VFS_FILE;
  n->ops = &eventfd_node_ops;
  n->priv = ctx;
  n->mode = S_IFREG | 0600;
  n->ref_count = 1;

  file_descriptor_t *fd =
      (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
  if (!fd) {
    vfs_node_free(n);
    return -ENOMEM;
  }
  fd->node = n;
  fd->flags = O_RDWR;
  fd->ref_count = 1;
  mutex_init(&fd->lock);
  wait_queue_init(&fd->read_wq);
  wait_queue_init(&fd->write_wq);

  free_fd = vfs_fd_install_ref(proc, fd, (flags & EFD_CLOEXEC) ? 1 : 0);
  if (free_fd < 0) {
    vfs_node_free(n);
    kfree(fd);
    return free_fd;
  }
  return (int64_t)free_fd;
}

int64_t k_eventfd(uint64_t initval, uint64_t a2, uint64_t a3, uint64_t a4,
                  uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return eventfd_create_internal(initval, 0);
}

int64_t k_eventfd2(uint64_t initval, uint64_t flags, uint64_t a3, uint64_t a4,
                   uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  return eventfd_create_internal(initval, (int)flags);
}