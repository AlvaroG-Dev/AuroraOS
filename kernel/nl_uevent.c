// kernel/nl_uevent.c — ver nl_uevent.h

#include "nl_uevent.h"
#include "heap.h"
#include "klog.h"
#include "mutex.h"
#include "process.h"
#include "spinlock.h"
#include "string.h"
#include "uaccess.h"
#include "vfs.h"
#include "wait.h"
#include "net/netif.h"
#include <stddef.h>
#include <stdint.h>

#define NETLINK_ROUTE 0
#define NETLINK_KOBJECT_UEVENT 15
#define NL_MAX_Q 64
#define NL_MSG_MAX 2048
#define U_O_NONBLOCK 0x800
#define SOCK_NONBLOCK_F 0x800
#define SOCK_CLOEXEC_F 0x80000
#define MSG_DONTWAIT_F 0x40
#define EPROTONOSUPPORT_N 93

struct sockaddr_nl_u {
  uint16_t nl_family;
  uint16_t nl_pad;
  uint32_t nl_pid;
  uint32_t nl_groups;
};

typedef struct nl_msg {
  struct nl_msg *next;
  size_t len;
  char data[];
} nl_msg_t;

typedef struct nl_sock {
  struct nl_sock *next;
  uint32_t pid;
  uint32_t groups;
  bool bound;
  bool nonblock;
  int proto;
  nl_msg_t *q_head, *q_tail;
  int q_count;
  wait_queue_t wq;
} nl_sock_t;

static spinlock_t g_lock;
static nl_sock_t *g_socks;
static uint32_t g_next_pid = 1000;
static vfs_ops_t nl_ops;

static void nl_free_queue(nl_msg_t *m) {
  while (m) {
    nl_msg_t *n = m->next;
    kfree(m);
    m = n;
  }
}

static int nl_close(vfs_node_t *node) {
  nl_sock_t *s = (nl_sock_t *)node->priv;
  if (!s)
    return 0;
  unsigned long fl = spin_lock_irqsave(&g_lock);
  nl_sock_t **pp = &g_socks;
  while (*pp && *pp != s)
    pp = &(*pp)->next;
  if (*pp)
    *pp = s->next;
  nl_msg_t *q = s->q_head;
  s->q_head = s->q_tail = NULL;
  spin_unlock_irqrestore(&g_lock, fl);
  nl_free_queue(q);
  node->priv = NULL;
  kfree(s);
  return 0;
}

static bool nl_readable(void *a) {
  return __atomic_load_n(&((nl_sock_t *)a)->q_head, __ATOMIC_ACQUIRE) != NULL;
}

// Saca un mensaje (bloquea si hace falta). Devuelve el nl_msg (kfree) o NULL
// con *err.
static nl_msg_t *nl_dequeue(nl_sock_t *s, bool nonblock, int *err) {
  for (;;) {
    unsigned long fl = spin_lock_irqsave(&g_lock);
    nl_msg_t *m = s->q_head;
    if (m) {
      s->q_head = m->next;
      if (!s->q_head)
        s->q_tail = NULL;
      s->q_count--;
      spin_unlock_irqrestore(&g_lock, fl);
      return m;
    }
    spin_unlock_irqrestore(&g_lock, fl);
    if (nonblock) {
      *err = -EAGAIN;
      return NULL;
    }
    int rc = wait_event_interruptible(&s->wq, nl_readable, s);
    if (rc < 0) {
      *err = rc;
      return NULL;
    }
  }
}

#define NL_MSG_PEEK 0x2
#define NL_MSG_TRUNC 0x20

// Fin de un recvmsg/recvfrom: con MSG_PEEK el mensaje vuelve a la cabeza.
static void nl_done(nl_sock_t *s, nl_msg_t *m, uint64_t flags) {
  if (!(flags & NL_MSG_PEEK)) {
    kfree(m);
    return;
  }
  unsigned long fl = spin_lock_irqsave(&g_lock);
  m->next = s->q_head;
  s->q_head = m;
  if (!s->q_tail)
    s->q_tail = m;
  s->q_count++;
  spin_unlock_irqrestore(&g_lock, fl);
  wake_up_all(&s->wq);
}

static int64_t nl_read(vfs_node_t *node, uint64_t off, size_t size, void *buf) {
  (void)off;
  nl_sock_t *s = (nl_sock_t *)node->priv;
  if (!s)
    return -EBADF;
  int err = 0;
  nl_msg_t *m = nl_dequeue(s, s->nonblock, &err);
  if (!m)
    return err;
  size_t n = m->len < size ? m->len : size;
  memcpy(buf, m->data, n);
  kfree(m);
  return (int64_t)n;
}

static int64_t nl_write(vfs_node_t *node, uint64_t off, size_t size,
                        const void *buf) {
  (void)node;
  (void)off;
  (void)buf;
  return (int64_t)size;
}

static int nl_poll(vfs_node_t *node, short events) {
  nl_sock_t *s = (nl_sock_t *)node->priv;
  if (!s)
    return 0;
  int rev = 0;
  if ((events & 1) && nl_readable(s))
    rev |= 1;
  if (events & 4)
    rev |= 4;
  return rev;
}

static wait_queue_t *nl_poll_wq(vfs_node_t *node) {
  nl_sock_t *s = (nl_sock_t *)node->priv;
  return s ? &s->wq : NULL;
}

static vfs_ops_t nl_ops = {
    .read = nl_read,
    .write = nl_write,
    .close = nl_close,
    .poll = nl_poll,
    .poll_wq = nl_poll_wq,
};

static nl_sock_t *get_nl(process_t *proc, int fd, file_descriptor_t **fout) {
  file_descriptor_t *f = vfs_fd_get_ref(proc, fd);
  if (!f)
    return NULL;
  if (!f->node || f->node->ops != &nl_ops || !f->node->priv) {
    vfs_fd_put_ref(f);
    return NULL;
  }
  *fout = f;
  return (nl_sock_t *)f->node->priv;
}

bool nl_fd_is_socket(process_t *proc, int fd) {
  if (!proc || fd < 0 || fd >= MAX_PROCESS_FDS)
    return false;
  file_descriptor_t *f = proc->fds[fd];
  return f && f->node && f->node->ops == &nl_ops;
}

int64_t nl_sys_socket(process_t *proc, uint64_t type, uint64_t proto) {
  if (proto != NETLINK_KOBJECT_UEVENT && proto != NETLINK_ROUTE)
    return -EPROTONOSUPPORT_N;
  int base = (int)(type & 0xF);
  if (base != 2 && base != 3) // SOCK_DGRAM / SOCK_RAW
    return -EINVAL;
  nl_sock_t *s = (nl_sock_t *)kzalloc(sizeof(*s));
  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(*n));
  file_descriptor_t *f = (file_descriptor_t *)kzalloc(sizeof(*f));
  if (!s || !n || !f) {
    if (s)
      kfree(s);
    if (n)
      kfree(n);
    if (f)
      kfree(f);
    return -ENOMEM;
  }
  wait_queue_init(&s->wq);
  s->nonblock = (type & SOCK_NONBLOCK_F) != 0;
  s->proto = (int)proto;
  const char *nm = "socket:[netlink]";
  memcpy(n->name, nm, strlen(nm) + 1);
  n->flags = VFS_FILE;
  n->ops = &nl_ops;
  n->priv = s;
  n->mode = S_IFSOCK | 0777;
  n->ref_count = 1;
  f->node = n;
  f->flags = O_RDWR | (s->nonblock ? U_O_NONBLOCK : 0);
  f->ref_count = 1;
  mutex_init(&f->lock);
  wait_queue_init(&f->read_wq);
  wait_queue_init(&f->write_wq);
  unsigned long fl = spin_lock_irqsave(&g_lock);
  s->next = g_socks;
  g_socks = s;
  spin_unlock_irqrestore(&g_lock, fl);
  int fd = vfs_fd_install_ref(proc, f, (type & SOCK_CLOEXEC_F) != 0);
  if (fd < 0) {
    vfs_node_free(n); // cierra y libera s
    kfree(f);
  }
  return fd;
}

int64_t nl_sys_bind(process_t *proc, int fd, uint64_t addr, uint64_t addrlen) {
  file_descriptor_t *f;
  nl_sock_t *s = get_nl(proc, fd, &f);
  if (!s)
    return -ENOTSOCK;
  struct sockaddr_nl_u sa;
  int64_t rc = 0;
  if (addrlen < sizeof(sa) || !access_ok((void *)addr, sizeof(sa)) ||
      copy_from_user(&sa, (void *)addr, sizeof(sa)) < 0) {
    rc = -EFAULT;
  } else if (sa.nl_family != AF_NETLINK_FAMILY) {
    rc = -EINVAL;
  } else {
    unsigned long fl = spin_lock_irqsave(&g_lock);
    s->pid = sa.nl_pid ? sa.nl_pid : __atomic_fetch_add(&g_next_pid, 1, __ATOMIC_ACQ_REL);
    s->groups = sa.nl_groups;
    s->bound = true;
    spin_unlock_irqrestore(&g_lock, fl);
  }
  vfs_fd_put_ref(f);
  return rc;
}

int64_t nl_sys_getsockname(process_t *proc, int fd, uint64_t addr,
                           uint64_t addrlen_ptr) {
  file_descriptor_t *f;
  nl_sock_t *s = get_nl(proc, fd, &f);
  if (!s)
    return -ENOTSOCK;
  struct sockaddr_nl_u sa = {AF_NETLINK_FAMILY, 0, s->pid, s->groups};
  uint32_t ulen = 0;
  if (addr && addrlen_ptr && access_ok((void *)addrlen_ptr, 4) &&
      copy_from_user(&ulen, (void *)addrlen_ptr, 4) == 0) {
    uint32_t n = ulen < sizeof(sa) ? ulen : (uint32_t)sizeof(sa);
    if (n && access_ok((void *)addr, n))
      (void)copy_to_user((void *)addr, &sa, n);
    uint32_t real = sizeof(sa);
    (void)copy_to_user((void *)addrlen_ptr, &real, 4);
  }
  vfs_fd_put_ref(f);
  return 0;
}

int64_t nl_sys_setsockopt(process_t *proc, int fd, uint64_t level,
                          uint64_t optname, uint64_t optval, uint64_t optlen) {
  (void)level;
  (void)optname;
  (void)optval;
  (void)optlen;
  file_descriptor_t *f;
  if (!get_nl(proc, fd, &f))
    return -ENOTSOCK;
  vfs_fd_put_ref(f); // SO_ATTACH_FILTER, SO_RCVBUFFORCE, SO_PASSCRED...: ok
  return 0;
}

int64_t nl_sys_getsockopt(process_t *proc, int fd, uint64_t level,
                          uint64_t optname, uint64_t optval,
                          uint64_t optlen_ptr) {
  (void)level;
  (void)optname;
  file_descriptor_t *f;
  if (!get_nl(proc, fd, &f))
    return -ENOTSOCK;
  vfs_fd_put_ref(f);
  int v = 0;
  uint32_t ulen = 0;
  if (optval && optlen_ptr && access_ok((void *)optlen_ptr, 4) &&
      copy_from_user(&ulen, (void *)optlen_ptr, 4) == 0 && ulen >= 4 &&
      access_ok((void *)optval, 4)) {
    (void)copy_to_user((void *)optval, &v, 4);
    uint32_t n = 4;
    (void)copy_to_user((void *)optlen_ptr, &n, 4);
  }
  return 0;
}

struct u_iovec {
  uint64_t base, len;
};
struct u_msghdr {
  uint64_t msg_name;
  uint32_t msg_namelen, _pad0;
  uint64_t msg_iov, msg_iovlen, msg_control, msg_controllen;
  uint32_t msg_flags, _pad1;
};

// ---------------------------------------------------------------------------
// NETLINK_ROUTE minimo: volcados RTM_GETLINK y RTM_GETADDR (IPv4) de las
// interfaces de net/netif.c, para getifaddrs/if_nameindex de glibc y el
// nsiproxy de Wine (iphlpapi: GetAdaptersInfo...). El resto de peticiones
// recibe un ACK (NLMSG_ERROR 0) o NLMSG_DONE si era un volcado. No hay
// avisos de cambios (los grupos se aceptan y no llega nada).
// ---------------------------------------------------------------------------
#define NLMSG_ERROR_T 2
#define NLMSG_DONE_T 3
#define NLM_F_MULTI 0x2
#define NLM_F_ACK 0x4
#define NLM_F_DUMP 0x300
#define RTM_GETLINK 18
#define RTM_NEWLINK 16
#define RTM_GETADDR 22
#define RTM_NEWADDR 20
#define NL_ALIGN(x) (((x) + 3u) & ~3u)

struct nlmsghdr_u {
  uint32_t len;
  uint16_t type, flags;
  uint32_t seq, pid;
};

static void nl_queue_msg(nl_sock_t *s, const void *data, size_t len) {
  nl_msg_t *m = (nl_msg_t *)kmalloc(sizeof(nl_msg_t) + len);
  if (!m)
    return;
  m->next = NULL;
  m->len = len;
  memcpy(m->data, data, len);
  unsigned long fl = spin_lock_irqsave(&g_lock);
  if (s->q_tail)
    s->q_tail->next = m;
  else
    s->q_head = m;
  s->q_tail = m;
  s->q_count++;
  wake_up_all(&s->wq);
  spin_unlock_irqrestore(&g_lock, fl);
}

typedef struct {
  char buf[NL_MSG_MAX];
  size_t len;  // bytes usados
  size_t msg;  // inicio del mensaje en curso
} nl_build_t;

static void *nlb_put(nl_build_t *b, size_t n) {
  size_t a = NL_ALIGN(n);
  if (b->len + a > sizeof(b->buf))
    return NULL;
  void *p = b->buf + b->len;
  memset(p, 0, a);
  b->len += a;
  return p;
}

static void nlb_begin(nl_build_t *b, uint16_t type, uint16_t flags,
                      uint32_t seq, uint32_t pid) {
  b->msg = b->len;
  struct nlmsghdr_u *h = (struct nlmsghdr_u *)nlb_put(b, sizeof(*h));
  if (!h)
    return;
  h->type = type;
  h->flags = flags;
  h->seq = seq;
  h->pid = pid;
}

static void nlb_attr(nl_build_t *b, uint16_t type, const void *data,
                     size_t len) {
  uint16_t *a = (uint16_t *)nlb_put(b, 4 + len);
  if (!a)
    return;
  a[0] = (uint16_t)(4 + len);
  a[1] = type;
  memcpy(a + 2, data, len);
}

static void nlb_end(nl_build_t *b) {
  struct nlmsghdr_u *h = (struct nlmsghdr_u *)(b->buf + b->msg);
  h->len = (uint32_t)(b->len - b->msg);
}

static uint32_t be32(uint32_t v) {
  return ((v & 0xff) << 24) | ((v & 0xff00) << 8) | ((v >> 8) & 0xff00) |
         (v >> 24);
}

static void nl_route_request(nl_sock_t *s, const struct nlmsghdr_u *rq,
                             const uint8_t *body, size_t blen) {
  nl_build_t *bp = (nl_build_t *)kmalloc(sizeof(*bp)); // 2 KiB: fuera de pila
  if (!bp)
    return;
#define b (*bp)
  (void)body;
  (void)blen;
  uint32_t pid = s->pid;
  bool dump = (rq->flags & NLM_F_DUMP) != 0;
  if (dump && (rq->type == RTM_GETLINK || rq->type == RTM_GETADDR)) {
    for (int i = 0; i < 64; i++) {
      netif_t *n = netif_get_by_index(i);
      if (!n)
        break;
      b.len = 0;
      if (rq->type == RTM_GETLINK) {
        nlb_begin(&b, RTM_NEWLINK, NLM_F_MULTI, rq->seq, pid);
        struct {
          uint8_t family, pad;
          uint16_t type;
          int32_t index;
          uint32_t flags, change;
        } *ifi = nlb_put(&b, 16);
        if (!ifi)
          continue;
        ifi->family = 0;
        ifi->type = n->is_loopback ? 772 : 1; // ARPHRD_LOOPBACK / ETHER
        ifi->index = i + 1;
        uint32_t fl = 0;
        if (netif_is_up(n))
          fl |= 0x1 | 0x40 | 0x10000; // UP, RUNNING, LOWER_UP
        fl |= n->is_loopback ? 0x8 : (0x2 | 0x1000); // LOOPBACK / BCAST|MCAST
        ifi->flags = fl;
        ifi->change = 0xffffffff;
        nlb_attr(&b, 3 /*IFLA_IFNAME*/, n->name, strlen(n->name) + 1);
        uint32_t mtu = n->is_loopback ? 65536 : 1500;
        nlb_attr(&b, 4 /*IFLA_MTU*/, &mtu, 4);
        uint8_t oper = netif_is_up(n) ? 6 : 2; // IF_OPER_UP / DOWN
        nlb_attr(&b, 16 /*IFLA_OPERSTATE*/, &oper, 1);
        uint32_t txq = 1000;
        nlb_attr(&b, 13 /*IFLA_TXQLEN*/, &txq, 4);
        nlb_attr(&b, 1 /*IFLA_ADDRESS*/, n->mac, 6);
        static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        static const uint8_t zero[6] = {0};
        nlb_attr(&b, 2 /*IFLA_BROADCAST*/, n->is_loopback ? zero : bcast, 6);
        struct {
          uint32_t rx_packets, tx_packets, rx_bytes, tx_bytes, rx_errors,
              tx_errors, rx_dropped, tx_dropped, mc, coll;
          uint32_t more[13];
        } st;
        memset(&st, 0, sizeof(st));
        st.rx_packets = (uint32_t)n->rx_packets;
        st.tx_packets = (uint32_t)n->tx_packets;
        st.rx_bytes = (uint32_t)n->rx_bytes;
        st.tx_bytes = (uint32_t)n->tx_bytes;
        st.rx_errors = (uint32_t)n->rx_errors;
        st.tx_errors = (uint32_t)n->tx_errors;
        st.rx_dropped = (uint32_t)n->rx_dropped;
        nlb_attr(&b, 7 /*IFLA_STATS*/, &st, sizeof(st));
        nlb_end(&b);
      } else {
        if (!n->ip)
          continue;
        nlb_begin(&b, RTM_NEWADDR, NLM_F_MULTI, rq->seq, pid);
        uint8_t *ifa = nlb_put(&b, 8);
        if (!ifa)
          continue;
        uint32_t mask = n->netmask;
        uint8_t plen = 0;
        while (plen < 32 && (mask & (0x80000000u >> plen)))
          plen++;
        ifa[0] = 2;    // AF_INET
        ifa[1] = plen; // prefixlen
        ifa[2] = 0x80; // IFA_F_PERMANENT
        ifa[3] = n->is_loopback ? 254 : 0; // RT_SCOPE_HOST / UNIVERSE
        int32_t idx = i + 1;
        memcpy(ifa + 4, &idx, 4);
        uint32_t ip = be32(n->ip);
        nlb_attr(&b, 1 /*IFA_ADDRESS*/, &ip, 4);
        nlb_attr(&b, 2 /*IFA_LOCAL*/, &ip, 4);
        if (!n->is_loopback) {
          uint32_t bc = be32(n->ip | ~n->netmask);
          nlb_attr(&b, 4 /*IFA_BROADCAST*/, &bc, 4);
        }
        nlb_attr(&b, 3 /*IFA_LABEL*/, n->name, strlen(n->name) + 1);
        uint32_t fl32 = 0x80;
        nlb_attr(&b, 8 /*IFA_FLAGS*/, &fl32, 4);
        nlb_end(&b);
      }
      nl_queue_msg(s, b.buf, b.len);
    }
  }
  b.len = 0;
  if (dump) {
    nlb_begin(&b, NLMSG_DONE_T, NLM_F_MULTI, rq->seq, pid);
    int32_t zero = 0;
    void *p = nlb_put(&b, 4);
    if (p)
      memcpy(p, &zero, 4);
  } else {
    // ACK (o error si no se entiende la peticion): nlmsgerr = error + hdr.
    nlb_begin(&b, NLMSG_ERROR_T, 0, rq->seq, pid);
    int32_t err = (rq->type == RTM_GETLINK || rq->type == RTM_GETADDR ||
                   (rq->flags & NLM_F_ACK)) ? 0 : -95; // EOPNOTSUPP
    void *p = nlb_put(&b, 4 + sizeof(*rq));
    if (p) {
      memcpy(p, &err, 4);
      memcpy((uint8_t *)p + 4, rq, sizeof(*rq));
    }
  }
  nlb_end(&b);
  nl_queue_msg(s, b.buf, b.len);
#undef b
  kfree(bp);
}

// Procesa los mensajes de una peticion de usuario (route) ya copiada.
static void nl_route_input(nl_sock_t *s, const uint8_t *data, size_t len) {
  if (!s->pid) {
    s->pid = __atomic_fetch_add(&g_next_pid, 1, __ATOMIC_ACQ_REL);
  }
  size_t off = 0;
  while (off + sizeof(struct nlmsghdr_u) <= len) {
    struct nlmsghdr_u h;
    memcpy(&h, data + off, sizeof(h));
    if (h.len < sizeof(h) || off + h.len > len)
      break;
    nl_route_request(s, &h, data + off + sizeof(h), h.len - sizeof(h));
    off += NL_ALIGN(h.len);
  }
}

int64_t nl_sys_sendmsg(process_t *proc, int fd, uint64_t msg_uptr,
                       uint64_t flags) {
  (void)flags;
  file_descriptor_t *f;
  nl_sock_t *s = get_nl(proc, fd, &f);
  if (!s)
    return -ENOTSOCK;
  struct u_msghdr mh;
  if (!access_ok((void *)msg_uptr, sizeof(mh)) ||
      copy_from_user(&mh, (void *)msg_uptr, sizeof(mh)) < 0) {
    vfs_fd_put_ref(f);
    return -EFAULT;
  }
  // uevent: se descarta (nadie escucha). route: se junta y se responde.
  uint8_t *req = s->proto == NETLINK_ROUTE ? kmalloc(NL_MSG_MAX) : NULL;
  uint64_t total = 0;
  size_t got = 0;
  struct u_iovec iov;
  int64_t rc = 0;
  for (uint64_t i = 0; i < mh.msg_iovlen && i < 64; i++) {
    if (copy_from_user(&iov, (void *)(mh.msg_iov + i * sizeof(iov)),
                       sizeof(iov)) < 0) {
      rc = -EFAULT;
      break;
    }
    if (req && iov.len && got + iov.len <= NL_MSG_MAX) {
      if (!access_ok((void *)iov.base, iov.len) ||
          copy_from_user(req + got, (void *)iov.base, iov.len) < 0) {
        rc = -EFAULT;
        break;
      }
      got += iov.len;
    }
    total += iov.len;
  }
  if (!rc && req)
    nl_route_input(s, req, got);
  if (req)
    kfree(req);
  vfs_fd_put_ref(f);
  return rc ? rc : (int64_t)total;
}

int64_t nl_sys_sendto(process_t *proc, int fd, uint64_t buf, uint64_t len) {
  file_descriptor_t *f;
  nl_sock_t *s = get_nl(proc, fd, &f);
  if (!s)
    return -ENOTSOCK;
  int64_t rc = (int64_t)len;
  if (s->proto == NETLINK_ROUTE && len && len <= NL_MSG_MAX) {
    uint8_t *req = kmalloc(len);
    if (!req)
      rc = -ENOMEM;
    else if (!access_ok((void *)buf, len) ||
             copy_from_user(req, (void *)buf, len) < 0)
      rc = -EFAULT;
    else
      nl_route_input(s, req, len);
    if (req)
      kfree(req);
  }
  vfs_fd_put_ref(f);
  return rc;
}

int64_t nl_sys_recvmsg(process_t *proc, int fd, uint64_t msg_uptr,
                       uint64_t flags) {
  file_descriptor_t *f;
  nl_sock_t *s = get_nl(proc, fd, &f);
  if (!s)
    return -ENOTSOCK;
  struct u_msghdr mh;
  if (!access_ok((void *)msg_uptr, sizeof(mh)) ||
      copy_from_user(&mh, (void *)msg_uptr, sizeof(mh)) < 0) {
    vfs_fd_put_ref(f);
    return -EFAULT;
  }
  bool nb = s->nonblock || (f->flags & U_O_NONBLOCK) || (flags & MSG_DONTWAIT_F);
  int err = 0;
  nl_msg_t *m = nl_dequeue(s, nb, &err);
  if (!m) {
    vfs_fd_put_ref(f);
    return err;
  }
  size_t left = m->len, off = 0;
  struct u_iovec iov;
  for (uint64_t i = 0; i < mh.msg_iovlen && i < 64 && left; i++) {
    if (copy_from_user(&iov, (void *)(mh.msg_iov + i * sizeof(iov)),
                       sizeof(iov)) < 0)
      break;
    size_t c = iov.len < left ? (size_t)iov.len : left;
    if (c && access_ok((void *)iov.base, c) &&
        copy_to_user((void *)iov.base, m->data + off, c) == 0) {
      off += c;
      left -= c;
    } else if (c) {
      break;
    }
  }
  // MSG_TRUNC pide el tamano real: GLib mira asi (con un iov vacio y MSG_PEEK)
  // cuanto ocupa el siguiente mensaje antes de leerlo.
  int64_t ret = (int64_t)((flags & NL_MSG_TRUNC) ? m->len : off);
  uint32_t mflags = left ? NL_MSG_TRUNC : 0;
  if (mh.msg_name && mh.msg_namelen >= sizeof(struct sockaddr_nl_u)) {
    struct sockaddr_nl_u from = {AF_NETLINK_FAMILY, 0, 0, 1};
    if (access_ok((void *)mh.msg_name, sizeof(from)))
      (void)copy_to_user((void *)mh.msg_name, &from, sizeof(from));
    mh.msg_namelen = sizeof(from);
  }
  mh.msg_controllen = 0;
  mh.msg_flags = mflags;
  (void)copy_to_user((void *)msg_uptr, &mh, sizeof(mh));
  nl_done(s, m, flags);
  vfs_fd_put_ref(f);
  return ret;
}

int64_t nl_sys_recvfrom(process_t *proc, int fd, uint64_t buf, uint64_t len,
                        uint64_t flags) {
  file_descriptor_t *f;
  nl_sock_t *s = get_nl(proc, fd, &f);
  if (!s)
    return -ENOTSOCK;
  bool nb = s->nonblock || (f->flags & U_O_NONBLOCK) || (flags & MSG_DONTWAIT_F);
  int err = 0;
  nl_msg_t *m = nl_dequeue(s, nb, &err);
  if (!m) {
    vfs_fd_put_ref(f);
    return err;
  }
  size_t n = m->len < len ? m->len : (size_t)len;
  int64_t ret = (int64_t)((flags & NL_MSG_TRUNC) ? m->len : n);
  if (n && (!access_ok((void *)buf, n) || copy_to_user((void *)buf, m->data, n) < 0))
    ret = -EFAULT;
  nl_done(s, m, flags);
  vfs_fd_put_ref(f);
  return ret;
}

void nl_uevent_broadcast(const char *msg, size_t len) {
  if (!msg || !len || len > NL_MSG_MAX)
    return;
  unsigned long fl = spin_lock_irqsave(&g_lock);
  for (nl_sock_t *s = g_socks; s; s = s->next) {
    if (s->proto != NETLINK_KOBJECT_UEVENT || !s->bound || !(s->groups & 1) ||
        s->q_count >= NL_MAX_Q)
      continue;
    nl_msg_t *m = (nl_msg_t *)kmalloc(sizeof(nl_msg_t) + len);
    if (!m)
      continue;
    m->next = NULL;
    m->len = len;
    memcpy(m->data, msg, len);
    if (s->q_tail)
      s->q_tail->next = m;
    else
      s->q_head = m;
    s->q_tail = m;
    s->q_count++;
    wake_up_all(&s->wq);
  }
  spin_unlock_irqrestore(&g_lock, fl);
}
