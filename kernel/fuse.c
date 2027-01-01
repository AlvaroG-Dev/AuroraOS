// kernel/fuse.c — ver fuse.h.
//
// Cada operacion del VFS se convierte en una peticion que el demonio lee de
// /dev/fuse y contesta escribiendo en el mismo fd. Sin cache de entradas ni de
// atributos: cada busqueda pregunta al demonio.
#include "fuse.h"
#include <errno.h>
#include <linux/fuse.h>
#include "heap.h"
#include "klog.h"
#include "mutex.h"
#include "process.h"
#include "sched.h"
#include "signal.h"
#include "spinlock.h"
#include "string.h"
#include "uaccess.h"
#include "userns.h"
#include "wait.h"

#define FUSE_MAGIC 0x65735546u
#define FUSE_MAX_DATA (128u * 1024)
#define FUSE_REPLY_MAX (FUSE_MAX_DATA + 4096)
#define FUSE_DIR_MAX 65536 // entradas por directorio
#define FUSE_MADE 16      // create() simultaneos pendientes de su open()

#define AF_O_ACCMODE 3
#define AF_O_CREAT 0100
#define AF_O_EXCL 0200
#define AF_O_NOCTTY 0400
#define AF_O_TRUNC 01000

struct freq {
  struct freq *next;
  uint64_t unique;
  uint8_t *in; // cabecera + argumentos, tal cual se entrega al demonio
  uint32_t in_len;
  uint8_t *out; // respuesta sin cabecera
  uint32_t out_len;
  int error;
  int done;
  int noreply; // FORGET, RELEASE: nadie espera
  int is_init; // FUSE_INIT: nadie espera, pero se lee la respuesta
  wait_queue_t wq;
};

struct fuse_conn {
  spinlock_t lock;
  struct freq *pend, *pend_tail; // por entregar
  struct freq *sent;             // entregadas, esperando respuesta
  wait_queue_t dev_wq;
  int aborted;
  int refs; // /dev/fuse, el montaje y cada nodo vivo
  uint64_t unique;
  uint32_t max_write;
  uint32_t uid, gid; // quien monto
  uint32_t root_mode;
  int allow_other, default_perm, mounted;
  struct vfs_mount_desc desc; // para /proc/mounts
  // FUSE_CREATE devuelve el fichero ya abierto: se guarda hasta el open() que
  // viene justo despues (un fichero creado 0444 no se podria volver a abrir).
  struct {
    uint64_t nodeid, fh;
    void *task;
  } made[FUSE_MADE];
};

struct dent {
  uint32_t type;
  char name[VFS_NAME_MAX];
};

struct fnode {
  struct fuse_conn *c;
  uint64_t nodeid;
  uint64_t fh;
  int opened, is_dir, open_flags;
  struct dent *dents;
  uint32_t ndents;
  mutex_t lock;
};

static vfs_ops_t fuse_node_ops;

// ---------------------------------------------------------------------------
// Conexion y peticiones
// ---------------------------------------------------------------------------
static void req_free(struct freq *r) {
  if (!r)
    return;
  kfree(r->in);
  kfree(r->out);
  kfree(r);
}

static struct fuse_conn *conn_get(struct fuse_conn *c) {
  __atomic_add_fetch(&c->refs, 1, __ATOMIC_ACQ_REL);
  return c;
}

static void conn_put(struct fuse_conn *c) {
  if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) > 0)
    return;
  while (c->pend) {
    struct freq *r = c->pend;
    c->pend = r->next;
    req_free(r);
  }
  kfree(c);
}

// El demonio cerro /dev/fuse o se desmonto: todo lo pendiente falla.
static void conn_abort(struct fuse_conn *c) {
  struct freq *drop = NULL;
  unsigned long f = spin_lock_irqsave(&c->lock);
  c->aborted = 1;
  struct freq **lists[2] = {&c->pend, &c->sent};
  for (int k = 0; k < 2; k++) {
    while (*lists[k]) {
      struct freq *r = *lists[k];
      *lists[k] = r->next;
      if (r->noreply || r->is_init) {
        r->next = drop;
        drop = r;
      } else {
        r->error = -ENOTCONN;
        __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
        wake_up_all(&r->wq); // con el cerrojo: quien espera libera `r`
      }
    }
  }
  c->pend_tail = NULL;
  spin_unlock_irqrestore(&c->lock, f);
  while (drop) {
    struct freq *r = drop;
    drop = r->next;
    req_free(r);
  }
  wake_up_all(&c->dev_wq);
}

static struct freq *req_new(struct fuse_conn *c, uint32_t opcode,
                            uint64_t nodeid, const void *a, size_t an,
                            const void *b, size_t bn) {
  struct freq *r = (struct freq *)kzalloc(sizeof(*r));
  if (!r)
    return NULL;
  r->in_len = (uint32_t)(sizeof(struct fuse_in_header) + an + bn);
  r->in = (uint8_t *)kmalloc(r->in_len);
  if (!r->in) {
    kfree(r);
    return NULL;
  }
  struct fuse_in_header h;
  memset(&h, 0, sizeof(h));
  h.len = r->in_len;
  h.opcode = opcode;
  h.unique = __atomic_add_fetch(&c->unique, 2, __ATOMIC_RELAXED);
  h.nodeid = nodeid;
  process_t *p = process_current();
  if (p) {
    h.uid = p->fsuid;
    h.gid = p->fsgid;
    h.pid = p->pid;
  }
  memcpy(r->in, &h, sizeof(h));
  if (an)
    memcpy(r->in + sizeof(h), a, an);
  if (bn)
    memcpy(r->in + sizeof(h) + an, b, bn);
  r->unique = h.unique;
  wait_queue_init(&r->wq);
  return r;
}

// Encola `r`. -ENOTCONN (y la libera) si la conexion ya no existe.
static int req_queue(struct fuse_conn *c, struct freq *r) {
  unsigned long f = spin_lock_irqsave(&c->lock);
  if (c->aborted) {
    spin_unlock_irqrestore(&c->lock, f);
    req_free(r);
    return -ENOTCONN;
  }
  if (c->pend_tail)
    c->pend_tail->next = r;
  else
    c->pend = r;
  c->pend_tail = r;
  spin_unlock_irqrestore(&c->lock, f);
  wake_up_all(&c->dev_wq);
  return 0;
}

static void req_noreply(struct fuse_conn *c, uint32_t opcode, uint64_t nodeid,
                        const void *a, size_t an) {
  struct freq *r = req_new(c, opcode, nodeid, a, an, NULL, 0);
  if (r) {
    r->noreply = 1;
    (void)req_queue(c, r);
  }
}

static bool req_done(void *arg) {
  return __atomic_load_n(&((struct freq *)arg)->done, __ATOMIC_ACQUIRE) != 0;
}

static int killed(void) {
  task_t *t = sched_current();
  return t && (__atomic_load_n(&t->sig_pending, __ATOMIC_ACQUIRE) &
               (1ULL << SIGKILL));
}

static void list_unlink(struct freq **head, struct freq *r) {
  while (*head && *head != r)
    head = &(*head)->next;
  if (*head)
    *head = r->next;
}

// Envia y espera la respuesta. Devuelve los bytes de la respuesta (en *out,
// que libera quien llama) o -errno. Las señales no interrumpen, como si el
// disco fuera lento; SIGKILL si.
static int fuse_call(struct fuse_conn *c, uint32_t opcode, uint64_t nodeid,
                     const void *a, size_t an, const void *b, size_t bn,
                     uint8_t **out) {
  if (out)
    *out = NULL;
  struct freq *r = req_new(c, opcode, nodeid, a, an, b, bn);
  if (!r)
    return -ENOMEM;
  int rc = req_queue(c, r);
  if (rc != 0)
    return rc;
  while (!req_done(r)) {
    wait_event_timeout(&r->wq, req_done, r, 100);
    if (!req_done(r) && killed())
      break;
  }
  unsigned long f = spin_lock_irqsave(&c->lock);
  if (!r->done) {
    list_unlink(&c->pend, r);
    list_unlink(&c->sent, r);
    c->pend_tail = c->pend;
    while (c->pend_tail && c->pend_tail->next)
      c->pend_tail = c->pend_tail->next;
    spin_unlock_irqrestore(&c->lock, f);
    req_free(r);
    return -EINTR;
  }
  spin_unlock_irqrestore(&c->lock, f);
  rc = r->error ? r->error : (int)r->out_len;
  if (rc >= 0 && out) {
    *out = r->out;
    r->out = NULL;
  }
  req_free(r);
  return rc;
}

// Peticion cuya respuesta es una estructura de tamaño fijo (o nada).
static int fuse_simple(struct fuse_conn *c, uint32_t opcode, uint64_t nodeid,
                       const void *a, size_t an, const void *b, size_t bn,
                       void *res, size_t resn) {
  uint8_t *out;
  int n = fuse_call(c, opcode, nodeid, a, an, b, bn, &out);
  if (n < 0)
    return n;
  if (res) {
    if ((size_t)n < resn) {
      kfree(out);
      return -EIO;
    }
    memcpy(res, out, resn);
  }
  kfree(out);
  return 0;
}

// ---------------------------------------------------------------------------
// /dev/fuse
// ---------------------------------------------------------------------------
static int dev_open(vfs_node_t *node, int flags) {
  (void)flags;
  struct fuse_conn *c = (struct fuse_conn *)kzalloc(sizeof(*c));
  if (!c)
    return -ENOMEM;
  spin_init(&c->lock);
  wait_queue_init(&c->dev_wq);
  c->refs = 1;
  c->max_write = 4096;
  node->priv = c;
  return 0;
}

static int dev_close(vfs_node_t *node) {
  struct fuse_conn *c = (struct fuse_conn *)node->priv;
  if (c) {
    node->priv = NULL;
    conn_abort(c);
    conn_put(c);
  }
  return 0;
}

static bool dev_has_work(void *arg) {
  struct fuse_conn *c = (struct fuse_conn *)arg;
  return __atomic_load_n(&c->pend, __ATOMIC_ACQUIRE) != NULL ||
         __atomic_load_n(&c->aborted, __ATOMIC_ACQUIRE);
}

static int64_t dev_reply(struct fuse_conn *c, const uint8_t *msg, size_t n);

static int64_t dev_read(struct file_descriptor *fd, void *ubuf, size_t n,
                        uint64_t *pos) {
  (void)pos;
  file_descriptor_t *f = (file_descriptor_t *)fd;
  struct fuse_conn *c = (struct fuse_conn *)f->node->priv;
  if (!c)
    return -EPERM;
  for (;;) {
    unsigned long lf = spin_lock_irqsave(&c->lock);
    if (c->aborted) {
      spin_unlock_irqrestore(&c->lock, lf);
      return -ENODEV;
    }
    struct freq *r = c->pend;
    if (r) {
      if (r->in_len > n) {
        spin_unlock_irqrestore(&c->lock, lf);
        return -EINVAL;
      }
      c->pend = r->next;
      if (!c->pend)
        c->pend_tail = NULL;
      r->next = NULL;
      // copy_to_user puede fallar o dormir: fuera del cerrojo y de las listas.
      uint32_t len = r->in_len;
      uint8_t *in = r->in;
      r->in = NULL;
      int noreply = r->noreply;
      uint64_t unique = r->unique;
      if (!noreply) {
        r->next = c->sent;
        c->sent = r;
      }
      spin_unlock_irqrestore(&c->lock, lf);
      long bad = copy_to_user(ubuf, in, len);
      kfree(in);
      if (noreply)
        req_free(r);
      if (bad && !noreply) {
        struct fuse_out_header err = {
            .len = sizeof(err), .error = -EIO, .unique = unique};
        (void)dev_reply(c, (const uint8_t *)&err, sizeof(err));
      }
      return bad ? -EFAULT : (int64_t)len;
    }
    spin_unlock_irqrestore(&c->lock, lf);
    if (f->flags & 04000) // O_NONBLOCK
      return -EAGAIN;
    if (wait_event_interruptible(&c->dev_wq, dev_has_work, c) < 0)
      return -EINTR;
  }
}

// Una respuesta entera (cabecera + datos) ya en memoria del kernel.
static int64_t dev_reply(struct fuse_conn *c, const uint8_t *msg, size_t n) {
  struct fuse_out_header h;
  if (n < sizeof(h) || n > sizeof(h) + FUSE_REPLY_MAX)
    return -EINVAL;
  memcpy(&h, msg, sizeof(h));
  if (h.len != n)
    return -EINVAL;
  if (h.unique == 0)
    return (int64_t)n; // notificaciones (invalidar): no hay cache que limpiar
  size_t plen = n - sizeof(h);
  uint8_t *data = NULL;
  if (plen) {
    data = (uint8_t *)kmalloc(plen);
    if (!data)
      return -ENOMEM;
    memcpy(data, msg + sizeof(h), plen);
  }
  unsigned long lf = spin_lock_irqsave(&c->lock);
  struct freq **pp = &c->sent;
  while (*pp && (*pp)->unique != h.unique)
    pp = &(*pp)->next;
  struct freq *r = *pp;
  if (!r) {
    spin_unlock_irqrestore(&c->lock, lf);
    kfree(data);
    return -ENOENT;
  }
  *pp = r->next;
  if (r->is_init) {
    spin_unlock_irqrestore(&c->lock, lf);
    struct fuse_init_out io;
    if (!h.error && plen >= 24) { // hasta max_write inclusive
      memcpy(&io, data, 24);
      if (io.max_write >= 4096)
        c->max_write = io.max_write < FUSE_MAX_DATA ? io.max_write
                                                    : FUSE_MAX_DATA;
    }
    kfree(data);
    req_free(r);
    return (int64_t)n;
  }
  r->error = h.error < 0 && h.error > -4096 ? h.error : (h.error ? -EIO : 0);
  r->out = data;
  r->out_len = (uint32_t)plen;
  __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
  wake_up_all(&r->wq);
  spin_unlock_irqrestore(&c->lock, lf);
  return (int64_t)n;
}

int64_t fuse_dev_reply(vfs_node_t *dev, const void *msg, size_t n) {
  struct fuse_conn *c = (struct fuse_conn *)dev->priv;
  return c ? dev_reply(c, (const uint8_t *)msg, n) : -EPERM;
}

static int64_t dev_write(struct file_descriptor *fd, const void *ubuf,
                         size_t n, uint64_t *pos) {
  (void)pos;
  file_descriptor_t *f = (file_descriptor_t *)fd;
  if (n < sizeof(struct fuse_out_header) ||
      n > sizeof(struct fuse_out_header) + FUSE_REPLY_MAX)
    return -EINVAL;
  uint8_t *msg = (uint8_t *)kmalloc(n);
  if (!msg)
    return -ENOMEM;
  int64_t rc = copy_from_user(msg, ubuf, n)
                   ? -EFAULT
                   : fuse_dev_reply(f->node, msg, n);
  kfree(msg);
  return rc;
}

static int dev_poll(vfs_node_t *node, short events) {
  struct fuse_conn *c = (struct fuse_conn *)node->priv;
  if (!c)
    return 8; // POLLERR
  int m = events & 4; // POLLOUT
  if (__atomic_load_n(&c->aborted, __ATOMIC_ACQUIRE))
    return m | 8;
  if (__atomic_load_n(&c->pend, __ATOMIC_ACQUIRE))
    m |= events & 1; // POLLIN
  return m;
}

static wait_queue_t *dev_poll_wq(vfs_node_t *node) {
  struct fuse_conn *c = (struct fuse_conn *)node->priv;
  return c ? &c->dev_wq : NULL;
}

vfs_ops_t fuse_dev_ops = {
    .open = dev_open,
    .close = dev_close,
    .read_fd = dev_read,
    .write_fd = dev_write,
    .poll = dev_poll,
    .poll_wq = dev_poll_wq,
};

// ---------------------------------------------------------------------------
// Nodos
// ---------------------------------------------------------------------------
static struct fnode *FN(vfs_node_t *n) { return (struct fnode *)n->priv; }

static void set_attr(vfs_node_t *n, const struct fuse_attr *a) {
  n->mode = a->mode;
  n->uid = a->uid;
  n->gid = a->gid;
  n->size = (size_t)a->size;
  n->inode = (uint32_t)a->ino;
  n->mtime_sec = (int64_t)a->mtime;
  n->atime_sec = (int64_t)a->atime;
  n->ctime_sec = (int64_t)a->ctime;
  n->nlink = a->nlink;
  n->blocks = a->blocks;
  n->rdev = a->rdev;
}

void fuse_refresh_node(vfs_node_t *node) {
  if (!node || node->ops != &fuse_node_ops)
    return;
  struct fnode *fn = FN(node);
  struct fuse_getattr_in in = {0};
  struct fuse_attr_out out;
  if (fn->opened && !fn->is_dir) {
    in.getattr_flags = FUSE_GETATTR_FH;
    in.fh = fn->fh;
  }
  if (fuse_simple(fn->c, FUSE_GETATTR, fn->nodeid, &in, sizeof(in), NULL, 0,
                  &out, sizeof(out)) == 0)
    set_attr(node, &out.attr);
}

static void forget(struct fuse_conn *c, uint64_t nodeid) {
  if (nodeid == FUSE_ROOT_ID)
    return;
  struct fuse_forget_in in = {.nlookup = 1};
  req_noreply(c, FUSE_FORGET, nodeid, &in, sizeof(in));
}

// Nodo del VFS para `nodeid` (consume la referencia de busqueda del demonio).
static vfs_node_t *make_node(struct fuse_conn *c, uint64_t nodeid,
                             const struct fuse_attr *a) {
  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(*n));
  struct fnode *fn = (struct fnode *)kzalloc(sizeof(*fn));
  if (!n || !fn) {
    kfree(n);
    kfree(fn);
    forget(c, nodeid);
    return NULL;
  }
  fn->c = conn_get(c);
  fn->nodeid = nodeid;
  mutex_init(&fn->lock);
  set_attr(n, a);
  fn->is_dir = (a->mode & S_IFMT) == S_IFDIR;
  n->flags = fn->is_dir ? VFS_DIRECTORY
             : (a->mode & S_IFMT) == S_IFCHR ? VFS_CHARDEVICE
                                             : VFS_FILE;
  n->ops = &fuse_node_ops;
  n->priv = fn;
  // Sin "default_permissions" los permisos los decide el demonio (Linux).
  n->no_perm_check = !c->default_perm;
  if ((a->mode & S_IFMT) == S_IFLNK) {
    uint8_t *out;
    int len = fuse_call(c, FUSE_READLINK, nodeid, NULL, 0, NULL, 0, &out);
    if (len >= 0) {
      if ((size_t)len >= sizeof(n->link_target))
        len = sizeof(n->link_target) - 1;
      memcpy(n->link_target, out, (size_t)len);
      n->link_target[len] = '\0';
      n->is_symlink = 1;
      kfree(out);
    }
  }
  return n;
}

static int lookup_in(struct fuse_conn *c, uint64_t parent, const char *name,
                     struct fuse_entry_out *e) {
  int rc = fuse_simple(c, FUSE_LOOKUP, parent, name, strlen(name) + 1, NULL, 0,
                       e, sizeof(*e));
  if (rc == 0 && e->nodeid == 0)
    rc = -ENOENT;
  return rc;
}

static int may_use(const struct fuse_conn *c) {
  process_t *p = process_current();
  return c->allow_other || !p || p->fsuid == c->uid;
}

static vfs_node_t *fuse_lookup(void *fs_priv, const char *path) {
  struct fuse_conn *c = (struct fuse_conn *)fs_priv;
  if (!c || !path || path[0] != '/' || !may_use(c))
    return NULL;
  struct fuse_entry_out e;
  memset(&e, 0, sizeof(e));
  e.nodeid = FUSE_ROOT_ID;
  const char *s = path;
  while (*s == '/')
    s++;
  if (!*s) {
    struct fuse_getattr_in in = {0};
    struct fuse_attr_out out;
    if (fuse_simple(c, FUSE_GETATTR, FUSE_ROOT_ID, &in, sizeof(in), NULL, 0,
                    &out, sizeof(out)) != 0)
      return NULL;
    return make_node(c, FUSE_ROOT_ID, &out.attr);
  }
  uint64_t parent = FUSE_ROOT_ID;
  char name[VFS_NAME_MAX];
  while (*s) {
    size_t l = 0;
    while (s[l] && s[l] != '/')
      l++;
    if (l >= sizeof(name)) {
      forget(c, parent);
      return NULL;
    }
    memcpy(name, s, l);
    name[l] = '\0';
    s += l;
    while (*s == '/')
      s++;
    int rc = lookup_in(c, parent, name, &e);
    forget(c, parent);
    if (rc != 0)
      return NULL;
    parent = e.nodeid;
  }
  return make_node(c, e.nodeid, &e.attr);
}

// Saca el fh que dejo el create() de esta tarea sobre `nodeid`.
static int made_take(struct fuse_conn *c, uint64_t nodeid, uint64_t *fh) {
  int found = 0;
  unsigned long f = spin_lock_irqsave(&c->lock);
  for (int i = 0; i < FUSE_MADE; i++)
    if (c->made[i].task == (void *)sched_current() &&
        c->made[i].nodeid == nodeid) {
      *fh = c->made[i].fh;
      c->made[i].task = NULL;
      found = 1;
      break;
    }
  spin_unlock_irqrestore(&c->lock, f);
  return found;
}

static void made_put(struct fuse_conn *c, uint64_t nodeid, uint64_t fh) {
  void *me = (void *)sched_current();
  uint64_t old_node = 0, old_fh = 0;
  unsigned long f = spin_lock_irqsave(&c->lock);
  int slot = -1;
  for (int i = 0; i < FUSE_MADE && slot < 0; i++)
    if (c->made[i].task == me)
      slot = i;
  for (int i = 0; i < FUSE_MADE && slot < 0; i++)
    if (!c->made[i].task)
      slot = i;
  if (slot < 0)
    slot = (int)(nodeid % FUSE_MADE);
  if (c->made[slot].task) { // nadie llego a abrirlo: hay que soltarlo
    old_node = c->made[slot].nodeid;
    old_fh = c->made[slot].fh;
  }
  c->made[slot].task = me;
  c->made[slot].nodeid = nodeid;
  c->made[slot].fh = fh;
  spin_unlock_irqrestore(&c->lock, f);
  if (old_node) {
    struct fuse_release_in rel = {.fh = old_fh, .flags = 2};
    req_noreply(c, FUSE_RELEASE, old_node, &rel, sizeof(rel));
  }
}

static int node_open_locked(vfs_node_t *node, int flags) {
  struct fnode *fn = FN(node);
  struct fuse_conn *c = fn->c;
  if (fn->opened)
    return 0;
  if (!fn->is_dir && made_take(c, fn->nodeid, &fn->fh)) {
    fn->opened = 1;
    fn->open_flags = flags;
    return 0;
  }
  struct fuse_open_in in = {0};
  struct fuse_open_out out;
  in.flags = (uint32_t)(flags & ~(AF_O_CREAT | AF_O_EXCL | AF_O_NOCTTY |
                                  AF_O_TRUNC));
  int rc = fuse_simple(c, fn->is_dir ? FUSE_OPENDIR : FUSE_OPEN, fn->nodeid,
                       &in, sizeof(in), NULL, 0, &out, sizeof(out));
  if (rc == -ENOSYS) { // el demonio no necesita open
    fn->fh = 0;
    rc = 0;
  } else if (rc == 0) {
    fn->fh = out.fh;
  }
  if (rc == 0) {
    fn->opened = 1;
    fn->open_flags = flags;
  }
  return rc;
}

// Para leer sin open() previo (exec, ELF, mmap) o escribir por la ruta.
static int node_ready(vfs_node_t *node, int flags) {
  struct fnode *fn = FN(node);
  mutex_lock(&fn->lock);
  int rc = node_open_locked(node, flags);
  mutex_unlock(&fn->lock);
  return rc;
}

static int fuse_op_open(vfs_node_t *node, int flags) {
  if (flags & 010000000) // O_PATH
    return 0;
  return node_ready(node, flags);
}

int fuse_flush_node(vfs_node_t *node) {
  if (!node || node->ops != &fuse_node_ops)
    return 0;
  struct fnode *fn = FN(node);
  if (!fn->opened || fn->is_dir)
    return 0;
  struct fuse_flush_in in = {.fh = fn->fh};
  int rc = fuse_simple(fn->c, FUSE_FLUSH, fn->nodeid, &in, sizeof(in), NULL, 0,
                       NULL, 0);
  return rc == -ENOSYS ? 0 : rc;
}

static int fuse_op_close(vfs_node_t *node) {
  struct fnode *fn = FN(node);
  if (!fn)
    return 0;
  struct fuse_conn *c = fn->c;
  if (fn->opened) {
    struct fuse_release_in in = {.fh = fn->fh,
                                 .flags = (uint32_t)fn->open_flags};
    req_noreply(c, fn->is_dir ? FUSE_RELEASEDIR : FUSE_RELEASE, fn->nodeid,
                &in, sizeof(in));
  }
  forget(c, fn->nodeid);
  kfree(fn->dents);
  kfree(fn);
  node->priv = NULL;
  conn_put(c);
  return 0;
}

static int64_t fuse_op_read(vfs_node_t *node, uint64_t off, size_t size,
                            void *buf) {
  struct fnode *fn = FN(node);
  int rc = node_ready(node, 0);
  if (rc != 0)
    return rc;
  size_t done = 0;
  while (done < size) {
    struct fuse_read_in in = {0};
    size_t want = size - done > FUSE_MAX_DATA ? FUSE_MAX_DATA : size - done;
    in.fh = fn->fh;
    in.offset = off + done;
    in.size = (uint32_t)want;
    in.flags = (uint32_t)fn->open_flags;
    uint8_t *out;
    int n = fuse_call(fn->c, FUSE_READ, fn->nodeid, &in, sizeof(in), NULL, 0,
                      &out);
    if (n < 0)
      return done ? (int64_t)done : n;
    if ((size_t)n > want)
      n = (int)want;
    memcpy((uint8_t *)buf + done, out, (size_t)n);
    kfree(out);
    done += (size_t)n;
    if ((size_t)n < want)
      break;
  }
  return (int64_t)done;
}

static int64_t fuse_op_write(vfs_node_t *node, uint64_t off, size_t size,
                             const void *buf) {
  struct fnode *fn = FN(node);
  int rc = node_ready(node, 1 /* O_WRONLY */);
  if (rc != 0)
    return rc;
  size_t done = 0;
  while (done < size) {
    struct fuse_write_in in = {0};
    struct fuse_write_out out;
    size_t want = size - done > fn->c->max_write ? fn->c->max_write
                                                 : size - done;
    in.fh = fn->fh;
    in.offset = off + done;
    in.size = (uint32_t)want;
    in.flags = (uint32_t)fn->open_flags;
    rc = fuse_simple(fn->c, FUSE_WRITE, fn->nodeid, &in, sizeof(in),
                     (const uint8_t *)buf + done, want, &out, sizeof(out));
    if (rc != 0)
      return done ? (int64_t)done : rc;
    if (out.size == 0 || out.size > want)
      return done ? (int64_t)done : -EIO;
    done += out.size;
  }
  if (off + done > node->size)
    node->size = (size_t)(off + done);
  return (int64_t)done;
}

// Respuesta comun de mknod/mkdir/symlink/link: solo interesa que exista.
static int make_entry(struct fnode *dir, uint32_t opcode, const void *a,
                      size_t an, const void *b, size_t bn) {
  struct fuse_entry_out e;
  int rc = fuse_simple(dir->c, opcode, dir->nodeid, a, an, b, bn, &e,
                       sizeof(e));
  if (rc == 0)
    forget(dir->c, e.nodeid);
  return rc;
}

static int fuse_op_create(vfs_node_t *dir, const char *name, uint32_t mode) {
  struct fnode *fn = FN(dir);
  struct fuse_create_in in = {.flags = AF_O_CREAT | AF_O_EXCL | 2 /* RDWR */,
                              .mode = S_IFREG | (mode & 07777)};
  uint8_t *out;
  int n = fuse_call(fn->c, FUSE_CREATE, fn->nodeid, &in, sizeof(in), name,
                    strlen(name) + 1, &out);
  if (n == -ENOSYS) {
    struct fuse_mknod_in mk = {.mode = S_IFREG | (mode & 07777)};
    return make_entry(fn, FUSE_MKNOD, &mk, sizeof(mk), name, strlen(name) + 1);
  }
  if (n < 0)
    return n;
  if ((size_t)n < sizeof(struct fuse_entry_out) + sizeof(struct fuse_open_out)) {
    kfree(out);
    return -EIO;
  }
  struct fuse_entry_out e;
  struct fuse_open_out o;
  memcpy(&e, out, sizeof(e));
  memcpy(&o, out + sizeof(e), sizeof(o));
  kfree(out);
  made_put(fn->c, e.nodeid, o.fh);
  return 0;
}

static int fuse_op_mkdir(vfs_node_t *dir, const char *name, uint32_t mode) {
  struct fuse_mkdir_in in = {.mode = mode & 07777};
  return make_entry(FN(dir), FUSE_MKDIR, &in, sizeof(in), name,
                    strlen(name) + 1);
}

static int fuse_op_mknod(vfs_node_t *dir, const char *name, uint32_t mode,
                         uint32_t rdev) {
  struct fuse_mknod_in in = {.mode = mode, .rdev = rdev};
  return make_entry(FN(dir), FUSE_MKNOD, &in, sizeof(in), name,
                    strlen(name) + 1);
}

static int fuse_op_symlink(vfs_node_t *dir, const char *name,
                           const char *target) {
  return make_entry(FN(dir), FUSE_SYMLINK, name, strlen(name) + 1, target,
                    strlen(target) + 1);
}

static int fuse_op_link(vfs_node_t *dir, const char *name, vfs_node_t *target) {
  if (target->ops != &fuse_node_ops || FN(target)->c != FN(dir)->c)
    return -EXDEV;
  struct fuse_link_in in = {.oldnodeid = FN(target)->nodeid};
  return make_entry(FN(dir), FUSE_LINK, &in, sizeof(in), name,
                    strlen(name) + 1);
}

static int fuse_op_unlink(vfs_node_t *dir, const char *name) {
  struct fnode *fn = FN(dir);
  struct fuse_entry_out e;
  int rc = lookup_in(fn->c, fn->nodeid, name, &e);
  if (rc != 0)
    return rc;
  int isdir = (e.attr.mode & S_IFMT) == S_IFDIR;
  forget(fn->c, e.nodeid);
  return fuse_simple(fn->c, isdir ? FUSE_RMDIR : FUSE_UNLINK, fn->nodeid, name,
                     strlen(name) + 1, NULL, 0, NULL, 0);
}

static int fuse_op_rename(vfs_node_t *src, const char *sn, vfs_node_t *dst,
                          const char *dn) {
  if (dst->ops != &fuse_node_ops || FN(dst)->c != FN(src)->c)
    return -EXDEV;
  struct fuse_rename_in in = {.newdir = FN(dst)->nodeid};
  size_t a = strlen(sn) + 1, b = strlen(dn) + 1;
  char *names = (char *)kmalloc(a + b);
  if (!names)
    return -ENOMEM;
  memcpy(names, sn, a);
  memcpy(names + a, dn, b);
  int rc = fuse_simple(FN(src)->c, FUSE_RENAME, FN(src)->nodeid, &in,
                       sizeof(in), names, a + b, NULL, 0);
  kfree(names);
  return rc;
}

static int setattr(vfs_node_t *node, struct fuse_setattr_in *in) {
  struct fnode *fn = FN(node);
  struct fuse_attr_out out;
  if (fn->opened && !fn->is_dir) {
    in->valid |= FATTR_FH;
    in->fh = fn->fh;
  }
  int rc = fuse_simple(fn->c, FUSE_SETATTR, fn->nodeid, in, sizeof(*in), NULL,
                       0, &out, sizeof(out));
  if (rc == 0)
    set_attr(node, &out.attr);
  return rc;
}

static int fuse_op_truncate(vfs_node_t *node, uint64_t size) {
  struct fuse_setattr_in in = {.valid = FATTR_SIZE, .size = size};
  return setattr(node, &in);
}

static int fuse_op_chmod(vfs_node_t *node, uint32_t mode) {
  struct fuse_setattr_in in = {.valid = FATTR_MODE,
                               .mode = (node->mode & S_IFMT) | (mode & 07777)};
  return setattr(node, &in);
}

static int fuse_op_chown(vfs_node_t *node, uint32_t uid, uint32_t gid) {
  struct fuse_setattr_in in = {0};
  if (uid != (uint32_t)-1) {
    in.valid |= FATTR_UID;
    in.uid = uid;
  }
  if (gid != (uint32_t)-1) {
    in.valid |= FATTR_GID;
    in.gid = gid;
  }
  return in.valid ? setattr(node, &in) : 0;
}

static int fuse_op_utimes(vfs_node_t *node, int64_t mtime) {
  struct fuse_setattr_in in = {.valid = FATTR_MTIME | FATTR_ATIME,
                               .mtime = (uint64_t)mtime,
                               .atime = (uint64_t)mtime};
  return setattr(node, &in);
}

static int fuse_op_fsync(vfs_node_t *node) {
  struct fnode *fn = FN(node);
  if (!fn->opened)
    return 0;
  struct fuse_fsync_in in = {.fh = fn->fh};
  int rc = fuse_simple(fn->c, fn->is_dir ? FUSE_FSYNCDIR : FUSE_FSYNC,
                       fn->nodeid, &in, sizeof(in), NULL, 0, NULL, 0);
  return rc == -ENOSYS ? 0 : rc;
}

// Lee el directorio entero en fn->dents (con fn->lock).
static int load_dir(vfs_node_t *dir) {
  struct fnode *fn = FN(dir);
  int rc = node_open_locked(dir, 0);
  if (rc != 0)
    return rc;
  kfree(fn->dents);
  fn->dents = NULL;
  fn->ndents = 0;
  uint32_t cap = 0;
  uint64_t off = 0;
  for (;;) {
    struct fuse_read_in in = {.fh = fn->fh, .offset = off, .size = 4096};
    uint8_t *out;
    int n = fuse_call(fn->c, FUSE_READDIR, fn->nodeid, &in, sizeof(in), NULL,
                      0, &out);
    if (n <= 0) {
      kfree(out);
      return n;
    }
    size_t p = 0;
    int got = 0;
    while (p + FUSE_NAME_OFFSET <= (size_t)n) {
      struct fuse_dirent d;
      memcpy(&d, out + p, FUSE_NAME_OFFSET);
      if (!d.namelen || p + FUSE_NAME_OFFSET + d.namelen > (size_t)n)
        break;
      const char *nm = (const char *)out + p + FUSE_NAME_OFFSET;
      p += FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + d.namelen);
      off = d.off;
      got = 1;
      if (d.namelen >= VFS_NAME_MAX || (nm[0] == '.' && d.namelen == 1) ||
          (d.namelen == 2 && nm[0] == '.' && nm[1] == '.'))
        continue;
      if (fn->ndents == cap) {
        if (cap >= FUSE_DIR_MAX)
          break;
        uint32_t nc = cap ? cap * 2 : 32;
        struct dent *nd = (struct dent *)kmalloc((size_t)nc * sizeof(*nd));
        if (!nd) {
          kfree(out);
          return -ENOMEM;
        }
        if (cap)
          memcpy(nd, fn->dents, (size_t)cap * sizeof(*nd));
        kfree(fn->dents);
        fn->dents = nd;
        cap = nc;
      }
      struct dent *e = &fn->dents[fn->ndents++];
      memcpy(e->name, nm, d.namelen);
      e->name[d.namelen] = '\0';
      e->type = d.type == 4 /* DT_DIR */   ? VFS_DIRECTORY
                : d.type == 10 /* DT_LNK */ ? VFS_SYMLINK_ENT
                                            : VFS_FILE;
    }
    kfree(out);
    if (!got || fn->ndents >= FUSE_DIR_MAX)
      return 0;
  }
}

static int fuse_op_readdir(vfs_node_t *dir, uint64_t index, vfs_dirent_t *out) {
  struct fnode *fn = FN(dir);
  mutex_lock(&fn->lock);
  int rc = 0;
  if (index == 0 || !fn->dents)
    rc = load_dir(dir);
  out->name[0] = '\0';
  out->type = 0;
  out->size = 0;
  if (rc == 0 && index < fn->ndents) {
    memcpy(out->name, fn->dents[index].name, VFS_NAME_MAX);
    out->type = fn->dents[index].type;
  }
  mutex_unlock(&fn->lock);
  return rc;
}

static vfs_ops_t fuse_node_ops = {
    .read = fuse_op_read,
    .write = fuse_op_write,
    .open = fuse_op_open,
    .close = fuse_op_close,
    .create = fuse_op_create,
    .mkdir = fuse_op_mkdir,
    .unlink = fuse_op_unlink,
    .mknod = fuse_op_mknod,
    .truncate = fuse_op_truncate,
    .readdir = fuse_op_readdir,
    .rename = fuse_op_rename,
    .symlink = fuse_op_symlink,
    .utimes = fuse_op_utimes,
    .chmod = fuse_op_chmod,
    .chown = fuse_op_chown,
    .link = fuse_op_link,
    .fsync = fuse_op_fsync,
};

// ---------------------------------------------------------------------------
// Sistema de ficheros
// ---------------------------------------------------------------------------
static int fuse_statfs(void *fs_priv, struct vfs_statfs *out) {
  struct fuse_conn *c = (struct fuse_conn *)fs_priv;
  memset(out, 0, sizeof(*out));
  out->f_type = FUSE_MAGIC;
  out->f_bsize = out->f_frsize = 4096;
  out->f_namelen = VFS_NAME_MAX - 1;
  struct fuse_statfs_out s;
  if (may_use(c) && fuse_simple(c, FUSE_STATFS, FUSE_ROOT_ID, NULL, 0, NULL, 0,
                                &s, sizeof(s)) == 0) {
    out->f_bsize = s.st.bsize;
    out->f_frsize = s.st.frsize ? s.st.frsize : s.st.bsize;
    out->f_blocks = s.st.blocks;
    out->f_bfree = s.st.bfree;
    out->f_bavail = s.st.bavail;
    out->f_files = s.st.files;
    out->f_ffree = s.st.ffree;
  }
  return 0;
}

static void fuse_umount(void *fs_priv) {
  struct fuse_conn *c = (struct fuse_conn *)fs_priv;
  conn_abort(c);
  conn_put(c);
}

void fuse_describe(void *fs_priv, struct vfs_mount_desc *d) {
  *d = ((struct fuse_conn *)fs_priv)->desc;
}

static vfs_fs_ops_t fuse_fs_ops = {
    .lookup = fuse_lookup,
    .name = "fuse",
    .statfs = fuse_statfs,
    .umount = fuse_umount,
};

struct vfs_fs_ops *fuse_get_vfs_ops(void) { return &fuse_fs_ops; }

void fuse_pin(void *priv) { conn_get((struct fuse_conn *)priv); }
void fuse_unpin(void *priv) { conn_put((struct fuse_conn *)priv); }

// "clave=numero" dentro de las opciones; -1 si no esta.
static long opt_num(const char *data, const char *key, int base) {
  size_t kl = strlen(key);
  for (const char *q = data; *q;) {
    if (!strncmp(q, key, kl) && q[kl] == '=') {
      long v = 0;
      for (q += kl + 1; *q >= '0' && *q < '0' + base; q++)
        v = v * base + (*q - '0');
      return v;
    }
    while (*q && *q != ',')
      q++;
    if (*q)
      q++;
  }
  return -1;
}

static int opt_has(const char *data, const char *key) {
  size_t kl = strlen(key);
  for (const char *q = data; *q;) {
    if (!strncmp(q, key, kl) && (q[kl] == ',' || !q[kl]))
      return 1;
    while (*q && *q != ',')
      q++;
    if (*q)
      q++;
  }
  return 0;
}

int fuse_new(vfs_node_t *dev, const char *type, const char *source,
             const char *data, void **out) {
  if (!dev || dev->ops != &fuse_dev_ops || !dev->priv)
    return -EINVAL;
  struct fuse_conn *c = (struct fuse_conn *)dev->priv;
  long mode = opt_num(data, "rootmode", 8);
  long uid = opt_num(data, "user_id", 10), gid = opt_num(data, "group_id", 10);
  if (mode < 0 || uid < 0 || gid < 0 || c->aborted)
    return -EINVAL;
  if (__atomic_exchange_n(&c->mounted, 1, __ATOMIC_ACQ_REL))
    return -EBUSY; // cada apertura de /dev/fuse sirve un montaje
  process_t *p = process_current();
  c->uid = cur_make_kuid(p, (uint32_t)uid);
  c->gid = cur_make_kgid(p, (uint32_t)gid);
  c->root_mode = (uint32_t)mode;
  c->allow_other = opt_has(data, "allow_other");
  c->default_perm = opt_has(data, "default_permissions");

  // fusermount3 -u busca su montaje por tipo "fuse*" y user_id=.
  snprintf(c->desc.type, sizeof(c->desc.type), "%s", type);
  snprintf(c->desc.source, sizeof(c->desc.source), "%s",
           source[0] ? source : type);
  for (char *q = c->desc.source; *q; q++)
    if (*q == ' ' || *q == '\n')
      *q = '_';
  snprintf(c->desc.opts, sizeof(c->desc.opts), "user_id=%u,group_id=%u%s",
           (unsigned)uid, (unsigned)gid, c->allow_other ? ",allow_other" : "");

  struct fuse_init_in in = {.major = FUSE_KERNEL_VERSION,
                            .minor = 31,
                            .max_readahead = FUSE_MAX_DATA,
                            .flags = FUSE_BIG_WRITES | FUSE_ASYNC_READ};
  struct freq *r = req_new(c, FUSE_INIT, 0, &in, sizeof(in), NULL, 0);
  if (!r)
    return -ENOMEM;
  // Va la primera de la cola. Nadie espera aqui: el demonio aun no lee (puede
  // ser el mismo proceso que monta).
  r->is_init = 1;
  int rc = req_queue(c, r);
  if (rc != 0)
    return rc;
  conn_get(c);
  *out = c;
  return 0;
}

void fuse_discard(void *priv) {
  struct fuse_conn *c = (struct fuse_conn *)priv;
  c->mounted = 0;
  conn_put(c);
}
