// kernel/unix_socket.c
//
// AF_UNIX: STREAM / DGRAM / SEQPACKET, nombres de ruta y abstractos,
// socketpair, SO_PEERCRED, SCM_RIGHTS y SCM_CREDENTIALS.
//
// Modelo:
//   - g_lock (mutex) ordena lo que cambia quien esta unido a quien: nombres, listen,
//     connect, accept, shutdown y close. Enviar y recibir no lo tocan, salvo para
//     buscar el destino de un datagrama por su nombre.
//   - g_ql (spinlock, IRQ cortadas) protege las colas de mensajes, `peer` y los estados
//     que las acompañan. Se tiene el tiempo de encadenar un mensaje: los datos se
//     copian de y a la memoria del programa sin ningun spinlock.
//   - Un envio es UNA copia a un mensaje propio, que luego se encadena. Quien lee copia
//     de la cabeza sin sacarla (rd_mx evita que otro lector la suelte) y la descuenta
//     despues.
//   - Cada socket tiene una wait queue y un contador `gen`, que cambia antes de cada
//     aviso. Quien espera lee `gen` bajo g_ql y duerme hasta que cambie: no hay
//     despertares perdidos.
//   - `tx_full`: la cola del par se lleno con lo que enviamos. Lo pone quien envia y lo
//     quita quien lee al bajar de la mitad; solo entonces se avisa al que envia.
//   - El socket tiene cuenta de referencias: el fichero, y quien avisa o espera en el sin
//     g_ql. `dead` = el fichero ya se cerro.
//   - SCM_RIGHTS: el mensaje retiene una referencia al file_descriptor_t
//     (vfs_fd_get_ref) hasta que el receptor lo instala en su tabla.
//   - Los nombres de ruta viven solo en una tabla interna (no se crea inodo
//     en el VFS todavía): connect() busca por ruta absoluta normalizada.

#include "unix_socket.h"
#include "signal.h"
#include "heap.h"
#include "ktime.h"
#include "klog.h"
#include "mutex.h"
#include "process.h"
#include "string.h"
#include "uaccess.h"
#include "vfs.h"
#include "wait.h"
#include <stddef.h>
#include <stdint.h>

#ifndef EISCONN
#define EISCONN 106
#endif
#ifndef EDESTADDRREQ
#define EDESTADDRREQ 89
#endif
#ifndef EPROTONOSUPPORT
#define EPROTONOSUPPORT 93
#endif
#ifndef EBADF
#define EBADF 9
#endif
#ifndef ENOMEM
#define ENOMEM 12
#endif
#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef ESOCKTNOSUPPORT_U
#define ESOCKTNOSUPPORT_U 94
#endif
#ifndef ENOPROTOOPT_U
#define ENOPROTOOPT_U 92
#endif
#ifndef EDOM
#define EDOM 33
#endif
#ifndef EACCES
#define EACCES 13
#endif

#define SOCK_STREAM_T 1
#define SOCK_DGRAM_T 2
#define SOCK_SEQPACKET_T 5

#define SOCK_NONBLOCK_F 0x800
#define SOCK_CLOEXEC_F 0x80000

#define U_O_NONBLOCK 0x800

#define MSG_PEEK_F 0x2
#define MSG_TRUNC_F 0x20
#define MSG_DONTWAIT_F 0x40
#define MSG_WAITALL_F 0x100
#define MSG_CTRUNC_F 0x8
#define MSG_CMSGCLOEXEC_F 0x40000000

#define SOL_SOCKET_L 1
#define SCM_RIGHTS_T 1
#define SCM_CREDENTIALS_T 2

#define SO_REUSEADDR_O 2
#define SO_TYPE_O 3
#define SO_ERROR_O 4
#define SO_SNDBUF_O 7
#define SO_RCVBUF_O 8
#define SO_PASSCRED_O 16
#define SO_PEERCRED_O 17
#define SO_RCVTIMEO_O 20
#define SO_SNDTIMEO_O 21
#define SO_PROTOCOL_O 38
#define SO_DOMAIN_O 39
#define SO_ACCEPTCONN_O 30

#define UNIX_BUF 212992
#define UNIX_MEM (256 * 1024) // lo que ocupan en total los mensajes de un STREAM
#define UNIX_CHUNK (32768 - sizeof(umsg_t)) // trozo de un STREAM: 8 paginas justas
#define UNIX_DGRAM_MAX_Q 256
#define UNIX_MAX_FDS 64
#define UNIX_NAME_MAX 256
#define UNIX_SUN_PATH 108
#define UNIX_BACKLOG_MAX 128
#define UNIX_IOV_MAX 1024

typedef struct {
  int32_t pid;
  uint32_t uid;
  uint32_t gid;
} ucred_t;

// Un mensaje: la cabecera, el nombre del emisor (datagramas) y los datos, seguidos.
typedef struct umsg {
  struct umsg *next;
  file_descriptor_t **fds;
  int nfds;
  int from_len;
  ucred_t cred;
  uint32_t mem; // lo que ocupa
  size_t len;
  size_t off; // ya leido
  uint8_t data[];
} umsg_t;

static inline uint8_t *msg_body(umsg_t *m) { return m->data + m->from_len; }

typedef struct usock {
  int type;
  bool nonblock;
  bool connected;
  bool listening;
  bool hup;      // el par cerró o hizo shutdown(WR): EOF tras vaciar la cola
  bool gone;     // el par cerró
  bool dead;     // cerrado: solo queda quien tenga una referencia
  bool tx_full;  // no cabe mas en la cola del par (ver arriba)
  bool shut_rd;  // shutdown(RD) local
  bool shut_wr;  // shutdown(WR) local
  bool passcred;
  int refs;
  struct usock *peer;
  struct usock *dst; // DGRAM con connect() a un nombre (con referencia)

  mutex_t rd_mx;
  umsg_t *rq_head;
  umsg_t *rq_tail;
  size_t rq_bytes;
  size_t rq_mem;
  int rq_count;

  // Listener
  struct usock *acc_head;
  struct usock *acc_tail;
  struct usock *acc_next;
  int acc_count;
  int backlog;
  int conn_wait; // connect() esperando sitio en el backlog

  // Nombre propio (bind) y destino por defecto de un DGRAM connect().
  char name[UNIX_NAME_MAX];
  int name_len;
  // Clave de busqueda: el nombre abstracto tal cual, o la identidad del fichero
  // (FS + ruta dentro de el), que no cambia con binds ni espacios de montaje.
  char match[UNIX_NAME_MAX];
  int match_len;
  struct usock *bnext;
  bool registered;
  char dst_name[UNIX_NAME_MAX];
  int dst_len;

  ucred_t peercred;
  bool has_peercred;

  uint64_t rcvtimeo, sndtimeo; // ns; 0 = sin plazo
  uint32_t gen;
  wait_queue_t wq;
  // Quien espera sitio en nuestra cola sin ser nuestro par (datagramas por nombre).
  int tx_waiters;
  uint32_t txgen;
  wait_queue_t txq;
} usock_t;

static mutex_t g_lock;
static spinlock_t g_ql;
static usock_t *g_bound;
static uint32_t g_autobind;

#define LOCK() mutex_lock(&g_lock)
#define UNLOCK() mutex_unlock(&g_lock)

// ---------------------------------------------------------------------------
// Espera por generación
// ---------------------------------------------------------------------------
typedef struct {
  uint32_t *gen;
  uint32_t seen;
} waitarg_t;

static bool gen_changed(void *a) {
  waitarg_t *w = (waitarg_t *)a;
  return __atomic_load_n(w->gen, __ATOMIC_ACQUIRE) != w->seen;
}

static void notify(usock_t *u) {
  __atomic_fetch_add(&u->gen, 1, __ATOMIC_ACQ_REL);
  wake_up_all(&u->wq);
}

// Duerme hasta que `*gen` deje de ser `seen` o pase el plazo (0 = sin plazo).
static int sleep_gen(wait_queue_t *wq, uint32_t *gen, uint32_t seen,
                     uint64_t deadline) {
  waitarg_t w = {gen, seen};
  int r = wait_event_interruptible_until(wq, gen_changed, &w, deadline);
  return r < 0 ? -EINTR : r == 0 ? -EAGAIN : 0;
}

static inline usock_t *uget(usock_t *u) {
  __atomic_fetch_add(&u->refs, 1, __ATOMIC_ACQ_REL);
  return u;
}
static void uput(usock_t *u) {
  if (u && __atomic_sub_fetch(&u->refs, 1, __ATOMIC_ACQ_REL) == 0)
    kfree(u);
}

// ---------------------------------------------------------------------------
// Memoria de donde salen o a donde van los datos: trozos del programa o del kernel
// ---------------------------------------------------------------------------
struct u_iovec {
  uint64_t base;
  uint64_t len;
};
typedef struct {
  const struct u_iovec *iov;
  size_t cnt;
  size_t off; // ya usado del primero
  bool kern;
} uiter_t;

// Mueve n bytes entre `k` y el iterador, que avanza. 0 o -EFAULT.
static int iter_copy(uiter_t *it, uint8_t *k, size_t n, bool to_iter) {
  while (n) {
    if (!it->cnt)
      return -EFAULT;
    size_t c = (size_t)it->iov->len - it->off;
    if (c > n)
      c = n;
    if (c) {
      void *p = (void *)(it->iov->base + it->off);
      if (it->kern)
        memcpy(to_iter ? p : k, to_iter ? k : p, c);
      else if ((to_iter ? copy_to_user(p, k, c) : copy_from_user(k, p, c)) < 0)
        return -EFAULT;
      k += c;
      n -= c;
      it->off += c;
    }
    if (it->off == it->iov->len) {
      it->iov++;
      it->cnt--;
      it->off = 0;
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Mensajes
// ---------------------------------------------------------------------------
static void msg_free(umsg_t *m) {
  while (m) {
    umsg_t *n = m->next;
    for (int i = 0; i < m->nfds; i++)
      if (m->fds[i])
        vfs_fd_put_ref(m->fds[i]);
    if (m->fds)
      kfree(m->fds);
    kfree(m);
    m = n;
  }
}

// Las tres, con g_ql.
static void rq_push(usock_t *u, umsg_t *m) {
  m->next = NULL;
  if (u->rq_tail)
    u->rq_tail->next = m;
  else
    u->rq_head = m;
  u->rq_tail = m;
  u->rq_bytes += m->len;
  u->rq_mem += m->mem;
  u->rq_count++;
}

// Quita la cabeza (el llamante descuenta los bytes).
static umsg_t *rq_pop(usock_t *u) {
  umsg_t *m = u->rq_head;
  u->rq_head = m->next;
  if (!u->rq_head)
    u->rq_tail = NULL;
  m->next = NULL;
  u->rq_mem -= m->mem;
  u->rq_count--;
  return m;
}

static umsg_t *rq_take_all(usock_t *u) {
  umsg_t *m = u->rq_head;
  u->rq_head = u->rq_tail = NULL;
  u->rq_bytes = u->rq_mem = 0;
  u->rq_count = 0;
  return m;
}

// ¿Cabe en la cola de `p` otro mensaje de `len`? Un STREAM puede pasarse en un trozo.
static bool rq_room(const usock_t *p, size_t len) {
  if (p->type == SOCK_STREAM_T)
    return p->rq_bytes < UNIX_BUF && p->rq_mem < UNIX_MEM;
  if (p->rq_count >= UNIX_DGRAM_MAX_Q)
    return false;
  return p->type == SOCK_DGRAM_T || p->rq_bytes == 0 ||
         p->rq_bytes + len <= UNIX_BUF;
}
static bool rq_low(const usock_t *p) {
  return p->rq_bytes <= UNIX_BUF / 2 && p->rq_mem <= UNIX_MEM / 2 &&
         p->rq_count <= UNIX_DGRAM_MAX_Q / 2;
}

// ---------------------------------------------------------------------------
// Tabla de nombres
// ---------------------------------------------------------------------------
// La clave con la que se busca el socket de `key` (ver usock.match).
static int match_key(const char *key, int klen, char *out) {
  if (klen > 0 && key[0] == '/' && klen < UNIX_NAME_MAX) {
    char path[UNIX_NAME_MAX + 1];
    memcpy(path, key, (size_t)klen);
    path[klen] = '\0';
    if (vfs_canon_path(path, out, UNIX_NAME_MAX) == 0)
      return (int)strlen(out);
  }
  memcpy(out, key, (size_t)klen);
  return klen;
}

static usock_t *find_bound(const char *key, int klen) {
  char want[UNIX_NAME_MAX];
  int len = match_key(key, klen, want);
  key = want;
  for (usock_t *u = g_bound; u; u = u->bnext)
    if (u->match_len == len && memcmp(u->match, key, (size_t)len) == 0)
      return u;
  return NULL;
}

static void unregister_name(usock_t *u) {
  if (!u->registered)
    return;
  usock_t **pp = &g_bound;
  while (*pp) {
    if (*pp == u) {
      *pp = u->bnext;
      break;
    }
    pp = &(*pp)->bnext;
  }
  u->registered = false;
  u->bnext = NULL;
}

// El nombre de ruta de un socket vive en el VFS como un inodo S_IFSOCK (como
// en Linux: persiste al cerrar el socket y se quita con unlink). Un socket cuyo
// fichero ya no existe sigue vivo pero es inalcanzable.
static bool path_inode_is_sock(const char *key, int klen) {
  char path[UNIX_NAME_MAX + 1];
  if (klen <= 0 || klen > UNIX_NAME_MAX)
    return false;
  memcpy(path, key, (size_t)klen);
  path[klen] = '\0'; // las claves no llevan NUL final
  vfs_node_t *n = vfs_lookup(path);
  if (!n)
    return false;
  bool ok = (n->mode & S_IFMT) == S_IFSOCK;
  vfs_node_free(n);
  return ok;
}

static void cred_of(process_t *proc, ucred_t *c) {
  c->pid = (int32_t)proc->pid;
  c->uid = proc->euid;
  c->gid = proc->egid;
}

// ---------------------------------------------------------------------------
// Ciclo de vida
// ---------------------------------------------------------------------------
static usock_t *unix_new(int type) {
  usock_t *u = (usock_t *)kzalloc(sizeof(*u));
  if (!u)
    return NULL;
  u->type = type;
  u->refs = 1;
  mutex_init(&u->rd_mx);
  wait_queue_init(&u->wq);
  wait_queue_init(&u->txq);
  return u;
}

// Con g_lock: rompe el enlace de `u` con su par y lo da por cerrado. Deja en *garbage
// sus mensajes, para soltarlos sin cerrojos.
static void unix_kill(usock_t *u, umsg_t **garbage) {
  unsigned long fl = spin_lock_irqsave(&g_ql);
  usock_t *p = u->peer;
  if (p) {
    p->peer = NULL;
    p->gone = true;
    p->hup = true;
    u->peer = NULL;
    uget(p);
  }
  u->dead = true;
  *garbage = rq_take_all(u);
  spin_unlock_irqrestore(&g_ql, fl);
  if (p) {
    notify(p);
    uput(p);
  }
}

static void unix_release(usock_t *u) {
  umsg_t *garbage = NULL;

  LOCK();
  unregister_name(u);
  unix_kill(u, &garbage);
  usock_t *kids = u->acc_head; // conectados y nunca aceptados
  u->acc_head = u->acc_tail = NULL;
  u->acc_count = 0;
  u->listening = false;
  UNLOCK();
  // connect() esperando sitio en el backlog y datagramas esperando sitio en la cola.
  notify(u);
  __atomic_fetch_add(&u->txgen, 1, __ATOMIC_ACQ_REL);
  wake_up_all(&u->txq);

  // Fuera del lock: soltar un fd puede cerrar otro socket (reentra en g_lock).
  msg_free(garbage);
  while (kids) {
    usock_t *c = kids;
    kids = c->acc_next;
    LOCK();
    unix_kill(c, &garbage);
    UNLOCK();
    msg_free(garbage);
    uput(c);
  }
  uput(u->dst);
  u->dst = NULL;
  uput(u);
}

// ---------------------------------------------------------------------------
// Nodo VFS
// ---------------------------------------------------------------------------
typedef struct rxinfo {
  file_descriptor_t **fds;
  int nfds;
  ucred_t cred;
  char *from; // de quien llama (UNIX_NAME_MAX), o NULL si no le interesa
  int from_len;
  size_t full_len; // longitud real del datagrama (para MSG_TRUNC)
  bool trunc;
} rxinfo_t;

static int64_t core_send(usock_t *u, bool nonblock, uiter_t *it, size_t len,
                         const char *dkey, int dklen, file_descriptor_t **fds,
                         int nfds, process_t *proc);
static int64_t core_recv(usock_t *u, bool nonblock, int flags, uiter_t *it,
                         size_t want, rxinfo_t *ri);

static void rx_drop(rxinfo_t *ri) {
  for (int i = 0; i < ri->nfds; i++)
    if (ri->fds[i])
      vfs_fd_put_ref(ri->fds[i]);
  if (ri->fds)
    kfree(ri->fds);
  ri->fds = NULL;
  ri->nfds = 0;
}

static int64_t rw_common(usock_t *u, bool nb, uiter_t *it, size_t n, bool write) {
  if (!u)
    return -EBADF;
  if (write) {
    int64_t r = core_send(u, nb, it, n, NULL, 0, NULL, 0, process_current());
    if (r == -EPIPE)
      signal_raise_sigpipe(); // write() en un socket sin par: como Linux
    return r;
  }
  if (n == 0)
    return 0; // read() de 0 bytes no espera; recv() si, como en Linux
  rxinfo_t ri = {0};
  int64_t r = core_recv(u, nb, 0, it, n, &ri);
  rx_drop(&ri);
  return r;
}

// Con un buffer del kernel (sendfile, splice).
static int64_t uv_read(vfs_node_t *node, uint64_t off, size_t size,
                       void *buf) {
  (void)off;
  usock_t *u = (usock_t *)node->priv;
  struct u_iovec v = {(uint64_t)buf, size};
  uiter_t it = {&v, 1, 0, true};
  return rw_common(u, u && u->nonblock, &it, size, false);
}

static int64_t uv_write(vfs_node_t *node, uint64_t off, size_t size,
                        const void *buf) {
  (void)off;
  usock_t *u = (usock_t *)node->priv;
  struct u_iovec v = {(uint64_t)buf, size};
  uiter_t it = {&v, 1, 0, true};
  return rw_common(u, u && u->nonblock, &it, size, true);
}

// read() y write(): directos a la memoria del programa. El VFS no coge cerrojos.
static int64_t uv_read_fd(file_descriptor_t *f, void *ubuf, size_t n,
                          uint64_t *pos) {
  (void)pos;
  usock_t *u = (usock_t *)f->node->priv;
  struct u_iovec v = {(uint64_t)ubuf, n};
  uiter_t it = {&v, 1, 0, false};
  return rw_common(u, u && (u->nonblock || (f->flags & U_O_NONBLOCK)), &it, n,
                   false);
}

static int64_t uv_write_fd(file_descriptor_t *f, const void *ubuf, size_t n,
                           uint64_t *pos) {
  (void)pos;
  usock_t *u = (usock_t *)f->node->priv;
  struct u_iovec v = {(uint64_t)ubuf, n};
  uiter_t it = {&v, 1, 0, false};
  return rw_common(u, u && (u->nonblock || (f->flags & U_O_NONBLOCK)), &it, n,
                   true);
}

static int uv_close(vfs_node_t *node) {
  usock_t *u = (usock_t *)node->priv;
  if (u) {
    node->priv = NULL;
    unix_release(u);
  }
  return 0;
}

// Lectura sin lock: el poll puede llamarse con spinlocks cogidos.
static int uv_poll(vfs_node_t *node, short events) {
  usock_t *u = (usock_t *)node->priv;
  if (!u)
    return 0;
  int rev = 0;
  bool hup = __atomic_load_n(&u->hup, __ATOMIC_ACQUIRE);
  bool rd = __atomic_load_n(&u->rq_head, __ATOMIC_ACQUIRE) != NULL ||
            __atomic_load_n(&u->acc_head, __ATOMIC_ACQUIRE) != NULL ||
            hup || u->shut_rd;
  if ((events & 1) && rd)
    rev |= 1; // POLLIN
  bool gone = u->gone || (hup && u->shut_wr);
  if ((events & 4) &&
      (hup || u->shut_wr ||
       ((u->type == SOCK_DGRAM_T || u->connected) &&
        !__atomic_load_n(&u->tx_full, __ATOMIC_ACQUIRE))))
    rev |= 4; // POLLOUT
  if (hup && u->connected)
    rev |= 0x2000 | (gone ? 0x10 : 0); // POLLRDHUP, POLLHUP
  return rev;
}

static wait_queue_t *uv_poll_wq(vfs_node_t *node) {
  usock_t *u = (usock_t *)node->priv;
  return u ? &u->wq : NULL;
}

static int64_t uv_ioctl(vfs_node_t *node, unsigned long req, uint64_t arg) {
  usock_t *u = (usock_t *)node->priv;
  if (!u)
    return -EBADF;
  if (req == 0x541B) { // FIONREAD
    unsigned long fl = spin_lock_irqsave(&g_ql);
    int n = (int)u->rq_bytes;
    if (u->type != SOCK_STREAM_T)
      n = u->rq_head ? (int)u->rq_head->len : 0;
    spin_unlock_irqrestore(&g_ql, fl);
    if (!access_ok((void *)arg, 4) || copy_to_user((void *)arg, &n, 4) < 0)
      return -EFAULT;
    return 0;
  }
  return -ENOTTY;
}

static vfs_ops_t unix_ops = {
    .read = uv_read,
    .write = uv_write,
    .close = uv_close,
    .poll = uv_poll,
    .poll_wq = uv_poll_wq,
    .ioctl = uv_ioctl,
    .read_fd = uv_read_fd,
    .write_fd = uv_write_fd,
};

bool unix_node_is(const vfs_node_t *n) { return n && n->ops == &unix_ops; }

bool unix_node_is_msg(const vfs_node_t *n) {
  return n && n->ops == &unix_ops && n->priv &&
         ((const usock_t *)n->priv)->type != SOCK_STREAM_T;
}

// Envuelve u en un fd nuevo. En error libera u.
static int64_t unix_wrap(process_t *proc, usock_t *u, bool cloexec) {
  vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(*node));
  if (!node) {
    unix_release(u);
    return -ENOMEM;
  }
  const char *nm = "socket:[unix]";
  size_t nl = strlen(nm);
  if (nl >= sizeof(node->name))
    nl = sizeof(node->name) - 1;
  memcpy(node->name, nm, nl);
  node->name[nl] = '\0';
  node->flags = VFS_FILE;
  node->ops = &unix_ops;
  node->priv = u;
  node->mode = S_IFSOCK | 0777;
  node->ref_count = 1;

  file_descriptor_t *fd = (file_descriptor_t *)kzalloc(sizeof(*fd));
  if (!fd) {
    kfree(node);
    unix_release(u);
    return -ENOMEM;
  }
  fd->node = node;
  fd->flags = O_RDWR | (u->nonblock ? U_O_NONBLOCK : 0);
  fd->ref_count = 1;
  mutex_init(&fd->lock);
  wait_queue_init(&fd->read_wq);
  wait_queue_init(&fd->write_wq);

  int r = vfs_fd_install_ref(proc, fd, cloexec);
  if (r < 0) {
    vfs_node_free(node); // cierra -> unix_release
    kfree(fd);
    return r;
  }
  return r;
}

// Obtiene el socket de un fd con una referencia al fd (hay que soltarla).
static usock_t *get_unix(process_t *proc, int fd, file_descriptor_t **fout) {
  file_descriptor_t *f = vfs_fd_get_ref(proc, fd);
  if (!f)
    return NULL;
  if (!f->node || f->node->ops != &unix_ops || !f->node->priv) {
    vfs_fd_put_ref(f);
    return NULL;
  }
  *fout = f;
  return (usock_t *)f->node->priv;
}

bool unix_fd_is_socket(process_t *proc, int fd) {
  if (!proc || fd < 0 || fd >= MAX_PROCESS_FDS)
    return false;
  file_descriptor_t *f = proc->fds[fd];
  return f && f->node && f->node->ops == &unix_ops;
}

static bool is_nonblock(usock_t *u, file_descriptor_t *f, uint64_t flags) {
  return u->nonblock || (f->flags & U_O_NONBLOCK) ||
         (flags & MSG_DONTWAIT_F);
}

// ---------------------------------------------------------------------------
// Direcciones
// ---------------------------------------------------------------------------
// Devuelve 0 con key/keylen; keylen==0 => autobind (solo family). Errno si no.
static int parse_addr(process_t *proc, uint64_t uaddr, uint64_t addrlen,
                      char *key, int *keylen) {
  if (addrlen < 2 || addrlen > sizeof(uint16_t) + UNIX_SUN_PATH + 8)
    return -EINVAL;
  uint8_t raw[2 + UNIX_SUN_PATH + 8];
  if (!access_ok((void *)uaddr, addrlen) ||
      copy_from_user(raw, (void *)uaddr, addrlen) < 0)
    return -EFAULT;
  if ((raw[0] | (raw[1] << 8)) != AF_UNIX_FAMILY)
    return -EAFNOSUPPORT;
  size_t n = addrlen - 2;
  if (n > UNIX_SUN_PATH)
    n = UNIX_SUN_PATH;
  if (n == 0) {
    *keylen = 0;
    return 0;
  }
  const uint8_t *p = raw + 2;
  if (p[0] == 0) { // abstracto: nombre exacto, incluido el NUL inicial
    memcpy(key, p, n);
    *keylen = (int)n;
    return 0;
  }
  char path[UNIX_SUN_PATH + 1];
  size_t pl = 0;
  while (pl < n && p[pl])
    pl++;
  memcpy(path, p, pl);
  path[pl] = '\0';
  char abs[UNIX_NAME_MAX];
  char cwd[VFS_PATH_MAX];
  if (proc)
    process_fs_snapshot(proc, cwd, sizeof(cwd), NULL, 0);
  else
    strcpy(cwd, "/");
  int rc = vfs_resolve_path(cwd, path, abs, sizeof(abs));
  if (rc < 0)
    return rc;
  size_t al = strlen(abs);
  memcpy(key, abs, al);
  *keylen = (int)al;
  return 0;
}

// Escribe sockaddr_un (family + nombre) y el addrlen real.
static void put_addr(uint64_t uaddr, uint64_t addrlen_ptr, const char *name,
                     int name_len) {
  if (!uaddr || !addrlen_ptr)
    return;
  uint32_t ulen = 0;
  if (!access_ok((void *)addrlen_ptr, 4) ||
      copy_from_user(&ulen, (void *)addrlen_ptr, 4) < 0)
    return;
  uint8_t out[2 + UNIX_NAME_MAX + 1];
  memset(out, 0, sizeof(out));
  out[0] = AF_UNIX_FAMILY;
  size_t total = 2;
  if (name_len > 0) {
    memcpy(out + 2, name, (size_t)name_len);
    total = 2 + (size_t)name_len + (name[0] == '/' ? 1 : 0);
  }
  size_t ncopy = total < ulen ? total : ulen;
  if (ncopy && access_ok((void *)uaddr, ncopy))
    (void)copy_to_user((void *)uaddr, out, ncopy);
  uint32_t real = (uint32_t)total;
  (void)copy_to_user((void *)addrlen_ptr, &real, 4);
}

// ---------------------------------------------------------------------------
// Envío / recepción (sobre buffers del kernel)
// ---------------------------------------------------------------------------
// Con g_ql: el destino de lo que envia `u`, con una referencia. `named` = el ya buscado
// por nombre, o NULL.
static int tx_target(usock_t *u, usock_t *named, usock_t **out) {
  usock_t *p;
  if (u->shut_wr)
    return -EPIPE;
  if (u->type == SOCK_DGRAM_T) {
    p = named ? named : u->peer ? u->peer : u->dst;
    if (!p)
      return u->connected ? -ECONNREFUSED : -EDESTADDRREQ;
    if (p->dead)
      return -ECONNREFUSED;
  } else {
    p = u->peer;
    if (!p)
      return u->connected ? -EPIPE : -ENOTCONN;
  }
  if (p->shut_rd)
    return -EPIPE;
  *out = uget(p);
  return 0;
}

// Encadena `m` en la cola del destino, esperando si no cabe. Si falla, `m` sigue siendo
// de quien llama.
static int tx_push(usock_t *u, usock_t *named, umsg_t *m, bool nonblock,
                   uint64_t deadline) {
  for (;;) {
    usock_t *p = NULL;
    unsigned long fl = spin_lock_irqsave(&g_ql);
    int rc = tx_target(u, named, &p);
    if (rc < 0) {
      spin_unlock_irqrestore(&g_ql, fl);
      return rc;
    }
    bool ours = p == u->peer;
    if (rq_room(p, m->len)) {
      rq_push(p, m);
      if (ours && !rq_room(p, 1))
        __atomic_store_n(&u->tx_full, true, __ATOMIC_RELEASE);
      spin_unlock_irqrestore(&g_ql, fl);
      notify(p);
      uput(p);
      return 0;
    }
    if (ours)
      __atomic_store_n(&u->tx_full, true, __ATOMIC_RELEASE);
    else if (!nonblock)
      p->tx_waiters++;
    uint32_t gen = __atomic_load_n(&u->gen, __ATOMIC_ACQUIRE);
    uint32_t txgen = __atomic_load_n(&p->txgen, __ATOMIC_ACQUIRE);
    spin_unlock_irqrestore(&g_ql, fl);
    if (nonblock)
      rc = -EAGAIN;
    else if (ours)
      rc = sleep_gen(&u->wq, &u->gen, gen, deadline);
    else
      rc = sleep_gen(&p->txq, &p->txgen, txgen, deadline);
    if (!ours && !nonblock) {
      fl = spin_lock_irqsave(&g_ql);
      p->tx_waiters--;
      spin_unlock_irqrestore(&g_ql, fl);
    }
    uput(p);
    if (rc < 0)
      return rc;
  }
}

static uint64_t deadline_of(uint64_t timeo) {
  return timeo ? ktime_ns() + timeo : 0;
}

// Si devuelve >= 0 los fds pasan a ser del mensaje; si < 0 siguen siendo del
// llamante (que debe soltarlos).
static int64_t core_send(usock_t *u, bool nonblock, uiter_t *it, size_t len,
                         const char *dkey, int dklen, file_descriptor_t **fds,
                         int nfds, process_t *proc) {
  bool stream = u->type == SOCK_STREAM_T;
  if (stream && len == 0)
    return 0;
  if (!stream && len > UNIX_BUF)
    return -EMSGSIZE;

  usock_t *named = NULL;
  if (dkey && dklen > 0) {
    LOCK();
    named = find_bound(dkey, dklen);
    if (named && named->type == SOCK_DGRAM_T)
      uget(named);
    else
      named = NULL;
    UNLOCK();
    if (!named)
      return -ECONNREFUSED;
  }

  uint64_t deadline = nonblock ? 0 : deadline_of(u->sndtimeo);
  int from_len = u->type == SOCK_DGRAM_T ? u->name_len : 0;
  size_t sent = 0;
  int64_t rc = 0;
  do {
    size_t n = len - sent;
    if (stream && n > UNIX_CHUNK)
      n = UNIX_CHUNK;
    size_t mem = sizeof(umsg_t) + (size_t)from_len + n;
    umsg_t *m = (umsg_t *)kmalloc_dirty(mem);
    if (!m && stream && n > 2048 - sizeof(umsg_t)) { // memoria a trozos
      n = 2048 - sizeof(umsg_t);
      mem = sizeof(umsg_t) + n;
      m = (umsg_t *)kmalloc_dirty(mem);
    }
    if (!m) {
      rc = -ENOMEM;
      break;
    }
    m->next = NULL;
    m->fds = NULL;
    m->nfds = 0;
    m->from_len = from_len;
    m->mem = (uint32_t)mem;
    m->len = n;
    m->off = 0;
    memset(&m->cred, 0, sizeof(m->cred));
    if (proc)
      cred_of(proc, &m->cred);
    memcpy(m->data, u->name, (size_t)from_len);
    rc = iter_copy(it, msg_body(m), n, false);
    if (rc == 0) {
      if (!sent) { // los fds van con los primeros datos
        m->fds = fds;
        m->nfds = nfds;
      }
      rc = tx_push(u, named, m, nonblock, deadline);
    }
    if (rc < 0) {
      m->fds = NULL;
      m->nfds = 0;
      msg_free(m);
      break;
    }
    sent += n;
  } while (sent < len);
  uput(named);
  return sent ? (int64_t)sent : rc;
}

// Con g_ql, tras sacar algo de la cola de `u`: a quien avisar de que hay sitio.
typedef struct {
  usock_t *peer;
  bool txq;
} room_t;
static room_t rx_room(usock_t *u) {
  room_t r = {NULL, false};
  if (u->peer && u->peer->tx_full && rq_low(u)) {
    __atomic_store_n(&u->peer->tx_full, false, __ATOMIC_RELEASE);
    r.peer = uget(u->peer);
  }
  if (u->tx_waiters && rq_room(u, 1)) {
    __atomic_fetch_add(&u->txgen, 1, __ATOMIC_ACQ_REL);
    r.txq = true;
  }
  return r;
}
static void room_notify(usock_t *u, room_t r) {
  if (r.peer) {
    notify(r.peer);
    uput(r.peer);
  }
  if (r.txq)
    wake_up_all(&u->txq);
}

static void rx_take_fds(rxinfo_t *ri, umsg_t *m) {
  if (m->nfds > 0 && !ri->fds) {
    ri->fds = m->fds;
    ri->nfds = m->nfds;
    m->fds = NULL;
    m->nfds = 0;
  }
}

// Espera a que haya algo en la cola. Entra y sale con rd_mx, que suelta al dormir.
// 1 = hay, 0 = fin de flujo, < 0 error.
static int rx_wait(usock_t *u, bool nonblock, uint64_t deadline) {
  for (;;) {
    int rc = 1;
    unsigned long fl = spin_lock_irqsave(&g_ql);
    uint32_t gen = __atomic_load_n(&u->gen, __ATOMIC_ACQUIRE);
    if (!u->rq_head) {
      if (u->type != SOCK_DGRAM_T && !u->connected && !u->hup)
        rc = -ENOTCONN;
      else if (u->hup || u->shut_rd)
        rc = 0;
      else
        rc = -EAGAIN;
    }
    spin_unlock_irqrestore(&g_ql, fl);
    if (rc != -EAGAIN || nonblock)
      return rc;
    mutex_unlock(&u->rd_mx);
    rc = sleep_gen(&u->wq, &u->gen, gen, deadline);
    mutex_lock(&u->rd_mx);
    if (rc < 0)
      return rc;
  }
}

// Datagrama o paquete: un mensaje entero; lo que no cabe se pierde.
static int64_t recv_msg(usock_t *u, bool peek, uiter_t *it, size_t want,
                        rxinfo_t *ri) {
  unsigned long fl = spin_lock_irqsave(&g_ql);
  umsg_t *m = u->rq_head;
  room_t room = {NULL, false};
  if (!peek) {
    rq_pop(u);
    u->rq_bytes -= m->len;
    room = rx_room(u);
  }
  spin_unlock_irqrestore(&g_ql, fl);
  room_notify(u, room);

  size_t n = m->len < want ? m->len : want;
  int rc = iter_copy(it, msg_body(m), n, true);
  ri->cred = m->cred;
  ri->from_len = m->from_len;
  if (ri->from)
    memcpy(ri->from, m->data, (size_t)m->from_len);
  ri->full_len = m->len;
  ri->trunc = n < m->len;
  if (!peek) {
    rx_take_fds(ri, m);
    msg_free(m);
  }
  return rc < 0 ? rc : (int64_t)n;
}

static int64_t core_recv(usock_t *u, bool nonblock, int flags, uiter_t *it,
                         size_t want, rxinfo_t *ri) {
  bool peek = (flags & MSG_PEEK_F) != 0;
  bool all = (flags & MSG_WAITALL_F) && !peek;
  bool stream = u->type == SOCK_STREAM_T;
  uint64_t deadline = nonblock ? 0 : deadline_of(u->rcvtimeo);

  mutex_lock(&u->rd_mx);
  int64_t rc = rx_wait(u, nonblock, deadline);
  if (rc <= 0) {
    mutex_unlock(&u->rd_mx);
    return rc;
  }
  if (!stream) {
    rc = recv_msg(u, peek, it, want, ri);
    mutex_unlock(&u->rd_mx);
    return rc;
  }

  size_t got = 0;
  umsg_t *m = __atomic_load_n(&u->rq_head, __ATOMIC_ACQUIRE);
  for (;;) {
    if (!m) {
      if (!all || rx_wait(u, nonblock, deadline) <= 0)
        break;
      m = __atomic_load_n(&u->rq_head, __ATOMIC_ACQUIRE);
    }
    if (!got)
      ri->cred = m->cred;
    else if (u->passcred && memcmp(&ri->cred, &m->cred, sizeof(m->cred)) != 0)
      break; // de otro emisor: en la siguiente lectura
    // Nadie mas saca mensajes (rd_mx), y los que llegan se ponen detras.
    size_t n = m->len - m->off;
    if (n > want - got)
      n = want - got;
    rc = iter_copy(it, msg_body(m) + m->off, n, true);
    if (rc < 0)
      break;
    got += n;
    bool had_fds = m->nfds > 0;
    umsg_t *done = NULL, *next;
    room_t room = {NULL, false};
    unsigned long fl = spin_lock_irqsave(&g_ql);
    if (peek) {
      next = m->next;
    } else {
      rx_take_fds(ri, m);
      m->off += n;
      u->rq_bytes -= n;
      if (m->off == m->len)
        done = rq_pop(u);
      next = u->rq_head;
      room = rx_room(u);
    }
    spin_unlock_irqrestore(&g_ql, fl);
    room_notify(u, room);
    msg_free(done);
    m = next;
    if (had_fds || got == want)
      break; // como Linux: lo que trae fds cierra la lectura
  }
  mutex_unlock(&u->rd_mx);
  return got ? (int64_t)got : rc;
}

// ---------------------------------------------------------------------------
// iovec / msghdr
// ---------------------------------------------------------------------------
struct u_msghdr {
  uint64_t msg_name;
  uint32_t msg_namelen;
  uint32_t _pad0;
  uint64_t msg_iov;
  uint64_t msg_iovlen;
  uint64_t msg_control;
  uint64_t msg_controllen;
  uint32_t msg_flags;
  uint32_t _pad1;
};

#define UNIX_FAST_IOV 8

// Trae los trozos de un msghdr a `fast` o, si no caben, al heap. *out queda a NULL si
// falla.
static int load_iov(uint64_t uiov, uint64_t cnt, struct u_iovec *fast,
                    struct u_iovec **out, size_t *total) {
  *out = NULL;
  *total = 0;
  if (cnt > UNIX_IOV_MAX)
    return -EMSGSIZE;
  size_t sz = (size_t)cnt * sizeof(*fast);
  struct u_iovec *iov =
      cnt <= UNIX_FAST_IOV ? fast : (struct u_iovec *)kmalloc_dirty(sz);
  if (!iov)
    return -ENOMEM;
  int rc = cnt && copy_from_user(iov, (void *)uiov, sz) < 0 ? -EFAULT : 0;
  for (size_t i = 0; rc == 0 && i < cnt; i++) {
    if (iov[i].len > 0x7ffff000ULL - *total)
      rc = -EINVAL;
    else if (iov[i].len && !access_ok((void *)iov[i].base, (size_t)iov[i].len))
      rc = -EFAULT;
    *total += (size_t)iov[i].len;
  }
  if (rc < 0) {
    if (iov != fast)
      kfree(iov);
    return rc;
  }
  *out = iov;
  return 0;
}
static void drop_iov(struct u_iovec *iov, const struct u_iovec *fast) {
  if (iov && iov != fast)
    kfree(iov);
}

#define CMSG_HDR 16
#define CMSG_ALIGN8(x) (((x) + 7) & ~(size_t)7)

// Procesa el buffer de control del emisor. Devuelve fds retenidos (ref) en
// *fds_out / *nfds_out. 0 o errno.
static int parse_control(process_t *proc, const struct u_msghdr *mh,
                         file_descriptor_t ***fds_out, int *nfds_out) {
  *fds_out = NULL;
  *nfds_out = 0;
  if (!mh->msg_control || mh->msg_controllen < CMSG_HDR)
    return 0;
  size_t clen = (size_t)mh->msg_controllen;
  if (clen > 4096)
    return -ENOBUFS;
  uint8_t *cb = (uint8_t *)kmalloc(clen);
  if (!cb)
    return -ENOMEM;
  if (!access_ok((void *)mh->msg_control, clen) ||
      copy_from_user(cb, (void *)mh->msg_control, clen) < 0) {
    kfree(cb);
    return -EFAULT;
  }
  file_descriptor_t **fds = NULL;
  int nfds = 0;
  size_t off = 0;
  int rc = 0;
  while (off + CMSG_HDR <= clen) {
    uint64_t l = *(uint64_t *)(cb + off);
    int32_t level = *(int32_t *)(cb + off + 8);
    int32_t type = *(int32_t *)(cb + off + 12);
    if (l < CMSG_HDR || off + l > clen) {
      rc = -EINVAL;
      break;
    }
    if (level == SOL_SOCKET_L && type == SCM_RIGHTS_T) {
      int n = (int)((l - CMSG_HDR) / 4);
      if (nfds + n > UNIX_MAX_FDS) {
        rc = -EINVAL;
        break;
      }
      if (!fds) {
        fds = (file_descriptor_t **)kzalloc(UNIX_MAX_FDS * sizeof(*fds));
        if (!fds) {
          rc = -ENOMEM;
          break;
        }
      }
      for (int i = 0; i < n; i++) {
        int32_t fd = *(int32_t *)(cb + off + CMSG_HDR + (size_t)i * 4);
        file_descriptor_t *f = vfs_fd_get_ref(proc, fd);
        if (!f) {
          rc = -EBADF;
          break;
        }
        fds[nfds++] = f;
      }
      if (rc)
        break;
    }
    // SCM_CREDENTIALS: las credenciales siempre son las reales del emisor.
    off += CMSG_ALIGN8(l);
  }
  kfree(cb);
  if (rc) {
    for (int i = 0; i < nfds; i++)
      vfs_fd_put_ref(fds[i]);
    if (fds)
      kfree(fds);
    return rc;
  }
  if (nfds == 0 && fds) {
    kfree(fds);
    fds = NULL;
  }
  *fds_out = fds;
  *nfds_out = nfds;
  return 0;
}

static void release_fds(file_descriptor_t **fds, int nfds) {
  for (int i = 0; i < nfds; i++)
    vfs_fd_put_ref(fds[i]);
  if (fds)
    kfree(fds);
}

// ---------------------------------------------------------------------------
// Syscalls
// ---------------------------------------------------------------------------
int64_t unix_sys_socket(process_t *proc, uint64_t type, uint64_t proto) {
  if (proto != 0)
    return -EPROTONOSUPPORT;
  int base = (int)(type & 0xF);
  if (base != SOCK_STREAM_T && base != SOCK_DGRAM_T &&
      base != SOCK_SEQPACKET_T)
    return -ESOCKTNOSUPPORT_U;
  usock_t *u = unix_new(base);
  if (!u)
    return -ENOMEM;
  u->nonblock = (type & SOCK_NONBLOCK_F) != 0;
  return unix_wrap(proc, u, (type & SOCK_CLOEXEC_F) != 0);
}

int64_t unix_sys_socketpair(process_t *proc, uint64_t type, uint64_t proto,
                            uint64_t sv_uptr) {
  if (proto != 0)
    return -EPROTONOSUPPORT;
  int base = (int)(type & 0xF);
  if (base != SOCK_STREAM_T && base != SOCK_DGRAM_T &&
      base != SOCK_SEQPACKET_T)
    return -ESOCKTNOSUPPORT_U;
  if (!access_ok((void *)sv_uptr, 8))
    return -EFAULT;
  usock_t *a = unix_new(base);
  usock_t *b = unix_new(base);
  if (!a || !b) {
    uput(a);
    uput(b);
    return -ENOMEM;
  }
  a->nonblock = b->nonblock = (type & SOCK_NONBLOCK_F) != 0;
  a->connected = b->connected = true;
  a->peer = b;
  b->peer = a;
  cred_of(proc, &a->peercred);
  b->peercred = a->peercred;
  a->has_peercred = b->has_peercred = true;

  bool cx = (type & SOCK_CLOEXEC_F) != 0;
  int64_t fa = unix_wrap(proc, a, cx);
  if (fa < 0) {
    // a ya se liberó (con b como par: unix_release lo desenlaza).
    unix_release(b);
    return fa;
  }
  int64_t fb = unix_wrap(proc, b, cx);
  if (fb < 0) {
    vfs_close_for_proc(proc, (int)fa);
    return fb;
  }
  int sv[2] = {(int)fa, (int)fb};
  if (copy_to_user((void *)sv_uptr, sv, sizeof(sv)) < 0) {
    vfs_close_for_proc(proc, (int)fa);
    vfs_close_for_proc(proc, (int)fb);
    return -EFAULT;
  }
  return 0;
}

int64_t unix_sys_bind(process_t *proc, int fd, uint64_t addr,
                      uint64_t addrlen) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  char key[UNIX_NAME_MAX];
  int klen = 0;
  int64_t rc = parse_addr(proc, addr, addrlen, key, &klen);
  if (rc < 0) {
    vfs_fd_put_ref(f);
    return rc;
  }
  LOCK();
  if (u->registered) {
    rc = -EINVAL;
  } else if (klen == 0) {
    // autobind: nombre abstracto "\0xxxxx"
    for (int tries = 0; tries < 0x100000; tries++) {
      uint32_t id = (g_autobind++) & 0xFFFFF;
      key[0] = 0;
      for (int i = 0; i < 5; i++)
        key[1 + i] = "0123456789abcdef"[(id >> (16 - 4 * i)) & 0xF];
      klen = 6;
      if (!find_bound(key, klen))
        break;
    }
    memcpy(u->name, key, (size_t)klen);
    u->name_len = klen;
    u->match_len = match_key(key, klen, u->match);
    u->bnext = g_bound;
    g_bound = u;
    u->registered = true;
    rc = 0;
  } else if (key[0] == '/' && find_bound(key, klen) &&
             !path_inode_is_sock(key, klen)) {
    // Nombre retenido por un socket cuyo fichero fue borrado: se libera.
    unregister_name(find_bound(key, klen));
    goto bind_new;
  } else if (find_bound(key, klen)) {
    rc = -EADDRINUSE;
  } else {
bind_new:
    if (key[0] == '/') {
      // Inodo S_IFSOCK en el VFS. Si el FS no admite mknod (initrd de solo
      // lectura...) el nombre solo existe en la tabla interna.
      char kpath[UNIX_NAME_MAX + 1];
      memcpy(kpath, key, (size_t)klen);
      kpath[klen] = '\0';
      int mrc = vfs_mknod_raw(kpath, S_IFSOCK | 0777, 0);
      if (mrc == -EEXIST) {
        rc = -EADDRINUSE;
        goto bind_done;
      }
    }
    memcpy(u->name, key, (size_t)klen);
    u->name_len = klen;
    u->match_len = match_key(key, klen, u->match);
    u->bnext = g_bound;
    g_bound = u;
    u->registered = true;
    rc = 0;
  }
bind_done:
  UNLOCK();
  vfs_fd_put_ref(f);
  return rc;
}

int64_t unix_sys_listen(process_t *proc, int fd, int backlog) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  int64_t rc = 0;
  LOCK();
  if (u->type == SOCK_DGRAM_T)
    rc = -EOPNOTSUPP;
  else if (u->connected)
    rc = -EINVAL;
  else if (!u->registered)
    rc = -EINVAL; // Linux autobinds; los clientes reales siempre hacen bind
  else {
    if (backlog < 1)
      backlog = 1;
    if (backlog > UNIX_BACKLOG_MAX)
      backlog = UNIX_BACKLOG_MAX;
    u->listening = true;
    u->backlog = backlog;
    cred_of(proc, &u->peercred);
    u->has_peercred = true;
  }
  UNLOCK();
  vfs_fd_put_ref(f);
  return rc;
}

int64_t unix_sys_connect(process_t *proc, int fd, uint64_t addr,
                         uint64_t addrlen) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  char key[UNIX_NAME_MAX];
  int klen = 0;
  int64_t rc = parse_addr(proc, addr, addrlen, key, &klen);
  if (rc < 0 || klen == 0) {
    vfs_fd_put_ref(f);
    return rc < 0 ? rc : -EINVAL;
  }
  bool nb = is_nonblock(u, f, 0);

  LOCK();
  for (;;) {
    usock_t *l = find_bound(key, klen);
    if (l && key[0] == '/' && !path_inode_is_sock(key, klen))
      l = NULL; // fichero borrado: el socket ya no es alcanzable
    if (u->type == SOCK_DGRAM_T) {
      if (!l || l->type != SOCK_DGRAM_T) {
        rc = (key[0] == '/') ? -ENOENT : -ECONNREFUSED;
      } else {
        unsigned long fl = spin_lock_irqsave(&g_ql);
        usock_t *old = u->dst;
        u->dst = uget(l);
        spin_unlock_irqrestore(&g_ql, fl);
        uput(old);
        memcpy(u->dst_name, key, (size_t)klen);
        u->dst_len = klen;
        rc = 0;
      }
      break;
    }
    if (u->connected || u->listening) {
      rc = u->connected ? -EISCONN : -EINVAL;
      break;
    }
    if (!l) {
      rc = (key[0] == '/') ? -ENOENT : -ECONNREFUSED;
      break;
    }
    if (!l->listening || l->type != u->type) {
      rc = -ECONNREFUSED;
      break;
    }
    if (l->acc_count >= l->backlog) {
      if (nb) {
        rc = -EAGAIN;
        break;
      }
      uint32_t gen = __atomic_load_n(&l->gen, __ATOMIC_ACQUIRE);
      uget(l);
      l->conn_wait++;
      UNLOCK();
      int w = sleep_gen(&l->wq, &l->gen, gen, 0);
      LOCK();
      l->conn_wait--;
      uput(l);
      if (w < 0) {
        rc = w;
        break;
      }
      continue;
    }
    usock_t *c = unix_new(u->type);
    if (!c) {
      rc = -ENOMEM;
      break;
    }
    c->connected = true;
    memcpy(c->name, l->name, (size_t)l->name_len);
    c->name_len = l->name_len; // getsockname del hijo = nombre del listener
    unsigned long fl = spin_lock_irqsave(&g_ql);
    c->peer = u;
    u->peer = c;
    u->connected = true;
    spin_unlock_irqrestore(&g_ql, fl);
    cred_of(proc, &c->peercred); // el servidor ve las credenciales del cliente
    c->has_peercred = true;
    u->peercred = l->peercred; // el cliente ve las del listener
    u->has_peercred = l->has_peercred;
    c->acc_next = NULL;
    if (l->acc_tail)
      l->acc_tail->acc_next = c;
    else
      l->acc_head = c;
    l->acc_tail = c;
    l->acc_count++;
    notify(l);
    rc = 0;
    break;
  }
  UNLOCK();
  vfs_fd_put_ref(f);
  return rc;
}

int64_t unix_sys_accept(process_t *proc, int fd, uint64_t addr,
                        uint64_t addrlen_ptr, uint64_t flags) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  bool nb = is_nonblock(u, f, 0);
  usock_t *c = NULL;

  LOCK();
  for (;;) {
    if (!u->listening) {
      UNLOCK();
      vfs_fd_put_ref(f);
      return -EINVAL;
    }
    if (u->acc_head) {
      c = u->acc_head;
      u->acc_head = c->acc_next;
      if (!u->acc_head)
        u->acc_tail = NULL;
      u->acc_count--;
      c->acc_next = NULL;
      if (u->conn_wait)
        notify(u); // hueco en el backlog
      break;
    }
    if (nb) {
      UNLOCK();
      vfs_fd_put_ref(f);
      return -EAGAIN;
    }
    uint32_t gen = __atomic_load_n(&u->gen, __ATOMIC_ACQUIRE);
    UNLOCK();
    int rc = sleep_gen(&u->wq, &u->gen, gen, 0);
    if (rc < 0) {
      vfs_fd_put_ref(f);
      return rc;
    }
    LOCK();
  }
  char pname[UNIX_NAME_MAX];
  int plen = 0;
  if (c->peer && c->peer->name_len > 0) {
    plen = c->peer->name_len;
    memcpy(pname, c->peer->name, (size_t)plen);
  }
  UNLOCK();
  vfs_fd_put_ref(f);

  c->nonblock = (flags & SOCK_NONBLOCK_F) != 0;
  int64_t nfd = unix_wrap(proc, c, (flags & SOCK_CLOEXEC_F) != 0);
  if (nfd < 0)
    return nfd;
  put_addr(addr, addrlen_ptr, pname, plen);
  return nfd;
}

int64_t unix_sys_sendmsg(process_t *proc, int fd, uint64_t msg_uptr,
                         uint64_t flags) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  struct u_msghdr mh;
  if (!msg_uptr || !access_ok((void *)msg_uptr, sizeof(mh)) ||
      copy_from_user(&mh, (void *)msg_uptr, sizeof(mh)) < 0) {
    vfs_fd_put_ref(f);
    return -EFAULT;
  }
  size_t total = 0;
  struct u_iovec fast[UNIX_FAST_IOV], *iov;
  int lrc = load_iov(mh.msg_iov, mh.msg_iovlen, fast, &iov, &total);
  if (lrc < 0) {
    vfs_fd_put_ref(f);
    return lrc;
  }

  char dkey[UNIX_NAME_MAX];
  int dklen = 0;
  int64_t rc = 0;
  if (mh.msg_name && mh.msg_namelen >= 2) {
    rc = parse_addr(proc, mh.msg_name, mh.msg_namelen, dkey, &dklen);
    if (rc == 0 && u->type != SOCK_DGRAM_T)
      dklen = 0; // en STREAM/SEQPACKET el destino se ignora
  }
  file_descriptor_t **fds = NULL;
  int nfds = 0;
  if (rc == 0)
    rc = parse_control(proc, &mh, &fds, &nfds);
  if (rc < 0) {
    drop_iov(iov, fast);
    vfs_fd_put_ref(f);
    return rc;
  }

  // Un mensaje sin datos pero con fds: Linux lo permite en DGRAM/SEQPACKET.
  if (total == 0 && u->type == SOCK_STREAM_T && nfds) {
    release_fds(fds, nfds);
    drop_iov(iov, fast);
    vfs_fd_put_ref(f);
    return 0;
  }

  uiter_t it = {iov, (size_t)mh.msg_iovlen, 0, false};
  int64_t r = core_send(u, is_nonblock(u, f, flags), &it, total,
                        dklen ? dkey : NULL, dklen, fds, nfds, proc);
  if (r == -EPIPE && !(flags & 0x4000)) // MSG_NOSIGNAL
    signal_raise_sigpipe();
  if (r < 0 && nfds)
    release_fds(fds, nfds);
  drop_iov(iov, fast);
  vfs_fd_put_ref(f);
  return r;
}

int64_t unix_sys_recvmsg(process_t *proc, int fd, uint64_t msg_uptr,
                         uint64_t flags) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  struct u_msghdr mh;
  if (!msg_uptr || !access_ok((void *)msg_uptr, sizeof(mh)) ||
      copy_from_user(&mh, (void *)msg_uptr, sizeof(mh)) < 0) {
    vfs_fd_put_ref(f);
    return -EFAULT;
  }
  size_t total = 0;
  struct u_iovec fast[UNIX_FAST_IOV], *iov;
  int lrc = load_iov(mh.msg_iov, mh.msg_iovlen, fast, &iov, &total);
  if (lrc < 0) {
    vfs_fd_put_ref(f);
    return lrc;
  }
  char from[UNIX_NAME_MAX];
  rxinfo_t rx = {0}, *ri = &rx;
  if (mh.msg_name)
    ri->from = from;
  uiter_t it = {iov, (size_t)mh.msg_iovlen, 0, false};
  int64_t n = core_recv(u, is_nonblock(u, f, flags), (int)flags, &it, total, ri);
  drop_iov(iov, fast);
  if (n < 0) {
    rx_drop(ri);
    vfs_fd_put_ref(f);
    return n;
  }

  uint32_t out_flags = ri->trunc ? MSG_TRUNC_F : 0;
  size_t ctl_used = 0;

  // Control: SCM_RIGHTS (+ SCM_CREDENTIALS si SO_PASSCRED).
  if (mh.msg_control && mh.msg_controllen >= CMSG_HDR) {
    uint8_t cb[CMSG_HDR + UNIX_MAX_FDS * 4 + 32];
    size_t cap = mh.msg_controllen;
    if (cap > sizeof(cb))
      cap = sizeof(cb);
    if (ri->nfds > 0) {
      int fit = (int)((cap - CMSG_HDR) / 4);
      if (fit > ri->nfds)
        fit = ri->nfds;
      if (fit < ri->nfds)
        out_flags |= MSG_CTRUNC_F;
      int installed = 0;
      int32_t newfds[UNIX_MAX_FDS];
      bool cx = (flags & MSG_CMSGCLOEXEC_F) != 0;
      for (int i = 0; i < ri->nfds; i++) {
        if (i < fit) {
          int nfd = vfs_fd_install_ref(proc, ri->fds[i], cx);
          if (nfd < 0) {
            vfs_fd_put_ref(ri->fds[i]);
            out_flags |= MSG_CTRUNC_F;
          } else {
            newfds[installed++] = nfd;
          }
        } else {
          vfs_fd_put_ref(ri->fds[i]);
        }
        ri->fds[i] = NULL;
      }
      if (installed) {
        *(uint64_t *)(cb) = CMSG_HDR + (uint64_t)installed * 4;
        *(int32_t *)(cb + 8) = SOL_SOCKET_L;
        *(int32_t *)(cb + 12) = SCM_RIGHTS_T;
        memcpy(cb + CMSG_HDR, newfds, (size_t)installed * 4);
        ctl_used = CMSG_ALIGN8(CMSG_HDR + (size_t)installed * 4);
      }
      kfree(ri->fds);
      ri->fds = NULL;
      ri->nfds = 0;
    }
    if (u->passcred && ctl_used + CMSG_HDR + 16 <= cap) {
      memset(cb + ctl_used, 0, CMSG_HDR + 16);
      *(uint64_t *)(cb + ctl_used) = CMSG_HDR + 12;
      *(int32_t *)(cb + ctl_used + 8) = SOL_SOCKET_L;
      *(int32_t *)(cb + ctl_used + 12) = SCM_CREDENTIALS_T;
      ucred_t uc = ri->cred;
      // El pid del emisor, tal como lo ve el receptor (su espacio de PID).
      uc.pid = (int32_t)process_gpid_to_user(process_current(), (uint32_t)uc.pid);
      memcpy(cb + ctl_used + CMSG_HDR, &uc, 12);
      ctl_used += CMSG_HDR + 16;
    }
    if (ctl_used &&
        (!access_ok((void *)mh.msg_control, ctl_used) ||
         copy_to_user((void *)mh.msg_control, cb, ctl_used) < 0))
      ctl_used = 0;
  } else if (ri->nfds > 0) {
    out_flags |= MSG_CTRUNC_F;
    rx_drop(ri);
  }

  // Dirección del emisor (DGRAM)
  uint32_t namelen_out = 0;
  if (mh.msg_name && u->type == SOCK_DGRAM_T) {
    uint8_t sa[2 + UNIX_NAME_MAX + 1];
    memset(sa, 0, sizeof(sa));
    sa[0] = AF_UNIX_FAMILY;
    size_t tot = 2;
    if (ri->from_len > 0) {
      memcpy(sa + 2, ri->from, (size_t)ri->from_len);
      tot = 2 + (size_t)ri->from_len + (ri->from[0] == '/' ? 1 : 0);
    }
    size_t c = tot < mh.msg_namelen ? tot : mh.msg_namelen;
    if (c && access_ok((void *)mh.msg_name, c))
      (void)copy_to_user((void *)mh.msg_name, sa, c);
    namelen_out = (uint32_t)tot;
  }

  struct u_msghdr out = mh;
  out.msg_namelen = namelen_out;
  out.msg_controllen = ctl_used;
  out.msg_flags = out_flags;
  (void)copy_to_user((void *)msg_uptr, &out, sizeof(out));

  int64_t ret = n;
  if ((flags & MSG_TRUNC_F) && u->type != SOCK_STREAM_T)
    ret = (int64_t)ri->full_len;
  vfs_fd_put_ref(f);
  return ret;
}

int64_t unix_sys_sendto(process_t *proc, int fd, uint64_t buf, uint64_t len,
                        uint64_t flags, uint64_t addr, uint64_t addrlen) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  size_t n = len > 0x7ffff000ULL ? 0x7ffff000UL : (size_t)len;
  if (n && !access_ok((void *)buf, n)) {
    vfs_fd_put_ref(f);
    return -EFAULT;
  }
  char dkey[UNIX_NAME_MAX];
  int dklen = 0;
  int64_t rc = 0;
  if (addr && addrlen >= 2 && u->type == SOCK_DGRAM_T)
    rc = parse_addr(proc, addr, addrlen, dkey, &dklen);
  if (rc < 0) {
    vfs_fd_put_ref(f);
    return rc;
  }
  struct u_iovec v = {buf, n};
  uiter_t it = {&v, 1, 0, false};
  int64_t r = core_send(u, is_nonblock(u, f, flags), &it, n,
                        dklen ? dkey : NULL, dklen, NULL, 0, proc);
  if (r == -EPIPE && !(flags & 0x4000)) // MSG_NOSIGNAL
    signal_raise_sigpipe();
  vfs_fd_put_ref(f);
  return r;
}

int64_t unix_sys_recvfrom(process_t *proc, int fd, uint64_t buf, uint64_t len,
                          uint64_t flags, uint64_t addr, uint64_t addrlen_ptr) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  size_t want = len > 0x7ffff000ULL ? 0x7ffff000UL : (size_t)len;
  if (want && !access_ok((void *)buf, want)) {
    vfs_fd_put_ref(f);
    return -EFAULT;
  }
  char from[UNIX_NAME_MAX];
  rxinfo_t ri = {0};
  if (addr)
    ri.from = from;
  struct u_iovec v = {buf, want};
  uiter_t it = {&v, 1, 0, false};
  int64_t n = core_recv(u, is_nonblock(u, f, flags), (int)flags, &it, want, &ri);
  if (n >= 0 && u->type == SOCK_DGRAM_T)
    put_addr(addr, addrlen_ptr, from, ri.from_len);
  if (n >= 0 && (flags & MSG_TRUNC_F) && u->type != SOCK_STREAM_T)
    n = (int64_t)ri.full_len;
  rx_drop(&ri);
  vfs_fd_put_ref(f);
  return n;
}

// readv y writev: un solo envio o una sola lectura. -ENOTSOCK si no es AF_UNIX.
int64_t unix_sys_rwv(process_t *proc, int fd, uint64_t uiov, uint64_t cnt,
                     bool write) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  size_t total = 0;
  struct u_iovec fast[UNIX_FAST_IOV], *iov;
  int64_t r = load_iov(uiov, cnt, fast, &iov, &total);
  if (r == 0) {
    uiter_t it = {iov, (size_t)cnt, 0, false};
    r = rw_common(u, is_nonblock(u, f, 0), &it, total, write);
    drop_iov(iov, fast);
  }
  vfs_fd_put_ref(f);
  return r;
}

int64_t unix_sys_getsockname(process_t *proc, int fd, uint64_t addr,
                             uint64_t addrlen_ptr, bool peer) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  char name[UNIX_NAME_MAX];
  int nl = 0;
  int64_t rc = 0;
  LOCK();
  if (peer) {
    if (!u->peer && !(u->type == SOCK_DGRAM_T && u->dst_len > 0))
      rc = -ENOTCONN;
    else if (u->peer) {
      nl = u->peer->name_len;
      memcpy(name, u->peer->name, (size_t)nl);
    } else {
      nl = u->dst_len;
      memcpy(name, u->dst_name, (size_t)nl);
    }
  } else {
    nl = u->name_len;
    memcpy(name, u->name, (size_t)nl);
  }
  UNLOCK();
  if (rc == 0)
    put_addr(addr, addrlen_ptr, name, nl);
  vfs_fd_put_ref(f);
  return rc;
}

int64_t unix_sys_shutdown(process_t *proc, int fd, int how) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  if (how < 0 || how > 2) {
    vfs_fd_put_ref(f);
    return -EINVAL;
  }
  int64_t rc = 0;
  LOCK();
  if (!u->connected && !u->peer && u->type != SOCK_DGRAM_T) {
    rc = -ENOTCONN;
  } else {
    // g_lock impide que el par desaparezca; su cierre lo espera.
    unsigned long fl = spin_lock_irqsave(&g_ql);
    if (how == 0 || how == 2)
      u->shut_rd = true;
    if (how == 1 || how == 2) {
      u->shut_wr = true;
      if (u->peer)
        u->peer->hup = true; // el par ve EOF tras vaciar la cola
    }
    spin_unlock_irqrestore(&g_ql, fl);
    if (u->peer)
      notify(u->peer); // EOF, o sus envíos ahora darán EPIPE
    notify(u);
  }
  UNLOCK();
  vfs_fd_put_ref(f);
  return rc;
}

int64_t unix_sys_setsockopt(process_t *proc, int fd, uint64_t level,
                            uint64_t optname, uint64_t optval,
                            uint64_t optlen) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  if (level == SOL_SOCKET_L && optname == SO_PASSCRED_O) {
    int v = 0;
    if (optlen < 4 || !access_ok((void *)optval, 4) ||
        copy_from_user(&v, (void *)optval, 4) < 0) {
      vfs_fd_put_ref(f);
      return -EFAULT;
    }
    u->passcred = v != 0;
  }
  if (level == SOL_SOCKET_L &&
      (optname == SO_RCVTIMEO_O || optname == SO_SNDTIMEO_O)) {
    int64_t tv[2];
    int64_t rc = optlen < sizeof(tv)                                  ? -EINVAL
                 : copy_from_user(tv, (void *)optval, sizeof(tv)) < 0 ? -EFAULT
                 : tv[1] < 0 || tv[1] >= 1000000                      ? -EDOM
                                                                      : 0;
    if (rc == 0) {
      uint64_t ns = tv[0] < 0             ? 1
                    : tv[0] > 1000000000L ? 0
                                          : (uint64_t)tv[0] * 1000000000ULL +
                                                (uint64_t)tv[1] * 1000;
      *(optname == SO_RCVTIMEO_O ? &u->rcvtimeo : &u->sndtimeo) = ns;
    }
    vfs_fd_put_ref(f);
    return rc;
  }
  // Resto de opciones (REUSEADDR, buffers...): se aceptan e ignoran.
  vfs_fd_put_ref(f);
  return 0;
}

int64_t unix_sys_getsockopt(process_t *proc, int fd, uint64_t level,
                            uint64_t optname, uint64_t optval,
                            uint64_t optlen_ptr) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return -ENOTSOCK;
  int64_t rc = 0;
  uint8_t out[16];
  uint32_t outlen = 4;
  memset(out, 0, sizeof(out));
  if (level != SOL_SOCKET_L) {
    rc = -ENOPROTOOPT_U;
  } else {
    int v = 0;
    switch (optname) {
    case SO_TYPE_O:
      v = u->type;
      break;
    case SO_ERROR_O:
      v = 0;
      break;
    case SO_SNDBUF_O:
    case SO_RCVBUF_O:
      v = UNIX_BUF;
      break;
    case SO_PASSCRED_O:
      v = u->passcred;
      break;
    case SO_ACCEPTCONN_O:
      v = u->listening;
      break;
    case SO_DOMAIN_O:
      v = AF_UNIX_FAMILY;
      break;
    case SO_PROTOCOL_O:
    case SO_REUSEADDR_O:
      v = 0;
      break;
    case SO_RCVTIMEO_O:
    case SO_SNDTIMEO_O: {
      uint64_t ns = optname == SO_RCVTIMEO_O ? u->rcvtimeo : u->sndtimeo;
      int64_t tv[2] = {(int64_t)(ns / 1000000000ULL),
                       (int64_t)(ns % 1000000000ULL / 1000)};
      memcpy(out, tv, 16);
      outlen = 16;
      goto done;
    }
    case SO_PEERCRED_O: {
      LOCK();
      bool ok = u->has_peercred;
      ucred_t c = u->peercred;
      UNLOCK();
      c.pid = (int32_t)process_gpid_to_user(process_current(), (uint32_t)c.pid);
      if (!ok) {
        rc = -ENOTCONN;
        break;
      }
      memcpy(out, &c, 12);
      outlen = 12;
      goto done;
    }
    default:
      rc = -ENOPROTOOPT_U;
      break;
    }
    if (rc == 0)
      memcpy(out, &v, 4);
  }
done:
  if (rc == 0) {
    uint32_t ulen = 0;
    if (!access_ok((void *)optlen_ptr, 4) ||
        copy_from_user(&ulen, (void *)optlen_ptr, 4) < 0) {
      rc = -EFAULT;
    } else {
      uint32_t n = ulen < outlen ? ulen : outlen;
      if (n && (!access_ok((void *)optval, n) ||
                copy_to_user((void *)optval, out, n) < 0))
        rc = -EFAULT;
      else
        (void)copy_to_user((void *)optlen_ptr, &n, 4);
    }
  }
  vfs_fd_put_ref(f);
  return rc;
}

void unix_set_nonblock(process_t *proc, int fd, bool nb) {
  file_descriptor_t *f;
  usock_t *u = get_unix(proc, fd, &f);
  if (!u)
    return;
  u->nonblock = nb;
  vfs_fd_put_ref(f);
}
