// kernel/net/socket.c

#include "socket.h"
#include "../heap.h"
#include "../klog.h"
#include "../sched.h"
#include "../spinlock.h"
#include "../string.h"
#include "../uaccess.h"
#include "icmp.h"
#include "ip.h"
#include "netif.h"
#include "tcp.h"
#include "udp.h"

#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef EPIPE
#define EPIPE 32
#endif
#ifndef ENOTCONN
#define ENOTCONN 107
#endif
#ifndef EDESTADDRREQ
#define EDESTADDRREQ 89
#endif
#ifndef EALREADY
#define EALREADY 114
#endif
#ifndef EINPROGRESS
#define EINPROGRESS 115
#endif
#ifndef EISCONN
#define EISCONN 106
#endif
#ifndef ECONNREFUSED
#define ECONNREFUSED 111
#endif

// ---------------------------------------------------------------------------
// Estructura interna del socket
// ---------------------------------------------------------------------------
struct socket {
  spinlock_t lock;
  int type;
  int protocol;
  int nonblock;
  int refcount;

  uint32_t local_ip;
  uint16_t local_port;
  uint32_t remote_ip;
  uint16_t remote_port;
  int connected;
  int connecting; // connect() de TCP sin recoger su resultado
  int bound;

  wait_queue_t rx_wq;
  skb_t *rx_head, *rx_tail;
  int rx_count;

  int is_ping;          // 1 si es SOCK_DGRAM + IPPROTO_ICMP
  uint16_t ping_ident;  // ident nuestro (índice en g_ping_socks)
  uint16_t user_ident;  // ident que el usuario puso en el header
  uint64_t rcvtimeo_ms; // 0 = sin timeout
  uint64_t sndtimeo_ms;
  uint8_t last_ttl;     // TTL del último paquete recibido

  int is_tcp;
  struct tcp_conn *tcp;
  int backlog;
};

// Tabla global de sockets UDP, indexada por puerto local.
#define UDP_SOCK_MAX 1024
static socket_t *g_udp_socks[UDP_SOCK_MAX];
static spinlock_t g_socks_lock;

#define PING_SOCK_MAX 32
static socket_t *g_ping_socks[PING_SOCK_MAX];

// Identificador del "puerto efímero" para asignaciones sin bind.
static uint16_t g_ephemeral_next = 0xC000;

// ---------------------------------------------------------------------------
// Handler global registrado con UDP: busca el socket por puerto y encola.
// ---------------------------------------------------------------------------
static void udp_socket_input(skb_t *skb, uint32_t src_ip, uint16_t src_port,
                             uint32_t dst_ip, uint16_t dst_port) {
  (void)dst_ip;

  unsigned long flags = spin_lock_irqsave(&g_socks_lock);
  socket_t *s = NULL;
  for (int i = 0; i < UDP_SOCK_MAX; i++) {
    if (g_udp_socks[i] && g_udp_socks[i]->local_port == dst_port) {
      s = g_udp_socks[i];
      break;
    }
  }
  if (s)
    socket_ref(s);
  spin_unlock_irqrestore(&g_socks_lock, flags);

  if (!s) {
    skb_free(skb);
    return;
  }

  flags = spin_lock_irqsave(&s->lock);
  // Conectado: solo lo de su par, como Linux (si no, cualquiera podria contestar por el
  // servidor DNS). Sin conectar se recuerda el ultimo que escribio.
  int mine = !s->connected || (s->remote_ip == src_ip && s->remote_port == src_port);
  if (!s->connected) {
    s->remote_ip = src_ip;
    s->remote_port = src_port;
  }
  spin_unlock_irqrestore(&s->lock, flags);
  if (!mine) {
    skb_free(skb);
    socket_put(s);
    return;
  }
  // De quien es cada datagrama va con el.
  skb->tcp_seq = src_ip;
  skb->protocol = src_port;

  socket_rx_enqueue(s, skb);
  socket_put(s);
}

// ---------------------------------------------------------------------------
// Slot en la tabla UDP
// ---------------------------------------------------------------------------
static int udp_table_insert(socket_t *s) {
  unsigned long flags = spin_lock_irqsave(&g_socks_lock);
  for (int i = 0; i < UDP_SOCK_MAX; i++) {
    if (!g_udp_socks[i]) {
      g_udp_socks[i] = s;
      spin_unlock_irqrestore(&g_socks_lock, flags);
      return 0;
    }
  }
  spin_unlock_irqrestore(&g_socks_lock, flags);
  return -ENOMEM;
}

static void udp_table_remove(socket_t *s) {
  unsigned long flags = spin_lock_irqsave(&g_socks_lock);
  for (int i = 0; i < UDP_SOCK_MAX; i++) {
    if (g_udp_socks[i] == s) {
      g_udp_socks[i] = NULL;
      break;
    }
  }
  spin_unlock_irqrestore(&g_socks_lock, flags);
}

static int udp_port_in_use(uint16_t port) {
  unsigned long flags = spin_lock_irqsave(&g_socks_lock);
  int found = 0;
  for (int i = 0; i < UDP_SOCK_MAX; i++) {
    if (g_udp_socks[i] && g_udp_socks[i]->local_port == port) {
      found = 1;
      break;
    }
  }
  spin_unlock_irqrestore(&g_socks_lock, flags);
  return found;
}

static uint16_t udp_alloc_ephemeral(void) {
  for (int i = 0; i < 0x3FFF; i++) {
    uint16_t p = g_ephemeral_next++;
    if (p < 0xC000)
      p = 0xC000;
    if (p == 0)
      continue;
    if (!udp_port_in_use(p))
      return p;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
void socket_subsystem_init(void) {
  memset(g_udp_socks, 0, sizeof(g_udp_socks));
  spin_init(&g_socks_lock);
  g_ephemeral_next = 0xC000;
  LOG_INFO("[SOCK] subsistema inicializado");
}

static int ping_table_insert(socket_t *s) {
  unsigned long flags = spin_lock_irqsave(&g_socks_lock);
  for (int i = 0; i < PING_SOCK_MAX; i++) {
    if (!g_ping_socks[i]) {
      g_ping_socks[i] = s;
      s->ping_ident = (uint16_t)(0x8000 + i);
      spin_unlock_irqrestore(&g_socks_lock, flags);
      return 0;
    }
  }
  spin_unlock_irqrestore(&g_socks_lock, flags);
  return -ENOMEM;
}

static void ping_table_remove(socket_t *s) {
  unsigned long flags = spin_lock_irqsave(&g_socks_lock);
  for (int i = 0; i < PING_SOCK_MAX; i++) {
    if (g_ping_socks[i] == s) {
      g_ping_socks[i] = NULL;
      break;
    }
  }
  spin_unlock_irqrestore(&g_socks_lock, flags);
}

static socket_t *ping_lookup(uint16_t ident) {
  if (ident < 0x8000 || ident >= 0x8000 + PING_SOCK_MAX)
    return NULL;
  unsigned long flags = spin_lock_irqsave(&g_socks_lock);
  socket_t *s = g_ping_socks[ident - 0x8000];
  if (s)
    socket_ref(s);
  spin_unlock_irqrestore(&g_socks_lock, flags);
  return s;
}

// Callback registrado con ICMP. Llega un echo reply ya validado; si el
// ident corresponde a un ping socket nuestro, mutamos el header para
// restaurar el ident del usuario y lo encolamos.
static void ping_reply_cb(uint32_t src_ip, uint16_t ident, uint16_t seq,
                          const uint8_t *data, size_t data_len, uint8_t ttl) {
  (void)seq;
  socket_t *s = ping_lookup(ident);
  if (!s)
    return;

  skb_t *sk = skb_alloc();
  if (!sk) {
    socket_put(s);
    return;
  }
  sk->ttl = ttl; // ← guardar
  uint8_t *p = (uint8_t *)skb_put(sk, 8 + data_len);
  if (!p) {
    skb_free(sk);
    socket_put(s);
    return;
  }
  p[0] = 0; // echo reply
  p[1] = 0;
  p[2] = 0;
  p[3] = 0; // csum temporal
  p[4] = (uint8_t)(s->user_ident >> 8);
  p[5] = (uint8_t)(s->user_ident & 0xFF);
  p[6] = (uint8_t)(seq >> 8);
  p[7] = (uint8_t)(seq & 0xFF);
  if (data_len)
    memcpy(p + 8, data, data_len);

  // checksum
  uint32_t sum = 0;
  for (size_t i = 0; i < 8 + data_len; i += 2) {
    uint16_t w =
        (uint16_t)((p[i] << 8) | (i + 1 < 8 + data_len ? p[i + 1] : 0));
    sum += w;
  }
  while (sum >> 16)
    sum = (sum & 0xFFFF) + (sum >> 16);
  uint16_t csum = (uint16_t)(~sum & 0xFFFF);
  p[2] = (uint8_t)(csum >> 8);
  p[3] = (uint8_t)(csum & 0xFF);

  // El peer del socket queda fijado al primer reply (UDP style).
  unsigned long flags = spin_lock_irqsave(&s->lock);
  if (!s->connected) {
    s->remote_ip = src_ip;
  }
  spin_unlock_irqrestore(&s->lock, flags);

  sk->tcp_seq = src_ip;
  sk->protocol = 0;
  socket_rx_enqueue(s, sk);
  socket_put(s);
}

socket_t *socket_create(int type, int protocol) {
  if (type != SOCK_DGRAM && type != SOCK_STREAM)
    return NULL;

  socket_t *s = (socket_t *)kzalloc(sizeof(*s));
  if (!s)
    return NULL;
  spin_init(&s->lock);
  wait_queue_init(&s->rx_wq);
  s->type = type;
  s->refcount = 1;
  s->local_ip = SOCK_ADDR_ANY;

  if (type == SOCK_STREAM) {
    if (protocol != SOCK_PROTO_AUTO && protocol != SOCK_IPPROTO_TCP) {
      kfree(s);
      return NULL;
    }
    tcp_conn_t *c = tcp_conn_alloc();
    if (!c) {
      kfree(s);
      return NULL;
    }
    s->protocol = SOCK_IPPROTO_TCP;
    s->is_tcp = 1;
    s->tcp = c;
    return s;
  }

  // SOCK_DGRAM: UDP o ICMP(ping).
  if (protocol != SOCK_PROTO_AUTO && protocol != SOCK_IPPROTO_UDP &&
      protocol != SOCK_IPPROTO_ICMP) {
    kfree(s);
    return NULL;
  }

  if (protocol == SOCK_IPPROTO_ICMP) {
    s->protocol = SOCK_IPPROTO_ICMP;
    s->is_ping = 1;
    if (ping_table_insert(s) != 0) {
      kfree(s);
      return NULL;
    }
    icmp_set_echo_reply_cb(ping_reply_cb);
  } else {
    s->protocol = SOCK_IPPROTO_UDP;
  }
  return s;
}

void socket_ref(socket_t *s) {
  if (s)
    __atomic_fetch_add(&s->refcount, 1, __ATOMIC_ACQ_REL);
}

void socket_put(socket_t *s) {
  if (!s)
    return;
  if (__atomic_fetch_sub(&s->refcount, 1, __ATOMIC_ACQ_REL) != 1)
    return;
  if (s->is_ping) {
    icmp_remove_echo_reply_cb(ping_reply_cb);
    ping_table_remove(s);
  } else if (s->is_tcp) {
    if (s->tcp)
      tcp_close(s->tcp);
  } else if (s->bound) {
    udp_table_remove(s);
  }
  skb_t *p = s->rx_head;
  while (p) {
    skb_t *n = p->next;
    skb_free(p);
    p = n;
  }
  kfree(s);
}

// ---------------------------------------------------------------------------
// Bind / connect
// ---------------------------------------------------------------------------
int socket_bind(socket_t *s, uint32_t ip, uint16_t port) {
  if (!s)
    return -EINVAL;
  if (s->bound)
    return -EINVAL;

  if (s->is_tcp) {
    // TCP: bind(0.0.0.0) se queda en "cualquier IP" (como Linux). Un servidor
    // atado asi acepta conexiones a 127.0.0.1 y a la IP de red; antes se
    // fijaba la IP de eth0 y `python3 -m http.server` no respondia en
    // localhost. La IP de origen de un cliente se elige en connect().
    if (port == 0) {
      port = udp_alloc_ephemeral();
      if (port == 0)
        return -EADDRINUSE;
    }
    s->local_ip = ip;
    s->local_port = port;
    s->bound = 1;
    return 0;
  }

  if (ip == SOCK_ADDR_ANY) {
    // Preferimos eth0 (IP "real" en QEMU user-mode).
    netif_t *n = netif_lookup("eth0");
    if (n && n->ip != 0) {
      ip = n->ip;
    } else {
      for (n = netif_first(); n; n = n->next) {
        if (n->ip != 0) {
          ip = n->ip;
          break;
        }
      }
    }
    if (ip == 0) {
      // Último recurso: 10.0.2.15 (QEMU user-mode networking).
      ip = 0x0A00020Fu;
      LOG_WARN("[SOCK] bind: sin netif con IP, usando 10.0.2.15");
    }
  }

  if (port == 0) {
    port = udp_alloc_ephemeral();
    if (port == 0)
      return -EADDRINUSE;
  }

  if (udp_port_in_use(port))
    return -EADDRINUSE;

  s->local_ip = ip;
  s->local_port = port;

  int rc = udp_register_port(port, udp_socket_input);
  if (rc != 0)
    return rc;

  rc = udp_table_insert(s);
  if (rc != 0) {
    udp_unregister_port(port);
    return rc;
  }

  s->bound = 1;
  return 0;
}

int socket_connect(socket_t *s, uint32_t ip, uint16_t port) {
  if (!s)
    return -EINVAL;
  // Como Linux: conectar a 0.0.0.0 es conectar a este equipo.
  // `python3 -m http.server` anuncia justo esa direccion.
  if (ip == SOCK_ADDR_ANY)
    ip = 0x7F000001u;

  if (s->is_tcp) {
    tcp_conn_t *c = s->tcp;
    if (c->is_listener)
      return -EISCONN;
    if (s->connecting) { // intento en curso o recien acabado
      if (c->state == TCP_STATE_SYN_SENT) {
        if (s->nonblock)
          return -EALREADY;
        int w = tcp_connect_wait(c);
        if (w != -EINTR)
          s->connecting = 0;
        return w;
      }
      s->connecting = 0;
      return c->handshake_ok < 0 ? (tcp_take_error(c), c->handshake_ok) : 0;
    }
    if (socket_is_connected(s))
      return -EISCONN;
    if (!s->bound) {
      int rc = socket_bind(s, SOCK_ADDR_ANY, 0);
      if (rc != 0)
        return rc;
    }
    uint32_t lip = s->local_ip;
    if (lip == SOCK_ADDR_ANY) {
      if ((ip >> 24) == 127) {
        lip = ip; // lazo local: origen = destino (127.0.0.1)
      } else {
        netif_t *n = netif_lookup("eth0");
        if (n && n->ip != 0)
          lip = n->ip;
        else
          for (n = netif_first(); n; n = n->next)
            if (n->ip != 0 && (n->ip >> 24) != 127) {
              lip = n->ip;
              break;
            }
      }
      s->local_ip = lip;
    }
    s->tcp->local_ip = lip;
    s->tcp->local_port = s->local_port;
    s->remote_ip = ip;
    s->remote_port = port;
    int rc = tcp_connect_start(s->tcp, ip, port, 60000);
    if (rc != 0)
      return rc;
    s->connecting = 1;
    // Sin bloquear (navegadores, Node): EINPROGRESS y poll avisa. Esperar aqui
    // el saludo paraba el bucle de eventos entero, hasta 10 s por conexion.
    if (s->nonblock && c->handshake_ok == 0)
      return -EINPROGRESS;
    rc = tcp_connect_wait(c);
    if (rc != -EINTR)
      s->connecting = 0;
    return rc;
  }

  if (!s->bound) {
    int rc = socket_bind(s, SOCK_ADDR_ANY, 0);
    if (rc != 0)
      return rc;
  }
  s->remote_ip = ip;
  s->remote_port = port;
  s->connected = 1;
  return 0;
}

// ---------------------------------------------------------------------------
// Send
// ---------------------------------------------------------------------------
#define UDP_MAX_PAYLOAD 65507

static int64_t socket_sendto_udp(socket_t *s, uiter_t *it, size_t len,
                                 uint32_t dst_ip, uint16_t dst_port) {
  if (len > UDP_MAX_PAYLOAD)
    return -EMSGSIZE;
  if (dst_ip == SOCK_ADDR_ANY || dst_port == 0)
    return dst_port ? -EDESTADDRREQ : -EINVAL;
  if (!s->bound) {
    int rc = socket_bind(s, SOCK_ADDR_ANY, 0);
    if (rc != 0)
      return rc;
  }

  skb_t *sk = skb_alloc_size(len);
  if (!sk)
    return -ENOMEM;
  void *p = skb_put(sk, len);
  if (!p || uiter_copy(it, p, len, false) < 0) {
    skb_free(sk);
    return p ? -EFAULT : -ENOMEM;
  }

  // Resolver el src ANTES de que udp_output calcule el checksum: si
  // ip_output reescribiera el src después, el checksum quedaría mal.
  uint32_t src = ip_pick_src(dst_ip, s->local_ip);
  int rc = udp_output(sk, src, dst_ip, s->local_port, dst_port);
  return rc < 0 ? rc : (int64_t)len;
}

int socket_sendto(socket_t *s, const void *buf, size_t len, uint32_t dst_ip,
                  uint16_t dst_port) {
  (void)dst_port;
  if (!s || !buf)
    return -EINVAL;
  if (s->is_ping) {
    if (len < 8)
      return -EINVAL;
    if (!s->bound) {
      int rc = socket_bind(s, SOCK_ADDR_ANY, 0);
      if (rc != 0)
        return rc;
    }
    // Guardar el ident del usuario y reemplazarlo por el nuestro.
    const uint8_t *ub = (const uint8_t *)buf;
    s->user_ident = (uint16_t)((ub[4] << 8) | ub[5]);

    skb_t *sk = skb_alloc_size(len);
    if (!sk)
      return -ENOMEM;
    uint8_t *p = (uint8_t *)skb_put(sk, len);
    if (!p) {
      skb_free(sk);
      return -ENOMEM;
    }
    memcpy(p, buf, len);
    // ICMP echo request (asumimos que el user puso type=8).
    p[0] = 8;
    p[1] = 0;
    p[4] = (uint8_t)(s->ping_ident >> 8);
    p[5] = (uint8_t)(s->ping_ident & 0xFF);
    // Recalcular checksum sobre el buffer con id ya reemplazado.
    p[2] = 0;
    p[3] = 0;
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2)
      sum += (uint16_t)((p[i] << 8) | p[i + 1]);
    if (len & 1)
      sum += (uint16_t)(p[len - 1] << 8);
    while (sum >> 16)
      sum = (sum & 0xFFFF) + (sum >> 16);
    uint16_t csum = (uint16_t)(~sum & 0xFFFF);
    p[2] = (uint8_t)(csum >> 8);
    p[3] = (uint8_t)(csum & 0xFF);

    uint32_t src = ip_pick_src(dst_ip, s->local_ip);
    int rc = ip_output(sk, src, dst_ip, SOCK_IPPROTO_ICMP);
    return rc < 0 ? rc : (int)len;
  }
  if (s->protocol != SOCK_IPPROTO_UDP && !s->is_ping)
    return -EOPNOTSUPP;
  struct u_iovec v = {(uint64_t)buf, len};
  uiter_t it = {&v, 1, 0, true};
  return (int)socket_sendto_udp(s, &it, len, dst_ip, dst_port);
}

int64_t socket_send_iter(socket_t *s, uiter_t *it, size_t len, int nonblock,
                         uint32_t dst_ip, uint16_t dst_port) {
  if (!s)
    return -EINVAL;
  if (s->is_tcp)
    return s->tcp ? tcp_send_iter(s->tcp, it, len, s->sndtimeo_ms,
                                  nonblock || s->nonblock ? TCP_IO_NONBLOCK : 0)
                  : -ENOTCONN;
  if (!s->is_ping)
    return socket_sendto_udp(s, it, len, dst_ip, dst_port);
  // ping: se retocan la cabecera y el checksum, en un buffer aparte.
  if (len > 65507)
    return -EMSGSIZE;
  void *k = kmalloc_dirty(len ? len : 1);
  if (!k)
    return -ENOMEM;
  int64_t rc = uiter_copy(it, k, len, false) < 0
                   ? -EFAULT
                   : socket_sendto(s, k, len, dst_ip, dst_port);
  kfree(k);
  return rc;
}

int socket_send(socket_t *s, const void *buf, size_t len) {
  if (!s || !buf)
    return -EINVAL;
  if (!s->is_tcp && !s->connected)
    return -EDESTADDRREQ;
  struct u_iovec v = {(uint64_t)buf, len};
  uiter_t it = {&v, 1, 0, true};
  return (int)socket_send_iter(s, &it, len, 0, s->remote_ip, s->remote_port);
}

// ---------------------------------------------------------------------------
// Recv
// ---------------------------------------------------------------------------
static bool socket_has_data(void *arg) {
  socket_t *s = (socket_t *)arg;
  unsigned long flags = spin_lock_irqsave(&s->lock);
  int has = (s->rx_count > 0);
  spin_unlock_irqrestore(&s->lock, flags);
  return has;
}

int socket_is_readable(socket_t *s) {
  if (!s)
    return 0;
  if (s->is_tcp)
    return tcp_is_readable(s->tcp);
  return socket_has_data(s);
}

static int64_t socket_recv_dgram(socket_t *s, uiter_t *it, size_t len, int flags,
                                 int nonblock, sock_rx_t *ri) {
  uint64_t deadline = s->rcvtimeo_ms ? sched_get_ticks() + s->rcvtimeo_ms : 0;
  int peek = (flags & SOCKET_MSG_PEEK) != 0;
  for (;;) {
    unsigned long f = spin_lock_irqsave(&s->lock);
    skb_t *sk = s->rx_head;
    if (sk && peek) {
      sk = skb_clone(sk); // otro hilo puede llevarselo mientras se copia
      if (!sk) {
        spin_unlock_irqrestore(&s->lock, f);
        return -ENOMEM;
      }
    } else if (sk) {
      s->rx_head = sk->next;
      if (!s->rx_head)
        s->rx_tail = NULL;
      s->rx_count--;
    }
    if (sk) {
      if (peek) {
        sk->protocol = s->rx_head->protocol;
      }
      s->last_ttl = sk->ttl;
    }
    spin_unlock_irqrestore(&s->lock, f);

    if (sk) {
      size_t full = skb_len(sk);
      size_t n = full < len ? full : len;
      int rc = uiter_copy(it, skb_data(sk), n, true);
      ri->ip = sk->tcp_seq;
      ri->port = sk->protocol;
      ri->full_len = full;
      skb_free(sk);
      return rc < 0 ? rc : (int64_t)n;
    }

    if (nonblock)
      return -EAGAIN;
    uint64_t left = 0;
    if (deadline) {
      uint64_t now = sched_get_ticks();
      if (now >= deadline)
        return -EAGAIN;
      left = deadline - now;
    }
    if (wait_event_interruptible_timeout(&s->rx_wq, socket_has_data, s, left) < 0)
      return -EINTR;
  }
}

int64_t socket_recv_iter(socket_t *s, uiter_t *it, size_t len, int flags,
                         int nonblock, sock_rx_t *ri) {
  memset(ri, 0, sizeof(*ri));
  nonblock |= s->nonblock;
  if (!s->is_tcp)
    return socket_recv_dgram(s, it, len, flags, nonblock, ri);

  tcp_conn_t *c = s->tcp;
  if (!c || c->is_listener || (c->state == TCP_STATE_CLOSED && !s->remote_port))
    return -ENOTCONN;
  if (c->state == TCP_STATE_SYN_SENT)
    return nonblock ? -EAGAIN : -ENOTCONN;
  ri->ip = s->remote_ip;
  ri->port = s->remote_port;
  int64_t n = tcp_recv_iter(c, it, len, s->rcvtimeo_ms,
                            (nonblock ? TCP_IO_NONBLOCK : 0) |
                                (flags & SOCKET_MSG_PEEK ? TCP_IO_PEEK : 0) |
                                (flags & SOCKET_MSG_WAITALL ? TCP_IO_WAITALL : 0));
  ri->full_len = n > 0 ? (size_t)n : 0;
  return n;
}

// Con un buffer del kernel.
int socket_recvfrom_flags(socket_t *s, void *buf, size_t len, uint64_t flags,
                          uint32_t *src_ip, uint16_t *src_port,
                          int *would_block) {
  if (!s || !buf)
    return -EINVAL;
  struct u_iovec v = {(uint64_t)buf, len};
  uiter_t it = {&v, 1, 0, true};
  sock_rx_t ri;
  int n = (int)socket_recv_iter(s, &it, len, (int)flags, 0, &ri);
  if (would_block)
    *would_block = n == -EAGAIN && s->nonblock;
  if (n >= 0) {
    if (src_ip)
      *src_ip = ri.ip;
    if (src_port)
      *src_port = ri.port;
  }
  return n;
}

int socket_recvfrom(socket_t *s, void *buf, size_t len, uint32_t *src_ip,
                    uint16_t *src_port, int *would_block) {
  return socket_recvfrom_flags(s, buf, len, 0, src_ip, src_port, would_block);
}

int socket_recv(socket_t *s, void *buf, size_t len, int *would_block) {
  return socket_recvfrom_flags(s, buf, len, 0, NULL, NULL, would_block);
}

int socket_shutdown(socket_t *s, int how) {
  if (!s->is_tcp)
    return s->connected ? 0 : -ENOTCONN;
  if (!s->tcp || s->tcp->is_listener)
    return -ENOTCONN;
  return tcp_shutdown(s->tcp, how != 1, how != 0);
}

// ---------------------------------------------------------------------------
// RX enqueue
// ---------------------------------------------------------------------------
void socket_rx_enqueue(socket_t *s, skb_t *skb) {
  if (!s || !skb)
    return;
  skb->next = NULL;
  unsigned long flags = spin_lock_irqsave(&s->lock);
  // Tope por socket (UDP/raw): sin el, un socket que nadie lee agota el pool.
  if (!s->tcp && s->rx_count >= 128) {
    spin_unlock_irqrestore(&s->lock, flags);
    skb_free(skb);
    return;
  }
  if (s->rx_tail)
    s->rx_tail->next = skb;
  else
    s->rx_head = skb;
  s->rx_tail = skb;
  s->rx_count++;
  spin_unlock_irqrestore(&s->lock, flags);
  wake_up_all(&s->rx_wq);
}

// ---------------------------------------------------------------------------
// Getters
// ---------------------------------------------------------------------------
uint16_t socket_local_port(const socket_t *s) { return s ? s->local_port : 0; }
uint32_t socket_local_ip(const socket_t *s) { return s ? s->local_ip : 0; }
uint32_t socket_remote_ip(const socket_t *s) { return s ? s->remote_ip : 0; }
uint16_t socket_remote_port(const socket_t *s) {
  return s ? s->remote_port : 0;
}
int socket_is_connected(const socket_t *s) {
  if (!s)
    return 0;
  if (!s->is_tcp || s->connected)
    return s->connected;
  return s->tcp && s->tcp->state != TCP_STATE_CLOSED &&
         s->tcp->state != TCP_STATE_LISTEN &&
         s->tcp->state != TCP_STATE_SYN_SENT;
}

int socket_take_error(socket_t *s) {
  return s && s->is_tcp ? tcp_take_error(s->tcp) : 0;
}

// Eventos de poll, en bits de Linux.
int socket_poll(socket_t *s, int events) {
  int rev = 0;
  tcp_conn_t *c = s->tcp;
  // Un socket TCP recien creado no tiene un final que leer.
  int fresh = s->is_tcp && c && !s->remote_port;
  if ((events & 1) && !(fresh && !c->is_listener) && socket_is_readable(s))
    rev |= 1;
  if (!s->is_tcp)
    return rev | (events & 4);
  if (!c)
    return rev | 16;
  if ((events & 4) && tcp_is_writable(c))
    rev |= 4;
  if (c->so_error)
    rev |= 8; // POLLERR
  if (c->state == TCP_STATE_CLOSED || (c->peer_closed && c->fin_sent))
    rev |= 16; // POLLHUP
  if ((events & 0x2000) && c->peer_closed)
    rev |= 0x2000; // POLLRDHUP
  return rev;
}

void socket_set_nonblock(socket_t *s, int nb) {
  if (s)
    s->nonblock = nb;
}

int socket_is_nonblock(const socket_t *s) { return s ? s->nonblock : 0; }

wait_queue_t *socket_rx_wq(socket_t *s) {
  if (!s)
    return NULL;
  // Para TCP los datos viven en el tcp_conn, no en el socket wrapper.
  // El path de recepción (tcp_input) despierta &c->rx_wq, y tcp_recv
  // duerme en &c->rx_wq. Si devolviéramos &s->rx_wq, el poll del
  // syscall se suscribiría a una queue que nunca se despierta.
  if (s->is_tcp && s->tcp)
    return s->tcp->is_listener ? &s->tcp->accept_wq : &s->tcp->rx_wq;
  return &s->rx_wq;
}

void socket_set_rcvtimeo(socket_t *s, uint64_t ms) {
  if (s)
    s->rcvtimeo_ms = ms;
}

void socket_set_sndtimeo(socket_t *s, uint64_t ms) {
  if (s)
    s->sndtimeo_ms = ms;
}

uint64_t socket_get_rcvtimeo(const socket_t *s) {
  return s ? s->rcvtimeo_ms : 0;
}

uint8_t socket_get_last_ttl(const socket_t *s) { return s ? s->last_ttl : 0; }

int socket_type(const socket_t *s) { return s ? s->type : 0; }

// ---------------------------------------------------------------------------
// [Fase 7e] listen / accept para TCP
// ---------------------------------------------------------------------------
int socket_listen(socket_t *s, int backlog) {
  (void)backlog; // ignoramos, usamos TCP_ACCEPT_MAX
  if (!s || !s->is_tcp || !s->tcp)
    return -EOPNOTSUPP;
  if (!s->bound) {
    int rc = socket_bind(s, SOCK_ADDR_ANY, 0);
    if (rc != 0)
      return rc;
  }
  return tcp_listen(s->tcp, s->local_ip, s->local_port);
}

socket_t *socket_accept(socket_t *listener, uint64_t timeout_ms) {
  if (!listener || !listener->is_tcp || !listener->tcp)
    return NULL;

  tcp_conn_t *child = tcp_accept(listener->tcp, timeout_ms);
  if (!child)
    return NULL;

  socket_t *s = (socket_t *)kzalloc(sizeof(*s));
  if (!s) {
    tcp_conn_free(child);
    return NULL;
  }
  spin_init(&s->lock);
  wait_queue_init(&s->rx_wq);
  s->type = SOCK_STREAM;
  s->protocol = SOCK_IPPROTO_TCP;
  s->is_tcp = 1;
  s->refcount = 1;
  s->tcp = child;
  s->local_ip = child->local_ip;
  s->local_port = child->local_port;
  s->remote_ip = child->remote_ip;
  s->remote_port = child->remote_port;
  s->bound = 1;
  s->connected = 1;
  return s;
}

// Bytes que se pueden leer ya (FIONREAD): todo lo que está en orden en TCP; en los demás, el
// primer datagrama.
size_t socket_rx_bytes(socket_t *s) {
  if (s->type == SOCK_STREAM && !s->tcp)
    return 0;
  int tcp = s->tcp != NULL;
  spinlock_t *l = tcp ? &s->tcp->rx_lock : &s->lock;
  unsigned long flags = spin_lock_irqsave(l);
  size_t n = 0;
  for (skb_t *b = tcp ? s->tcp->rx_head : s->rx_head; b; b = tcp ? b->next : NULL)
    n += (size_t)(b->tail - b->head);
  spin_unlock_irqrestore(l, flags);
  return n;
}
