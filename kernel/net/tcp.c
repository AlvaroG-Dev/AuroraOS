// kernel/net/tcp.c
//
// TCP completo con WSCALE, CWND, RTO dinámico, fast retransmit,
// fast recovery (NewReno) y autotune de ventana de recepción.

#include "../random.h"
#include "tcp.h"
#include "../heap.h"
#include "../klog.h"
#include "../sched.h"
#include "../spinlock.h"
#include "loopback.h"
#include "../string.h"
#include "../time.h"
#include "../uaccess.h"
#include "checksum.h"
#include "ip.h"
#include "netif.h"
#include "../kthread.h"

// ---------------------------------------------------------------------------
// Tabla hash
// ---------------------------------------------------------------------------
// Firefox abre cientos de conexiones: con 64 en total, los socket() siguientes
// fallaban y un servidor local no podia aceptar a nadie.
#define TCP_HASH_BUCKETS 256
#define TCP_CONN_MAX 4096
#define TCP_ORPHAN_FIN2_MS 10000 // esperando el FIN del otro lado
#define TCP_ORPHAN_TW_MS 2000    // TIME_WAIT
#define TCP_ORPHAN_MAX_MS 60000  // tope para vaciar lo pendiente tras close()

static tcp_conn_t *g_tcp_buckets[TCP_HASH_BUCKETS];
static spinlock_t g_tcp_lock;
static int g_conn_count;

static inline unsigned tcp_hash(uint32_t lip, uint16_t lp, uint32_t rip,
                                uint16_t rp) {
  uint32_t h = lip * 0x9E3779B1u;
  h ^= rip * 0x85EBCA77u;
  h ^= ((uint32_t)lp << 16) | (uint32_t)rp;
  h ^= h >> 16;
  h *= 0x85EBCA6Bu;
  h ^= h >> 13;
  return h & (TCP_HASH_BUCKETS - 1);
}

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------
static int tcp_send_segment(tcp_conn_t *c, uint16_t flags, uint32_t seq,
                            uint32_t ack, const void *payload,
                            size_t payload_len);
static int tcp_send_segment_ex(tcp_conn_t *c, uint16_t flags, uint32_t seq,
                               uint32_t ack, const void *payload,
                               size_t payload_len, int do_enqueue);

tcp_stats_t g_tcp_stats;
#define TCP_STAT(f) __atomic_fetch_add(&g_tcp_stats.f, 1, __ATOMIC_RELAXED)
static size_t tcp_rx_window(tcp_conn_t *c);
static uint16_t tcp_rx_window_wire(tcp_conn_t *c, int is_syn);
static bool tcp_handshake_done(void *arg);
static uint32_t tcp_pick_isn(void);
static void tcp_rtt_update(tcp_conn_t *c, uint64_t rtt_ms);
static void tcp_autotune_sample(tcp_conn_t *c, size_t delivered);
static void tcp_fast_retransmit(tcp_conn_t *c);

// ---------------------------------------------------------------------------
// Parseo
// ---------------------------------------------------------------------------
static inline uint16_t rd16be(const uint8_t *p) {
  return (uint16_t)((p[0] << 8) | p[1]);
}
static inline uint32_t rd32be(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

int tcp_parse_header(const uint8_t *seg, size_t seg_len, tcp_hdr_t *out) {
  if (!seg || !out)
    return -EINVAL;
  if (seg_len < TCP_HDR_MIN_LEN)
    return -EINVAL;

  uint8_t data_offset = (uint8_t)((seg[12] >> 4) & 0x0F);
  if (data_offset < 5)
    return -EINVAL;

  size_t hdr_len = (size_t)data_offset * 4;
  if (hdr_len > seg_len || hdr_len > TCP_HDR_MAX_LEN)
    return -EINVAL;

  memset(out, 0, sizeof(*out));
  out->sport = rd16be(seg + 0);
  out->dport = rd16be(seg + 2);
  out->seq = rd32be(seg + 4);
  out->ack = rd32be(seg + 8);
  out->data_offset = data_offset;
  out->flags = (uint16_t)(((seg[12] & 0x01) << 8) | seg[13]);
  out->window = rd16be(seg + 14);
  out->csum = rd16be(seg + 16);
  out->urgent = rd16be(seg + 18);
  out->hdr_len = hdr_len;
  return 0;
}

// Parsea MSS y WSCALE del SYN/SYN-ACK.
static void tcp_parse_syn_opts(const uint8_t *seg, const tcp_hdr_t *h,
                               uint16_t *mss_out, uint8_t *wscale_out,
                               int *has_wscale) {
  *mss_out = 0;
  *wscale_out = 0;
  *has_wscale = 0;
  size_t i = TCP_HDR_MIN_LEN;
  while (i < h->hdr_len) {
    uint8_t kind = seg[i];
    if (kind == 0)
      break;
    if (kind == 1) {
      i++;
      continue;
    }
    if (i + 1 >= h->hdr_len)
      break;
    uint8_t olen = seg[i + 1];
    if (olen < 2 || i + olen > h->hdr_len)
      break;
    if (kind == 2 && olen == 4)
      *mss_out = rd16be(seg + i + 2);
    if (kind == 3 && olen == 3) {
      uint8_t s = seg[i + 2];
      if (s > 14)
        s = 14;
      *wscale_out = s;
      *has_wscale = 1;
    }
    i += olen;
  }
}

// 1 si el SYN/SYN-ACK lleva la opción SACK-permitted (kind 4).
static int tcp_syn_has_sack_perm(const uint8_t *seg, const tcp_hdr_t *h) {
  size_t i = TCP_HDR_MIN_LEN;
  while (i < h->hdr_len) {
    uint8_t kind = seg[i];
    if (kind == 0)
      break;
    if (kind == 1) {
      i++;
      continue;
    }
    if (i + 1 >= h->hdr_len)
      break;
    uint8_t olen = seg[i + 1];
    if (olen < 2 || i + olen > h->hdr_len)
      break;
    if (kind == 4 && olen == 2)
      return 1;
    i += olen;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Checksum
// ---------------------------------------------------------------------------
int tcp_checksum_verify(uint32_t src_ip, uint32_t dst_ip, const uint8_t *seg,
                        size_t seg_len) {
  return inet_csum_pseudo_verify(src_ip, dst_ip, IP_PROTO_TCP, seg, seg_len);
}
uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip, const uint8_t *seg,
                      size_t seg_len) {
  return inet_csum_pseudo(src_ip, dst_ip, IP_PROTO_TCP, seg, seg_len);
}

// ---------------------------------------------------------------------------
// RTT estimation (RFC 6298 Jacobson/Karels)
// ---------------------------------------------------------------------------
static void tcp_rtt_update(tcp_conn_t *c, uint64_t rtt_ms) {
  if (rtt_ms == 0)
    rtt_ms = 1;

  if (!c->rtt_measured) {
    c->srtt_ms = (uint32_t)rtt_ms;
    c->rttvar_ms = (uint32_t)(rtt_ms / 2);
    c->rtt_measured = 1;
  } else {
    int64_t delta = (int64_t)rtt_ms - (int64_t)c->srtt_ms;
    if (delta < 0)
      delta = -delta;
    // RTTVAR = 3/4 * RTTVAR + 1/4 * |SRTT - R|
    c->rttvar_ms = (c->rttvar_ms * 3 + (uint32_t)delta) / 4;
    // SRTT = 7/8 * SRTT + 1/8 * R
    c->srtt_ms = (c->srtt_ms * 7 + (uint32_t)rtt_ms) / 8;
  }

  uint64_t rto = c->srtt_ms + 4 * c->rttvar_ms;
  if (rto < TCP_RTO_MIN_MS)
    rto = TCP_RTO_MIN_MS;
  if (rto > TCP_RTO_MAX_MS)
    rto = TCP_RTO_MAX_MS;
  c->rto_ms = (uint32_t)rto;
}

// ---------------------------------------------------------------------------
// Autotune
//
// target = 2 * rate_kbps * RTT_ms  (Linux: tcp_rcv_space_adjust)
// Así el buffer de recepción cubre exactamente 2 RTT de datos al rate
// que la app está consumiendo.
// ---------------------------------------------------------------------------
static void tcp_autotune_sample(tcp_conn_t *c, size_t delivered) {
  if (!c || delivered == 0)
    return;
  c->rcv_sample_bytes += delivered;

  uint64_t now = sched_get_ticks();
  if (c->rcv_sample_tick == 0) {
    c->rcv_sample_tick = now;
    return;
  }
  uint64_t elapsed = now - c->rcv_sample_tick;
  if (elapsed < TCP_AUTOTUNE_SAMPLE_MS)
    return;

  if (elapsed == 0)
    elapsed = 1;
  uint64_t instant_rate = c->rcv_sample_bytes / elapsed;
  // Guard: primer sample con pocos bytes (slow-start calentando), ignorar.
  if (c->rate_ewma_kbps == 0 && c->rcv_sample_bytes < (uint64_t)(4u * 1460u)) {
    c->rcv_sample_bytes = 0;
    c->rcv_sample_tick = now;
    return;
  }

  // [EWMA] Suavizar el rate. 7/8 del anterior + 1/8 del nuevo. Ignora
  // los picos de "curl no está leyendo" que disparan el rate a 0.
  //
  // Además, si el rate instantáneo es >2x o <0.5x el suavizado, lo
  // descartamos (outlier). Evita que un solo sample malo tumbe la
  // ventana.
  if (c->rate_ewma_kbps == 0) {
    c->rate_ewma_kbps = instant_rate;
  } else {
    uint64_t r = c->rate_ewma_kbps;
    if (instant_rate > r * 2) {
      instant_rate = r * 2;
    } else if (instant_rate * 2 < r) {
      instant_rate = r / 2;
    }
    c->rate_ewma_kbps = (r * 7 + instant_rate) / 8;
  }

  uint32_t rtt = c->srtt_ms;
  if (rtt < TCP_AUTOTUNE_RTT_FLOOR_MS)
    rtt = TCP_AUTOTUNE_RTT_FLOOR_MS;
  if (rtt > 2000)
    rtt = 2000;

  uint64_t target = 2 * c->rate_ewma_kbps * (uint64_t)rtt;

  uint32_t min_w = c->rcv_window_min;
  uint32_t max_w = c->rcv_window_max;
  if (target < min_w)
    target = min_w;
  if (target > max_w)
    target = max_w;

  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  uint32_t old = c->rcv_window_target;
  // Limitar bajada brusca: max 25% menos por sample (sube libre, baja suave).
  if (old > 0 && (uint32_t)target < old) {
    uint32_t floor75 = old - old / 4;
    if ((uint32_t)target < floor75)
      target = floor75;
    if (target < min_w)
      target = min_w;
  }
  c->rcv_window_target = (uint32_t)target;
  spin_unlock_irqrestore(&c->rx_lock, flags);

  if (old == 0 || target * 4 > old * 5 || target * 4 < old * 3) {
    LOG_DEBUG("[TCP-AUTOTUNE] %u->%u win=%u->%u KB rate_ewma=%lu KB/s inst=%lu "
              "KB/s rtt=%u ms",
              c->local_port, c->remote_port, (unsigned)(old / 1024),
              (unsigned)(target / 1024), (unsigned long)c->rate_ewma_kbps,
              (unsigned long)instant_rate, rtt);
  }

  c->rcv_sample_bytes = 0;
  c->rcv_sample_tick = now;
}

// Cuando se retransmite, la red está descartando. Bajar target un 25%.
static void tcp_autotune_backoff(tcp_conn_t *c) {
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  uint32_t t = c->rcv_window_target;
  uint32_t new_t = t * 3 / 4;
  if (new_t < c->rcv_window_min)
    new_t = c->rcv_window_min;
  c->rcv_window_target = new_t;
  spin_unlock_irqrestore(&c->rx_lock, flags);
}

// ---------------------------------------------------------------------------
// Conexiones
// ---------------------------------------------------------------------------
tcp_conn_t *tcp_conn_alloc(void) {
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  if (g_conn_count >= TCP_CONN_MAX) {
    spin_unlock_irqrestore(&g_tcp_lock, flags);
    return NULL;
  }
  g_conn_count++;
  spin_unlock_irqrestore(&g_tcp_lock, flags);

  tcp_conn_t *c = (tcp_conn_t *)kzalloc(sizeof(*c));
  if (!c) {
    flags = spin_lock_irqsave(&g_tcp_lock);
    g_conn_count--;
    spin_unlock_irqrestore(&g_tcp_lock, flags);
    return NULL;
  }
  c->state = TCP_STATE_CLOSED;
  c->refs = 1;
  wait_queue_init(&c->handshake_wq);
  wait_queue_init(&c->rx_wq);
  spin_init(&c->rx_lock);

  // Congestión: arrancar con 4 MSS.
  c->cwnd = 4 * 1460;
  c->ssthresh = 65535;

  // Autotune: empezar pequeño, crecerá con el uso.
  c->rcv_window_target = TCP_RX_WINDOW_INIT;
  c->rcv_window_max = TCP_RX_BUFFER_BYTES;
  c->rcv_window_min = TCP_RX_WINDOW_MIN;
  c->rcv_sample_tick = 0;
  c->rcv_sample_bytes = 0;

  // RTT: sin sample inicial.
  c->srtt_ms = 0;
  c->rttvar_ms = 0;
  c->rto_ms = TCP_RTO_INITIAL_MS;
  c->rtt_measured = 0;
  c->rtt_probe_outstanding = 0;

  // Fast retransmit.
  c->dup_ack_count = 0;
  c->in_fast_recovery = 0;
  c->recover_seq = 0;
  c->rate_ewma_kbps = 0;

  return c;
}

static void tcp_conn_destroy(tcp_conn_t *c) {
  skb_t *r = c->rtx_head;
  while (r) {
    skb_t *n = r->next;
    skb_free(r);
    r = n;
  }
  c->rtx_head = c->rtx_tail = NULL;

  skb_t *p = c->rx_head;
  while (p) {
    skb_t *n = p->next;
    skb_free(p);
    p = n;
  }
  p = c->ooo_head;
  while (p) {
    skb_t *n = p->next;
    skb_free(p);
    p = n;
  }
  kfree(c);
}

// La entrada y el temporizador usan la conexion fuera de g_tcp_lock mientras
// otra CPU puede estar cerrandola: cada uno coge su referencia (con g_tcp_lock)
// y la memoria se libera con la ultima.
static void tcp_conn_put(tcp_conn_t *c) {
  if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) != 0)
    return;
  tcp_conn_destroy(c);
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  if (g_conn_count > 0)
    g_conn_count--;
  spin_unlock_irqrestore(&g_tcp_lock, flags);
}

// Suelta la referencia del dueno: fuera de la tabla y muerta.
void tcp_conn_free(tcp_conn_t *c) {
  if (!c)
    return;
  tcp_conn_remove(c);
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  tcp_conn_t *a = c->accept_head;
  c->accept_head = c->accept_tail = NULL;
  c->accept_count = 0;
  if (c->is_listener) {
    // Ningun hijo debe volver a mirar a este oyente. Los que aun no estaban en
    // la cola de accept() se quedan sin dueno y los recoge el temporizador.
    c->is_listener = 0;
    for (int i = 0; i < TCP_HASH_BUCKETS; i++)
      for (tcp_conn_t *p = g_tcp_buckets[i]; p; p = p->next)
        if (p->parent_listener == c) {
          p->parent_listener = NULL;
          if (p->embryo)
            p->state = TCP_STATE_CLOSED;
        }
  }
  spin_unlock_irqrestore(&g_tcp_lock, flags);
  flags = spin_lock_irqsave(&c->rx_lock);
  c->state = TCP_STATE_CLOSED;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  while (a) {
    tcp_conn_t *n = a->accept_next;
    a->accept_next = NULL;
    tcp_conn_free(a);
    a = n;
  }
  tcp_conn_put(c);
}

// Conexion sin dueno (cerrada por la aplicacion o a medio aceptar): la libera
// quien antes lo pida, una sola vez.
static void tcp_orphan_reap(tcp_conn_t *c) {
  if (__atomic_exchange_n(&c->orphan, 0, __ATOMIC_ACQ_REL) ||
      __atomic_exchange_n(&c->embryo, 0, __ATOMIC_ACQ_REL))
    tcp_conn_free(c);
}

// Estados con enlace ya establecido: siguen procesando ACK y FIN.
static int tcp_state_synced(int st) {
  return st == TCP_STATE_ESTABLISHED || st == TCP_STATE_CLOSE_WAIT ||
         st == TCP_STATE_FIN_WAIT_1 || st == TCP_STATE_FIN_WAIT_2 ||
         st == TCP_STATE_CLOSING || st == TCP_STATE_LAST_ACK ||
         st == TCP_STATE_TIME_WAIT;
}

int tcp_conn_insert(tcp_conn_t *c) {
  if (!c || c->local_port == 0)
    return -EINVAL;
  if (c->local_ip == 0 && !c->is_listener) // solo un oyente va en 0.0.0.0
    return -EINVAL;
  if (!c->is_listener && (c->remote_ip == 0 || c->remote_port == 0))
    return -EINVAL;

  unsigned h =
      tcp_hash(c->local_ip, c->local_port, c->remote_ip, c->remote_port);
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  for (tcp_conn_t *p = g_tcp_buckets[h]; p; p = p->next) {
    if (p == c) {
      spin_unlock_irqrestore(&g_tcp_lock, flags);
      return 0;
    }
    if (p->local_ip == c->local_ip && p->local_port == c->local_port &&
        p->remote_ip == c->remote_ip && p->remote_port == c->remote_port) {
      spin_unlock_irqrestore(&g_tcp_lock, flags);
      return -EEXIST;
    }
  }
  c->next = g_tcp_buckets[h];
  g_tcp_buckets[h] = c;
  spin_unlock_irqrestore(&g_tcp_lock, flags);
  return 0;
}

void tcp_conn_remove(tcp_conn_t *c) {
  if (!c)
    return;
  unsigned h =
      tcp_hash(c->local_ip, c->local_port, c->remote_ip, c->remote_port);
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  int found = 0;
  tcp_conn_t **pp = &g_tcp_buckets[h];
  while (*pp) {
    if (*pp == c) {
      *pp = c->next;
      c->next = NULL;
      found = 1;
      break;
    }
    pp = &(*pp)->next;
  }
  // Si la tupla cambio tras insertarla (otro hash), la conexion sigue en su
  // cubo antiguo: sin este barrido quedaria un puntero colgante tras liberarla
  // (use-after-free en tcp_timer_tick, visto con apt y varias conexiones).
  for (int i = 0; !found && i < TCP_HASH_BUCKETS; i++) {
    pp = &g_tcp_buckets[i];
    while (*pp) {
      if (*pp == c) {
        *pp = c->next;
        c->next = NULL;
        found = 1;
        break;
      }
      pp = &(*pp)->next;
    }
  }
  spin_unlock_irqrestore(&g_tcp_lock, flags);
}

static tcp_conn_t *tcp_conn_find(uint32_t lip, uint16_t lp, uint32_t rip,
                                 uint16_t rp, int get) {
  unsigned h = tcp_hash(lip, lp, rip, rp);
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  tcp_conn_t *found = NULL;
  for (tcp_conn_t *p = g_tcp_buckets[h]; p; p = p->next) {
    if (p->local_ip == lip && p->local_port == lp && p->remote_ip == rip &&
        p->remote_port == rp) {
      found = p;
      if (get)
        __atomic_add_fetch(&p->refs, 1, __ATOMIC_RELAXED);
      break;
    }
  }
  spin_unlock_irqrestore(&g_tcp_lock, flags);
  return found;
}

// Sin referencia: solo para quien ya sabe que no la van a cerrar (pruebas).
tcp_conn_t *tcp_conn_lookup(uint32_t lip, uint16_t lp, uint32_t rip,
                            uint16_t rp) {
  return tcp_conn_find(lip, lp, rip, rp, 0);
}

// Devuelve el oyente con una referencia cogida.
static tcp_conn_t *tcp_listener_lookup(uint32_t lip, uint16_t lp) {
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  tcp_conn_t *found = NULL;
  // Primero el oyente atado a esa IP; si no hay, el de 0.0.0.0 (cualquiera).
  for (int pass = 0; pass < 2 && !found; pass++) {
    uint32_t want = pass == 0 ? lip : 0;
    if (pass == 1 && lip == 0)
      break;
    unsigned h = tcp_hash(want, lp, 0, 0);
    for (tcp_conn_t *p = g_tcp_buckets[h]; p; p = p->next) {
      if (p->is_listener && p->local_ip == want && p->local_port == lp) {
        found = p;
        __atomic_add_fetch(&p->refs, 1, __ATOMIC_RELAXED);
        break;
      }
    }
  }
  spin_unlock_irqrestore(&g_tcp_lock, flags);
  return found;
}

// /proc/net/tcp con el formato de Linux (IP en hexadecimal tal y como esta en
// memoria en orden de red, puerto en orden de host). ss/netstat y los scripts
// que esperan un puerto en escucha (estado 0A) lo leen.
size_t tcp_proc_format(char *buf, size_t cap) {
  static const uint8_t lst[] = {7, 0x0A, 2, 3, 1, 4, 5, 8, 0x0B, 9, 6};
  size_t o = 0;
  int sl = 0;
  if (!buf || cap < 2)
    return 0;
  o += (size_t)snprintf(buf, cap,
                        "  sl  local_address rem_address   st tx_queue rx_queue tr "
                        "tm->when retrnsmt   uid  timeout inode\n");
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  for (int i = 0; i < TCP_HASH_BUCKETS && o + 160 < cap; i++) {
    for (tcp_conn_t *p = g_tcp_buckets[i]; p && o + 160 < cap; p = p->next) {
      unsigned st = (unsigned)p->state < sizeof(lst) ? lst[p->state] : 7;
      uint32_t l = __builtin_bswap32(p->local_ip), r = __builtin_bswap32(p->remote_ip);
      o += (size_t)snprintf(buf + o, cap - o,
                            "%s%d: %08X:%04X %08X:%04X %02X 00000000:00000000 00:00000000 "
                            "00000000     0        0 0\n",
                            sl < 10 ? "   " : sl < 100 ? "  " : " ", sl, l, p->local_port, r,
                            p->remote_port, st);
      sl++;
    }
  }
  spin_unlock_irqrestore(&g_tcp_lock, flags);
  return o < cap ? o : cap - 1;
}

void tcp_flush(void) {
  // El hilo tcp-timer puede estar usando alguna: se suelta la referencia de la
  // tabla, no se libera a mano.
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  tcp_conn_t *all = NULL;
  for (int i = 0; i < TCP_HASH_BUCKETS; i++) {
    while (g_tcp_buckets[i]) {
      tcp_conn_t *p = g_tcp_buckets[i];
      g_tcp_buckets[i] = p->next;
      p->orphan = p->embryo = 0;
      p->state = TCP_STATE_CLOSED;
      p->next = all;
      all = p;
    }
  }
  spin_unlock_irqrestore(&g_tcp_lock, flags);
  while (all) {
    tcp_conn_t *n = all->next;
    all->next = NULL;
    tcp_conn_put(all);
    all = n;
  }
  flags = spin_lock_irqsave(&g_tcp_lock);
  g_conn_count = 0;
  spin_unlock_irqrestore(&g_tcp_lock, flags);
}

// ---------------------------------------------------------------------------
// Envío de segmento
// ---------------------------------------------------------------------------
// Bloques SACK (RFC 2018) a partir de la cola fuera de orden, que está
// ordenada por seq. Se fusionan los contiguos. Devuelve cuántos bloques.
static int tcp_collect_sack(tcp_conn_t *c, uint32_t *l, uint32_t *r, int max) {
  int n = 0;
  unsigned long f = spin_lock_irqsave(&c->rx_lock);
  for (skb_t *s = c->ooo_head; s; s = s->next) {
    uint32_t start = s->tcp_seq;
    uint32_t end = start + (uint32_t)skb_len(s);
    if (n > 0 && r[n - 1] == start) {
      r[n - 1] = end;
      continue;
    }
    if (n == max)
      break;
    l[n] = start;
    r[n] = end;
    n++;
  }
  spin_unlock_irqrestore(&c->rx_lock, f);
  return n;
}

static int tcp_send_segment_ex(tcp_conn_t *c, uint16_t flags, uint32_t seq,
                               uint32_t ack, const void *payload,
                               size_t payload_len, int do_enqueue) {
  // SYN: MSS(4) NOP WSCALE(3) SACK-perm(2) NOP NOP = 12 bytes. El SYN-ACK
  // solo ofrece SACK si el peer lo ofreció antes.
  int syn_sack = (flags & TCP_SYN) && (!(flags & TCP_ACK) || c->sack_ok);
  // ACK puro con bloques SACK (hasta 3): NOP NOP kind len + 8 bytes/bloque.
  uint32_t sack_l[3], sack_r[3];
  int nsack = 0;
  if (!(flags & TCP_SYN) && payload_len == 0 && c->sack_ok)
    nsack = tcp_collect_sack(c, sack_l, sack_r, 3);
  size_t opt_len = (flags & TCP_SYN) ? 12 : (nsack ? 4 + 8 * (size_t)nsack : 0);
  size_t hdr_len = TCP_HDR_MIN_LEN + opt_len;
  size_t seg_len = hdr_len + payload_len;
  // Arranque del temporizador de retransmision: si no hay nada pendiente de
  // ACK, este segmento es el primero en vuelo y el RTO cuenta desde ahora. Sin
  // esto last_ack_tick quedaba con la hora del handshake y, tras un rato
  // inactivo (curl cargando OpenSSL desde el pendrive), el primer envio de
  // datos se retransmitia a los 0,2 ms y encogia la ventana de recepcion.
  if (do_enqueue && payload_len > 0 && !c->rtx_head) {
    unsigned long tf = spin_lock_irqsave(&c->rx_lock);
    c->last_ack_tick = sched_get_ticks();
    spin_unlock_irqrestore(&c->rx_lock, tf);
  }
  skb_t *sk = skb_alloc();
  if (!sk)
    return -ENOMEM;

  uint8_t *seg = (uint8_t *)skb_put(sk, seg_len);
  if (!seg) {
    skb_free(sk);
    return -ENOMEM;
  }
  memset(seg, 0, hdr_len);

  seg[0] = (uint8_t)(c->local_port >> 8);
  seg[1] = (uint8_t)(c->local_port & 0xFF);
  seg[2] = (uint8_t)(c->remote_port >> 8);
  seg[3] = (uint8_t)(c->remote_port & 0xFF);
  seg[4] = (uint8_t)(seq >> 24);
  seg[5] = (uint8_t)(seq >> 16);
  seg[6] = (uint8_t)(seq >> 8);
  seg[7] = (uint8_t)(seq);
  seg[8] = (uint8_t)(ack >> 24);
  seg[9] = (uint8_t)(ack >> 16);
  seg[10] = (uint8_t)(ack >> 8);
  seg[11] = (uint8_t)(ack);
  seg[12] = (uint8_t)((hdr_len / 4) << 4);
  seg[13] = (uint8_t)(flags & 0xFF);
  if (flags & TCP_NS)
    seg[12] |= 0x01;

  uint16_t wire_window = tcp_rx_window_wire(c, (flags & TCP_SYN) != 0);
  if ((flags & TCP_ACK) && payload_len == 0 && !(flags & TCP_SYN)) {
    TCP_STAT(ack_sent);
    if (wire_window == 0)
      TCP_STAT(zero_window);
  }
  seg[14] = (uint8_t)(wire_window >> 8);
  seg[15] = (uint8_t)(wire_window & 0xFF);

  if (flags & TCP_SYN) {
    seg[20] = 2; // MSS
    seg[21] = 4;
    seg[22] = (uint8_t)(TCP_RX_MSS >> 8);
    seg[23] = (uint8_t)(TCP_RX_MSS & 0xFF);
    seg[24] = 3; // WSCALE
    seg[25] = 3;
    seg[26] = TCP_WSCALE_SHIFT;
    seg[27] = 1; // NOP
    if (syn_sack) {
      seg[28] = 4; // SACK permitted
      seg[29] = 2;
    } else {
      seg[28] = 1;
      seg[29] = 1;
    }
    seg[30] = 1;
    seg[31] = 1;
  } else if (nsack) {
    seg[20] = 1; // NOP
    seg[21] = 1; // NOP
    seg[22] = 5; // SACK
    seg[23] = (uint8_t)(2 + 8 * nsack);
    for (int i = 0; i < nsack; i++) {
      uint8_t *o = seg + 24 + 8 * i;
      o[0] = (uint8_t)(sack_l[i] >> 24);
      o[1] = (uint8_t)(sack_l[i] >> 16);
      o[2] = (uint8_t)(sack_l[i] >> 8);
      o[3] = (uint8_t)(sack_l[i]);
      o[4] = (uint8_t)(sack_r[i] >> 24);
      o[5] = (uint8_t)(sack_r[i] >> 16);
      o[6] = (uint8_t)(sack_r[i] >> 8);
      o[7] = (uint8_t)(sack_r[i]);
    }
  }

  if (payload_len)
    memcpy(seg + hdr_len, payload, payload_len);

  uint16_t csum = tcp_checksum(c->local_ip, c->remote_ip, seg, seg_len);
  seg[16] = (uint8_t)(csum >> 8);
  seg[17] = (uint8_t)(csum & 0xFF);

  // Copia para la cola de retransmisión.
  skb_t *copy = NULL;
  if (do_enqueue && payload_len > 0) {
    copy = skb_alloc();
    if (copy) {
      uint8_t *cp = (uint8_t *)skb_put(copy, seg_len);
      if (cp) {
        memcpy(cp, seg, seg_len);
        copy->tcp_seq = seq;
        copy->next = NULL;
      } else {
        skb_free(copy);
        copy = NULL;
      }
    }
  }

  // [RTT] Registrar el probe antes de enviar.
  if (payload_len > 0 && c->rtt_probe_outstanding == 0) {
    c->rtt_probe_seq = seq + (uint32_t)payload_len;
    c->rtt_probe_tick = sched_get_ticks();
    c->rtt_probe_outstanding = 1;
  }

  // En la cola de retransmision y con snd_nxt avanzado ANTES de emitir: el ACK
  // puede llegar antes de que ip_output vuelva (siempre, en loopback) y se
  // descartaba por acusar algo "no enviado".
  int queued_tx = do_enqueue && payload_len > 0;
  if (queued_tx) {
    unsigned long rf = spin_lock_irqsave(&c->rx_lock);
    if (copy) {
      if (c->rtx_tail)
        c->rtx_tail->next = copy;
      else
        c->rtx_head = copy;
      c->rtx_tail = copy;
      c->rtx_count++;
    }
    c->snd_nxt = seq + (uint32_t)payload_len;
    spin_unlock_irqrestore(&c->rx_lock, rf);
  }

  int rc = ip_output(sk, c->local_ip, c->remote_ip, IP_PROTO_TCP);
  if (rc != 0) {
    LOG_DEBUG("[TCP] ip_output falló en flag=0x%x", flags);
    if (queued_tx && copy)
      return 0; // cola del driver llena, etc.: lo reenvia el temporizador
    if (queued_tx) {
      unsigned long rf = spin_lock_irqsave(&c->rx_lock);
      c->snd_nxt = seq;
      spin_unlock_irqrestore(&c->rx_lock, rf);
    }
    return rc;
  }

  unsigned long rx_flags = spin_lock_irqsave(&c->rx_lock);
  c->rcv_last_window = wire_window;
  c->pending_window_update = 0;
  if (flags & TCP_ACK)
    c->ack_pending = 0; // este segmento ya lleva el ACK
  spin_unlock_irqrestore(&c->rx_lock, rx_flags);
  return 0;
}

static int tcp_send_segment(tcp_conn_t *c, uint16_t flags, uint32_t seq,
                            uint32_t ack, const void *payload,
                            size_t payload_len) {
  return tcp_send_segment_ex(c, flags, seq, ack, payload, payload_len, 1);
}

// Reenvia el segmento `v` de la cola. Se llama con rx_lock cogido y lo suelta:
// los datos se copian antes, porque un ACK en otra CPU puede liberar `v`.
static void tcp_rexmit_unlock(tcp_conn_t *c, skb_t *v, unsigned long rf) {
  uint8_t *raw = skb_data(v);
  size_t raw_len = skb_len(v);
  size_t h2 = (size_t)((raw[12] >> 4) & 0x0F) * 4;
  uint32_t seq = v->tcp_seq;
  size_t plen = raw_len > h2 ? raw_len - h2 : 0;
  skb_t *tmp = plen ? skb_alloc() : NULL;
  uint8_t *d = tmp ? (uint8_t *)skb_put(tmp, plen) : NULL;
  if (d)
    memcpy(d, raw + h2, plen);
  spin_unlock_irqrestore(&c->rx_lock, rf);
  if (d)
    (void)tcp_send_segment_ex(c, TCP_ACK | TCP_PSH, seq, c->rcv_nxt, d, plen,
                              /*do_enqueue=*/0);
  if (tmp)
    skb_free(tmp);
}

static bool tcp_handshake_done(void *arg) {
  tcp_conn_t *c = (tcp_conn_t *)arg;
  return c->handshake_ok != 0;
}

static int tcp_seq_before(uint32_t a, uint32_t b) {
  return (int32_t)(a - b) < 0;
}

// ---------------------------------------------------------------------------
// Reensamblado RX
// ---------------------------------------------------------------------------
static void tcp_rx_append(tcp_conn_t *c, skb_t *skb) {
  skb->next = NULL;
  if (c->rx_tail)
    c->rx_tail->next = skb;
  else
    c->rx_head = skb;
  c->rx_tail = skb;
  c->rx_count++;
}

static void tcp_rx_drain_ooo_locked(tcp_conn_t *c) {
  while (c->ooo_head) {
    skb_t *next = c->ooo_head;
    size_t queued_len = skb_len(next);
    int32_t offset = (int32_t)(next->tcp_seq - c->rcv_nxt);
    if (offset > 0)
      break;
    c->ooo_head = next->next;
    c->ooo_count--;
    if (offset < 0) {
      size_t overlap = (size_t)(c->rcv_nxt - next->tcp_seq);
      if (overlap >= queued_len) {
        c->rx_buffered_bytes -= queued_len;
        c->rx_total_queued -= queued_len;
        skb_free(next);
        continue;
      }
      skb_pull(next, overlap);
      c->rx_buffered_bytes -= overlap;
      c->rx_total_queued -= overlap;
      next->tcp_seq = c->rcv_nxt;
    }
    size_t remaining = skb_len(next);
    c->rcv_nxt += (uint32_t)remaining;
    tcp_rx_append(c, next);
  }
}

// ---------------------------------------------------------------------------
// Ventana de recepción: real + wire
// ---------------------------------------------------------------------------
static size_t tcp_rx_window(tcp_conn_t *c) {
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  size_t buffered = c->rx_buffered_bytes;
  size_t free_bytes =
      buffered < TCP_RX_BUFFER_BYTES ? TCP_RX_BUFFER_BYTES - buffered : 0;
  int used_skbs = c->rx_count + c->ooo_count;
  size_t free_skbs =
      used_skbs < TCP_RX_MAX_SKBS ? (size_t)(TCP_RX_MAX_SKBS - used_skbs) : 0;
  size_t free_slots_bytes = free_skbs * TCP_RX_MSS;
  uint32_t target = c->rcv_window_target;
  spin_unlock_irqrestore(&c->rx_lock, flags);

  size_t window = free_bytes < free_slots_bytes ? free_bytes : free_slots_bytes;
  if (window > target)
    window = target;
  return window;
}

static uint16_t tcp_rx_window_wire(tcp_conn_t *c, int is_syn) {
  size_t raw = tcp_rx_window(c);
  if (is_syn || !c->wscale_negotiated) {
    return raw > 65535u ? 65535u : (uint16_t)raw;
  }
  uint16_t w = (uint16_t)(raw >> c->rcv_wscale);
  if (w == 0 && raw > 0)
    w = 1;
  return w;
}

static void tcp_send_window_update(tcp_conn_t *c) {
  if (c->state != TCP_STATE_ESTABLISHED && c->state != TCP_STATE_CLOSE_WAIT)
    return;

  uint16_t wire_window = tcp_rx_window_wire(c, /*is_syn=*/0);

  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  uint16_t last_window = c->rcv_last_window;
  int pending = c->pending_window_update;
  spin_unlock_irqrestore(&c->rx_lock, flags);

  if (!pending && wire_window <= last_window)
    return;

  int rc = tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, NULL, 0);
  if (rc != 0) {
    LOG_WARN("[TCP] window update falló (rc=%d)", rc);
    flags = spin_lock_irqsave(&c->rx_lock);
    c->pending_window_update = 1;
    spin_unlock_irqrestore(&c->rx_lock, flags);
  }
}

// ---------------------------------------------------------------------------
// FIN
// ---------------------------------------------------------------------------
static int tcp_consume_fin(tcp_conn_t *c, uint32_t fin_seq) {
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  if (fin_seq != c->rcv_nxt) {
    spin_unlock_irqrestore(&c->rx_lock, flags);
    return 0;
  }
  c->rcv_nxt++;
  c->peer_closed = 1;
  if (c->state == TCP_STATE_ESTABLISHED) {
    c->state = TCP_STATE_CLOSE_WAIT;
  } else if (c->state == TCP_STATE_FIN_WAIT_1) {
    c->state = TCP_STATE_CLOSING;
  } else if (c->state == TCP_STATE_FIN_WAIT_2) {
    c->state = TCP_STATE_TIME_WAIT;
    c->orphan_tick = sched_get_ticks();
  }
  spin_unlock_irqrestore(&c->rx_lock, flags);
  wake_up_all(&c->rx_wq);
  return 1;
}

// ---------------------------------------------------------------------------
// Encolar payload recibido (con reensamblado OOO)
// ---------------------------------------------------------------------------
static int tcp_rx_queue_payload(tcp_conn_t *c, skb_t *skb, uint32_t seq,
                                size_t payload_len, size_t tcp_hdr_len) {
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int32_t offset = (int32_t)(seq - c->rcv_nxt);
  if (offset < 0) {
    size_t overlap = (size_t)(c->rcv_nxt - seq);
    if (overlap >= payload_len) {
      spin_unlock_irqrestore(&c->rx_lock, flags);
      TCP_STAT(rx_dup);
      return 0;
    }
    skb_pull(skb, tcp_hdr_len + overlap);
    payload_len -= overlap;
    seq = c->rcv_nxt;
  } else {
    skb_pull(skb, tcp_hdr_len);
  }

  if (c->rx_buffered_bytes >= TCP_RX_BUFFER_BYTES ||
      payload_len > TCP_RX_BUFFER_BYTES - c->rx_buffered_bytes ||
      c->rx_count + c->ooo_count >= TCP_RX_MAX_SKBS ||
      skb_pool_free_count() < TCP_SKB_RESERVE) {
    spin_unlock_irqrestore(&c->rx_lock, flags);
    TCP_STAT(rx_dropped);
    if (skb_pool_free_count() < TCP_SKB_RESERVE)
      TCP_STAT(pool_low);
    return 0;
  }

  if (seq == c->rcv_nxt) {
    c->rx_buffered_bytes += payload_len;
    c->rx_total_queued += payload_len;
    c->rcv_nxt += (uint32_t)payload_len;
    tcp_rx_append(c, skb);
    tcp_rx_drain_ooo_locked(c);
    spin_unlock_irqrestore(&c->rx_lock, flags);
    return 1;
  }

  uint32_t distance = seq - c->rcv_nxt;
  if (distance >= 65535u || c->ooo_count >= 64) {
    spin_unlock_irqrestore(&c->rx_lock, flags);
    TCP_STAT(rx_dropped);
    return 0;
  }

  skb_t **link = &c->ooo_head;
  while (*link && tcp_seq_before((*link)->tcp_seq, seq)) {
    size_t queued_len = skb_len(*link);
    uint32_t queued_distance = (*link)->tcp_seq - c->rcv_nxt;
    if (distance < queued_distance + queued_len) {
      spin_unlock_irqrestore(&c->rx_lock, flags);
      return 0;
    }
    link = &(*link)->next;
  }
  if (*link) {
    size_t incoming_len = payload_len;
    uint32_t queued_distance = (*link)->tcp_seq - c->rcv_nxt;
    if (distance + incoming_len > queued_distance) {
      spin_unlock_irqrestore(&c->rx_lock, flags);
      return 0;
    }
  }

  skb->tcp_seq = seq;
  skb->next = *link;
  *link = skb;
  c->ooo_count++;
  c->rx_buffered_bytes += payload_len;
  c->rx_total_queued += payload_len;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  return 1;
}

// ---------------------------------------------------------------------------
// Handshake
// ---------------------------------------------------------------------------
// El saludo ha fracasado. connect() o el que haga poll lo recogen.
static void tcp_connect_fail(tcp_conn_t *c, int err) {
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int mine = c->handshake_ok == 0;
  if (mine) {
    c->handshake_ok = err;
    if (c->async) { // sin nadie esperando en connect()
      c->so_error = -err;
      c->peer_closed = 1;
      c->state = TCP_STATE_CLOSED;
    }
  }
  spin_unlock_irqrestore(&c->rx_lock, flags);
  if (!mine)
    return;
  wake_up_all(&c->handshake_wq);
  wake_up_all(&c->rx_wq);
}

static void tcp_handle_syn_sent(tcp_conn_t *c, skb_t *skb, const tcp_hdr_t *h,
                                uint32_t src_ip) {
  (void)src_ip;

  if (h->flags & TCP_RST) {
    LOG_DEBUG("[TCP] connect: RST recibido");
    tcp_connect_fail(c, -ECONNREFUSED);
    skb_free(skb);
    return;
  }

  if ((h->flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
    if (h->ack != c->snd_nxt) {
      LOG_DEBUG("[TCP] connect: SYN-ACK con ack=%u, esperado %u", h->ack,
                c->snd_una);
      skb_free(skb);
      return;
    }
    // [RTT] Sample inicial del handshake.
    if (c->syn_sent_tick) {
      uint64_t rtt = sched_get_ticks() - c->syn_sent_tick;
      tcp_rtt_update(c, rtt);
    }

    c->rcv_nxt = h->seq + 1;
    c->snd_una = h->ack;
    c->snd_nxt = h->ack;

    uint16_t mss = 0;
    uint8_t wscale = 0;
    int has_ws = 0;
    tcp_parse_syn_opts(skb_data(skb), h, &mss, &wscale, &has_ws);
    c->sack_ok = (uint8_t)tcp_syn_has_sack_perm(skb_data(skb), h);
    c->peer_mss = mss;
    c->peer_window = h->window;
    c->peer_window_tick = sched_get_ticks();

    if (has_ws) {
      c->snd_wscale = wscale;
      c->rcv_wscale = TCP_WSCALE_SHIFT;
      c->wscale_negotiated = 1;
    } else {
      c->snd_wscale = 0;
      c->rcv_wscale = 0;
      c->wscale_negotiated = 0;
    }

    uint16_t mss0 = c->peer_mss ? c->peer_mss : 1460;
    c->cwnd = (uint32_t)mss0 * 4;
    c->ssthresh = 65535;
    c->last_ack_tick = sched_get_ticks();
    c->rtx_consec_retries = 0;

    c->state = TCP_STATE_ESTABLISHED;
    c->handshake_ok = 1;

    (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, NULL, 0);

    LOG_INFO("[TCP] conectado %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u "
             "(peer_win=%u mss=%u cwnd=%u ws=%d/%d srtt=%u rto=%u)",
             (c->local_ip >> 24) & 0xFF, (c->local_ip >> 16) & 0xFF,
             (c->local_ip >> 8) & 0xFF, c->local_ip & 0xFF, c->local_port,
             (c->remote_ip >> 24) & 0xFF, (c->remote_ip >> 16) & 0xFF,
             (c->remote_ip >> 8) & 0xFF, c->remote_ip & 0xFF, c->remote_port,
             c->peer_window, c->peer_mss, c->cwnd,
             c->wscale_negotiated ? c->rcv_wscale : 0,
             c->wscale_negotiated ? c->snd_wscale : 0, c->srtt_ms, c->rto_ms);

    wake_up_all(&c->handshake_wq);
    wake_up_all(&c->rx_wq); // poll: ya se puede escribir
    skb_free(skb);
    return;
  }

  LOG_DEBUG("[TCP] connect: flags 0x%x inesperados en SYN_SENT", h->flags);
  skb_free(skb);
}

// [SEC] Inundacion de SYN: tope de conexiones a medio abrir por escuchador.
#define TCP_SYN_RCVD_MAX 64
static unsigned tcp_count_embryonic(const tcp_conn_t *listener) {
  unsigned n = 0;
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  for (int i = 0; i < TCP_HASH_BUCKETS; i++)
    for (tcp_conn_t *p = g_tcp_buckets[i]; p; p = p->next)
      if (p->parent_listener == listener && p->state == TCP_STATE_SYN_RECEIVED)
        n++;
  spin_unlock_irqrestore(&g_tcp_lock, flags);
  return n;
}

static void tcp_handle_listen(tcp_conn_t *listener, skb_t *skb,
                              const tcp_hdr_t *h, uint32_t src_ip,
                              uint32_t dst_ip) {
  if (tcp_count_embryonic(listener) >= TCP_SYN_RCVD_MAX) {
    skb_free(skb); // se descarta el SYN: el cliente reintenta
    return;
  }
  tcp_conn_t *child = tcp_conn_alloc();
  if (!child) {
    skb_free(skb);
    return;
  }

  // Oyente en 0.0.0.0: la conexion usa la IP a la que llego el SYN.
  child->local_ip = listener->local_ip ? listener->local_ip : dst_ip;
  child->local_port = listener->local_port;
  child->remote_ip = src_ip;
  child->remote_port = h->sport;
  child->snd_isn = tcp_pick_isn();
  child->snd_una = child->snd_isn;
  child->snd_nxt = child->snd_isn + 1;
  child->rcv_nxt = h->seq + 1;
  child->syn_sent_tick = sched_get_ticks();

  uint16_t mss = 0;
  uint8_t wscale = 0;
  int has_ws = 0;
  tcp_parse_syn_opts(skb_data(skb), h, &mss, &wscale, &has_ws);
  child->sack_ok = (uint8_t)tcp_syn_has_sack_perm(skb_data(skb), h);
  child->peer_mss = mss;
  child->peer_window = h->window;
  child->peer_window_tick = sched_get_ticks();
  if (has_ws) {
    child->snd_wscale = wscale;
    child->rcv_wscale = TCP_WSCALE_SHIFT;
    child->wscale_negotiated = 1;
  } else {
    child->snd_wscale = 0;
    child->rcv_wscale = 0;
    child->wscale_negotiated = 0;
  }

  uint16_t mss0 = child->peer_mss ? child->peer_mss : 1460;
  child->cwnd = (uint32_t)mss0 * 4;
  child->ssthresh = 65535;
  child->state = TCP_STATE_SYN_RECEIVED;
  child->parent_listener = listener;
  child->embryo = 1;
  __atomic_add_fetch(&child->refs, 1, __ATOMIC_RELAXED); // la de esta funcion

  if (tcp_conn_insert(child) != 0) {
    tcp_orphan_reap(child);
    tcp_conn_put(child);
    skb_free(skb);
    return;
  }

  int rc = tcp_send_segment(child, TCP_SYN | TCP_ACK, child->snd_isn,
                            child->rcv_nxt, NULL, 0);
  if (rc != 0) {
    tcp_orphan_reap(child);
    tcp_conn_put(child);
    skb_free(skb);
    return;
  }
  tcp_conn_put(child);

  LOG_DEBUG("[TCP] listen: SYN de %u.%u.%u.%u:%u, SYN-ACK enviado",
            (src_ip >> 24) & 0xFF, (src_ip >> 16) & 0xFF, (src_ip >> 8) & 0xFF,
            src_ip & 0xFF, h->sport);
  skb_free(skb);
}

static void tcp_handle_syn_received(tcp_conn_t *c, skb_t *skb,
                                    const tcp_hdr_t *h, uint32_t src_ip) {
  (void)src_ip;

  if (h->flags & TCP_RST) {
    LOG_DEBUG("[TCP] SYN_RECEIVED: RST, abortando");
    c->state = TCP_STATE_CLOSED;
    skb_free(skb);
    return;
  }
  if (!(h->flags & TCP_ACK)) {
    skb_free(skb);
    return;
  }
  if (h->ack != c->snd_nxt) {
    LOG_DEBUG("[TCP] SYN_RECEIVED: ack=%u, esperado %u", h->ack, c->snd_una);
    skb_free(skb);
    return;
  }

  // [RTT] Sample desde el SYN-ACK → ACK.
  if (c->syn_sent_tick) {
    uint64_t rtt = sched_get_ticks() - c->syn_sent_tick;
    tcp_rtt_update(c, rtt);
  }

  c->snd_una = h->ack;
  c->snd_nxt = h->ack;

  uint32_t w = h->window;
  if (c->wscale_negotiated)
    w <<= c->snd_wscale;
  if (w > TCP_PEER_WINDOW_MAX)
    w = TCP_PEER_WINDOW_MAX;
  c->peer_window = w;
  c->peer_window_tick = sched_get_ticks();
  c->last_ack_tick = sched_get_ticks();
  c->state = TCP_STATE_ESTABLISHED;

  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  tcp_conn_t *lis = c->parent_listener;
  if (!lis && c->embryo) { // el oyente se cerro entretanto
    spin_unlock_irqrestore(&g_tcp_lock, flags);
    c->state = TCP_STATE_CLOSED;
    skb_free(skb);
    return;
  }
  if (lis) {
    if (lis->accept_count >= TCP_ACCEPT_MAX) {
      spin_unlock_irqrestore(&g_tcp_lock, flags);
      LOG_WARN("[TCP] accept queue llena, drop conn");
      c->state = TCP_STATE_CLOSED;
      skb_free(skb);
      return;
    }
    // Desde aqui la conexion es del oyente (cola de accept).
    c->embryo = 0;
    c->parent_listener = NULL;
    __atomic_add_fetch(&lis->refs, 1, __ATOMIC_RELAXED);
    c->accept_next = NULL;
    if (lis->accept_tail)
      lis->accept_tail->accept_next = c;
    else
      lis->accept_head = c;
    lis->accept_tail = c;
    lis->accept_count++;
    spin_unlock_irqrestore(&g_tcp_lock, flags);
    wake_up_all(&lis->accept_wq);
    tcp_conn_put(lis);
  } else {
    spin_unlock_irqrestore(&g_tcp_lock, flags);
  }

  LOG_INFO("[TCP] aceptada conexión local=%u.%u.%u.%u:%u remote=%u.%u.%u.%u:%u",
           (c->local_ip >> 24) & 0xFF, (c->local_ip >> 16) & 0xFF,
           (c->local_ip >> 8) & 0xFF, c->local_ip & 0xFF, c->local_port,
           (c->remote_ip >> 24) & 0xFF, (c->remote_ip >> 16) & 0xFF,
           (c->remote_ip >> 8) & 0xFF, c->remote_ip & 0xFF, c->remote_port);
  skb_free(skb);
}

// ---------------------------------------------------------------------------
// Fast retransmit + fast recovery (NewReno)
// ---------------------------------------------------------------------------
// Opciones SACK (kind 5) de un ACK entrante -> bloques del emisor.
static void tcp_parse_sack_blocks(tcp_conn_t *c, const uint8_t *seg,
                                  const tcp_hdr_t *h) {
  uint8_t n = 0;
  size_t i = TCP_HDR_MIN_LEN;
  while (i < h->hdr_len) {
    uint8_t kind = seg[i];
    if (kind == 0)
      break;
    if (kind == 1) {
      i++;
      continue;
    }
    if (i + 1 >= h->hdr_len)
      break;
    uint8_t olen = seg[i + 1];
    if (olen < 2 || i + olen > h->hdr_len)
      break;
    if (kind == 5) {
      for (size_t o = i + 2; o + 8 <= i + olen && n < 4; o += 8) {
        c->snd_sack_l[n] = rd32be(seg + o);
        c->snd_sack_r[n] = rd32be(seg + o + 4);
        n++;
      }
    }
    i += olen;
  }
  c->snd_nsack = n;
}

static int tcp_range_sacked(const tcp_conn_t *c, uint32_t s, uint32_t e) {
  for (int i = 0; i < c->snd_nsack; i++)
    if ((int32_t)(s - c->snd_sack_l[i]) >= 0 &&
        (int32_t)(e - c->snd_sack_r[i]) <= 0)
      return 1;
  return 0;
}

// Con SACK: en cada dup ACK de la recuperacion se retransmite el primer hueco
// aun no reenviado (por debajo del mayor byte con SACK), no solo la cabeza.
static void tcp_sack_retransmit(tcp_conn_t *c) {
  unsigned long rf = spin_lock_irqsave(&c->rx_lock);
  if (!c->snd_nsack) {
    spin_unlock_irqrestore(&c->rx_lock, rf);
    return;
  }
  uint32_t hi = c->snd_sack_r[0];
  for (int i = 1; i < c->snd_nsack; i++)
    if ((int32_t)(c->snd_sack_r[i] - hi) > 0)
      hi = c->snd_sack_r[i];
  uint32_t from = c->snd_una;
  if ((int32_t)(c->rexmit_next - from) > 0)
    from = c->rexmit_next;
  for (skb_t *v = c->rtx_head; v; v = v->next) {
    uint8_t *raw = skb_data(v);
    size_t raw_len = skb_len(v);
    size_t h2 = (size_t)((raw[12] >> 4) & 0x0F) * 4;
    if (raw_len <= h2)
      continue;
    uint32_t sq = v->tcp_seq, eq = sq + (uint32_t)(raw_len - h2);
    if ((int32_t)(sq - hi) >= 0)
      break;
    if ((int32_t)(sq - from) < 0 || tcp_range_sacked(c, sq, eq))
      continue;
    c->rexmit_next = eq;
    c->last_ack_tick = sched_get_ticks();
    tcp_rexmit_unlock(c, v, rf);
    return;
  }
  spin_unlock_irqrestore(&c->rx_lock, rf);
}

static void tcp_fast_retransmit(tcp_conn_t *c) {
  unsigned long rf = spin_lock_irqsave(&c->rx_lock);
  skb_t *v = c->rtx_head;
  if (!v) {
    spin_unlock_irqrestore(&c->rx_lock, rf);
    return;
  }
  uint8_t *raw = skb_data(v);
  size_t raw_len = skb_len(v);
  uint8_t doff = (raw[12] >> 4) & 0x0F;
  size_t h2 = (size_t)doff * 4;
  size_t plen = raw_len - h2;
  uint32_t seq = v->tcp_seq;

  // Actualizar ssthresh/cwnd (RFC 5681).
  uint16_t mss = c->peer_mss ? c->peer_mss : 1460;
  if (mss > TCP_RX_MSS)
    mss = TCP_RX_MSS;
  uint32_t flight = c->snd_nxt - c->snd_una;
  uint32_t new_ssthresh = flight / 2;
  if (new_ssthresh < 2u * mss)
    new_ssthresh = 2u * mss;
  c->ssthresh = new_ssthresh;
  c->cwnd = new_ssthresh + 3u * mss;
  c->in_fast_recovery = 1;
  c->recover_seq = c->snd_nxt;
  c->rexmit_next = seq + (uint32_t)plen;
  c->last_ack_tick = sched_get_ticks();
  c->rtx_consec_retries++;
  tcp_rexmit_unlock(c, v, rf);
}

// RST a un segmento que no es de ninguna conexion, como Linux: el cliente ve
// "conexion rechazada" en vez de esperar 10 s.
static void tcp_send_reset(uint32_t lip, uint32_t rip, const tcp_hdr_t *h,
                           size_t payload_len) {
  skb_t *sk = skb_alloc();
  uint8_t *seg = sk ? (uint8_t *)skb_put(sk, TCP_HDR_MIN_LEN) : NULL;
  if (!seg) {
    if (sk)
      skb_free(sk);
    return;
  }
  uint32_t seq = (h->flags & TCP_ACK) ? h->ack : 0;
  uint32_t ack = h->seq + (uint32_t)payload_len + !!(h->flags & TCP_SYN) +
                 !!(h->flags & TCP_FIN);
  memset(seg, 0, TCP_HDR_MIN_LEN);
  seg[0] = (uint8_t)(h->dport >> 8);
  seg[1] = (uint8_t)h->dport;
  seg[2] = (uint8_t)(h->sport >> 8);
  seg[3] = (uint8_t)h->sport;
  for (int i = 0; i < 4; i++)
    seg[4 + i] = (uint8_t)(seq >> (24 - 8 * i));
  if (!(h->flags & TCP_ACK))
    for (int i = 0; i < 4; i++)
      seg[8 + i] = (uint8_t)(ack >> (24 - 8 * i));
  seg[12] = (TCP_HDR_MIN_LEN / 4) << 4;
  seg[13] = (uint8_t)(TCP_RST | ((h->flags & TCP_ACK) ? 0 : TCP_ACK));
  uint16_t csum = tcp_checksum(lip, rip, seg, TCP_HDR_MIN_LEN);
  seg[16] = (uint8_t)(csum >> 8);
  seg[17] = (uint8_t)csum;
  (void)ip_output(sk, lip, rip, IP_PROTO_TCP);
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
static void tcp_input_conn(tcp_conn_t *c, skb_t *skb, tcp_hdr_t *h, size_t len,
                           uint32_t src_ip, uint32_t dst_ip);

static void tcp_input(skb_t *skb, uint32_t src_ip, uint32_t dst_ip,
                      uint8_t proto) {
  (void)proto;
  if (!skb)
    return;

  size_t len = skb_len(skb);
  tcp_hdr_t hdr;
  if (tcp_parse_header(skb_data(skb), len, &hdr) != 0) {
    LOG_DEBUG("[TCP] drop: header mal formado (len=%lu)", (unsigned long)len);
    skb_free(skb);
    return;
  }
  if (tcp_checksum_verify(src_ip, dst_ip, skb_data(skb), len) != 0) {
    LOG_DEBUG("[TCP] drop: checksum malo");
    skb_free(skb);
    return;
  }

  int is_syn = (hdr.flags & TCP_SYN) && !(hdr.flags & TCP_ACK);
  tcp_conn_t *c = tcp_conn_find(dst_ip, hdr.dport, src_ip, hdr.sport, 1);
  if (c && is_syn && c->orphan && c->state == TCP_STATE_TIME_WAIT) {
    tcp_orphan_reap(c); // el cliente reutiliza el puerto: conexion nueva
    tcp_conn_put(c);
    c = NULL;
  }
  if (c) {
    tcp_input_conn(c, skb, &hdr, len, src_ip, dst_ip);
    tcp_conn_put(c);
    return;
  }
  tcp_conn_t *lis = tcp_listener_lookup(dst_ip, hdr.dport);
  if (lis && is_syn) {
    tcp_handle_listen(lis, skb, &hdr, src_ip, dst_ip);
  } else {
    if (!(hdr.flags & TCP_RST))
      tcp_send_reset(dst_ip, src_ip, &hdr, len - hdr.hdr_len);
    skb_free(skb);
  }
  if (lis)
    tcp_conn_put(lis);
}

// Segmento para una conexion conocida. Quien llama tiene una referencia.
static void tcp_input_conn(tcp_conn_t *c, skb_t *skb, tcp_hdr_t *h, size_t len,
                           uint32_t src_ip, uint32_t dst_ip) {
  tcp_hdr_t hdr = *h;

  if (c->state == TCP_STATE_SYN_SENT) {
    tcp_handle_syn_sent(c, skb, &hdr, src_ip);
    return;
  }
  if (c->state == TCP_STATE_SYN_RECEIVED) {
    tcp_handle_syn_received(c, skb, &hdr, src_ip);
    return;
  }

  if (tcp_state_synced(c->state)) {
    if (hdr.flags & TCP_RST) {
      unsigned long rx_flags = spin_lock_irqsave(&c->rx_lock);
      c->state = TCP_STATE_CLOSED;
      c->peer_closed = 1;
      spin_unlock_irqrestore(&c->rx_lock, rx_flags);
      wake_up_all(&c->rx_wq);
      wake_up_all(&c->handshake_wq);
      skb_free(skb);
      return;
    }

    size_t payload_len = len - hdr.hdr_len;

    // Datos nuevos para una conexion que la aplicacion ya cerro: RST.
    if (c->orphan && payload_len > 0 &&
        tcp_seq_before(c->rcv_nxt, hdr.seq + (uint32_t)payload_len)) {
      tcp_send_reset(dst_ip, src_ip, &hdr, payload_len);
      c->state = TCP_STATE_CLOSED; // la recoge el temporizador
      skb_free(skb);
      return;
    }

    // Procesar ACK.
    if (hdr.flags & TCP_ACK) {
      unsigned long rx_flags = spin_lock_irqsave(&c->rx_lock);
      int acked_new = 0;
      int is_dup_ack = 0;
      if ((int32_t)(hdr.ack - c->snd_una) > 0 &&
          (int32_t)(hdr.ack - c->snd_nxt) <= 0) {
        c->snd_una = hdr.ack;
        c->last_ack_tick = sched_get_ticks();
        c->rtx_consec_retries = 0;
        c->dup_ack_count = 0;
        acked_new = 1;
        // El ACK nuevo deshace el backoff exponencial del RTO (antes quedaba
        // en hasta 60 s para siempre tras la primera retransmision).
        if (c->rtt_measured) {
          uint64_t r0 = c->srtt_ms + 4 * (uint64_t)c->rttvar_ms;
          if (r0 < TCP_RTO_MIN_MS) r0 = TCP_RTO_MIN_MS;
          if (r0 > TCP_RTO_MAX_MS) r0 = TCP_RTO_MAX_MS;
          c->rto_ms = (uint32_t)r0;
        } else {
          c->rto_ms = TCP_RTO_INITIAL_MS;
        }

        // [RTT] Karn's algorithm: solo muestrear si no hubo retransmisión.
        if (c->rtt_probe_outstanding &&
            (int32_t)(hdr.ack - c->rtt_probe_seq) >= 0) {
          uint64_t rtt = sched_get_ticks() - c->rtt_probe_tick;
          c->rtt_probe_outstanding = 0;
          spin_unlock_irqrestore(&c->rx_lock, rx_flags);
          tcp_rtt_update(c, rtt);
          rx_flags = spin_lock_irqsave(&c->rx_lock);
        }

        // CWND: slow start vs congestion avoidance.
        uint16_t mss = c->peer_mss ? c->peer_mss : 1460;
        if (c->cwnd < c->ssthresh) {
          c->cwnd += mss;
        } else {
          uint32_t inc = (uint32_t)((uint64_t)mss * mss / c->cwnd);
          if (inc < 1)
            inc = 1;
          c->cwnd += inc;
        }
        if (c->cwnd > TCP_PEER_WINDOW_MAX)
          c->cwnd = TCP_PEER_WINDOW_MAX;
      } else if (hdr.ack == c->snd_una && c->snd_una != c->snd_nxt &&
                 payload_len == 0 &&
                 !(hdr.flags & (TCP_SYN | TCP_FIN | TCP_RST))) {
        // Dup ACK puro.
        is_dup_ack = 1;
        c->dup_ack_count++;
      }
      // Todo acusado, incluido nuestro FIN.
      if (c->snd_una == c->snd_nxt) {
        if (c->state == TCP_STATE_FIN_WAIT_1) {
          c->state = TCP_STATE_FIN_WAIT_2;
          c->orphan_tick = sched_get_ticks();
        } else if (c->state == TCP_STATE_CLOSING) {
          c->state = TCP_STATE_TIME_WAIT;
          c->orphan_tick = sched_get_ticks();
        } else if (c->state == TCP_STATE_LAST_ACK) {
          c->state = TCP_STATE_CLOSED;
        }
      }

      if (hdr.hdr_len > TCP_HDR_MIN_LEN)
        tcp_parse_sack_blocks(c, skb_data(skb), &hdr);
      else
        c->snd_nsack = 0;

      // Actualizar ventana del peer.
      uint32_t w = hdr.window;
      if (c->wscale_negotiated && !(hdr.flags & TCP_SYN))
        w <<= c->snd_wscale;
      if (w > TCP_PEER_WINDOW_MAX)
        w = TCP_PEER_WINDOW_MAX;
      c->peer_window = w;
      c->peer_window_tick = sched_get_ticks();
      spin_unlock_irqrestore(&c->rx_lock, rx_flags);

      // Fast retransmit.
      if (is_dup_ack && c->dup_ack_count == TCP_DUP_ACK_THRESHOLD &&
          !c->in_fast_recovery && c->rtx_head) {
        tcp_fast_retransmit(c);
      } else if (is_dup_ack && c->in_fast_recovery) {
        // Fast recovery: cada dup ACK extra infla cwnd en 1 MSS.
        tcp_sack_retransmit(c);
        uint16_t mss = c->peer_mss ? c->peer_mss : 1460;
        unsigned long f = spin_lock_irqsave(&c->rx_lock);
        c->cwnd += mss;
        if (c->cwnd > TCP_PEER_WINDOW_MAX)
          c->cwnd = TCP_PEER_WINDOW_MAX;
        spin_unlock_irqrestore(&c->rx_lock, f);
      }

      // Fast recovery exit.
      if (acked_new && c->in_fast_recovery) {
        unsigned long f = spin_lock_irqsave(&c->rx_lock);
        if ((int32_t)(c->snd_una - c->recover_seq) >= 0) {
          c->in_fast_recovery = 0;
          c->cwnd = c->ssthresh;
        }
        spin_unlock_irqrestore(&c->rx_lock, f);
      }

      // Liberar de la cola RTX lo ACKeado.
      if (acked_new) {
        unsigned long rxf = spin_lock_irqsave(&c->rx_lock);
        while (c->rtx_head) {
          skb_t *v = c->rtx_head;
          uint8_t *raw = skb_data(v);
          size_t raw_len = skb_len(v);
          uint8_t doff = (raw[12] >> 4) & 0x0F;
          size_t h2 = (size_t)doff * 4;
          size_t plen = raw_len - h2;
          uint32_t end_seq = v->tcp_seq + (uint32_t)plen;
          if ((int32_t)(hdr.ack - end_seq) >= 0) {
            c->rtx_head = v->next;
            if (!c->rtx_head)
              c->rtx_tail = NULL;
            c->rtx_count--;
            spin_unlock_irqrestore(&c->rx_lock, rxf);
            skb_free(v);
            rxf = spin_lock_irqsave(&c->rx_lock);
          } else {
            break;
          }
        }
        spin_unlock_irqrestore(&c->rx_lock, rxf);
        wake_up_all(&c->rx_wq);
      }

      // ACK parcial en recuperacion (NewReno): el siguiente hueco se
      // retransmite ya, sin esperar otro RTO (con backoff).
      if (acked_new && c->in_fast_recovery) {
        unsigned long pf = spin_lock_irqsave(&c->rx_lock);
        if (c->rtx_head && (int32_t)(c->snd_una - c->recover_seq) < 0) {
          c->last_ack_tick = sched_get_ticks();
          tcp_rexmit_unlock(c, c->rtx_head, pf);
        } else {
          spin_unlock_irqrestore(&c->rx_lock, pf);
        }
      }
    }

    // Procesar payload.
    int queued = 0;
    if (payload_len > 0) {
      uint32_t rcv_before = c->rcv_nxt;
      queued = tcp_rx_queue_payload(c, skb, hdr.seq, payload_len, hdr.hdr_len);
      TCP_STAT(rx_segs);
      if (queued) {
        if (hdr.seq == rcv_before)
          TCP_STAT(rx_inorder);
        else
          TCP_STAT(rx_ooo);
      }
      if (!__atomic_exchange_n(&c->trace_rx_payload_logged, 1,
                               __ATOMIC_RELAXED)) {
        LOG_INFO("[TCP] primer payload RX local=%u remote=%u seq=%u "
                 "len=%lu rcv_nxt=%u queued=%d",
                 c->local_port, c->remote_port, hdr.seq,
                 (unsigned long)payload_len, c->rcv_nxt, queued);
      }
      // ACK retrasado: en orden, sin huecos pendientes y sin FIN se acusa
      // uno de cada dos segmentos (o a los TCP_DELACK_MS). Fuera de orden,
      // duplicado o descartado se acusa ya, para que el emisor detecte la
      // pérdida (dupacks / SACK).
      int in_order = queued && hdr.seq == rcv_before && c->ooo_count == 0 &&
                     !(hdr.flags & TCP_FIN);
      int send_now = 1;
      if (in_order) {
        unsigned long af = spin_lock_irqsave(&c->rx_lock);
        if (c->ack_pending == 0)
          c->ack_tick = sched_get_ticks();
        c->ack_pending++;
        send_now = c->ack_pending >= 2;
        spin_unlock_irqrestore(&c->rx_lock, af);
        if (!send_now)
          TCP_STAT(ack_delayed);
      }
      if (send_now) {
        int ack_rc =
            tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, NULL, 0);
        if (ack_rc != 0 && !__atomic_exchange_n(&c->trace_ack_error_logged, 1,
                                                __ATOMIC_RELAXED)) {
          LOG_WARN("[TCP] ACK TX falló rc=%d", ack_rc);
        }
      }
      if (queued)
        wake_up_all(&c->rx_wq);
    }

    uint32_t fin_seq = hdr.seq + (uint32_t)payload_len;

    if (c->pending_fin && c->pending_fin_seq == c->rcv_nxt) {
      uint32_t fs = c->pending_fin_seq;
      c->pending_fin = 0;
      (void)tcp_consume_fin(c, fs);
      (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, NULL, 0);
    }

    if (hdr.flags & TCP_FIN) {
      if (tcp_consume_fin(c, fin_seq)) {
        (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, NULL, 0);
      } else if (tcp_seq_before(c->rcv_nxt, fin_seq) &&
                 (!c->pending_fin ||
                  tcp_seq_before(fin_seq, c->pending_fin_seq))) {
        c->pending_fin_seq = fin_seq;
        c->pending_fin = 1;
        (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, NULL, 0);
      } else {
        (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, NULL, 0);
      }
      LOG_INFO("[TCP] peer cerró conexión (FIN) local=%u remote=%u",
               c->local_port, c->remote_port);
    }

    if (!queued)
      skb_free(skb);
    return;
  }

  if (c->handler) {
    c->handler(c, skb, &hdr, src_ip, dst_ip);
    return;
  }
  skb_free(skb);
}

// ---------------------------------------------------------------------------
// tcp_connect
// ---------------------------------------------------------------------------
static uint32_t tcp_pick_isn(void) {
  // ISN impredecible (CSPRNG); evita la suplantación de conexiones por
  // adivinación de secuencia (RFC 6528).
  uint32_t isn = random_u32();
  if (isn == 0)
    isn = 1;
  return isn;
}

int tcp_connect_start(tcp_conn_t *c, uint32_t remote_ip, uint16_t remote_port,
                      uint64_t timeout_ms) {
  if (!c || remote_ip == 0 || remote_port == 0)
    return -EINVAL;

  tcp_conn_remove(c); // por si un intento anterior fracaso
  c->async = 1;
  c->so_error = 0;
  c->peer_closed = 0;
  c->syn_rto = TCP_RTO_INITIAL_MS;
  c->syn_retry_at = sched_get_ticks() + c->syn_rto;
  c->syn_deadline = sched_get_ticks() + timeout_ms;
  c->remote_ip = remote_ip;
  c->remote_port = remote_port;
  c->snd_isn = tcp_pick_isn();
  c->snd_una = c->snd_isn;
  c->snd_nxt = c->snd_isn + 1;
  c->rcv_nxt = 0;
  c->handshake_ok = 0;
  c->state = TCP_STATE_SYN_SENT;
  c->peer_window = 65535;
  c->cwnd = 4 * 1460;
  c->ssthresh = 65535;
  c->last_ack_tick = 0;
  c->rtx_consec_retries = 0;
  c->rtx_total_retries = 0;
  c->pending_window_update = 0;
  c->wscale_negotiated = 0;
  c->sack_ok = 0;
  c->ack_pending = 0;
  c->snd_wscale = 0;
  c->rcv_wscale = 0;
  c->syn_sent_tick = sched_get_ticks();
  // Inicializar sample tick para que el primer elapsed sea controlado.
  c->rcv_sample_tick = sched_get_ticks();
  c->rcv_sample_bytes = 0;
  c->rate_ewma_kbps = 0;

  int rc = tcp_conn_insert(c);
  if (rc != 0) {
    c->state = TCP_STATE_CLOSED;
    return rc;
  }

  if (tcp_send_segment(c, TCP_SYN, c->snd_isn, 0, NULL, 0) != 0) {
    tcp_conn_remove(c);
    c->state = TCP_STATE_CLOSED;
    return -ENOMEM;
  }

  return 0;
}

int tcp_connect_wait(tcp_conn_t *c) {
  // Los reenvios y el plazo los lleva el temporizador. Con una senal la conexion
  // sigue su curso, como en Linux: antes se giraba aqui sin dormir ni volver.
  int r = wait_event_interruptible(&c->handshake_wq, tcp_handshake_done, c);
  if (r < 0 && c->handshake_ok == 0)
    return -EINTR;
  c->so_error = 0;
  return c->handshake_ok < 0 ? c->handshake_ok : 0;
}

int tcp_connect(tcp_conn_t *c, uint32_t remote_ip, uint16_t remote_port,
                uint64_t timeout_ms) {
  int rc = tcp_connect_start(c, remote_ip, remote_port, timeout_ms);
  return rc ? rc : tcp_connect_wait(c);
}

int tcp_take_error(tcp_conn_t *c) {
  return c ? __atomic_exchange_n(&c->so_error, 0, __ATOMIC_ACQ_REL) : 0;
}

// ---------------------------------------------------------------------------
// listen / accept
// ---------------------------------------------------------------------------
int tcp_listen(tcp_conn_t *c, uint32_t local_ip, uint16_t local_port) {
  if (!c || local_port == 0)
    return -EINVAL;
  if (c->state != TCP_STATE_CLOSED)
    return -EINVAL;

  // local_ip 0 = escuchar en todas las IP (tcp_listener_lookup lo usa de
  // comodin).
  c->local_ip = local_ip;
  c->local_port = local_port;
  c->remote_ip = 0;
  c->remote_port = 0;
  c->is_listener = 1;
  c->state = TCP_STATE_LISTEN;
  wait_queue_init(&c->accept_wq);
  c->accept_head = c->accept_tail = NULL;
  c->accept_count = 0;

  int rc = tcp_conn_insert(c);
  if (rc != 0) {
    c->state = TCP_STATE_CLOSED;
    c->is_listener = 0;
    return rc;
  }
  LOG_INFO("[TCP] listen en %u.%u.%u.%u:%u", (local_ip >> 24) & 0xFF,
           (local_ip >> 16) & 0xFF, (local_ip >> 8) & 0xFF, local_ip & 0xFF,
           local_port);
  return 0;
}

static bool tcp_accept_has_pending(void *arg) {
  tcp_conn_t *l = (tcp_conn_t *)arg;
  unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
  int has = l->accept_count > 0;
  spin_unlock_irqrestore(&g_tcp_lock, flags);
  return has;
}

tcp_conn_t *tcp_accept(tcp_conn_t *listener, uint64_t timeout_ms) {
  if (!listener || !listener->is_listener)
    return NULL;
  uint64_t deadline = (timeout_ms > 0) ? sched_get_ticks() + timeout_ms : 0;

  for (;;) {
    unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
    tcp_conn_t *c = listener->accept_head;
    if (c) {
      listener->accept_head = c->accept_next;
      if (!listener->accept_head)
        listener->accept_tail = NULL;
      listener->accept_count--;
      c->accept_next = NULL;
      spin_unlock_irqrestore(&g_tcp_lock, flags);
      return c;
    }
    spin_unlock_irqrestore(&g_tcp_lock, flags);
    if (timeout_ms == 0)
      return NULL;
    uint64_t wait = 1000; // red de seguridad
    if (deadline > 0) {
      uint64_t now = sched_get_ticks();
      if (now >= deadline)
        return NULL;
      uint64_t left = deadline - now;
      if (left < wait)
        wait = left;
    }
    if (wait_event_interruptible_timeout(
            &listener->accept_wq, tcp_accept_has_pending, listener, wait) < 0)
      return NULL; // senal: sin esto se giraba aqui hasta el plazo
  }
}

// ---------------------------------------------------------------------------
// tcp_send
// ---------------------------------------------------------------------------
static bool tcp_send_can_progress(void *arg) {
  tcp_conn_t *c = (tcp_conn_t *)arg;
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  uint32_t in_flight = c->snd_nxt - c->snd_una;
  uint32_t peer_win = c->peer_window ? c->peer_window : 65535;
  uint32_t cwnd = c->cwnd < 1460 ? 1460 : c->cwnd;
  uint32_t window = (peer_win < cwnd) ? peer_win : cwnd;
  int can = (in_flight < window) || (c->state != TCP_STATE_ESTABLISHED &&
                                     c->state != TCP_STATE_CLOSE_WAIT);
  spin_unlock_irqrestore(&c->rx_lock, flags);
  return can;
}

// Enviar tras cerrar o resetearse la conexion: EPIPE (como Linux). ENOTCONN solo si
// aun no esta conectada. Una libreria TLS que ve ENOTCONN reintenta sin fin.
static int tcp_send_state_err(int state) {
  switch (state) {
  case TCP_STATE_CLOSED:
  case TCP_STATE_FIN_WAIT_1:
  case TCP_STATE_FIN_WAIT_2:
  case TCP_STATE_CLOSING:
  case TCP_STATE_LAST_ACK:
  case TCP_STATE_TIME_WAIT:
    return -EPIPE;
  default:
    return -ENOTCONN;
  }
}

// POLLOUT: cabe algo en la ventana, o la conexion acabo (write da el error).
int tcp_is_writable(tcp_conn_t *c) {
  return c && !c->is_listener && c->state != TCP_STATE_SYN_SENT &&
         tcp_send_can_progress(c);
}

int tcp_send(tcp_conn_t *c, const void *buf, size_t len) {
  return tcp_send_flags(c, buf, len, 0);
}

int tcp_send_flags(tcp_conn_t *c, const void *buf, size_t len, int nonblock) {
  if (!c || !buf)
    return -EINVAL;
  // CLOSE_WAIT (el otro lado cerro su mitad): se puede seguir enviando.
  if (c->state == TCP_STATE_SYN_SENT && nonblock)
    return -EAGAIN;
  if (c->state != TCP_STATE_ESTABLISHED && c->state != TCP_STATE_CLOSE_WAIT)
    return tcp_send_state_err(c->state);
  if (len == 0)
    return 0;

  const uint8_t *p = (const uint8_t *)buf;
  size_t sent = 0;
  size_t mss = TCP_RX_MSS;
  if (c->peer_mss >= 64) {
    mss = c->peer_mss;
    if (mss > TCP_RX_MSS)
      mss = TCP_RX_MSS;
  }

  while (sent < len) {
    unsigned long flags = spin_lock_irqsave(&c->rx_lock);
    uint32_t in_flight = c->snd_nxt - c->snd_una;
    uint32_t peer_win = c->peer_window ? c->peer_window : 65535;
    uint32_t cwnd = c->cwnd < 1460 ? 1460 : c->cwnd;
    uint32_t window = (peer_win < cwnd) ? peer_win : cwnd;
    uint32_t credit = (in_flight < window) ? (window - in_flight) : 0;
    int cur_state = c->state;
    int state_ok = (cur_state == TCP_STATE_ESTABLISHED ||
                    cur_state == TCP_STATE_CLOSE_WAIT);
    spin_unlock_irqrestore(&c->rx_lock, flags);

    if (!state_ok)
      return sent > 0 ? (int)sent : tcp_send_state_err(cur_state);

    if (credit == 0) {
      if (nonblock)
        return sent > 0 ? (int)sent : -EAGAIN;
      long r = wait_event_interruptible_timeout(&c->rx_wq,
                                                tcp_send_can_progress, c, 1000);
      if (r < 0)
        return sent > 0 ? (int)sent : -EINTR;
      if (r == 0) {
        LOG_WARN("[TCP] TX stall: in_flight=%u peer_win=%u cwnd=%u",
                 c->snd_nxt - c->snd_una, c->peer_window, c->cwnd);
        (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, NULL, 0);
        c->rtx_consec_retries++;
        if (c->rtx_consec_retries >= 6) {
          flags = spin_lock_irqsave(&c->rx_lock);
          c->state = TCP_STATE_CLOSED;
          spin_unlock_irqrestore(&c->rx_lock, flags);
          wake_up_all(&c->rx_wq);
          return sent > 0 ? (int)sent : -ETIMEDOUT;
        }
        continue;
      }
      continue;
    }

    size_t chunk = len - sent;
    if (chunk > mss)
      chunk = mss;
    if (chunk > credit)
      chunk = credit;

    uint32_t seq0 = c->snd_nxt; // tcp_send_segment lo avanza
    int rc = tcp_send_segment(c, TCP_ACK | TCP_PSH, seq0, c->rcv_nxt,
                              p + sent, chunk);
    if (!__atomic_exchange_n(&c->trace_tx_payload_logged, 1,
                             __ATOMIC_RELAXED)) {
      LOG_INFO("[TCP] primer payload TX local=%u remote=%u seq=%u "
               "len=%lu peer_mss=%u peer_win=%u cwnd=%u rc=%d",
               c->local_port, c->remote_port, seq0, (unsigned long)chunk,
               c->peer_mss, c->peer_window, c->cwnd, rc);
    }
    if (rc != 0)
      return sent > 0 ? (int)sent : rc;

    sent += chunk;
  }
  return (int)sent;
}

// ---------------------------------------------------------------------------
// recv
// ---------------------------------------------------------------------------
static bool tcp_rx_has_data(void *arg) {
  tcp_conn_t *c = (tcp_conn_t *)arg;
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int has_data =
      c->rx_count > 0 || c->peer_closed || c->state == TCP_STATE_CLOSED;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  return has_data;
}

static size_t tcp_rx_read_locked(tcp_conn_t *c, void *buf, size_t len,
                                 int peek) {
  size_t copied = 0;
  skb_t *skb = c->rx_head;
  while (skb && copied < len) {
    size_t available = skb_len(skb);
    size_t amount = len - copied;
    if (amount > available)
      amount = available;

    memcpy((uint8_t *)buf + copied, skb_data(skb), amount);
    copied += amount;

    if (peek) {
      skb = skb->next;
    } else {
      c->rx_buffered_bytes -= amount;
      c->rx_total_consumed += amount;
      if (amount == available) {
        c->rx_head = skb->next;
        if (!c->rx_head)
          c->rx_tail = NULL;
        c->rx_count--;
        skb_free(skb);
        skb = c->rx_head;
      } else {
        skb_pull(skb, amount);
      }
    }
  }
  return copied;
}

int tcp_recv_flags(tcp_conn_t *c, void *buf, size_t len, uint64_t timeout_ms,
                   int peek) {
  if (!c || !buf)
    return -EINVAL;
  if (len == 0)
    return 0;

  uint64_t deadline = (timeout_ms > 0) ? sched_get_ticks() + timeout_ms : 0;

  for (;;) {
    unsigned long flags = spin_lock_irqsave(&c->rx_lock);
    size_t n = tcp_rx_read_locked(c, buf, len, peek);
    int closed = c->peer_closed || c->state == TCP_STATE_CLOSED;
    spin_unlock_irqrestore(&c->rx_lock, flags);

    if (n > 0) {
      if (!peek) {
        tcp_autotune_sample(c, n);
        tcp_send_window_update(c);
      }
      return (int)n;
    }
    if (closed)
      return 0;

    uint64_t wait = 1000; // red de seguridad
    if (deadline > 0) {
      uint64_t now = sched_get_ticks();
      if (now >= deadline)
        return -ETIMEDOUT;
      uint64_t left = deadline - now;
      if (left < wait)
        wait = left;
    }
    long r =
        wait_event_interruptible_timeout(&c->rx_wq, tcp_rx_has_data, c, wait);
    if (r < 0)
      return -EINTR;
  }
}

int tcp_recv(tcp_conn_t *c, void *buf, size_t len, uint64_t timeout_ms) {
  return tcp_recv_flags(c, buf, len, timeout_ms, 0);
}

int tcp_recv_nonblock_flags(tcp_conn_t *c, void *buf, size_t len, int peek) {
  if (!c || !buf)
    return -EINVAL;
  if (len == 0)
    return 0;
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  size_t n = tcp_rx_read_locked(c, buf, len, peek);
  int closed = c->peer_closed || c->state == TCP_STATE_CLOSED;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  if (n > 0) {
    if (!peek) {
      tcp_autotune_sample(c, n);
      tcp_send_window_update(c);
    }
    return (int)n;
  }
  if (closed)
    return 0;
  return -EAGAIN;
}

int tcp_recv_nonblock(tcp_conn_t *c, void *buf, size_t len) {
  return tcp_recv_nonblock_flags(c, buf, len, 0);
}

int tcp_is_readable(tcp_conn_t *c) {
  if (!c)
    return 0;
  // Oyente: "legible" = hay una conexion esperando accept() (asi lo ven
  // select/poll/epoll; sin esto `python3 -m http.server` nunca aceptaba).
  if (c->is_listener) {
    unsigned long gf = spin_lock_irqsave(&g_tcp_lock);
    int pend = c->accept_head != NULL;
    spin_unlock_irqrestore(&g_tcp_lock, gf);
    return pend;
  }
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int readable =
      c->rx_count > 0 || c->peer_closed || c->state == TCP_STATE_CLOSED;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  return readable;
}

int tcp_peer_closed(tcp_conn_t *c) {
  if (!c)
    return 0;
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int closed = c->peer_closed;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  return closed;
}

// ---------------------------------------------------------------------------
// close
// ---------------------------------------------------------------------------
void tcp_close(tcp_conn_t *c) {
  if (!c)
    return;
  // Como Linux: close() no tira lo que aun no ha acusado el otro lado. La
  // conexion queda huerfana en la tabla y el temporizador reenvia lo pendiente
  // y el FIN. Antes se liberaba en el acto y un paquete perdido dejaba la
  // respuesta a medias (http.server escribe y cierra).
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int st = c->state;
  if (st != TCP_STATE_ESTABLISHED && st != TCP_STATE_CLOSE_WAIT) {
    spin_unlock_irqrestore(&c->rx_lock, flags);
    tcp_conn_free(c);
    return;
  }
  uint32_t fin_seq = c->snd_nxt++;
  c->state = st == TCP_STATE_ESTABLISHED ? TCP_STATE_FIN_WAIT_1
                                         : TCP_STATE_LAST_ACK;
  c->close_tick = c->orphan_tick = sched_get_ticks();
  if (!c->rtx_head)
    c->last_ack_tick = c->orphan_tick;
  c->rtx_consec_retries = 0;
  skb_t *p = c->rx_head;
  c->rx_head = c->rx_tail = NULL;
  c->rx_count = 0;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  while (p) {
    skb_t *n = p->next;
    skb_free(p);
    p = n;
  }
  (void)tcp_send_segment(c, TCP_FIN | TCP_ACK, fin_seq, c->rcv_nxt, NULL, 0);
  tcp_conn_t *h = tcp_conn_lookup(c->local_ip, c->local_port, c->remote_ip,
                                  c->remote_port);
  if (h != c) { // fuera de la tabla no la veria el temporizador
    tcp_conn_free(c);
    return;
  }
  // Ultimo uso de `c`: desde aqui puede liberarla el temporizador.
  __atomic_store_n(&c->orphan, 1, __ATOMIC_RELEASE);
}

// ---------------------------------------------------------------------------
// Timer tick: RTO, retransmisión, autotune backoff
// ---------------------------------------------------------------------------
#define TCP_DELACK_MS 40
#define TCP_TIMER_BATCH 64

// Otra CPU puede haber puesto la marca despues de leer `now`: 0, no un valor
// enorme.
static uint64_t tcp_since(uint64_t now, uint64_t mark) {
  return now > mark ? now - mark : 0;
}

static void tcp_conn_timer(tcp_conn_t *c, uint64_t now) {
  if (c->state == TCP_STATE_SYN_SENT && c->async) {
    if (now >= c->syn_deadline) {
      LOG_WARN("[TCP] connect timeout");
      tcp_connect_fail(c, -ETIMEDOUT);
    } else if (now >= c->syn_retry_at) {
      c->syn_rto = c->syn_rto * 2 > TCP_RTO_MAX_MS ? TCP_RTO_MAX_MS : c->syn_rto * 2;
      c->syn_retry_at = now + c->syn_rto;
      (void)tcp_send_segment(c, TCP_SYN, c->snd_isn, 0, NULL, 0);
    }
    return;
  }
  // [SEC] Conexion a medio abrir que nunca completa el saludo: se da por
  // muerta a los 30 s (deja de contar para el tope por escuchador).
  if (c->state == TCP_STATE_SYN_RECEIVED && c->syn_sent_tick &&
      tcp_since(now, c->syn_sent_tick) >= 30000) {
    c->state = TCP_STATE_CLOSED;
    c->peer_closed = 1;
  }
  // Sin dueno y acabadas.
  if (c->embryo && c->state == TCP_STATE_CLOSED) {
    tcp_orphan_reap(c);
    return;
  }
  if (c->orphan) {
    uint64_t idle = tcp_since(now, c->orphan_tick);
    if (c->state == TCP_STATE_CLOSED ||
        (c->state == TCP_STATE_TIME_WAIT && idle >= TCP_ORPHAN_TW_MS) ||
        (c->state == TCP_STATE_FIN_WAIT_2 && idle >= TCP_ORPHAN_FIN2_MS) ||
        tcp_since(now, c->close_tick) >= TCP_ORPHAN_MAX_MS) {
      tcp_orphan_reap(c);
      return;
    }
  }
  if (!tcp_state_synced(c->state))
    return;

  // ACK retrasado vencido.
  if (c->ack_pending && tcp_since(now, c->ack_tick) >= TCP_DELACK_MS) {
    TCP_STAT(ack_timer);
    (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, NULL, 0);
  }

  unsigned long rf = spin_lock_irqsave(&c->rx_lock);
  uint32_t rto = c->rto_ms ? c->rto_ms : TCP_RTO_INITIAL_MS;
  if (c->snd_una == c->snd_nxt || c->last_ack_tick == 0 ||
      tcp_since(now, c->last_ack_tick) < rto) {
    spin_unlock_irqrestore(&c->rx_lock, rf);
    return;
  }
  TCP_STAT(rtx_timeouts);
  int cons = ++c->rtx_consec_retries;
  int had_data = c->rtx_head != NULL;
  c->last_ack_tick = now;
  if (had_data) {
    skb_t *v = c->rtx_head;
    c->rtx_total_retries++;
    c->rtt_probe_outstanding = 0; // Karn
    if (!c->in_fast_recovery) {
      uint16_t m = c->peer_mss ? c->peer_mss : 1460;
      uint32_t fl = c->snd_nxt - c->snd_una;
      c->ssthresh = fl / 2 < 2u * m ? 2u * m : fl / 2;
      c->cwnd = m;
      c->in_fast_recovery = 1;
      c->recover_seq = c->snd_nxt;
      c->rexmit_next = 0;
    }
    // RTO backoff exponencial.
    c->rto_ms = rto * 2 > TCP_RTO_MAX_MS ? TCP_RTO_MAX_MS : rto * 2;
    uint32_t seq = v->tcp_seq;
    tcp_rexmit_unlock(c, v, rf);
    LOG_WARN("[TCP] RTX %u->%u seq=%u intento=%d", c->local_port,
             c->remote_port, seq, cons);
    tcp_autotune_backoff(c); // la red está descartando
  } else {
    int fin = c->orphan && (c->state == TCP_STATE_FIN_WAIT_1 ||
                            c->state == TCP_STATE_CLOSING ||
                            c->state == TCP_STATE_LAST_ACK);
    uint32_t seq = fin ? c->snd_nxt - 1 : c->snd_nxt;
    if (fin)
      c->rto_ms = rto * 2 > TCP_RTO_MAX_MS ? TCP_RTO_MAX_MS : rto * 2;
    spin_unlock_irqrestore(&c->rx_lock, rf);
    (void)tcp_send_segment(c, fin ? TCP_FIN | TCP_ACK : TCP_ACK, seq,
                           c->rcv_nxt, NULL, 0);
  }

  if (cons >= 6) {
    LOG_ERR("[TCP] conn %u->%u abort tras %d reintentos", c->local_port,
            c->remote_port, cons);
    rf = spin_lock_irqsave(&c->rx_lock);
    c->state = TCP_STATE_CLOSED;
    c->peer_closed = 1;
    spin_unlock_irqrestore(&c->rx_lock, rf);
    wake_up_all(&c->rx_wq);
    wake_up_all(&c->handshake_wq);
  }
}

// Repasa todas las conexiones. Corre en un hilo, no en la interrupcion del
// reloj: envia por el driver, y los cerrojos de los drivers de Linux
// (spin_lock_bh) se cogen con las interrupciones abiertas. Desde el tick, si la
// CPU 0 estaba dentro del driver de Wi-Fi, esperaba un cerrojo que tenia ella
// misma: equipo congelado. Tampoco se envia con g_tcp_lock cogido.
void tcp_timer_tick(void) {
  tcp_conn_t *batch[TCP_TIMER_BATCH];
  for (int i = 0; i < TCP_HASH_BUCKETS; i++) {
    if (!__atomic_load_n(&g_tcp_buckets[i], __ATOMIC_RELAXED))
      continue;
    int n = 0;
    unsigned long flags = spin_lock_irqsave(&g_tcp_lock);
    for (tcp_conn_t *c = g_tcp_buckets[i]; c && n < TCP_TIMER_BATCH;
         c = c->next) {
      __atomic_add_fetch(&c->refs, 1, __ATOMIC_RELAXED);
      batch[n++] = c;
    }
    spin_unlock_irqrestore(&g_tcp_lock, flags);
    for (int k = 0; k < n; k++) {
      tcp_conn_timer(batch[k], sched_get_ticks());
      tcp_conn_put(batch[k]);
    }
  }
}

#define TCP_TIMER_PERIOD 10 // ms
static wait_queue_t g_tcp_timer_wq;
static volatile int g_tcp_timer_due;
static int g_tcp_timer_running;

static bool tcp_timer_due(void *arg) {
  (void)arg;
  return g_tcp_timer_due != 0;
}

static int tcp_timer_thread(void *arg) {
  (void)arg;
  for (;;) {
    wait_event(&g_tcp_timer_wq, tcp_timer_due, NULL);
    g_tcp_timer_due = 0;
    tcp_timer_tick();
  }
  return 0;
}

// Desde la interrupcion del reloj: solo avisa al hilo, y solo si hay algo.
void tcp_timer_kick(void) {
  static uint64_t last;
  uint64_t now = sched_get_ticks();
  if (!g_tcp_timer_running || g_conn_count == 0 ||
      now - last < TCP_TIMER_PERIOD)
    return;
  last = now;
  g_tcp_timer_due = 1;
  wake_up_all(&g_tcp_timer_wq);
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
void tcp_init(void) {
  memset(g_tcp_buckets, 0, sizeof(g_tcp_buckets));
  spin_init(&g_tcp_lock);
  g_conn_count = 0;
  wait_queue_init(&g_tcp_timer_wq);
  if (kthread_run(tcp_timer_thread, NULL, "tcp-timer"))
    g_tcp_timer_running = 1;
  else
    LOG_ERR("[TCP] sin hilo de temporizador: no habra retransmisiones");

  int rc = ip_register_protocol(IP_PROTO_TCP, tcp_input);
  if (rc != 0) {
    LOG_ERR("[TCP] ip_register_protocol(6) rc=%d", rc);
    return;
  }
  LOG_INFO("[TCP] listo (%d buckets, %d conns max, MSS=%u, WSCALE=%u, "
           "RXBUF=%u KB, autotune=%u-%u KB)",
           TCP_HASH_BUCKETS, TCP_CONN_MAX, TCP_RX_MSS, TCP_WSCALE_SHIFT,
           (unsigned)(TCP_RX_BUFFER_BYTES / 1024),
           (unsigned)(TCP_RX_WINDOW_MIN / 1024),
           (unsigned)(TCP_RX_BUFFER_BYTES / 1024));
}