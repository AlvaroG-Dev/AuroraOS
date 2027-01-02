// kernel/net/tcp.c
//
// TCP completo con WSCALE, CWND, RTO dinámico, fast retransmit,
// fast recovery (NewReno) y autotune de ventana de recepción.

#include "../random.h"
#include "tcp.h"
#include "../heap.h"
#include "../klog.h"
#include "../ktime.h"
#include "../sched.h"
#include "../spinlock.h"
#include "loopback.h"
#include "../string.h"
#include "../time.h"
#include "../uaccess.h"
#include "checksum.h"
#include "ip.h"
#include "netif.h"

#ifndef ECONNRESET
#define ECONNRESET 104
#endif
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
                            uint32_t ack);

tcp_stats_t g_tcp_stats;
#define TCP_STAT(f) __atomic_fetch_add(&g_tcp_stats.f, 1, __ATOMIC_RELAXED)
static size_t tcp_rx_window(tcp_conn_t *c);
static uint32_t tcp_send_mss(const tcp_conn_t *c);
static uint16_t tcp_rx_window_wire(tcp_conn_t *c, int is_syn);
static bool tcp_handshake_done(void *arg);
static uint32_t tcp_pick_isn(void);
static void tcp_rtt_update(tcp_conn_t *c, uint64_t rtt_ms);
static void tcp_autotune_sample(tcp_conn_t *c, size_t delivered);
static void tcp_recover(tcp_conn_t *c);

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
  mutex_init(&c->tx_mx);
  mutex_init(&c->rd_mx);
  c->rx_mss = TCP_RX_MSS;

  c->cwnd = TCP_INIT_CWND_SEGS * 1460;
  c->ssthresh = TCP_SSTHRESH_INF;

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
// Bloques SACK (RFC 2018) de la cola fuera de orden, que esta ordenada por seq: los que
// contienen lo ultimo que ha llegado, del mas reciente al mas antiguo. Devuelve cuántos.
static int tcp_collect_sack(tcp_conn_t *c, uint32_t *l, uint32_t *r, int max) {
  uint32_t bl[3], br[3];
  int have[3] = {0, 0, 0}, n = 0;
  unsigned long f = spin_lock_irqsave(&c->rx_lock);
  for (skb_t *s = c->ooo_head; s;) {
    uint32_t a = s->tcp_seq, b = a;
    while (s && s->tcp_seq == b) {
      b += (uint32_t)skb_len(s);
      s = s->next;
    }
    for (int i = 0; i < 3; i++)
      if (c->sack_recent[i] - a < b - a) {
        bl[i] = a;
        br[i] = b;
        have[i] = 1;
      }
  }
  for (int i = 0; i < 3 && n < max; i++) {
    int dup = !have[i];
    for (int k = 0; k < n && !dup; k++)
      dup = l[k] == bl[i];
    if (!dup) {
      l[n] = bl[i];
      r[n++] = br[i];
    }
  }
  spin_unlock_irqrestore(&c->rx_lock, f);
  return n;
}

#define TCP_HDR_ROOM 60 // cabecera TCP con todas sus opciones

// Un skb con los datos puestos y sitio delante para la cabecera TCP y las de debajo.
static skb_t *tcp_payload_skb(const void *data, uiter_t *it, size_t n, int *err) {
  *err = -ENOMEM;
  skb_t *sk = skb_alloc_size(TCP_HDR_ROOM + n);
  if (!sk)
    return NULL;
  skb_reserve(sk, TCP_HDR_ROOM);
  void *d = skb_put(sk, n);
  if (!d) {
    skb_free(sk);
    return NULL;
  }
  if (it) {
    if (uiter_copy(it, d, n, false) < 0) {
      *err = -EFAULT;
      skb_free(sk);
      return NULL;
    }
  } else {
    memcpy(d, data, n);
  }
  return sk;
}

// Envia un segmento con los datos de `sk` (o sin datos, si es NULL). Consume `sk`.
static int tcp_xmit_skb(tcp_conn_t *c, uint16_t flags, uint32_t seq, uint32_t ack,
                        skb_t *sk, int do_enqueue) {
  size_t payload_len = sk ? skb_len(sk) : 0;
  // SYN: MSS(4) NOP WSCALE(3) SACK-perm(2) NOP NOP = 12 bytes. El SYN-ACK
  // solo ofrece SACK si el peer lo ofreció antes.
  int syn_sack = (flags & TCP_SYN) && (!(flags & TCP_ACK) || c->sack_ok);
  // ACK puro con bloques SACK (hasta 3): NOP NOP kind len + 8 bytes/bloque.
  uint32_t sack_l[3], sack_r[3];
  int nsack = 0;
  if (!(flags & TCP_SYN) && payload_len == 0 && c->sack_ok && c->ooo_head)
    nsack = tcp_collect_sack(c, sack_l, sack_r, 3);
  size_t opt_len = (flags & TCP_SYN) ? 12 : (nsack ? 4 + 8 * (size_t)nsack : 0);
  size_t hdr_len = TCP_HDR_MIN_LEN + opt_len;
  if (!sk) {
    sk = skb_alloc();
    if (!sk)
      return -ENOMEM;
    skb_reserve(sk, TCP_HDR_ROOM);
  }
  uint8_t *seg = (uint8_t *)skb_push(sk, hdr_len);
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
    seg[22] = (uint8_t)(c->rx_mss >> 8);
    seg[23] = (uint8_t)(c->rx_mss & 0xFF);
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
  sk->flags |= SKB_F_CSUM_LATER;

  // Para la cola de retransmisión: solo los datos.
  skb_t *copy = NULL;
  if (do_enqueue && payload_len > 0) {
    copy = skb_clone(sk);
    if (!copy) { // sin ella no se podria reenviar
      skb_free(sk);
      return -ENOMEM;
    }
    skb_pull(copy, hdr_len);
    copy->tcp_seq = seq;
    copy->tx_ns = ktime_ns();
    copy->next = NULL;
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
    // El temporizador de retransmision cuenta desde el primer segmento en vuelo, no
    // desde el ultimo ACK (que puede ser de hace horas).
    if (!c->rtx_head)
      c->last_ack_tick = sched_get_ticks();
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
  if (flags & TCP_ACK) {
    uint32_t edge = ack + ((flags & TCP_SYN) || !c->wscale_negotiated
                               ? wire_window
                               : (uint32_t)wire_window << c->rcv_wscale);
    if ((int32_t)(edge - c->rcv_adv) > 0 || c->rcv_adv == 0)
      c->rcv_adv = edge;
  }
  c->rcv_last_window = wire_window;
  c->pending_window_update = 0;
  if (flags & TCP_ACK)
    c->ack_pending = 0; // este segmento ya lleva el ACK
  spin_unlock_irqrestore(&c->rx_lock, rx_flags);
  return 0;
}

// Segmento sin datos.
static int tcp_send_segment(tcp_conn_t *c, uint16_t flags, uint32_t seq,
                            uint32_t ack) {
  return tcp_xmit_skb(c, flags, seq, ack, NULL, 0);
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
// Con rx_lock. Lo pequeño se junta con lo anterior, de modo que cada skb menos el ultimo
// lleva al menos TCP_SKB_MIN_FILL bytes: con eso cuenta la ventana, y miles de envios de
// unos bytes no agotan los skbs de la conexion.
static void tcp_rx_append(tcp_conn_t *c, skb_t *skb) {
  skb->next = NULL;
  size_t n = skb_len(skb);
  skb_t *t = c->rx_tail;
  if (t && (n < TCP_RX_MSS || skb_len(t) < TCP_SKB_MIN_FILL) && skb_tailroom(t) &&
      skb_can_append(t)) {
    size_t k = n < skb_tailroom(t) ? n : skb_tailroom(t);
    memcpy(skb_put(t, k), skb_data(skb), k);
    if (k == n) {
      skb_free(skb);
      return;
    }
    skb_pull(skb, k);
    skb_to_front(skb); // que el hueco de delante sirva para lo siguiente
  }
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
    if (!c->ooo_head)
      c->ooo_tail = NULL;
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
  size_t free_slots_bytes = free_skbs * TCP_SKB_MIN_FILL;
  uint32_t target = c->rcv_window_target;
  int32_t promised = c->rcv_adv ? (int32_t)(c->rcv_adv - c->rcv_nxt) : 0;
  spin_unlock_irqrestore(&c->rx_lock, flags);

  size_t window = free_bytes < free_slots_bytes ? free_bytes : free_slots_bytes;
  if (window > target)
    window = target;
  if (promised > 0 && window < (size_t)promised)
    window = (size_t)promised; // lo ya ofrecido no se retira (RFC 1122)
  return window;
}

static uint16_t tcp_rx_window_wire(tcp_conn_t *c, int is_syn) {
  size_t raw = tcp_rx_window(c);
  if (is_syn || !c->wscale_negotiated) {
    return raw > 65535u ? 65535u : (uint16_t)raw;
  }
  raw >>= c->rcv_wscale;
  return raw > 65535u ? 65535u : (uint16_t)raw;
}

// Tras leer: avisa al emisor de que hay sitio cuando la ventana que le queda se ha
// quedado en la mitad o menos (como Linux). Con un ACK por lectura, una descarga
// leida a trozos mandaba mas ACKs que segmentos recibia.
static void tcp_send_window_update(tcp_conn_t *c) {
  int st = c->state;
  if (st != TCP_STATE_ESTABLISHED && st != TCP_STATE_FIN_WAIT_1 &&
      st != TCP_STATE_FIN_WAIT_2)
    return;

  size_t window = tcp_rx_window(c);
  if (!c->wscale_negotiated && window > 65535)
    window = 65535;
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int32_t left = (int32_t)(c->rcv_adv - c->rcv_nxt);
  int pending = c->pending_window_update;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  if (left < 0)
    left = 0;
  if (!pending &&
      (window < (size_t)left * 2 || window - (size_t)left < c->rx_mss))
    return;

  int rc = tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt);
  if (rc != 0) {
    LOG_DEBUG("[TCP] window update falló (rc=%d)", rc);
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
  if (distance >= TCP_RX_BUFFER_BYTES || c->ooo_count >= TCP_OOO_MAX) {
    spin_unlock_irqrestore(&c->rx_lock, flags);
    TCP_STAT(rx_dropped);
    return 0;
  }

  skb_t **link = &c->ooo_head;
  // Lo normal tras una perdida: llega lo que va detras del ultimo.
  if (c->ooo_tail &&
      (int32_t)(seq - (c->ooo_tail->tcp_seq + (uint32_t)skb_len(c->ooo_tail))) >= 0)
    link = &c->ooo_tail->next;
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
  if (!skb->next)
    c->ooo_tail = skb;
  c->ooo_count++;
  c->sack_recent[2] = c->sack_recent[1];
  c->sack_recent[1] = c->sack_recent[0];
  c->sack_recent[0] = seq;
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

    c->snd_wl1 = h->seq;
    c->cwnd = tcp_send_mss(c) * TCP_INIT_CWND_SEGS;
    c->ssthresh = TCP_SSTHRESH_INF;
    c->last_ack_tick = sched_get_ticks();
    c->rtx_consec_retries = 0;

    c->state = TCP_STATE_ESTABLISHED;
    c->handshake_ok = 1;

    (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt);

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

  child->snd_wl1 = h->seq;
  child->rx_mss = ip_is_local(src_ip) ? TCP_LO_MSS : TCP_RX_MSS;
  child->cwnd = tcp_send_mss(child) * TCP_INIT_CWND_SEGS;
  child->ssthresh = TCP_SSTHRESH_INF;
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
                            child->rcv_nxt);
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
// Recuperacion de perdidas. Todo con rx_lock, menos tcp_recover.
// ---------------------------------------------------------------------------
#define TCP_REO_MIN_NS 1000000ULL // 1 ms de desorden no es una perdida

// Bytes que se cree que siguen en la red (RFC 6675, "pipe").
static uint32_t tcp_pipe(const tcp_conn_t *c) {
  uint32_t out = c->snd_nxt - c->snd_una;
  uint32_t gone = c->sacked_out + c->lost_out;
  if (!c->sack_ok) // cada ACK duplicado es un segmento que llego
    gone += c->dup_ack_count * tcp_send_mss(c);
  return gone < out ? out - gone : 0;
}

static void tcp_mark_lost(tcp_conn_t *c, skb_t *v) {
  if (!(v->flags & (SKB_F_LOST | SKB_F_SACKED))) {
    v->flags |= SKB_F_LOST;
    c->lost_out += (uint32_t)skb_len(v);
  }
}

static void tcp_unmark_lost(tcp_conn_t *c, skb_t *v) {
  if (v->flags & SKB_F_LOST) {
    v->flags &= (uint8_t)~SKB_F_LOST;
    c->lost_out -= (uint32_t)skb_len(v);
  }
}

// El otro lado tiene `v`: lo que salio bastante antes y no ha llegado se ha perdido.
static void tcp_rack_advance(tcp_conn_t *c, const skb_t *v, uint64_t now) {
  uint64_t rtt = now > v->tx_ns ? now - v->tx_ns : 0;
  if (!(v->flags & SKB_F_RETX)) {
    if (!c->min_rtt_ns || rtt < c->min_rtt_ns)
      c->min_rtt_ns = rtt ? rtt : 1;
  } else if (rtt < c->min_rtt_ns) {
    return; // lo que ha llegado es el original, no el reenvio
  }
  if (v->tx_ns > c->rack_ns)
    c->rack_ns = v->tx_ns;
}

// Opciones SACK (kind 5) de un ACK entrante.
static void tcp_read_sack(tcp_conn_t *c, const uint8_t *seg, const tcp_hdr_t *h,
                          uint64_t now) {
  uint32_t l[4], r[4];
  int n = 0;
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
        l[n] = rd32be(seg + o);
        r[n] = rd32be(seg + o + 4);
        // Fuera de lo enviado, o ya acusado (D-SACK): no dice nada.
        if ((int32_t)(r[n] - l[n]) > 0 && (int32_t)(l[n] - c->snd_una) >= 0 &&
            (int32_t)(r[n] - c->snd_nxt) <= 0)
          n++;
      }
    }
    i += olen;
  }
  if (!n)
    return;
  uint32_t hi = r[0];
  for (int k = 1; k < n; k++)
    if ((int32_t)(r[k] - hi) > 0)
      hi = r[k];
  for (skb_t *v = c->rtx_head; v && (int32_t)(v->tcp_seq - hi) < 0; v = v->next) {
    if (v->flags & SKB_F_SACKED)
      continue;
    uint32_t e = v->tcp_seq + (uint32_t)skb_len(v);
    for (int k = 0; k < n; k++)
      if ((int32_t)(v->tcp_seq - l[k]) >= 0 && (int32_t)(e - r[k]) <= 0) {
        tcp_unmark_lost(c, v);
        v->flags |= SKB_F_SACKED;
        c->sacked_out += (uint32_t)skb_len(v);
        tcp_rack_advance(c, v, now);
        break;
      }
  }
}

// Da por perdido lo que tiene tres segmentos por encima ya recibidos, o lo que salio
// antes (con margen) que algo ya recibido. Entra en recuperacion si hace falta.
static void tcp_detect_lost(tcp_conn_t *c) {
  uint32_t mss = tcp_send_mss(c);
  if (c->sacked_out) {
    uint64_t reo = c->min_rtt_ns / 4;
    if (reo < TCP_REO_MIN_NS)
      reo = TCP_REO_MIN_NS;
    uint32_t above = c->sacked_out; // recibidos por encima del que se mira
    for (skb_t *v = c->rtx_head; v && above; v = v->next) {
      if (v->flags & SKB_F_SACKED) {
        above -= (uint32_t)skb_len(v);
        continue;
      }
      if ((!(v->flags & SKB_F_RETX) && above >= 3 * mss) ||
          v->tx_ns + reo < c->rack_ns)
        tcp_mark_lost(c, v);
    }
  } else if (!c->sack_ok && c->rtx_head && !(c->rtx_head->flags & SKB_F_RETX) &&
             (c->dup_ack_count >= TCP_DUP_ACK_THRESHOLD || c->in_recovery)) {
    tcp_mark_lost(c, c->rtx_head); // sin SACK, de uno en uno (NewReno)
  }
  if (c->lost_out && !c->in_recovery) {
    uint32_t flight = c->snd_nxt - c->snd_una;
    uint32_t th = (uint32_t)((uint64_t)flight * 7 / 10); // como CUBIC
    c->ssthresh = th < 2 * mss ? 2 * mss : th;
    if (c->cwnd > c->ssthresh)
      c->cwnd = c->ssthresh;
    c->in_recovery = TCP_REC_FAST;
    c->recover_seq = c->snd_nxt;
  }
}

// Reenvia lo perdido mientras quepa en la ventana de congestion. Sin cerrojos.
static void tcp_recover(tcp_conn_t *c) {
  for (;;) {
    skb_t *batch[8];
    int n = 0;
    unsigned long rf = spin_lock_irqsave(&c->rx_lock);
    for (skb_t *v = c->rtx_head; v && n < 8 && c->lost_out; v = v->next) {
      if (!(v->flags & SKB_F_LOST))
        continue;
      if (tcp_pipe(c) >= c->cwnd)
        break;
      skb_t *k = skb_clone(v); // un ACK en otra CPU puede liberar `v`
      if (!k)
        break;
      tcp_unmark_lost(c, v);
      v->flags |= SKB_F_RETX;
      v->tx_ns = ktime_ns();
      c->last_ack_tick = sched_get_ticks();
      c->rtt_probe_outstanding = 0; // Karn
      c->rtx_total_retries++;
      batch[n++] = k;
    }
    spin_unlock_irqrestore(&c->rx_lock, rf);
    for (int i = 0; i < n; i++) {
      skb_t *k = batch[i];
      uint32_t seq = k->tcp_seq;
      if (!skb_can_append(k)) { // comparte datos con el original: en copia propia
        int err;
        skb_t *own = tcp_payload_skb(skb_data(k), NULL, skb_len(k), &err);
        skb_free(k);
        k = own;
      }
      if (k) {
        k->flags = 0;
        (void)tcp_xmit_skb(c, TCP_ACK | TCP_PSH, seq, c->rcv_nxt, k, 0);
      }
    }
    if (n < 8)
      return;
  }
}

// Procesa el ACK de un segmento. Devuelve 1 si hay que despertar a quien espera; deja en
// *done lo que ya no hace falta, para soltarlo sin el cerrojo.
static int tcp_ack_locked(tcp_conn_t *c, const uint8_t *seg, const tcp_hdr_t *hdr,
                          size_t payload_len, skb_t **done) {
  uint64_t now = ktime_ns();
  int wake = 0, advanced = 0;
  uint32_t w = hdr->window; // ya escalada
  if (c->wscale_negotiated && !(hdr->flags & TCP_SYN))
    w <<= c->snd_wscale;
  if (w > TCP_PEER_WINDOW_MAX)
    w = TCP_PEER_WINDOW_MAX;

  if ((int32_t)(hdr->ack - c->snd_una) > 0 &&
      (int32_t)(hdr->ack - c->snd_nxt) <= 0) {
    uint32_t acked = hdr->ack - c->snd_una;
    advanced = wake = 1;
    c->snd_una = hdr->ack;
    c->last_ack_tick = sched_get_ticks();
    c->rtx_consec_retries = 0;
    c->dup_ack_count = 0;
    c->tlp_out = 0;
    // Lo acusado sale de la cola.
    while (c->rtx_head) {
      skb_t *v = c->rtx_head;
      if ((int32_t)(hdr->ack - (v->tcp_seq + (uint32_t)skb_len(v))) < 0)
        break;
      if (v->flags & SKB_F_SACKED)
        c->sacked_out -= (uint32_t)skb_len(v);
      else
        tcp_rack_advance(c, v, now);
      tcp_unmark_lost(c, v);
      c->rtx_head = v->next;
      if (!c->rtx_head)
        c->rtx_tail = NULL;
      c->rtx_count--;
      v->next = *done;
      *done = v;
    }
    // [RTT] Karn: solo se mide lo que no se ha reenviado.
    if (c->rtt_probe_outstanding && (int32_t)(hdr->ack - c->rtt_probe_seq) >= 0) {
      c->rtt_probe_outstanding = 0;
      tcp_rtt_update(c, sched_get_ticks() - c->rtt_probe_tick);
    } else {
      // El ACK nuevo deshace el backoff exponencial del RTO (antes quedaba
      // en hasta 60 s para siempre tras la primera retransmision).
      uint64_t r0 = c->rtt_measured ? c->srtt_ms + 4 * (uint64_t)c->rttvar_ms
                                    : TCP_RTO_INITIAL_MS;
      c->rto_ms = (uint32_t)(r0 < TCP_RTO_MIN_MS   ? TCP_RTO_MIN_MS
                             : r0 > TCP_RTO_MAX_MS ? TCP_RTO_MAX_MS
                                                   : r0);
    }
    if (c->in_recovery && (int32_t)(c->snd_una - c->recover_seq) >= 0)
      c->in_recovery = TCP_REC_NONE;

    // CWND: slow start vs congestion avoidance.
    if (c->in_recovery != TCP_REC_FAST) {
      uint32_t mss = tcp_send_mss(c);
      if (c->cwnd < c->ssthresh) {
        // Un ACK cubre dos segmentos: se cuentan los bytes (RFC 3465, L=2).
        c->cwnd += acked > 2 * mss ? 2 * mss : acked;
      } else {
        uint32_t inc = (uint32_t)((uint64_t)mss * acked / c->cwnd);
        c->cwnd += inc < 1 ? 1 : inc > mss ? mss : inc;
      }
      if (c->cwnd > TCP_PEER_WINDOW_MAX)
        c->cwnd = TCP_PEER_WINDOW_MAX;
    }
  } else if (hdr->ack == c->snd_una && c->snd_una != c->snd_nxt &&
             payload_len == 0 && w == c->peer_window &&
             !(hdr->flags & (TCP_SYN | TCP_FIN | TCP_RST))) {
    // Dup ACK puro (RFC 5681: con otra ventana es un aviso de sitio).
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

  // Dos ACK enviados desde CPUs distintas pueden llegar al reves: la ventana de uno viejo
  // no vale (RFC 793, SND.WL1/WL2).
  if (advanced || c->peer_window_tick == 0 ||
      (hdr->ack == c->snd_una &&
       ((int32_t)(hdr->seq - c->snd_wl1) > 0 ||
        (hdr->seq == c->snd_wl1 && w > c->peer_window)))) {
    if (w > c->peer_window)
      wake = 1;
    c->peer_window = w;
    c->snd_wl1 = hdr->seq;
  }
  c->peer_window_tick = sched_get_ticks();

  if (c->rtx_head) {
    if (c->sack_ok && hdr->hdr_len > TCP_HDR_MIN_LEN)
      tcp_read_sack(c, seg, hdr, now);
    if (c->sacked_out || c->dup_ack_count || c->in_recovery)
      tcp_detect_lost(c);
  }
  return wake;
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
  sk->flags |= SKB_F_CSUM_LATER;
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
  if (!(skb->flags & SKB_F_CSUM_LATER) &&
      tcp_checksum_verify(src_ip, dst_ip, skb_data(skb), len) != 0) {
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
      if (c->state == TCP_STATE_ESTABLISHED || c->state == TCP_STATE_FIN_WAIT_1 ||
          c->state == TCP_STATE_FIN_WAIT_2)
        c->so_error = ECONNRESET;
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
      skb_t *done = NULL;
      unsigned long rx_flags = spin_lock_irqsave(&c->rx_lock);
      int wake = tcp_ack_locked(c, skb_data(skb), &hdr, payload_len, &done);
      int lost = c->lost_out != 0;
      spin_unlock_irqrestore(&c->rx_lock, rx_flags);
      while (done) {
        skb_t *n = done->next;
        skb_free(done);
        done = n;
      }
      if (lost)
        tcp_recover(c);
      if (wake)
        wake_up_all(&c->rx_wq);
    }

    // Sonda de ventana o keepalive (seq ya recibido, sin datos): se contesta.
    if (payload_len == 0 && !(hdr.flags & (TCP_SYN | TCP_FIN)) &&
        tcp_seq_before(hdr.seq, c->rcv_nxt) && hdr.seq == c->rcv_nxt - 1)
      (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt);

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
            tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt);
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
      (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt);
    }

    if (hdr.flags & TCP_FIN) {
      if (tcp_consume_fin(c, fin_seq)) {
        (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt);
      } else if (tcp_seq_before(c->rcv_nxt, fin_seq) &&
                 (!c->pending_fin ||
                  tcp_seq_before(fin_seq, c->pending_fin_seq))) {
        c->pending_fin_seq = fin_seq;
        c->pending_fin = 1;
        (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt);
      } else {
        (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt);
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
  c->rx_mss = ip_is_local(remote_ip) ? TCP_LO_MSS : TCP_RX_MSS;
  c->cwnd = TCP_INIT_CWND_SEGS * c->rx_mss;
  c->ssthresh = TCP_SSTHRESH_INF;
  c->rcv_adv = 0;
  c->rd_shut = c->fin_sent = 0;
  c->tx_blocked = 0;
  c->last_ack_tick = 0;
  c->rtx_consec_retries = 0;
  c->rtx_total_retries = 0;
  c->in_recovery = TCP_REC_NONE;
  c->sacked_out = c->lost_out = c->dup_ack_count = 0;
  c->tlp_out = 0;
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

  if (tcp_send_segment(c, TCP_SYN, c->snd_isn, 0) != 0) {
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
static uint32_t tcp_send_mss(const tcp_conn_t *c) {
  uint32_t m = c->peer_mss >= 64 ? c->peer_mss : 1460;
  return m > c->rx_mss ? c->rx_mss : m;
}

static inline int tcp_can_tx(int st) {
  // CLOSE_WAIT (el otro lado cerro su mitad): se puede seguir enviando.
  return st == TCP_STATE_ESTABLISHED || st == TCP_STATE_CLOSE_WAIT;
}

// Con rx_lock: bytes que se pueden enviar ya. 0 tambien si el hueco es menor que un
// segmento y hay datos en vuelo: se espera a que se junte uno entero en vez de llenar la
// red de segmentos pequeños (RFC 1122, 4.2.3.4).
static uint32_t tcp_tx_credit(const tcp_conn_t *c) {
  uint32_t mss = tcp_send_mss(c);
  uint32_t in_flight = c->snd_nxt - c->snd_una;
  uint32_t win = c->peer_window_tick || c->peer_window ? c->peer_window : 65535;
  uint32_t cwnd = c->cwnd < mss ? mss : c->cwnd;
  uint32_t pipe = tcp_pipe(c);
  if (in_flight >= win || pipe >= cwnd)
    return 0;
  if (c->rtx_count >= TCP_TX_MAX_SKBS ||
      (c->rtx_count && skb_pool_free_count() < 2 * TCP_SKB_RESERVE))
    return 0;
  uint32_t credit = win - in_flight < cwnd - pipe ? win - in_flight : cwnd - pipe;
  if (win > cwnd)
    win = cwnd;
  if (in_flight && credit < mss && credit < win / 2)
    return 0;
  return credit;
}

static bool tcp_send_can_progress(void *arg) {
  tcp_conn_t *c = (tcp_conn_t *)arg;
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int can = !tcp_can_tx(c->state) || tcp_tx_credit(c) > 0;
  if (!can)
    c->tx_blocked = 1;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  return can;
}

// Enviar tras cerrar o resetearse la conexion: EPIPE (como Linux). ENOTCONN solo si
// aun no esta conectada. Una libreria TLS que ve ENOTCONN reintenta sin fin.
static int tcp_send_state_err(tcp_conn_t *c) {
  switch (c->state) {
  case TCP_STATE_CLOSED: {
    int e = tcp_take_error(c);
    return e ? -e : -EPIPE;
  }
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

int64_t tcp_send_iter(tcp_conn_t *c, uiter_t *it, size_t len, uint64_t timeout_ms,
                      int flags) {
  if (!c)
    return -EINVAL;
  if (c->state == TCP_STATE_SYN_SENT && (flags & TCP_IO_NONBLOCK))
    return -EAGAIN;
  if (!tcp_can_tx(c->state))
    return tcp_send_state_err(c);

  uint64_t deadline = timeout_ms ? sched_get_ticks() + timeout_ms : 0;
  size_t sent = 0;
  int64_t rc = 0;
  mutex_lock(&c->tx_mx);
  while (sent < len) {
    unsigned long f = spin_lock_irqsave(&c->rx_lock);
    uint32_t credit = tcp_tx_credit(c);
    int ok = tcp_can_tx(c->state);
    c->tx_blocked = ok && !credit;
    spin_unlock_irqrestore(&c->rx_lock, f);
    if (!ok) {
      if (!sent)
        rc = tcp_send_state_err(c);
      break;
    }
    if (!credit) {
      if (flags & TCP_IO_NONBLOCK) {
        rc = -EAGAIN;
        break;
      }
      uint64_t left = 0;
      if (deadline) {
        uint64_t now = sched_get_ticks();
        if (now >= deadline) {
          rc = -EAGAIN;
          break;
        }
        left = deadline - now;
      }
      // Sin plazo: si el otro lado no contesta, lo decide el temporizador.
      mutex_unlock(&c->tx_mx);
      long r = wait_event_interruptible_timeout(&c->rx_wq, tcp_send_can_progress,
                                                c, left);
      mutex_lock(&c->tx_mx);
      if (r < 0) {
        rc = -EINTR;
        break;
      }
      continue;
    }

    size_t chunk = len - sent;
    uint32_t mss = tcp_send_mss(c);
    if (chunk > mss)
      chunk = mss;
    if (chunk > credit)
      chunk = credit;
    int err;
    skb_t *sk = tcp_payload_skb(NULL, it, chunk, &err);
    if (!sk) {
      rc = err;
      break;
    }
    uint32_t seq0 = c->snd_nxt; // tcp_xmit_skb lo avanza
    rc = tcp_xmit_skb(c, TCP_ACK | TCP_PSH, seq0, c->rcv_nxt, sk, 1);
    if (!c->trace_tx_payload_logged) {
      c->trace_tx_payload_logged = 1;
      LOG_INFO("[TCP] primer payload TX local=%u remote=%u seq=%u "
               "len=%lu peer_mss=%u peer_win=%u cwnd=%u rc=%d",
               c->local_port, c->remote_port, seq0, (unsigned long)chunk,
               c->peer_mss, c->peer_window, c->cwnd, (int)rc);
    }
    if (rc != 0)
      break;
    sent += chunk;
  }
  mutex_unlock(&c->tx_mx);
  return sent ? (int64_t)sent : rc;
}

int tcp_send_flags(tcp_conn_t *c, const void *buf, size_t len, int nonblock) {
  if (!buf)
    return -EINVAL;
  struct u_iovec v = {(uint64_t)buf, len};
  uiter_t it = {&v, 1, 0, true};
  return (int)tcp_send_iter(c, &it, len, 0, nonblock ? TCP_IO_NONBLOCK : 0);
}

int tcp_send(tcp_conn_t *c, const void *buf, size_t len) {
  return tcp_send_flags(c, buf, len, 0);
}

// ---------------------------------------------------------------------------
// recv
// ---------------------------------------------------------------------------
static bool tcp_rx_has_data(void *arg) {
  tcp_conn_t *c = (tcp_conn_t *)arg;
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int has_data = c->rx_head != NULL || c->peer_closed || c->rd_shut ||
                 c->state == TCP_STATE_CLOSED;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  return has_data;
}

int64_t tcp_recv_iter(tcp_conn_t *c, uiter_t *it, size_t len, uint64_t timeout_ms,
                      int flags) {
  if (!c)
    return -EINVAL;
  if (len == 0)
    return 0;
  int peek = (flags & TCP_IO_PEEK) != 0;
  uint64_t deadline = timeout_ms ? sched_get_ticks() + timeout_ms : 0;
  size_t got = 0;
  int64_t rc = 0;
  skb_t *cur = NULL; // solo con PEEK: por donde se va, y cuanto de el
  size_t cur_off = 0;

  // rd_mx: nadie mas saca de la cola, asi que la cabeza no se libera mientras se copia
  // de ella sin el spinlock. Lo que llega se añade detras de `n`.
  mutex_lock(&c->rd_mx);
  while (got < len) {
    unsigned long f = spin_lock_irqsave(&c->rx_lock);
    skb_t *s;
    if (!peek) {
      s = c->rx_head;
    } else {
      if (!cur)
        cur = c->rx_head;
      else if (cur_off == skb_len(cur) && cur->next)
        cur = cur->next, cur_off = 0;
      s = cur && cur_off < skb_len(cur) ? cur : NULL;
    }
    size_t n = s ? skb_len(s) - cur_off : 0;
    int ended = c->peer_closed || c->rd_shut || c->state == TCP_STATE_CLOSED;
    spin_unlock_irqrestore(&c->rx_lock, f);

    if (!s) {
      if (got && (!(flags & TCP_IO_WAITALL) || peek))
        break;
      if (ended) {
        if (!got)
          rc = -tcp_take_error(c);
        break;
      }
      if (flags & TCP_IO_NONBLOCK) {
        rc = -EAGAIN;
        break;
      }
      uint64_t left = 0;
      if (deadline) {
        uint64_t now = sched_get_ticks();
        if (now >= deadline) {
          rc = -EAGAIN;
          break;
        }
        left = deadline - now;
      }
      if (got)
        tcp_send_window_update(c);
      mutex_unlock(&c->rd_mx);
      long r = wait_event_interruptible_timeout(&c->rx_wq, tcp_rx_has_data, c, left);
      mutex_lock(&c->rd_mx);
      if (r < 0) {
        rc = -EINTR;
        break;
      }
      continue;
    }

    if (n > len - got)
      n = len - got;
    if (uiter_copy(it, skb_data(s) + cur_off, n, true) < 0) {
      rc = -EFAULT;
      break;
    }
    got += n;
    if (peek) {
      cur_off += n;
      continue;
    }
    skb_t *done = NULL;
    f = spin_lock_irqsave(&c->rx_lock);
    skb_pull(s, n);
    c->rx_buffered_bytes -= n;
    c->rx_total_consumed += n;
    if (skb_len(s) == 0) {
      done = s;
      c->rx_head = s->next;
      if (!c->rx_head)
        c->rx_tail = NULL;
      c->rx_count--;
    }
    spin_unlock_irqrestore(&c->rx_lock, f);
    skb_free(done);
  }
  mutex_unlock(&c->rd_mx);
  if (got && !peek) {
    tcp_autotune_sample(c, got);
    tcp_send_window_update(c);
  }
  return got ? (int64_t)got : rc;
}

int tcp_recv_flags(tcp_conn_t *c, void *buf, size_t len, uint64_t timeout_ms,
                   int peek) {
  if (!buf)
    return -EINVAL;
  struct u_iovec v = {(uint64_t)buf, len};
  uiter_t it = {&v, 1, 0, true};
  int r = (int)tcp_recv_iter(c, &it, len, timeout_ms, peek ? TCP_IO_PEEK : 0);
  return r == -EAGAIN ? -ETIMEDOUT : r;
}

int tcp_recv(tcp_conn_t *c, void *buf, size_t len, uint64_t timeout_ms) {
  return tcp_recv_flags(c, buf, len, timeout_ms, 0);
}

int tcp_recv_nonblock_flags(tcp_conn_t *c, void *buf, size_t len, int peek) {
  if (!buf)
    return -EINVAL;
  struct u_iovec v = {(uint64_t)buf, len};
  uiter_t it = {&v, 1, 0, true};
  return (int)tcp_recv_iter(c, &it, len, 0,
                            TCP_IO_NONBLOCK | (peek ? TCP_IO_PEEK : 0));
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
  int readable = c->rx_head != NULL || c->peer_closed || c->rd_shut ||
                 c->state == TCP_STATE_CLOSED;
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
// Con rx_lock: reserva el numero de secuencia del FIN y pasa al estado que toca.
static uint32_t tcp_fin_locked(tcp_conn_t *c) {
  uint32_t seq = c->snd_nxt++;
  c->state = c->state == TCP_STATE_ESTABLISHED ? TCP_STATE_FIN_WAIT_1
                                               : TCP_STATE_LAST_ACK;
  c->fin_sent = 1;
  if (!c->rtx_head)
    c->last_ack_tick = sched_get_ticks();
  c->rtx_consec_retries = 0;
  return seq;
}

// shutdown(2): con `wr` el otro lado ve el final y se puede seguir leyendo.
int tcp_shutdown(tcp_conn_t *c, int rd, int wr) {
  if (!tcp_state_synced(c->state))
    return -ENOTCONN;
  if (rd)
    c->rd_shut = 1;
  if (wr) {
    mutex_lock(&c->tx_mx); // detras de lo que otro hilo este enviando
    unsigned long flags = spin_lock_irqsave(&c->rx_lock);
    int send = tcp_can_tx(c->state);
    uint32_t seq = send ? tcp_fin_locked(c) : 0;
    spin_unlock_irqrestore(&c->rx_lock, flags);
    if (send)
      (void)tcp_send_segment(c, TCP_FIN | TCP_ACK, seq, c->rcv_nxt);
    mutex_unlock(&c->tx_mx);
  }
  wake_up_all(&c->rx_wq);
  return 0;
}

void tcp_close(tcp_conn_t *c) {
  if (!c)
    return;
  // Como Linux: close() no tira lo que aun no ha acusado el otro lado. La
  // conexion queda huerfana en la tabla y el temporizador reenvia lo pendiente
  // y el FIN. Antes se liberaba en el acto y un paquete perdido dejaba la
  // respuesta a medias (http.server escribe y cierra).
  unsigned long flags = spin_lock_irqsave(&c->rx_lock);
  int st = c->state;
  // Tras shutdown(SHUT_WR) el FIN ya ha salido: solo queda terminar sin dueño.
  int closing = c->fin_sent && tcp_state_synced(st);
  if (!tcp_can_tx(st) && !closing) {
    spin_unlock_irqrestore(&c->rx_lock, flags);
    tcp_conn_free(c);
    return;
  }
  uint32_t fin_seq = 0;
  c->close_tick = sched_get_ticks();
  if (!closing) {
    fin_seq = tcp_fin_locked(c);
    c->orphan_tick = c->close_tick;
  } else if (st == TCP_STATE_FIN_WAIT_2) {
    c->orphan_tick = c->close_tick;
  }
  skb_t *p = c->rx_head;
  c->rx_head = c->rx_tail = NULL;
  c->rx_count = 0;
  spin_unlock_irqrestore(&c->rx_lock, flags);
  while (p) {
    skb_t *n = p->next;
    skb_free(p);
    p = n;
  }
  if (!closing)
    (void)tcp_send_segment(c, TCP_FIN | TCP_ACK, fin_seq, c->rcv_nxt);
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
      (void)tcp_send_segment(c, TCP_SYN, c->snd_isn, 0);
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
    (void)tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt);
  }

  unsigned long rf = spin_lock_irqsave(&c->rx_lock);
  // Ventana a cero y alguien esperando para enviar: el aviso de sitio pudo perderse, asi
  // que se pregunta (RFC 1122, 4.2.2.17).
  if (c->tx_blocked && c->peer_window == 0 && c->snd_una == c->snd_nxt) {
    int go = 0;
    if (!c->probe_ms) {
      c->probe_ms = TCP_RTO_MIN_MS;
      c->probe_tick = now;
    } else if (tcp_since(now, c->probe_tick) >= c->probe_ms) {
      go = 1;
      c->probe_tick = now;
      c->probe_ms = c->probe_ms * 2 > TCP_RTO_MAX_MS ? (uint32_t)TCP_RTO_MAX_MS
                                                     : c->probe_ms * 2;
    }
    spin_unlock_irqrestore(&c->rx_lock, rf);
    if (go)
      (void)tcp_send_segment(c, TCP_ACK, c->snd_una - 1, c->rcv_nxt);
    return;
  }
  c->probe_ms = 0;
  // Lo que esperaba a ver si solo venia desordenado.
  if (c->sacked_out && !c->lost_out)
    tcp_detect_lost(c);
  // Sonda de cola (RFC 8985): si se pierde lo ultimo de una rafaga nadie manda ACK
  // duplicados. Se repite el ultimo segmento en vez de esperar el RTO.
  skb_t *tail = c->rtx_tail;
  if (tail && c->sack_ok && c->rtx_count > 1 && !c->tlp_out && !c->in_recovery &&
      !c->lost_out && !(tail->flags & SKB_F_SACKED) &&
      ktime_ns() > tail->tx_ns + (c->srtt_ms * 2ULL + 10) * 1000000ULL) {
    c->tlp_out = 1;
    tail->flags |= SKB_F_LOST;
    c->lost_out += (uint32_t)skb_len(tail);
    spin_unlock_irqrestore(&c->rx_lock, rf);
    tcp_recover(c);
    return;
  }
  if (c->lost_out && tcp_pipe(c) < c->cwnd) {
    spin_unlock_irqrestore(&c->rx_lock, rf);
    tcp_recover(c);
    return;
  }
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
    uint32_t m = tcp_send_mss(c);
    if (c->in_recovery != TCP_REC_RTO) {
      uint32_t fl = c->snd_nxt - c->snd_una;
      c->ssthresh = fl / 2 < 2u * m ? 2u * m : fl / 2;
      c->in_recovery = TCP_REC_RTO;
    }
    c->cwnd = m;
    c->recover_seq = c->snd_nxt;
    c->dup_ack_count = 0;
    c->tlp_out = 0;
    // Lo no recibido se da por perdido. Si la cabeza constaba como recibida y no la
    // acusa, el otro lado la ha tirado: lo que dijo no vale.
    int renege = (c->rtx_head->flags & SKB_F_SACKED) != 0;
    if (renege)
      c->sacked_out = 0;
    for (skb_t *v = c->rtx_head; v; v = v->next) {
      if (renege)
        v->flags &= (uint8_t)~SKB_F_SACKED;
      v->flags &= (uint8_t)~SKB_F_RETX;
      tcp_mark_lost(c, v);
    }
    // RTO backoff exponencial.
    c->rto_ms = rto * 2 > TCP_RTO_MAX_MS ? TCP_RTO_MAX_MS : rto * 2;
    uint32_t seq = c->rtx_head->tcp_seq;
    spin_unlock_irqrestore(&c->rx_lock, rf);
    tcp_recover(c);
    LOG_WARN("[TCP] RTX %u->%u seq=%u intento=%d", c->local_port,
             c->remote_port, seq, cons);
  } else {
    int fin = c->fin_sent && (c->state == TCP_STATE_FIN_WAIT_1 ||
                            c->state == TCP_STATE_CLOSING ||
                            c->state == TCP_STATE_LAST_ACK);
    uint32_t seq = fin ? c->snd_nxt - 1 : c->snd_nxt;
    if (fin)
      c->rto_ms = rto * 2 > TCP_RTO_MAX_MS ? TCP_RTO_MAX_MS : rto * 2;
    spin_unlock_irqrestore(&c->rx_lock, rf);
    (void)tcp_send_segment(c, fin ? TCP_FIN | TCP_ACK : TCP_ACK, seq,
                           c->rcv_nxt);
  }

  // Sin sitio en el otro lado no es que no conteste.
  if (cons >= TCP_RETRIES_MAX && c->peer_window) {
    LOG_ERR("[TCP] conn %u->%u abort tras %d reintentos", c->local_port,
            c->remote_port, cons);
    rf = spin_lock_irqsave(&c->rx_lock);
    c->state = TCP_STATE_CLOSED;
    c->peer_closed = 1;
    c->so_error = ETIMEDOUT;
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