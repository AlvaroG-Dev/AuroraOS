// kernel/pty.c
//
// [PTY Fase 2] Implementación del pool de PTYs y el par master/slave.
//
// Ver pty.h para la descripción del modelo.

#include "pty.h"
#include "heap.h"
#include "klog.h"
#include "process.h"
#include "pty.h" // [2.3] tty_get_path para /proc/<pid>/ctty
#include "string.h"
#include "uaccess.h"
#include "vfs.h"

static tty_pty_t g_ptys[PTY_MAX];
static spinlock_t g_pty_lock;
static int g_pty_ready = 0;

void pty_init(void) {
  memset(g_ptys, 0, sizeof(g_ptys));
  spin_init(&g_pty_lock);
  g_pty_ready = 1;
  LOG_INFO("[PTY] Pool inicializado (%d slots)", PTY_MAX);
}

// ---------------------------------------------------------------------------
// Asignación
// ---------------------------------------------------------------------------
tty_pty_t *pty_alloc(void) {
  if (!g_pty_ready)
    return NULL;

  unsigned long flags = spin_lock_irqsave(&g_pty_lock);
  tty_pty_t *found = NULL;
  for (int i = 0; i < PTY_MAX; i++) {
    if (!g_ptys[i].in_use) {
      found = &g_ptys[i];
      break;
    }
  }
  if (!found) {
    spin_unlock_irqrestore(&g_pty_lock, flags);
    return NULL;
  }

  // Reset completo del slot.
  memset(found, 0, sizeof(*found));
  found->in_use = 1;
  found->index = (uint32_t)(found - g_ptys);
  found->slave_locked = 0;
  found->master_open = 0;
  found->slave_open = 0;
  found->slave_ever_opened = 0;
  found->slave.fg_pgid = 0;
  found->slave.session_leader_pid = 0;

  spin_init(&found->slave.lock);
  spin_init(&found->m_lock);
  wait_queue_init(&found->slave.read_wq);
  wait_queue_init(&found->m_read_wq);

  tty_set_defaults(&found->slave);
  found->slave.pty = found;
  found->slave.winsize_cols = 80;
  found->slave.winsize_rows = 24;

  spin_unlock_irqrestore(&g_pty_lock, flags);
  LOG_DEBUG("[PTY] alloc -> /dev/pts/%u", found->index);
  return found;
}

void pty_free(tty_pty_t *pty) {
  if (!pty || !pty->in_use)
    return;
  unsigned long flags = spin_lock_irqsave(&g_pty_lock);
  LOG_DEBUG("[PTY] free /dev/pts/%u", pty->index);
  pty->in_use = 0;
  spin_unlock_irqrestore(&g_pty_lock, flags);

  wake_up_all(&pty->m_read_wq);
  // wake_up_all(&pty->m_write_wq);   ← ELIMINAR

  process_clear_ctty_for((struct tty *)&pty->slave);
}

void pty_release_master(void *pty_ptr) {
  tty_pty_t *pty = (tty_pty_t *)pty_ptr;
  if (!pty)
    return;
  unsigned long flags = spin_lock_irqsave(&g_pty_lock);
  if (pty->master_open > 0)
    pty->master_open--;
  int free_it = (pty->master_open == 0 && pty->slave_open == 0);
  int closed = pty->master_open == 0;
  spin_unlock_irqrestore(&g_pty_lock, flags);
  if (free_it)
    pty_free(pty);
  else if (closed) // quien esperaba para escribir recibe EIO
    wake_up_all(&pty->slave.read_wq);
}

void pty_release_slave(void *pty_ptr) {
  tty_pty_t *pty = (tty_pty_t *)pty_ptr;
  if (!pty)
    return;
  unsigned long flags = spin_lock_irqsave(&g_pty_lock);
  if (pty->slave_open > 0)
    pty->slave_open--;
  int became_eof = (pty->slave_open == 0);
  int free_it = (pty->master_open == 0 && pty->slave_open == 0);
  spin_unlock_irqrestore(&g_pty_lock, flags);

  if (free_it) {
    pty_free(pty);
  } else if (became_eof) {
    wake_up_all(&pty->m_read_wq);
  }
}

// ---------------------------------------------------------------------------
// Master → Slave
// ---------------------------------------------------------------------------
int64_t pty_master_write(tty_pty_t *pty, const void *buf, size_t size) {
  if (!pty || !buf || size == 0)
    return 0;
  const uint8_t *src = (const uint8_t *)buf;
  size_t i = 0;
  while (i < size && tty_slave_can_receive(&pty->slave, src[i]))
    tty_slave_receive(&pty->slave, src[i++]);
  return (int64_t)i; // puede ser menos: el slave está lleno
}

// El programa ha leído su entrada: hay sitio para quien escribe en el master.
void pty_input_drained(struct tty_pty *pty) { wake_up_all(&pty->m_read_wq); }

static bool pty_input_has_room(void *arg) {
  tty_pty_t *pty = (tty_pty_t *)arg;
  return tty_slave_can_receive(&pty->slave, 'a') ||
         __atomic_load_n(&pty->slave_open, __ATOMIC_ACQUIRE) == 0;
}

// write() del master. Como en Linux: si el programa no lee, con O_NONBLOCK se
// devuelve lo que cupo (o EAGAIN) y sin él se espera, sin el cerrojo del fd para
// que otro hilo pueda seguir leyendo del master.
static int64_t pty_master_write_fd(file_descriptor_t *f, const void *ubuf,
                                   size_t n, uint64_t *pos) {
  if (pos != &f->offset)
    return -ESPIPE;
  tty_pty_t *pty = (tty_pty_t *)f->node->priv;
  size_t total = 0;
  int64_t err = 0;
  while (total < n) {
    uint8_t tmp[256];
    size_t chunk = n - total < sizeof(tmp) ? n - total : sizeof(tmp);
    if (copy_from_user(tmp, (const uint8_t *)ubuf + total, chunk) < 0) {
      err = -EFAULT;
      break;
    }
    size_t done = (size_t)pty_master_write(pty, tmp, chunk);
    total += done;
    if (done == chunk)
      continue;
    if (__atomic_load_n(&pty->slave_open, __ATOMIC_ACQUIRE) == 0) {
      total = n; // nadie lo va a leer ya
      break;
    }
    if (f->flags & 0x800 /* O_NONBLOCK */) {
      err = -EAGAIN;
      break;
    }
    int rc = wait_event_interruptible(&pty->m_read_wq, pty_input_has_room, pty);
    if (rc < 0) {
      err = rc;
      break;
    }
  }
  return total ? (int64_t)total : err;
}

// ---------------------------------------------------------------------------
// Slave → Master.
//
// Como en Linux: lo que escribe el programa ESPERA a que el terminal lea
// (pty_slave_write_user), o da EAGAIN con O_NONBLOCK. El eco (pty_slave_emit) no
// puede esperar, porque lo genera quien escribe en el master, que suele ser el
// mismo que tiene que leer: si no cabe, se descarta.
// ---------------------------------------------------------------------------

// Hay sitio para escribir. Con histéresis: se despierta al vaciarse la mitad y no
// por cada byte leído.
static bool pty_output_has_room(void *arg) {
  tty_pty_t *pty = (tty_pty_t *)arg;
  return __atomic_load_n(&pty->m_count, __ATOMIC_ACQUIRE) <= PTY_M_BUF_SIZE / 2 ||
         __atomic_load_n(&pty->master_open, __ATOMIC_ACQUIRE) == 0;
}

// Mete lo que quepa de `src`, con el post-proceso de salida (OPOST|ONLCR:
// "\n" -> "\r\n"). Devuelve los bytes de `src` consumidos.
size_t pty_slave_push(tty_pty_t *pty, const uint8_t *src, size_t size) {
  bool onlcr = (pty->slave.oflag & TTY_OFLAG_OPOST) && (pty->slave.oflag & TTY_OFLAG_ONLCR);
  size_t i = 0;
  unsigned long flags = spin_lock_irqsave(&pty->m_lock);
  for (; i < size; i++) {
    bool nl = onlcr && src[i] == '\n';
    if (pty->m_count + (nl ? 2 : 1) > PTY_M_BUF_SIZE)
      break;
    if (nl) {
      pty->m_buf[pty->m_tail] = '\r';
      pty->m_tail = (pty->m_tail + 1) % PTY_M_BUF_SIZE;
      pty->m_count++;
    }
    pty->m_buf[pty->m_tail] = src[i];
    pty->m_tail = (pty->m_tail + 1) % PTY_M_BUF_SIZE;
    pty->m_count++;
  }
  spin_unlock_irqrestore(&pty->m_lock, flags);
  if (i)
    wake_up_all(&pty->m_read_wq);
  return i;
}

// write() de un programa sobre el slave (/dev/pts/N o /dev/tty).
int64_t pty_slave_write_user(tty_pty_t *pty, const void *ubuf, size_t n, int nonblock) {
  // Un fd más mientras dura: por /dev/tty se puede escribir sin tener abierto el
  // slave, y el hueco no debe reutilizarse con alguien esperando en él.
  unsigned long flags = spin_lock_irqsave(&g_pty_lock);
  bool alive = pty->in_use && pty->master_open > 0;
  if (alive)
    pty->slave_open++;
  spin_unlock_irqrestore(&g_pty_lock, flags);
  if (!alive)
    return -EIO;
  size_t total = 0;
  int64_t err = 0;
  while (total < n) {
    uint8_t tmp[512];
    size_t chunk = n - total < sizeof(tmp) ? n - total : sizeof(tmp);
    if (copy_from_user(tmp, (const uint8_t *)ubuf + total, chunk) < 0) {
      err = -EFAULT;
      break;
    }
    if (__atomic_load_n(&pty->master_open, __ATOMIC_ACQUIRE) == 0) {
      err = -EIO; // el terminal se ha cerrado
      break;
    }
    size_t done = pty_slave_push(pty, tmp, chunk);
    total += done;
    if (done == chunk)
      continue;
    if (nonblock) {
      err = -EAGAIN;
      break;
    }
    int rc = wait_event_interruptible(&pty->slave.read_wq, pty_output_has_room, pty);
    if (rc < 0) {
      err = rc;
      break;
    }
  }
  pty_release_slave(pty);
  return total ? (int64_t)total : err;
}

static int64_t pty_slave_write_fd(file_descriptor_t *f, const void *ubuf, size_t n,
                                  uint64_t *pos) {
  if (pos != &f->offset)
    return -ESPIPE;
  return pty_slave_write_user((tty_pty_t *)f->node->priv, ubuf, n,
                              f->flags & 0x800 /* O_NONBLOCK */);
}

bool pty_slave_writable(tty_pty_t *pty) { return pty_output_has_room(pty); }

void pty_slave_emit(struct tty_pty *pty_opaque, const void *buf, size_t size) {
  tty_pty_t *pty = (tty_pty_t *)pty_opaque;
  if (!pty || !buf || size == 0)
    return;

  const uint8_t *src = (const uint8_t *)buf;
  unsigned long flags = spin_lock_irqsave(&pty->m_lock);
  size_t space = PTY_M_BUF_SIZE - pty->m_count;
  size_t to_write = size;
  size_t dropped = 0;
  if (to_write > space) {
    dropped = to_write - space;
    to_write = space;
  }
  for (size_t i = 0; i < to_write; i++) {
    pty->m_buf[pty->m_tail] = src[i];
    pty->m_tail = (pty->m_tail + 1) % PTY_M_BUF_SIZE;
  }
  pty->m_count += to_write;
  size_t m_count_now = pty->m_count;
  spin_unlock_irqrestore(&pty->m_lock, flags);

  if (to_write > 0)
    wake_up_all(&pty->m_read_wq);

  // [rate-limit] Solo loguear 1 vez por segundo por PTY. Antes, un
  // volcado grande inundaba el serial con cientos de WARN en pocos ms.
  if (dropped > 0) {
    static uint64_t last_warn_tick[PTY_MAX] = {0};
    uint64_t now = sched_get_ticks();
    uint32_t idx = pty->index;
    if (idx < PTY_MAX && now - last_warn_tick[idx] >= 1000) {
      last_warn_tick[idx] = now;
      LOG_WARN("[PTY] /dev/pts/%u buffer lleno (%zu/%d). "
               "Descartados %zu bytes (rate-limited)",
               idx, m_count_now, PTY_M_BUF_SIZE, dropped);
    }
  }
}

// ---------------------------------------------------------------------------
// Read del master
// ---------------------------------------------------------------------------
//
// [FIX EOF] Condición de despertar del master:
//   - hay datos en m_buf → true
//   - slave ya fue abierto y ahora no tiene ningún fd abierto → true (EOF)
//   - en cualquier otro caso → false
//
// El "slave_ever_opened" evita que, durante la ventana entre
// open(master) y open(slave), la condición dé EOF falso.
static bool pty_master_has_data(void *arg) {
  tty_pty_t *pty = (tty_pty_t *)arg;

  unsigned long flags = spin_lock_irqsave(&pty->m_lock);
  bool has_data = pty->m_count > 0;
  spin_unlock_irqrestore(&pty->m_lock, flags);
  if (has_data)
    return true;

  unsigned long flags2 = spin_lock_irqsave(&g_pty_lock);
  bool eof = (pty->slave_ever_opened && pty->slave_open == 0);
  spin_unlock_irqrestore(&g_pty_lock, flags2);
  return eof;
}

int64_t pty_master_read(tty_pty_t *pty, void *buf, size_t size) {
  if (!pty || !buf || size == 0)
    return 0;

  for (;;) {
    long rc = wait_event_interruptible_timeout(&pty->m_read_wq,
                                               pty_master_has_data, pty, 100);
    if (rc < 0)
      return -EINTR;
    // rc == 0: timeout → volver a iterar. Si nadie despertó por datos,
    // reintentamos: nunca bloqueamos más de 100 ms.

    unsigned long flags = spin_lock_irqsave(&pty->m_lock);
    size_t n = pty->m_count < size ? pty->m_count : size;
    uint8_t *out = (uint8_t *)buf;
    for (size_t i = 0; i < n; i++) {
      out[i] = pty->m_buf[pty->m_head];
      pty->m_head = (pty->m_head + 1) % PTY_M_BUF_SIZE;
    }
    bool was_full = pty->m_count > PTY_M_BUF_SIZE / 2;
    pty->m_count -= n;
    bool room = was_full && pty->m_count <= PTY_M_BUF_SIZE / 2;
    spin_unlock_irqrestore(&pty->m_lock, flags);
    if (room) // programas esperando para escribir (write o POLLOUT)
      wake_up_all(&pty->slave.read_wq);

    if (n > 0)
      return (int64_t)n;

    unsigned long flags2 = spin_lock_irqsave(&g_pty_lock);
    bool eof = (pty->slave_ever_opened && pty->slave_open == 0);
    spin_unlock_irqrestore(&g_pty_lock, flags2);
    if (eof)
      return 0;
  }
}

// ---------------------------------------------------------------------------
// Condiciones para poll
// ---------------------------------------------------------------------------
//
// [FIX EOF] SIN CAMBIOS respecto a la versión original. Solo mira m_count.
// Añadir aquí la condición de EOF hacía que poll() del terminal app
// devolviera POLLIN antes de que el slave estuviera listo, causando un
// busy-loop en el render loop.
bool pty_master_readable(tty_pty_t *pty) {
  if (!pty)
    return false;
  unsigned long flags = spin_lock_irqsave(&pty->m_lock);
  bool ok = pty->m_count > 0;
  spin_unlock_irqrestore(&pty->m_lock, flags);
  return ok;
}

bool pty_slave_readable(tty_pty_t *pty) {
  if (!pty)
    return false;
  unsigned long flags = spin_lock_irqsave(&pty->slave.lock);
  bool ok = pty->slave.count > 0 || pty->slave.eof_pending;
  spin_unlock_irqrestore(&pty->slave.lock, flags);
  return ok;
}

// ---------------------------------------------------------------------------
// [Fase 3] file_descriptor_t ops para master y slave.
//
// El nodo lleva priv = tty_pty_t* del par. Cada fd tiene su propio nodo
// (no compartido), así que node->priv es único por fd.
// ---------------------------------------------------------------------------

static int64_t pty_master_read_op(vfs_node_t *n, uint64_t off, size_t sz,
                                  void *buf) {
  (void)off;
  return pty_master_read((tty_pty_t *)n->priv, buf, sz);
}

static int64_t pty_master_write_op(vfs_node_t *n, uint64_t off, size_t sz,
                                   const void *buf) {
  (void)off;
  return pty_master_write((tty_pty_t *)n->priv, buf, sz);
}

static int pty_master_poll_op(vfs_node_t *n, short events) {
  tty_pty_t *p = (tty_pty_t *)n->priv;
  int rev = 0;

  if ((events & 1 /*POLLIN*/) && pty_master_readable(p))
    rev |= 1;
  if ((events & 4 /*POLLOUT*/) && pty_input_has_room(p))
    rev |= 4;

  unsigned long flags = spin_lock_irqsave(&g_pty_lock);
  bool eof = (p->slave_ever_opened && p->slave_open == 0);
  spin_unlock_irqrestore(&g_pty_lock, flags);
  if (eof)
    rev |= 0x10; // POLLHUP

  return rev;
}

static int64_t pty_master_ioctl_op(vfs_node_t *n, unsigned long req,
                                   uint64_t arg) {
  tty_pty_t *p = (tty_pty_t *)n->priv;

  switch (req) {
  case TIOCGPTN: { // Devolver el índice N (int).
    if (!access_ok((void *)arg, sizeof(int32_t)))
      return -EFAULT;
    int32_t num = (int32_t)p->index;
    if (copy_to_user((void *)arg, &num, sizeof(num)) < 0)
      return -EFAULT;
    return 0;
  }
  case TIOCSPTLCK: { // Bloquear/desbloquear el slave.
    if (!access_ok((void *)arg, sizeof(int32_t)))
      return -EFAULT;
    int32_t val;
    if (copy_from_user(&val, (void *)arg, sizeof(val)) < 0)
      return -EFAULT;
    unsigned long flags = spin_lock_irqsave(&g_pty_lock);
    p->slave_locked = (val != 0) ? 1 : 0;
    spin_unlock_irqrestore(&g_pty_lock, flags);
    return 0;
  }
  // Resto de ioctls (TIOCGWINSZ, TIOCSWINSZ, TCGETS, TCSETS, ...) van
  // al slave. Es lo que hace Linux: el master actúa como proxy del
  // termios/winsize del slave.
  default:
    return tty_ioctl(&p->slave, req, arg);
  }
}

static int pty_master_close_op(vfs_node_t *n) {
  pty_release_master(n->priv);
  return 0;
}

static wait_queue_t *pty_master_poll_wq_op(vfs_node_t *n) {
  return &((tty_pty_t *)n->priv)->m_read_wq;
}

static wait_queue_t *pty_slave_poll_wq_op(vfs_node_t *n) {
  return &((tty_pty_t *)n->priv)->slave.read_wq;
}

static vfs_ops_t pty_master_ops = {
    .read = pty_master_read_op,
    .write = pty_master_write_op,
    .write_fd = pty_master_write_fd,
    .poll = pty_master_poll_op,
    .poll_wq = pty_master_poll_wq_op,
    .ioctl = pty_master_ioctl_op,
    .close = pty_master_close_op,
};

// ---------------------------------------------------------------------------
// Ops del slave: delegan directamente en el tty_t embebido del par.
// ---------------------------------------------------------------------------

static int64_t pty_slave_read_op(vfs_node_t *n, uint64_t off, size_t sz,
                                 void *buf) {
  return tty_read(&((tty_pty_t *)n->priv)->slave, off, sz, buf);
}

static int64_t pty_slave_write_op(vfs_node_t *n, uint64_t off, size_t sz,
                                  const void *buf) {
  return tty_write(&((tty_pty_t *)n->priv)->slave, off, sz, buf);
}

static int pty_slave_poll_op(vfs_node_t *n, short events) {
  return tty_poll(&((tty_pty_t *)n->priv)->slave, events);
}

static int64_t pty_slave_ioctl_op(vfs_node_t *n, unsigned long req,
                                  uint64_t arg) {
  return tty_ioctl(&((tty_pty_t *)n->priv)->slave, req, arg);
}

static int pty_slave_close_op(vfs_node_t *n) {
  pty_release_slave(n->priv);
  return 0;
}

static vfs_ops_t pty_slave_ops = {
    .read = pty_slave_read_op,
    .write = pty_slave_write_op,
    .write_fd = pty_slave_write_fd,
    .poll = pty_slave_poll_op,
    .poll_wq = pty_slave_poll_wq_op,
    .ioctl = pty_slave_ioctl_op,
    .close = pty_slave_close_op,
};

// ---------------------------------------------------------------------------
// Helper: construir (nodo, fd) y publicar en proc->fds[fd_num].
//
// [FIX] El nodo lleva el PATH COMPLETO en node->name ("/dev/ptmx" o
// "/dev/pts/N"), no solo el nombre corto ("ptmx", "pts"). El VFS usa
// node->name para:
//   - El symlink /proc/<pid>/fd/N, que lsof lee como readlink.
//   - Cualquier lookup posterior que reconstruya el path.
//
// Antes pasábamos "ptmx" / "pts" y el symlink quedaba como "ptmx" o
// "pts" a secas, que lsof mostraba tal cual (parecía un path inválido).
// ---------------------------------------------------------------------------
static int pty_install_fd(struct process *proc, int fd_num, tty_pty_t *p,
                          vfs_ops_t *ops, const char *name) {
  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
  if (!n)
    return -ENOMEM;
  size_t nl = strlen(name);
  if (nl >= sizeof(n->name))
    nl = sizeof(n->name) - 1;
  memcpy(n->name, name, nl);
  n->name[nl] = '\0';
  n->flags = VFS_CHARDEVICE;
  n->ops = ops;
  n->priv = p;
  n->mode = S_IFCHR | 0620;
  // Major 136 = /dev/pts (Linux). Minor = índice del PTY.
  n->rdev = (136u << 8) | (uint32_t)(p->index & 0xFF);
  n->ref_count = 1;

  file_descriptor_t *fd =
      (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
  if (!fd) {
    kfree(n);
    return -ENOMEM;
  }
  fd->node = n;
  fd->offset = 0;
  fd->flags = O_RDWR;
  fd->ref_count = 1;
  wait_queue_init(&fd->read_wq);
  wait_queue_init(&fd->write_wq);

  proc->fds[fd_num] = fd;
  return 0;
}

// ---------------------------------------------------------------------------
// Open del master: /dev/ptmx
// ---------------------------------------------------------------------------
int pty_open_master_fd(struct process *proc, int fd_num) {
  if (!proc || fd_num < 0 || fd_num >= MAX_PROCESS_FDS)
    return -EINVAL;
  if (proc->fds[fd_num])
    return -EBUSY;

  tty_pty_t *p = pty_alloc();
  if (!p)
    return -ENOMEM;

  unsigned long flags = spin_lock_irqsave(&g_pty_lock);
  if (p->master_open > 0) {
    spin_unlock_irqrestore(&g_pty_lock, flags);
    pty_free(p);
    return -EBUSY;
  }
  p->master_open = 1;
  spin_unlock_irqrestore(&g_pty_lock, flags);

  // [FIX] path completo, no "ptmx".
  int rc = pty_install_fd(proc, fd_num, p, &pty_master_ops, "/dev/ptmx");
  if (rc != 0) {
    pty_release_master(p);
    return rc;
  }
  LOG_DEBUG("[PTY] open master -> /dev/pts/%u", p->index);
  return 0;
}

// ---------------------------------------------------------------------------
// Open del slave: /dev/pts/N
// ---------------------------------------------------------------------------
void pty_acquire_ctty(struct process *proc, int index) {
  if (!proc || index < 0 || index >= PTY_MAX)
    return;
  tty_pty_t *p = &g_ptys[index];
  if (proc->sid != proc->pid || proc->ctty || p->slave.session_leader_pid != 0)
    return;
  p->slave.session_leader_pid = proc->pid;
  p->slave.fg_pgid = proc->pgid;
  proc->ctty = &p->slave;
}

int pty_open_slave_fd(struct process *proc, int fd_num, int index) {
  if (!proc || fd_num < 0 || fd_num >= MAX_PROCESS_FDS)
    return -EINVAL;
  if (index < 0 || index >= PTY_MAX)
    return -EINVAL;
  if (proc->fds[fd_num])
    return -EBUSY;

  tty_pty_t *p = &g_ptys[index];

  unsigned long flags = spin_lock_irqsave(&g_pty_lock);
  if (!p->in_use) {
    spin_unlock_irqrestore(&g_pty_lock, flags);
    return -ENOENT;
  }
  if (p->slave_locked) {
    spin_unlock_irqrestore(&g_pty_lock, flags);
    return -EIO;
  }
  if (p->master_open == 0) {
    // El slave solo existe mientras haya master. Sin master, no hay
    // quién reciba el output ni quién envíe el input.
    spin_unlock_irqrestore(&g_pty_lock, flags);
    return -ENXIO;
  }
  p->slave_open++;
  p->slave_ever_opened = 1; // [FIX EOF]
  spin_unlock_irqrestore(&g_pty_lock, flags);

  // [FIX] Construir "/dev/pts/N" en un buffer local.
  char name[32];
  int n = 0;
  const char *pfx = "/dev/pts/";
  while (*pfx && n < (int)sizeof(name) - 3)
    name[n++] = *pfx++;
  if (index == 0) {
    name[n++] = '0';
  } else {
    char tmp[8];
    int tn = 0;
    int v = index;
    while (v > 0) {
      tmp[tn++] = (char)('0' + v % 10);
      v /= 10;
    }
    while (tn > 0 && n < (int)sizeof(name) - 1)
      name[n++] = tmp[--tn];
  }
  name[n] = '\0';

  int rc = pty_install_fd(proc, fd_num, p, &pty_slave_ops, name);
  if (rc != 0) {
    pty_release_slave(p);
    return rc;
  }
  LOG_DEBUG("[PTY] open slave /dev/pts/%d", index);
  return 0;
}

int pty_is_in_use(int idx) {
  if (idx < 0 || idx >= PTY_MAX)
    return 0;
  return g_ptys[idx].in_use;
}

struct tty_pty *pty_slave_from_fd(struct file_descriptor *fd) {
  if (!fd || !fd->node)
    return NULL;
  if (fd->node->ops != &pty_slave_ops)
    return NULL;
  return (struct tty_pty *)fd->node->priv;
}

void pty_set_fg_pgid(struct tty_pty *pty_opaque, uint32_t pgid) {
  if (!pty_opaque)
    return;
  tty_pty_t *pty = (tty_pty_t *)pty_opaque;
  unsigned long flags = spin_lock_irqsave(&pty->slave.lock);
  pty->slave.fg_pgid = pgid;
  spin_unlock_irqrestore(&pty->slave.lock, flags);
}

// ---------------------------------------------------------------------------
// [2.3] Path del nodo del tty. Lo usa /proc/<pid>/ctty.
//   - Slave de un PTY: "/dev/pts/N".
//   - Console tty:     "/dev/console".
// ---------------------------------------------------------------------------
int tty_get_path(struct tty *t, char *buf, size_t bufsz) {
  if (!t || !buf || bufsz < 16)
    return -1;

  if (t->pty) {
    tty_pty_t *p = (tty_pty_t *)t->pty;
    char tmp[16];
    int n = 0;
    const char *pfx = "/dev/pts/";
    while (*pfx && n < (int)sizeof(tmp) - 3)
      tmp[n++] = *pfx++;
    if (p->index == 0) {
      tmp[n++] = '0';
    } else {
      char d[8];
      int dn = 0;
      uint32_t v = p->index;
      while (v > 0) {
        d[dn++] = (char)('0' + v % 10);
        v /= 10;
      }
      while (dn > 0 && n < (int)sizeof(tmp) - 1)
        tmp[n++] = d[--dn];
    }
    tmp[n] = '\0';
    if ((size_t)(n + 1) > bufsz)
      return -1;
    memcpy(buf, tmp, (size_t)(n + 1));
    return 0;
  }

  const char *c = "/dev/console";
  size_t cl = strlen(c);
  if (cl + 1 > bufsz)
    return -1;
  memcpy(buf, c, cl + 1);
  return 0;
}