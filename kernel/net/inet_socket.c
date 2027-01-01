// kernel/net/inet_socket.c

#include "inet_socket.h"
#include "../heap.h"
#include "../klog.h"
#include "../mutex.h"
#include "../process.h"
#include "../string.h"
#include "../uaccess.h"
#include "../vfs.h"
#include "../signal.h"
#include "socket.h"

#ifndef EDESTADDRREQ
#define EDESTADDRREQ 89
#endif

bool inet_node_is(const vfs_node_t *n);

// Estructuras de userland (Linux x86_64).
struct user_sockaddr_in {
  uint16_t sin_family;
  uint16_t sin_port; // big endian
  uint32_t sin_addr; // big endian
  uint8_t sin_zero[8];
};

// ---------------------------------------------------------------------------
// Vnode ops
// ---------------------------------------------------------------------------

static int64_t sk_read_op(vfs_node_t *node, uint64_t off, size_t size,
                          void *buf) {
  (void)off;
  socket_t *s = (socket_t *)node->priv;
  return socket_recv(s, buf, size, NULL);
}

static int64_t sk_write_op(vfs_node_t *node, uint64_t off, size_t size,
                           const void *buf) {
  (void)off;
  socket_t *s = (socket_t *)node->priv;
  return socket_send(s, buf, size);
}

#define MSG_DONTWAIT_ 0x40
#define MSG_TRUNC_ 0x20
#define MSG_NOSIGNAL_ 0x4000
#define O_NONBLOCK_ 0x800

// Con una referencia al fichero, que mantiene vivo el socket aunque otro hilo lo
// cierre. NULL si el fd no es un socket de red.
static file_descriptor_t *inet_get(struct process *proc, int fd) {
  file_descriptor_t *f = vfs_fd_get_ref(proc, fd);
  if (f && !inet_node_is(f->node)) {
    vfs_fd_put_ref(f);
    f = NULL;
  }
  return f;
}

static int64_t f_send(file_descriptor_t *f, uiter_t *it, size_t len, int flags,
                      uint32_t ip, uint16_t port) {
  socket_t *s = (socket_t *)f->node->priv;
  int nb = (flags & MSG_DONTWAIT_) || (f->flags & O_NONBLOCK_);
  int64_t r = socket_send_iter(s, it, len, nb, ip, port);
  if (r == -EPIPE && !(flags & MSG_NOSIGNAL_) && socket_type(s) == SOCK_STREAM)
    signal_raise_sigpipe();
  return r;
}

int64_t inet_sys_send(struct process *proc, int fd, uiter_t *it, size_t len,
                      int flags, const uint32_t *to_ip, uint16_t to_port) {
  file_descriptor_t *f = inet_get(proc, fd);
  if (!f)
    return -ENOTSOCK;
  socket_t *s = (socket_t *)f->node->priv;
  uint32_t ip = to_ip ? *to_ip : socket_remote_ip(s);
  uint16_t port = to_ip ? to_port : socket_remote_port(s);
  int64_t r;
  if (!to_ip && socket_type(s) != SOCK_STREAM && !ip && !port)
    r = -EDESTADDRREQ;
  else
    r = f_send(f, it, len, flags, ip, port);
  vfs_fd_put_ref(f);
  return r;
}

int64_t inet_sys_recv(struct process *proc, int fd, uiter_t *it, size_t len,
                      int flags, sock_rx_t *ri, uint8_t *ttl) {
  file_descriptor_t *f = inet_get(proc, fd);
  if (!f)
    return -ENOTSOCK;
  socket_t *s = (socket_t *)f->node->priv;
  int nb = (flags & MSG_DONTWAIT_) || (f->flags & O_NONBLOCK_);
  int64_t r = socket_recv_iter(s, it, len, flags, nb, ri);
  if (ttl)
    *ttl = socket_get_last_ttl(s);
  vfs_fd_put_ref(f);
  return r;
}

int64_t inet_sys_rwv(struct process *proc, int fd, uint64_t uiov, uint64_t cnt,
                     bool write) {
  size_t total;
  struct u_iovec fast[UIO_FAST], *iov;
  int64_t r = uio_load(uiov, cnt, fast, &iov, &total);
  if (r < 0)
    return r;
  uiter_t it = {iov, (size_t)cnt, 0, false};
  sock_rx_t ri;
  r = write ? inet_sys_send(proc, fd, &it, total, 0, NULL, 0)
            : inet_sys_recv(proc, fd, &it, total, 0, &ri, NULL);
  uio_drop(iov, fast);
  return r;
}

int inet_sys_shutdown(struct process *proc, int fd, int how) {
  if (how < 0 || how > 2)
    return -EINVAL;
  file_descriptor_t *f = inet_get(proc, fd);
  if (!f)
    return -ENOTSOCK;
  int r = socket_shutdown((socket_t *)f->node->priv, how);
  vfs_fd_put_ref(f);
  return r;
}

// read() y write(). El VFS no coge cerrojos: el socket tiene los suyos.
static int64_t sk_read_fd(file_descriptor_t *f, void *ubuf, size_t n,
                          uint64_t *pos) {
  (void)pos;
  struct u_iovec v = {(uint64_t)ubuf, n};
  uiter_t it = {&v, 1, 0, false};
  sock_rx_t ri;
  return socket_recv_iter((socket_t *)f->node->priv, &it, n, 0,
                          (f->flags & O_NONBLOCK_) != 0, &ri);
}

static int64_t sk_write_fd(file_descriptor_t *f, const void *ubuf, size_t n,
                           uint64_t *pos) {
  (void)pos;
  socket_t *s = (socket_t *)f->node->priv;
  if (socket_type(s) != SOCK_STREAM && !socket_is_connected(s))
    return -EDESTADDRREQ;
  struct u_iovec v = {(uint64_t)ubuf, n};
  uiter_t it = {&v, 1, 0, false};
  return f_send(f, &it, n, 0, socket_remote_ip(s), socket_remote_port(s));
}

static int sk_close_op(vfs_node_t *node) {
  socket_t *s = (socket_t *)node->priv;
  if (s) {
    socket_put(s);
    node->priv = NULL;
  }
  return 0;
}

static int sk_poll_op(vfs_node_t *node, short events) {
  socket_t *s = (socket_t *)node->priv;
  if (!s)
    return 0;
  return socket_poll(s, events);
}

static wait_queue_t *sk_poll_wq_op(vfs_node_t *node) {
  socket_t *s = (socket_t *)node->priv;
  return socket_rx_wq(s);
}

static vfs_ops_t inet_socket_ops = {
    .read = sk_read_op,
    .write = sk_write_op,
    .read_fd = sk_read_fd,
    .write_fd = sk_write_fd,
    .close = sk_close_op,
    .poll = sk_poll_op,
    .poll_wq = sk_poll_wq_op,
};

bool inet_node_is(const vfs_node_t *n) { return n && n->ops == &inet_socket_ops; }

// ---------------------------------------------------------------------------
// Factory
// ---------------------------------------------------------------------------
static int64_t wrap_socket(struct process *proc, socket_t *s, int flags) {
  vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(*node));
  if (!node) {
    socket_put(s);
    return -ENOMEM;
  }
  const char *nm =
      (socket_type(s) == SOCK_STREAM) ? "socket:[tcp]" : "socket:[udp]";
  size_t nl = strlen(nm);
  if (nl >= sizeof(node->name))
    nl = sizeof(node->name) - 1;
  memcpy(node->name, nm, nl);
  node->name[nl] = '\0';
  node->flags = VFS_FILE;
  node->ops = &inet_socket_ops;
  node->priv = s;
  node->mode = S_IFREG | 0600;
  node->ref_count = 1;

  file_descriptor_t *fd = (file_descriptor_t *)kzalloc(sizeof(*fd));
  if (!fd) {
    kfree(node);
    socket_put(s);
    return -ENOMEM;
  }
  fd->node = node;
  fd->offset = 0;
  fd->flags = O_RDWR | ((flags & SOCK_NONBLOCK) ? 0x800 : 0); // accept() lo mira
  fd->ref_count = 1;
  mutex_init(&fd->lock);
  wait_queue_init(&fd->read_wq);
  wait_queue_init(&fd->write_wq);

  // Con fd_lock: dos hilos creando sockets a la vez recibian el mismo numero.
  int free_fd = vfs_fd_install_ref(proc, fd, (flags & SOCK_CLOEXEC) ? 1 : 0);
  if (free_fd < 0) {
    kfree(fd);
    kfree(node);
    socket_put(s);
  }
  return free_fd;
}

int64_t inet_socket_create(struct process *proc, int type, int protocol) {
  if (!proc)
    return -EFAULT;

  int flags = type & ~0xF;
  int base_type = type & 0xF;
  if (base_type != SOCK_DGRAM && base_type != SOCK_STREAM)
    return -EOPNOTSUPP;

  socket_t *s = socket_create(base_type, protocol);
  if (!s)
    return -EOPNOTSUPP;
  if (flags & SOCK_NONBLOCK)
    socket_set_nonblock(s, 1);

  int64_t r = wrap_socket(proc, s, flags);
  if (r >= 0)
    LOG_DEBUG("[SOCK] fd=%d creado (type=%d proto=%d)", (int)r, base_type,
              protocol);
  return r;
}

int64_t inet_socket_wrap(struct process *proc, struct socket *s) {
  if (!proc || !s)
    return -EINVAL;
  return wrap_socket(proc, s, 0);
}

// ---------------------------------------------------------------------------
// Helpers para syscall.c
// ---------------------------------------------------------------------------
socket_t *inet_socket_from_fd(struct process *proc, int fd) {
  if (!proc || fd < 0 || fd >= MAX_PROCESS_FDS)
    return NULL;
  file_descriptor_t *f = proc->fds[fd];
  if (!f || !f->node || f->node->ops != &inet_socket_ops)
    return NULL;
  return (socket_t *)f->node->priv;
}