// kernel/net/filter.c — cortafuegos con estado (Plan_Seguridad S6).
//
// Flujo:
//   ip_input  -> fw_filter_in  (cadena IN,  tras validar la cabecera)
//   ip_output -> fw_filter_out (cadena OUT, tras elegir la ruta)
// El trafico por loopback (o de la maquina hacia si misma) nunca se filtra.
//
// Cada paquete se clasifica con la tabla de conexiones:
//   NEW         primer paquete (TCP: SYN sin ACK) o sin respuesta aun
//   ESTABLISHED ya se vio trafico en sentido contrario
//   RELATED     error ICMP que corresponde a una conexion conocida
//   INVALID     TCP sin SYN y sin conexion, ICMP de error huerfano, truncado
// Solo los paquetes ACEPTADOS crean o refrescan conexiones, de modo que un
// atacante no puede llenar la tabla con trafico que las reglas descartan.

#include "filter.h"
#include "../cmdline.h"
#include "../heap.h"
#include "../klog.h"
#include "../process.h"
#include "../sched.h"
#include "../string.h"
#include "../uaccess.h"
#include "ip.h"
#include "loopback.h"

static inline uint16_t rd16be(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static inline uint32_t rd32be(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

#define FW_MAX_RULES 128
#define CT_BUCKETS 512
#define CT_WAYS 4
#define CT_MAX (CT_BUCKETS * CT_WAYS)

#define T_TCP_SYN_MS 30000ull
#define T_TCP_EST_MS 7200000ull
#define T_TCP_FIN_MS 60000ull
#define T_UDP_MS 30000ull
#define T_UDP_STREAM_MS 180000ull
#define T_ICMP_MS 30000ull

typedef struct {
  uint8_t used;
  uint8_t chain;
  uint8_t action;
  uint8_t proto; // 0 = cualquiera
  uint8_t states;
  uint8_t log;
  uint16_t sp_lo, sp_hi, dp_lo, dp_hi; // 0..65535 = cualquiera
  uint32_t sip, smask, dip, dmask;
  char iface[8];
  uint64_t pkts, bytes;
} fw_rule_t;

typedef struct {
  uint8_t used;
  uint8_t proto;
  uint8_t reply_seen;
  uint8_t closing;
  uint32_t a_ip, b_ip; // a -> b es el sentido original
  uint16_t a_port, b_port;
  uint64_t expire;
  uint64_t pkts, bytes;
} ct_t;

static spinlock_t g_lock;
static int g_enabled = 1;
static int g_policy[2] = {FW_ACCEPT, FW_ACCEPT};
static fw_rule_t g_rules[FW_MAX_RULES];
static ct_t *g_ct;
static uint32_t g_ct_count;
static uint64_t g_drop_pkts[2], g_accept_pkts[2];
static uint32_t g_log_budget;
static uint64_t g_log_tick;

// ---------------------------------------------------------------------------
// Paquete -> tupla
// ---------------------------------------------------------------------------
typedef struct {
  uint8_t proto;
  uint8_t tcp_flags;
  uint8_t icmp_type;
  uint8_t valid;
  uint32_t src, dst;
  uint16_t sport, dport;
} pkt_t;

#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_ACK 0x10

static void pkt_parse(pkt_t *p, uint32_t src, uint32_t dst, uint8_t proto,
                      const uint8_t *l4, size_t n) {
  memset(p, 0, sizeof(*p));
  p->proto = proto;
  p->src = src;
  p->dst = dst;
  p->valid = 1;
  if (proto == IP_PROTO_TCP) {
    if (n < 20) {
      p->valid = 0;
      return;
    }
    p->sport = rd16be(l4);
    p->dport = rd16be(l4 + 2);
    p->tcp_flags = l4[13];
  } else if (proto == IP_PROTO_UDP) {
    if (n < 8) {
      p->valid = 0;
      return;
    }
    p->sport = rd16be(l4);
    p->dport = rd16be(l4 + 2);
  } else if (proto == IP_PROTO_ICMP) {
    if (n < 8) {
      p->valid = 0;
      return;
    }
    p->icmp_type = l4[0];
    if (l4[0] == 8 || l4[0] == 0) // echo: el identificador hace de puerto
      p->sport = p->dport = rd16be(l4 + 4);
  }
}

static int icmp_is_error(uint8_t t) {
  return t == 3 || t == 4 || t == 5 || t == 11 || t == 12;
}

// ---------------------------------------------------------------------------
// Tabla de conexiones
// ---------------------------------------------------------------------------
static uint32_t ct_hash(uint8_t proto, uint32_t a, uint32_t b, uint16_t pa,
                        uint16_t pb) {
  // Simetrica: la misma conexion cae en el mismo cubo en ambos sentidos.
  uint32_t h = (a ^ b) * 2654435761u;
  h ^= ((uint32_t)(pa ^ pb) + proto) * 40503u;
  h ^= h >> 15;
  return h % CT_BUCKETS;
}

// Busca la conexion; *reply = 1 si el paquete va en sentido de respuesta.
static ct_t *ct_find(uint8_t proto, uint32_t s, uint32_t d, uint16_t sp,
                     uint16_t dp, uint64_t now, int *reply) {
  ct_t *b = &g_ct[ct_hash(proto, s, d, sp, dp) * CT_WAYS];
  for (int i = 0; i < CT_WAYS; i++) {
    ct_t *c = &b[i];
    if (!c->used || c->proto != proto)
      continue;
    if (c->expire <= now) {
      c->used = 0;
      g_ct_count--;
      continue;
    }
    if (c->a_ip == s && c->b_ip == d && c->a_port == sp && c->b_port == dp) {
      *reply = 0;
      return c;
    }
    if (c->a_ip == d && c->b_ip == s && c->a_port == dp && c->b_port == sp) {
      *reply = 1;
      return c;
    }
  }
  return NULL;
}

static ct_t *ct_create(const pkt_t *p, uint64_t now) {
  ct_t *b = &g_ct[ct_hash(p->proto, p->src, p->dst, p->sport, p->dport) *
                  CT_WAYS];
  ct_t *victim = NULL;
  for (int i = 0; i < CT_WAYS; i++) {
    ct_t *c = &b[i];
    if (!c->used || c->expire <= now) {
      victim = c;
      break;
    }
    // Sin hueco: sacrificar la conexion no establecida mas antigua.
    if (!c->reply_seen && (!victim || c->expire < victim->expire))
      victim = c;
  }
  if (!victim)
    return NULL; // cubo lleno de conexiones establecidas: el paquete NEW no se rastrea
  if (!victim->used)
    g_ct_count++;
  memset(victim, 0, sizeof(*victim));
  victim->used = 1;
  victim->proto = p->proto;
  victim->a_ip = p->src;
  victim->b_ip = p->dst;
  victim->a_port = p->sport;
  victim->b_port = p->dport;
  return victim;
}

static uint64_t ct_timeout(const ct_t *c) {
  if (c->proto == IP_PROTO_TCP) {
    if (c->closing)
      return T_TCP_FIN_MS;
    return c->reply_seen ? T_TCP_EST_MS : T_TCP_SYN_MS;
  }
  if (c->proto == IP_PROTO_UDP)
    return c->reply_seen ? T_UDP_STREAM_MS : T_UDP_MS;
  return T_ICMP_MS;
}

// ---------------------------------------------------------------------------
// Reglas
// ---------------------------------------------------------------------------
static int rule_match(const fw_rule_t *r, const pkt_t *p, const netif_t *nif,
                      unsigned state) {
  if (r->proto && r->proto != p->proto)
    return 0;
  if ((p->src & r->smask) != (r->sip & r->smask))
    return 0;
  if ((p->dst & r->dmask) != (r->dip & r->dmask))
    return 0;
  if (r->states && !(r->states & state))
    return 0;
  if (r->iface[0] && (!nif || strcmp(r->iface, nif->name) != 0))
    return 0;
  if (p->proto == IP_PROTO_TCP || p->proto == IP_PROTO_UDP) {
    if (p->sport < r->sp_lo || p->sport > r->sp_hi)
      return 0;
    if (p->dport < r->dp_lo || p->dport > r->dp_hi)
      return 0;
  } else if (r->sp_lo != 0 || r->sp_hi != 0xFFFF || r->dp_lo != 0 ||
             r->dp_hi != 0xFFFF) {
    return 0; // regla con puertos: solo TCP/UDP
  }
  return 1;
}

static void fw_log(int chain, const char *what, const pkt_t *p,
                   const netif_t *nif) {
  uint64_t now = sched_get_ticks();
  if (now - g_log_tick >= 1000) {
    g_log_tick = now;
    g_log_budget = 5;
  }
  if (g_log_budget == 0)
    return;
  g_log_budget--;
  LOG_INFO("[FW] %s %s if=%s proto=%u %u.%u.%u.%u:%u > %u.%u.%u.%u:%u", what,
           chain == FW_IN ? "IN" : "OUT", nif ? nif->name : "?", p->proto,
           p->src >> 24, (p->src >> 16) & 255, (p->src >> 8) & 255,
           p->src & 255, p->sport, p->dst >> 24, (p->dst >> 16) & 255,
           (p->dst >> 8) & 255, p->dst & 255, p->dport);
}

static int fw_decide(int chain, const netif_t *nif, uint32_t src, uint32_t dst,
                     uint8_t proto, const uint8_t *l4, size_t l4_len,
                     size_t bytes) {
  if (!g_enabled || !g_ct)
    return 0;
  // Trafico local: nunca se filtra.
  if (src == dst || (dst >> 24) == 127 || (src >> 24) == 127 ||
      (nif && nif->is_loopback))
    return 0;

  pkt_t p;
  pkt_parse(&p, src, dst, proto, l4, l4_len);

  uint64_t now = sched_get_ticks();
  unsigned long fl;
  fl = spin_lock_irqsave(&g_lock);

  // 1) Clasificar.
  unsigned state = FW_ST_NEW;
  ct_t *c = NULL;
  int reply = 0;
  int trackable = 1;
  if (!p.valid) {
    state = FW_ST_INVALID;
    trackable = 0;
  } else if (proto == IP_PROTO_ICMP && icmp_is_error(p.icmp_type)) {
    trackable = 0;
    state = FW_ST_INVALID;
    // El cuerpo lleva la cabecera IP + 8 bytes del paquete que dio el error.
    if (l4_len >= 8 + 20 + 8 && (l4[8] >> 4) == 4) {
      const uint8_t *e = l4 + 8;
      size_t eh = (size_t)(e[0] & 0x0F) * 4;
      if (eh >= 20 && l4_len >= 8 + eh + 4) {
        uint8_t ep = e[9];
        uint32_t es = rd32be(e + 12), ed = rd32be(e + 16);
        uint16_t esp = 0, edp = 0;
        if (ep == IP_PROTO_TCP || ep == IP_PROTO_UDP) {
          esp = rd16be(e + eh);
          edp = rd16be(e + eh + 2);
        } else if (ep == IP_PROTO_ICMP && l4_len >= 8 + eh + 8) {
          esp = edp = rd16be(e + eh + 4);
        }
        int r2;
        if (ct_find(ep, es, ed, esp, edp, now, &r2))
          state = FW_ST_RELATED;
      }
    }
  } else if (proto == IP_PROTO_TCP || proto == IP_PROTO_UDP ||
             (proto == IP_PROTO_ICMP &&
              (p.icmp_type == 8 || p.icmp_type == 0))) {
    c = ct_find(proto, src, dst, p.sport, p.dport, now, &reply);
    if (c) {
      state = (reply || c->reply_seen) ? FW_ST_ESTABLISHED : FW_ST_NEW;
      if (!reply && proto == IP_PROTO_ICMP)
        state = c->reply_seen ? FW_ST_ESTABLISHED : FW_ST_NEW;
    } else if (proto == IP_PROTO_TCP &&
               ((p.tcp_flags & (TCP_SYN | TCP_ACK)) != TCP_SYN)) {
      state = FW_ST_INVALID; // segmento sin conexion que no abre una
      trackable = 0;
    }
  } else {
    trackable = 0; // otros protocolos/tipos ICMP: sin estado
  }

  // 2) Reglas en orden.
  int verdict = g_policy[chain];
  fw_rule_t *hit = NULL;
  for (int i = 0; i < FW_MAX_RULES; i++) {
    fw_rule_t *r = &g_rules[i];
    if (!r->used || r->chain != chain)
      continue;
    if (rule_match(r, &p, nif, state)) {
      hit = r;
      verdict = r->action;
      break;
    }
  }

  // 3) Efectos.
  if (hit) {
    hit->pkts++;
    hit->bytes += bytes;
  }
  if (verdict == FW_ACCEPT) {
    g_accept_pkts[chain]++;
    if (trackable) {
      if (!c && state == FW_ST_NEW)
        c = ct_create(&p, now), reply = 0;
      if (c) {
        if (reply)
          c->reply_seen = 1;
        if (proto == IP_PROTO_TCP && (p.tcp_flags & (TCP_FIN | TCP_RST)))
          c->closing = 1;
        c->pkts++;
        c->bytes += bytes;
        c->expire = now + ct_timeout(c);
      }
    }
  } else {
    g_drop_pkts[chain]++;
  }
  int do_log = hit && hit->log;
  spin_unlock_irqrestore(&g_lock, fl);

  if (do_log)
    fw_log(chain, verdict == FW_ACCEPT ? "ACCEPT" : "DROP", &p, nif);
  return verdict == FW_ACCEPT ? 0 : -1;
}

int fw_filter_in(const netif_t *nif, const uint8_t *ip, size_t hdr_len,
                 size_t total_len) {
  if (!g_enabled)
    return 0;
  if (total_len < hdr_len)
    return 0;
  return fw_decide(FW_IN, nif, rd32be(ip + 12), rd32be(ip + 16), ip[9],
                   ip + hdr_len, total_len - hdr_len, total_len);
}

int fw_filter_out(const netif_t *nif, uint32_t src, uint32_t dst, uint8_t proto,
                  const uint8_t *l4, size_t l4_len) {
  if (!g_enabled)
    return 0;
  return fw_decide(FW_OUT, nif, src, dst, proto, l4, l4_len, l4_len + 20);
}

int fw_enabled(void) { return g_enabled; }

// ---------------------------------------------------------------------------
// Administracion
// ---------------------------------------------------------------------------
static void rule_defaults(fw_rule_t *r) {
  memset(r, 0, sizeof(*r));
  r->sp_hi = 0xFFFF;
  r->dp_hi = 0xFFFF;
}

static int parse_uint(const char *s, unsigned long max, unsigned long *out) {
  if (!*s)
    return -1;
  unsigned long v = 0;
  for (; *s; s++) {
    if (*s < '0' || *s > '9')
      return -1;
    v = v * 10 + (unsigned long)(*s - '0');
    if (v > max)
      return -1;
  }
  *out = v;
  return 0;
}

static int parse_ip(const char *s, uint32_t *ip, uint32_t *mask) {
  uint32_t v = 0;
  int parts = 0;
  const char *p = s;
  while (parts < 4) {
    unsigned long o;
    char tmp[4];
    int n = 0;
    while (*p >= '0' && *p <= '9' && n < 3)
      tmp[n++] = *p++;
    tmp[n] = 0;
    if (parse_uint(tmp, 255, &o) != 0)
      return -1;
    v = (v << 8) | (uint32_t)o;
    parts++;
    if (parts < 4) {
      if (*p != '.')
        return -1;
      p++;
    }
  }
  unsigned long bits = 32;
  if (*p == '/') {
    if (parse_uint(p + 1, 32, &bits) != 0)
      return -1;
  } else if (*p) {
    return -1;
  }
  *ip = v;
  *mask = bits == 0 ? 0 : (0xFFFFFFFFu << (32 - bits));
  return 0;
}

static int parse_ports(const char *s, uint16_t *lo, uint16_t *hi) {
  char a[8] = {0}, b[8] = {0};
  const char *dash = NULL;
  for (const char *p = s; *p; p++)
    if (*p == '-')
      dash = p;
  size_t la = dash ? (size_t)(dash - s) : strlen(s);
  if (la == 0 || la >= sizeof(a))
    return -1;
  memcpy(a, s, la);
  unsigned long x, y;
  if (parse_uint(a, 65535, &x) != 0)
    return -1;
  y = x;
  if (dash) {
    size_t lb = strlen(dash + 1);
    if (lb == 0 || lb >= sizeof(b))
      return -1;
    memcpy(b, dash + 1, lb);
    if (parse_uint(b, 65535, &y) != 0 || y < x)
      return -1;
  }
  *lo = (uint16_t)x;
  *hi = (uint16_t)y;
  return 0;
}

static int parse_states(const char *s, uint8_t *out) {
  uint8_t m = 0;
  char w[16];
  while (*s) {
    size_t n = 0;
    while (*s && *s != ',' && n < sizeof(w) - 1)
      w[n++] = *s++;
    w[n] = 0;
    if (*s == ',')
      s++;
    else if (*s)
      return -1;
    if (strcmp(w, "new") == 0)
      m |= FW_ST_NEW;
    else if (strcmp(w, "established") == 0)
      m |= FW_ST_ESTABLISHED;
    else if (strcmp(w, "related") == 0)
      m |= FW_ST_RELATED;
    else if (strcmp(w, "invalid") == 0)
      m |= FW_ST_INVALID;
    else
      return -1;
  }
  *out = m;
  return m ? 0 : -1;
}

static int parse_chain(const char *s) {
  if (strcmp(s, "in") == 0)
    return FW_IN;
  if (strcmp(s, "out") == 0)
    return FW_OUT;
  return -1;
}

// Rellena una regla a partir de tokens[first..n). Formato:
//   <accept|drop> [proto tcp|udp|icmp|N] [src ip[/n]] [dst ip[/n]]
//   [sport p[-q]] [dport p[-q]] [iface X] [state a,b] [log]
static int parse_rule(fw_rule_t *r, int chain, char **t, int n) {
  rule_defaults(r);
  r->used = 1;
  r->chain = (uint8_t)chain;
  int i = 0;
  if (i >= n)
    return -EINVAL;
  if (strcmp(t[i], "accept") == 0)
    r->action = FW_ACCEPT;
  else if (strcmp(t[i], "drop") == 0)
    r->action = FW_DROP;
  else
    return -EINVAL;
  i++;
  while (i < n) {
    const char *k = t[i];
    if (strcmp(k, "log") == 0) {
      r->log = 1;
      i++;
      continue;
    }
    if (i + 1 >= n)
      return -EINVAL;
    const char *v = t[i + 1];
    unsigned long u;
    if (strcmp(k, "proto") == 0) {
      if (strcmp(v, "tcp") == 0)
        r->proto = IP_PROTO_TCP;
      else if (strcmp(v, "udp") == 0)
        r->proto = IP_PROTO_UDP;
      else if (strcmp(v, "icmp") == 0)
        r->proto = IP_PROTO_ICMP;
      else if (parse_uint(v, 255, &u) == 0 && u != 0)
        r->proto = (uint8_t)u;
      else
        return -EINVAL;
    } else if (strcmp(k, "src") == 0) {
      if (parse_ip(v, &r->sip, &r->smask) != 0)
        return -EINVAL;
    } else if (strcmp(k, "dst") == 0) {
      if (parse_ip(v, &r->dip, &r->dmask) != 0)
        return -EINVAL;
    } else if (strcmp(k, "sport") == 0) {
      if (parse_ports(v, &r->sp_lo, &r->sp_hi) != 0)
        return -EINVAL;
    } else if (strcmp(k, "dport") == 0) {
      if (parse_ports(v, &r->dp_lo, &r->dp_hi) != 0)
        return -EINVAL;
    } else if (strcmp(k, "iface") == 0) {
      if (strlen(v) >= sizeof(r->iface))
        return -EINVAL;
      strcpy(r->iface, v);
    } else if (strcmp(k, "state") == 0) {
      if (parse_states(v, &r->states) != 0)
        return -EINVAL;
    } else {
      return -EINVAL;
    }
    i += 2;
  }
  // Puertos sin protocolo implicito -> exige tcp/udp.
  if ((r->sp_lo != 0 || r->sp_hi != 0xFFFF || r->dp_lo != 0 ||
       r->dp_hi != 0xFFFF) &&
      r->proto != IP_PROTO_TCP && r->proto != IP_PROTO_UDP)
    return -EINVAL;
  return 0;
}

static int rule_count(int chain) {
  int n = 0;
  for (int i = 0; i < FW_MAX_RULES; i++)
    if (g_rules[i].used && g_rules[i].chain == chain)
      n++;
  return n;
}

// Posicion 1-based dentro de la cadena -> indice absoluto (-1 si no existe).
static int rule_index(int chain, int pos) {
  int n = 0;
  for (int i = 0; i < FW_MAX_RULES; i++)
    if (g_rules[i].used && g_rules[i].chain == chain && ++n == pos)
      return i;
  return -1;
}

// Inserta en la posicion pos (1-based, pos = count+1 -> al final). El orden
// absoluto de g_rules decide la prioridad, asi que desplazamos el resto.
static int rule_insert(int chain, int pos, const fw_rule_t *r) {
  int free_slot = -1;
  for (int i = 0; i < FW_MAX_RULES; i++)
    if (!g_rules[i].used) {
      free_slot = i;
      break;
    }
  if (free_slot < 0)
    return -ENOSPC;
  int cnt = rule_count(chain);
  if (pos < 1 || pos > cnt + 1)
    return -EINVAL;
  // Compactar: reconstruir el array con la regla en su sitio.
  static fw_rule_t tmp[FW_MAX_RULES];
  int o = 0;
  int placed = 0, seen = 0;
  for (int i = 0; i < FW_MAX_RULES; i++) {
    if (!g_rules[i].used)
      continue;
    if (!placed && g_rules[i].chain == chain && seen + 1 == pos) {
      tmp[o++] = *r;
      placed = 1;
    }
    if (g_rules[i].chain == chain)
      seen++;
    tmp[o++] = g_rules[i];
  }
  if (!placed)
    tmp[o++] = *r;
  memset(g_rules, 0, sizeof(g_rules));
  memcpy(g_rules, tmp, (size_t)o * sizeof(fw_rule_t));
  return 0;
}

static void ct_flush_locked(void) {
  if (g_ct)
    memset(g_ct, 0, sizeof(ct_t) * CT_MAX);
  g_ct_count = 0;
}

// Perfil por omision: se acepta todo salvo las conexiones NUEVAS de entrada a
// servicios que suelen ser peligrosos si quedan expuestos (telnet, SMB, RDP,
// VNC, bases de datos...). Las respuestas a tus propias conexiones siempre pasan.
static void add_default_locked(void) {
  static const char *R[] = {
      "accept state established,related",
      "drop state invalid",
      "drop proto tcp dport 21 state new",
      "drop proto tcp dport 23 state new",
      "drop proto tcp dport 111 state new",
      "drop proto tcp dport 135-139 state new",
      "drop proto tcp dport 445 state new",
      "drop proto tcp dport 512-514 state new",
      "drop proto tcp dport 1433 state new",
      "drop proto tcp dport 2049 state new",
      "drop proto tcp dport 3306 state new",
      "drop proto tcp dport 3389 state new",
      "drop proto tcp dport 5432 state new",
      "drop proto tcp dport 5900-5901 state new",
      "drop proto tcp dport 5985-5986 state new",
      "drop proto tcp dport 6379 state new",
      "drop proto tcp dport 9200 state new",
      "drop proto tcp dport 11211 state new",
      "drop proto tcp dport 27017 state new",
      "drop proto udp dport 69 state new",
      "drop proto udp dport 111 state new",
      "drop proto udp dport 137-138 state new",
      "drop proto udp dport 161 state new",
      "drop proto udp dport 2049 state new",
      "drop proto udp dport 11211 state new",
  };
  memset(g_rules, 0, sizeof(g_rules));
  for (unsigned i = 0; i < sizeof(R) / sizeof(R[0]); i++) {
    char line[96];
    char *t[12];
    int n = 0;
    strcpy(line, R[i]);
    for (char *p = line; *p;) {
      t[n++] = p;
      while (*p && *p != ' ')
        p++;
      if (*p)
        *p++ = 0;
    }
    fw_rule_t r;
    if (parse_rule(&r, FW_IN, t, n) == 0)
      rule_insert(FW_IN, rule_count(FW_IN) + 1, &r);
  }
  g_policy[FW_IN] = FW_ACCEPT;
  g_policy[FW_OUT] = FW_ACCEPT;
}

static int fw_line(char *line) {
  char *t[24];
  int n = 0;
  char *p = line;
  while (*p && n < 24) {
    while (*p == ' ' || *p == '\t')
      p++;
    if (!*p || *p == '#')
      break;
    t[n++] = p;
    while (*p && *p != ' ' && *p != '\t')
      p++;
    if (*p)
      *p++ = 0;
  }
  if (n == 0)
    return 0;

  unsigned long fl;
  int rc = 0;
  fl = spin_lock_irqsave(&g_lock);
  if (strcmp(t[0], "enable") == 0) {
    g_enabled = 1;
  } else if (strcmp(t[0], "disable") == 0) {
    g_enabled = 0;
  } else if (strcmp(t[0], "default") == 0) {
    add_default_locked();
    ct_flush_locked();
  } else if (strcmp(t[0], "zero") == 0) {
    for (int i = 0; i < FW_MAX_RULES; i++)
      g_rules[i].pkts = g_rules[i].bytes = 0;
    g_drop_pkts[0] = g_drop_pkts[1] = g_accept_pkts[0] = g_accept_pkts[1] = 0;
  } else if (strcmp(t[0], "ct") == 0) {
    if (n == 2 && strcmp(t[1], "flush") == 0)
      ct_flush_locked();
    else
      rc = -EINVAL;
  } else if (strcmp(t[0], "flush") == 0) {
    if (n == 1) {
      memset(g_rules, 0, sizeof(g_rules));
    } else {
      int ch = parse_chain(t[1]);
      if (ch < 0 || n != 2) {
        rc = -EINVAL;
      } else {
        for (int i = 0; i < FW_MAX_RULES; i++)
          if (g_rules[i].used && g_rules[i].chain == ch)
            memset(&g_rules[i], 0, sizeof(g_rules[i]));
      }
    }
  } else if (strcmp(t[0], "policy") == 0) {
    int ch = n == 3 ? parse_chain(t[1]) : -1;
    if (ch < 0)
      rc = -EINVAL;
    else if (strcmp(t[2], "accept") == 0)
      g_policy[ch] = FW_ACCEPT;
    else if (strcmp(t[2], "drop") == 0)
      g_policy[ch] = FW_DROP;
    else
      rc = -EINVAL;
  } else if (strcmp(t[0], "add") == 0 || strcmp(t[0], "insert") == 0) {
    int ins = t[0][0] == 'i';
    int ch = n >= 3 ? parse_chain(t[1]) : -1;
    int first = 2;
    int pos = 0;
    unsigned long u;
    if (ch < 0) {
      rc = -EINVAL;
    } else {
      if (ins) {
        if (n < 4 || parse_uint(t[2], 1000, &u) != 0 || u == 0)
          rc = -EINVAL;
        else {
          pos = (int)u;
          first = 3;
        }
      }
      fw_rule_t r;
      if (rc == 0)
        rc = parse_rule(&r, ch, t + first, n - first);
      if (rc == 0) {
        if (!ins)
          pos = rule_count(ch) + 1;
        rc = rule_insert(ch, pos, &r);
      }
    }
  } else if (strcmp(t[0], "del") == 0) {
    int ch = n == 3 ? parse_chain(t[1]) : -1;
    unsigned long u;
    if (ch < 0 || parse_uint(t[2], 1000, &u) != 0) {
      rc = -EINVAL;
    } else {
      int idx = rule_index(ch, (int)u);
      if (idx < 0)
        rc = -ENOENT;
      else
        memset(&g_rules[idx], 0, sizeof(g_rules[idx]));
    }
  } else {
    rc = -EINVAL;
  }
  spin_unlock_irqrestore(&g_lock, fl);
  return rc;
}

int fw_command(const char *buf, size_t len) {
  if (!buf)
    return -EINVAL;
  if (!capable(CAP_NET_ADMIN))
    return -EPERM;
  char line[256];
  size_t i = 0;
  int result = 0;
  while (i < len) {
    size_t n = 0;
    while (i < len && buf[i] != '\n') {
      if (n < sizeof(line) - 1)
        line[n++] = buf[i];
      else
        return -EINVAL;
      i++;
    }
    i++;
    line[n] = 0;
    int rc = fw_line(line);
    if (rc != 0 && result == 0)
      result = rc;
  }
  return result;
}

void fw_reset(void) {
  unsigned long fl;
  fl = spin_lock_irqsave(&g_lock);
  memset(g_rules, 0, sizeof(g_rules));
  g_policy[0] = g_policy[1] = FW_ACCEPT;
  g_enabled = 1;
  g_drop_pkts[0] = g_drop_pkts[1] = g_accept_pkts[0] = g_accept_pkts[1] = 0;
  ct_flush_locked();
  spin_unlock_irqrestore(&g_lock, fl);
}

// ---------------------------------------------------------------------------
// Volcado (lo que se lee de /proc/net/firewall; es reinyectable con fw_command)
// ---------------------------------------------------------------------------
static size_t put_ip(char *b, size_t cap, size_t o, uint32_t ip) {
  return o + (size_t)snprintf(b + o, cap - o, "%u.%u.%u.%u", ip >> 24,
                              (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

char *fw_dump(size_t *len_out) {
  const size_t CAP = 49152;
  char *b = (char *)kmalloc(CAP);
  if (!b)
    return NULL;
  size_t o = 0;
  unsigned long fl;
  fl = spin_lock_irqsave(&g_lock);
  o += (size_t)snprintf(b + o, CAP - o, "%s\npolicy in %s\npolicy out %s\n",
                        g_enabled ? "enable" : "disable",
                        g_policy[FW_IN] == FW_DROP ? "drop" : "accept",
                        g_policy[FW_OUT] == FW_DROP ? "drop" : "accept");
  for (int i = 0; i < FW_MAX_RULES && o + 256 < CAP; i++) {
    const fw_rule_t *r = &g_rules[i];
    if (!r->used)
      continue;
    o += (size_t)snprintf(b + o, CAP - o, "add %s %s", r->chain ? "out" : "in",
                          r->action == FW_ACCEPT ? "accept" : "drop");
    if (r->proto) {
      const char *pn = r->proto == IP_PROTO_TCP    ? "tcp"
                       : r->proto == IP_PROTO_UDP  ? "udp"
                       : r->proto == IP_PROTO_ICMP ? "icmp"
                                                   : NULL;
      if (pn)
        o += (size_t)snprintf(b + o, CAP - o, " proto %s", pn);
      else
        o += (size_t)snprintf(b + o, CAP - o, " proto %u", r->proto);
    }
    if (r->smask) {
      o += (size_t)snprintf(b + o, CAP - o, " src ");
      o = put_ip(b, CAP, o, r->sip);
      int bits = 0;
      for (uint32_t m = r->smask; m; m <<= 1)
        bits++;
      o += (size_t)snprintf(b + o, CAP - o, "/%d", bits);
    }
    if (r->dmask) {
      o += (size_t)snprintf(b + o, CAP - o, " dst ");
      o = put_ip(b, CAP, o, r->dip);
      int bits = 0;
      for (uint32_t m = r->dmask; m; m <<= 1)
        bits++;
      o += (size_t)snprintf(b + o, CAP - o, "/%d", bits);
    }
    if (r->sp_lo != 0 || r->sp_hi != 0xFFFF) {
      if (r->sp_lo == r->sp_hi)
        o += (size_t)snprintf(b + o, CAP - o, " sport %u", r->sp_lo);
      else
        o += (size_t)snprintf(b + o, CAP - o, " sport %u-%u", r->sp_lo,
                              r->sp_hi);
    }
    if (r->dp_lo != 0 || r->dp_hi != 0xFFFF) {
      if (r->dp_lo == r->dp_hi)
        o += (size_t)snprintf(b + o, CAP - o, " dport %u", r->dp_lo);
      else
        o += (size_t)snprintf(b + o, CAP - o, " dport %u-%u", r->dp_lo,
                              r->dp_hi);
    }
    if (r->iface[0])
      o += (size_t)snprintf(b + o, CAP - o, " iface %s", r->iface);
    if (r->states) {
      o += (size_t)snprintf(b + o, CAP - o, " state ");
      int first = 1;
      static const struct { unsigned bit; const char *n; } S[] = {
          {FW_ST_NEW, "new"},
          {FW_ST_ESTABLISHED, "established"},
          {FW_ST_RELATED, "related"},
          {FW_ST_INVALID, "invalid"}};
      for (int k = 0; k < 4; k++)
        if (r->states & S[k].bit) {
          o += (size_t)snprintf(b + o, CAP - o, "%s%s", first ? "" : ",",
                                S[k].n);
          first = 0;
        }
    }
    if (r->log)
      o += (size_t)snprintf(b + o, CAP - o, " log");
    o += (size_t)snprintf(b + o, CAP - o, " # pkts=%lu bytes=%lu\n",
                          (unsigned long)r->pkts, (unsigned long)r->bytes);
  }
  o += (size_t)snprintf(b + o, CAP - o,
                        "# in: aceptados=%lu descartados=%lu  out: "
                        "aceptados=%lu descartados=%lu\n",
                        (unsigned long)g_accept_pkts[0],
                        (unsigned long)g_drop_pkts[0],
                        (unsigned long)g_accept_pkts[1],
                        (unsigned long)g_drop_pkts[1]);
  o += (size_t)snprintf(b + o, CAP - o, "# conntrack %u/%u\n",
                        (unsigned)g_ct_count, (unsigned)CT_MAX);
  uint64_t now = sched_get_ticks();
  int shown = 0;
  for (uint32_t i = 0; g_ct && i < CT_MAX && shown < 128 && o + 200 < CAP;
       i++) {
    const ct_t *c = &g_ct[i];
    if (!c->used || c->expire <= now)
      continue;
    shown++;
    o += (size_t)snprintf(b + o, CAP - o, "# ct %s ",
                          c->proto == IP_PROTO_TCP    ? "tcp"
                          : c->proto == IP_PROTO_UDP  ? "udp"
                          : c->proto == IP_PROTO_ICMP ? "icmp"
                                                      : "?");
    o = put_ip(b, CAP, o, c->a_ip);
    o += (size_t)snprintf(b + o, CAP - o, ":%u > ", c->a_port);
    o = put_ip(b, CAP, o, c->b_ip);
    o += (size_t)snprintf(b + o, CAP - o, ":%u %s ttl=%lu pkts=%lu bytes=%lu\n",
                          c->b_port, c->reply_seen ? "established" : "new",
                          (unsigned long)((c->expire - now) / 1000),
                          (unsigned long)c->pkts, (unsigned long)c->bytes);
  }
  spin_unlock_irqrestore(&g_lock, fl);
  if (o >= CAP)
    o = CAP - 1;
  b[o] = 0;
  *len_out = o;
  return b;
}

void fw_init(void) {
  spin_init(&g_lock);
  char v[8] = {0};
  if (cmdline_get("sec.fw", v, sizeof(v)) == 1 && v[0] == '0') {
    g_enabled = 0;
    LOG_INFO("[SEC] firewall: desactivado (sec.fw=0)");
    return;
  }
  g_ct = (ct_t *)kzalloc(sizeof(ct_t) * CT_MAX);
  if (!g_ct) {
    g_enabled = 0;
    LOG_WARN("[SEC] firewall: sin memoria para conntrack, desactivado");
    return;
  }
  LOG_INFO("[SEC] firewall: activo (%u conexiones max); politica ACCEPT hasta "
           "que aurora-fw cargue las reglas",
           (unsigned)CT_MAX);
}
