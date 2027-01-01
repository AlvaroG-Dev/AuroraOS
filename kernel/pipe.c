// kernel/pipe.c
//
// Pipe anónimo. Dos nodos VFS (read end / write end) que comparten un
// mismo pipe_t. El buffer es un ring de PIPE_BUF_SIZE bytes.
//
// Semántica:
//   - read: si no hay datos y quedan writers, bloquea. Si no hay datos
//     y no quedan writers, devuelve 0 (EOF).
//   - write: si no hay hueco y quedan readers, bloquea. Si no quedan
//     readers, devuelve -EPIPE (el shell lo trata como error).
//
// refcount:
//   - pipe->readers y pipe->writers cuentan nodos VFS vivos, no
//     holders del fd. El refcount del file_descriptor_t (gestionado por
//     vfs_close_for_proc) garantiza que un nodo solo se libera cuando el
//     último holder del fd cierra. En ese momento pipe_close decrementa
//     el contador correspondiente exactamente una vez.
//   - Cuando ambos contadores llegan a 0, se libera pipe_t.

#include "pipe.h"
#include "signal.h"
#include "heap.h"
#include "klog.h"
#include "mutex.h"
#include "process.h"
#include "sched.h"
#include "spinlock.h"
#include "string.h"
#include "uaccess.h"
#include "wait.h"
#include <stddef.h>

#ifndef EPIPE
#define EPIPE 32
#endif

// El buffer es un anillo con un productor y un consumidor a la vez: quien escribe
// (con wr_lock) solo toca el hueco libre y `head`; quien lee (con rd_lock), lo
// ocupado y `tail`. `count` los sincroniza, asi que cada lado copia directamente
// de/a la memoria del usuario sin parar al otro ni cortar las IRQ.
typedef struct pipe {
  uint8_t buf[PIPE_BUF_SIZE];
  size_t head;  // índice de escritura
  size_t tail;  // índice de lectura
  size_t count; // bytes en el buffer
  mutex_t rd_lock, wr_lock;
  int readers;
  int writers;
  int refs; // extremos VFS vivos (2 al crear). Controla el kfree(pipe_t).
  wait_queue_t read_wq;
  wait_queue_t write_wq;
  spinlock_t lock;
} pipe_t;

typedef struct {
  pipe_t *pipe;
  int is_write; // 0 = read end, 1 = write end
} pipe_end_t;

// ---------------------------------------------------------------------------
// Condiciones de despertar
// ---------------------------------------------------------------------------
static bool pipe_has_data(void *arg) {
  pipe_t *p = (pipe_t *)arg;

  size_t count = __atomic_load_n(&p->count, __ATOMIC_ACQUIRE);
  int writers = __atomic_load_n(&p->writers, __ATOMIC_ACQUIRE);
  return count > 0 || writers == 0;
}

// Escrituras de hasta esto son atomicas (POSIX): o cabe entera o se espera.
#define PIPE_ATOMIC 4096

typedef struct {
  pipe_t *p;
  size_t need;
} pipe_space_t;

static bool pipe_has_space(void *arg) {
  pipe_space_t *w = (pipe_space_t *)arg;
  size_t count = __atomic_load_n(&w->p->count, __ATOMIC_ACQUIRE);
  int readers = __atomic_load_n(&w->p->readers, __ATOMIC_ACQUIRE);
  return PIPE_BUF_SIZE - count >= w->need || readers == 0;
}

static bool pipe_readable(vfs_node_t *node) {
  pipe_end_t *end = node ? (pipe_end_t *)node->priv : NULL;
  if (!end || end->is_write)
    return false;
  return pipe_has_data(end->pipe);
}

static int pipe_read_poll(vfs_node_t *node, short events) {
  pipe_end_t *end = node ? (pipe_end_t *)node->priv : NULL;
  if (!end || end->is_write)
    return 0;
  // Como Linux: POLLIN solo si hay datos; sin escritores, POLLHUP.
  pipe_t *p = end->pipe;
  int ready = 0;
  if (__atomic_load_n(&p->writers, __ATOMIC_ACQUIRE) == 0)
    ready |= 16;
  if ((events & 1) && __atomic_load_n(&p->count, __ATOMIC_ACQUIRE) > 0)
    ready |= 1;
  return ready;
}

static int pipe_write_poll(vfs_node_t *node, short events) {
  pipe_end_t *end = node ? (pipe_end_t *)node->priv : NULL;
  if (!end || !end->is_write)
    return 0;
  pipe_t *p = end->pipe;
  int ready = 0;
  int readers = __atomic_load_n(&p->readers, __ATOMIC_ACQUIRE);
  size_t count = __atomic_load_n(&p->count, __ATOMIC_ACQUIRE);
  if (readers == 0)
    ready |= 8; // POLLERR
  if ((events & 4) && PIPE_BUF_SIZE - count >= PIPE_ATOMIC)
    ready |= 4;
  return ready;
}

// FIONREAD: cuánto hay sin leer. Java lo pregunta siempre al leer la salida de otro programa.
static int64_t pipe_ioctl(vfs_node_t *node, unsigned long req, uint64_t arg) {
  pipe_end_t *end = node ? (pipe_end_t *)node->priv : NULL;
  if (!end || req != 0x541B)
    return -ENOTTY;
  int n = (int)__atomic_load_n(&end->pipe->count, __ATOMIC_ACQUIRE);
  return !access_ok((void *)arg, 4) || copy_to_user((void *)arg, &n, 4) < 0 ? -EFAULT : 0;
}

static wait_queue_t *pipe_read_poll_wq(vfs_node_t *node) {
  pipe_end_t *end = node ? (pipe_end_t *)node->priv : NULL;
  return end ? &end->pipe->read_wq : NULL;
}

static wait_queue_t *pipe_write_poll_wq(vfs_node_t *node) {
  pipe_end_t *end = node ? (pipe_end_t *)node->priv : NULL;
  return end ? &end->pipe->write_wq : NULL;
}

// ---------------------------------------------------------------------------
// Ops
// ---------------------------------------------------------------------------
static int pipe_copy(void *dst, const void *src, size_t n, int from_user,
                     int to_user) {
  if (from_user)
    return copy_from_user(dst, src, n) < 0 ? -EFAULT : 0;
  if (to_user)
    return copy_to_user(dst, src, n) < 0 ? -EFAULT : 0;
  memcpy(dst, src, n);
  return 0;
}

static int64_t pipe_do_read(vfs_node_t *node, void *buf, size_t size, int user,
                            int nonblock) {
  pipe_end_t *end = (pipe_end_t *)node->priv;
  if (!end || !buf || end->is_write)
    return -EINVAL;
  pipe_t *p = end->pipe;
  if (size == 0)
    return 0;
  for (;;) {
    if (!pipe_has_data(p)) {
      if (nonblock)
        return -EAGAIN;
      int rc = wait_event_interruptible(&p->read_wq, pipe_has_data, p);
      if (rc < 0)
        return rc;
    }
    mutex_lock(&p->rd_lock);
    int writers = __atomic_load_n(&p->writers, __ATOMIC_ACQUIRE);
    size_t n = __atomic_load_n(&p->count, __ATOMIC_ACQUIRE);
    if (n == 0) {
      mutex_unlock(&p->rd_lock);
      if (writers == 0)
        return 0; // EOF (writers se leyo antes que count)
      continue;   // otro lector se llevo los datos
    }
    if (n > size)
      n = size;
    size_t first = PIPE_BUF_SIZE - p->tail;
    if (first > n)
      first = n;
    int rc = pipe_copy(buf, p->buf + p->tail, first, 0, user);
    if (rc == 0 && n > first)
      rc = pipe_copy((uint8_t *)buf + first, p->buf, n - first, 0, user);
    if (rc == 0) {
      p->tail = (p->tail + n) % PIPE_BUF_SIZE;
      __atomic_fetch_sub(&p->count, n, __ATOMIC_SEQ_CST);
    }
    mutex_unlock(&p->rd_lock);
    if (rc < 0)
      return rc;
    wake_up_all(&p->write_wq);
    return (int64_t)n;
  }
}

static int64_t pipe_do_write(vfs_node_t *node, const void *buf, size_t size,
                             int user, int nonblock) {
  pipe_end_t *end = (pipe_end_t *)node->priv;
  if (!end || !buf || !end->is_write)
    return -EINVAL;
  pipe_t *p = end->pipe;
  size_t total = 0;
  int64_t err = 0;
  while (total < size) {
    pipe_space_t w = {p, size <= PIPE_ATOMIC ? size : 1};
    if (!pipe_has_space(&w)) {
      if (nonblock) {
        err = -EAGAIN;
        break;
      }
      int rc = wait_event_interruptible(&p->write_wq, pipe_has_space, &w);
      if (rc < 0) {
        err = rc;
        break;
      }
    }
    mutex_lock(&p->wr_lock);
    if (__atomic_load_n(&p->readers, __ATOMIC_ACQUIRE) == 0) {
      mutex_unlock(&p->wr_lock);
      signal_raise_sigpipe(); // write() en pipe sin lectores: SIGPIPE + EPIPE
      err = -EPIPE;
      break;
    }
    size_t n = PIPE_BUF_SIZE - __atomic_load_n(&p->count, __ATOMIC_ACQUIRE);
    if (n < w.need) { // otro escritor lo ocupo
      mutex_unlock(&p->wr_lock);
      continue;
    }
    if (n > size - total)
      n = size - total;
    const uint8_t *src = (const uint8_t *)buf + total;
    size_t first = PIPE_BUF_SIZE - p->head;
    if (first > n)
      first = n;
    int rc = pipe_copy(p->buf + p->head, src, first, user, 0);
    if (rc == 0 && n > first)
      rc = pipe_copy(p->buf, src + first, n - first, user, 0);
    if (rc == 0) {
      p->head = (p->head + n) % PIPE_BUF_SIZE;
      __atomic_fetch_add(&p->count, n, __ATOMIC_SEQ_CST);
      total += n;
    }
    mutex_unlock(&p->wr_lock);
    if (rc < 0) {
      err = rc;
      break;
    }
    wake_up_all(&p->read_wq);
  }
  return total ? (int64_t)total : err;
}

static int64_t pipe_read(vfs_node_t *node, uint64_t offset, size_t size,
                         void *buf) {
  (void)offset;
  return pipe_do_read(node, buf, size, 0, 0);
}

static int64_t pipe_write(vfs_node_t *node, uint64_t offset, size_t size,
                          const void *buf) {
  (void)offset;
  return pipe_do_write(node, buf, size, 0, 0);
}

static int64_t pipe_read_fd(file_descriptor_t *f, void *ubuf, size_t n,
                            uint64_t *pos) {
  if (pos != &f->offset)
    return -ESPIPE; // pread
  return pipe_do_read(f->node, ubuf, n, 1, f->flags & 0x800 /* O_NONBLOCK */);
}

static int64_t pipe_write_fd(file_descriptor_t *f, const void *ubuf, size_t n,
                             uint64_t *pos) {
  if (pos != &f->offset)
    return -ESPIPE;
  return pipe_do_write(f->node, ubuf, n, 1, f->flags & 0x800);
}

static int pipe_open(vfs_node_t *node, int flags) {
  (void)node;
  (void)flags;
  return 0;
}

static int pipe_close(vfs_node_t *node) {
  pipe_end_t *end = (pipe_end_t *)node->priv;
  if (!end)
    return 0;
  pipe_t *p = end->pipe;
  int is_write = end->is_write;

  unsigned long flags = spin_lock_irqsave(&p->lock);
  if (is_write)
    __atomic_fetch_sub(&p->writers, 1, __ATOMIC_RELEASE);
  else
    __atomic_fetch_sub(&p->readers, 1, __ATOMIC_RELEASE);
  int new_readers = p->readers;
  int new_writers = p->writers;
  spin_unlock_irqrestore(&p->lock, flags);

  LOG_TRACE("[PIPE-CLOSE] is_write=%d -> readers=%d writers=%d", is_write,
            new_readers, new_writers);

  kfree(end);
  node->priv = NULL;

  // Despertar al otro extremo para que vea EOF o -EPIPE.
  // p sigue vivo: todavía tenemos nuestra referencia (refs).
  wake_up_all(&p->read_wq);
  wake_up_all(&p->write_wq);

  // Solo el último extremo en llegar aquí libera pipe_t. Se hace
  // DESPUÉS de los wake_up, así nadie toca p tras el kfree.
  if (__atomic_sub_fetch(&p->refs, 1, __ATOMIC_ACQ_REL) == 0)
    kfree(p);
  return 0;
}

static vfs_ops_t pipe_read_ops = {
    .read = pipe_read,
    .read_fd = pipe_read_fd,
    .write = NULL,
    .open = pipe_open,
    .close = pipe_close,
    .readable = pipe_readable,
    .poll = pipe_read_poll,
    .poll_wq = pipe_read_poll_wq,
    .ioctl = pipe_ioctl,
};

static vfs_ops_t pipe_write_ops = {
    .read = NULL,
    .write = pipe_write,
    .write_fd = pipe_write_fd,
    .open = pipe_open,
    .close = pipe_close,
    .readable = NULL,
    .poll = pipe_write_poll,
    .poll_wq = pipe_write_poll_wq,
    .ioctl = pipe_ioctl,
};

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------
int vfs_pipe_create(vfs_node_t **read_end, vfs_node_t **write_end) {
  if (!read_end || !write_end)
    return -EINVAL;

  pipe_t *p = (pipe_t *)kzalloc(sizeof(pipe_t));
  pipe_end_t *re = (pipe_end_t *)kzalloc(sizeof(pipe_end_t));
  pipe_end_t *we = (pipe_end_t *)kzalloc(sizeof(pipe_end_t));
  vfs_node_t *rn = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
  vfs_node_t *wn = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
  if (!p || !re || !we || !rn || !wn) {
    kfree(p);
    kfree(re);
    kfree(we);
    kfree(rn);
    kfree(wn);
    return -ENOMEM;
  }

  wait_queue_init(&p->read_wq);
  wait_queue_init(&p->write_wq);
  spin_init(&p->lock);
  mutex_init(&p->rd_lock);
  mutex_init(&p->wr_lock);
  p->readers = 1;
  p->writers = 1;
  p->refs = 2; // [FIX] un ref por extremo

  re->pipe = p;
  re->is_write = 0;
  we->pipe = p;
  we->is_write = 1;

  rn->name[0] = 'p';
  rn->name[1] = '\0';
  rn->flags = VFS_FILE;
  rn->size = 0;
  // S_IFIFO + inodo unico por tuberia: GNU grep compara dev/ino de stdin y stdout
  // (si ambos parecen el mismo fichero regular dice "input file is also the output").
  static uint64_t g_pipe_ino = 0x40000000ull;
  uint64_t pino = __atomic_add_fetch(&g_pipe_ino, 1, __ATOMIC_RELAXED);
  rn->mode = 0010000 | 0600;
  rn->inode = pino;
  rn->ops = &pipe_read_ops;
  rn->fs = NULL;
  rn->priv = re;

  rn->ref_count = 1; // ← AÑADIR
  wn->ref_count = 1; // ← AÑADIR

  wn->name[0] = 'p';
  wn->name[1] = '\0';
  wn->flags = VFS_FILE;
  wn->size = 0;
  wn->mode = 0010000 | 0600;
  wn->inode = pino;
  wn->ops = &pipe_write_ops;
  wn->fs = NULL;
  wn->priv = we;

  *read_end = rn;
  *write_end = wn;
  return 0;
}
int vfs_node_is_pipe(const vfs_node_t *n) {
  return n && (n->ops == &pipe_read_ops || n->ops == &pipe_write_ops);
}
