// kernel/net/filter_tests.c — pruebas del cortafuegos con estado (S6).
#include "../heap.h"
#include "../klog.h"
#include "../string.h"
#include "../test.h"
#include "filter.h"
#include "ip.h"
#include "netif.h"
#include <stdint.h>

#define ME 0x0A000001u
#define PEER 0x0A000002u
#define OTHER 0x0A000063u

#define FWC(s) fw_command((s), strlen(s))
static netif_t g_n;

static const char *find_str(const char *h, const char *n) {
  size_t ln = strlen(n);
  for (; *h; h++)
    if (strncmp(h, n, ln) == 0)
      return h;
  return NULL;
}

static void put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static void setup(void) {
  memset(&g_n, 0, sizeof(g_n));
  g_n.name[0] = 'e';
  g_n.name[1] = '0';
  fw_reset();
}

// Construye cabecera IP + transporte y llama al filtro de entrada.
static int in_pkt(uint32_t s, uint32_t d, uint8_t proto, const uint8_t *l4,
                  size_t n) {
  uint8_t b[128];
  memset(b, 0, sizeof(b));
  b[0] = 0x45;
  b[9] = proto;
  put32(b + 12, s);
  put32(b + 16, d);
  memcpy(b + 20, l4, n);
  return fw_filter_in(&g_n, b, 20, 20 + n);
}

static int out_pkt(uint32_t s, uint32_t d, uint8_t proto, const uint8_t *l4,
                   size_t n) {
  return fw_filter_out(&g_n, s, d, proto, l4, n);
}

static size_t tcp(uint8_t *b, uint16_t sp, uint16_t dp, uint8_t flags) {
  memset(b, 0, 20);
  b[0] = sp >> 8; b[1] = sp; b[2] = dp >> 8; b[3] = dp;
  b[12] = 0x50;
  b[13] = flags;
  return 20;
}
static size_t udp(uint8_t *b, uint16_t sp, uint16_t dp) {
  memset(b, 0, 8);
  b[0] = sp >> 8; b[1] = sp; b[2] = dp >> 8; b[3] = dp; b[5] = 8;
  return 8;
}
static size_t icmp_echo(uint8_t *b, uint8_t type, uint16_t id) {
  memset(b, 0, 8);
  b[0] = type;
  b[4] = id >> 8; b[5] = id;
  return 8;
}

static void test_fw_stateful(void) {
  setup();
  TEST_ASSERT_EQ(FWC("default"), 0);
  // Variante estricta para probar el estado: todo lo nuevo de entrada se bloquea,
  // salvo ping y DHCP.
  TEST_ASSERT_EQ(FWC("flush in\npolicy in drop\nadd in drop state invalid\n"
                     "add in accept state established,related\nadd in accept proto icmp\n"
                     "add in accept proto udp sport 67 dport 68"), 0);
  uint8_t p[64];
  size_t n;

  // Sin conexion: SYN entrante al puerto 22 -> descartado (politica DROP).
  n = tcp(p, 4000, 22, 0x02);
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_TCP, p, n) != 0, "syn entrante");
  // ACK suelto sin conexion: INVALID.
  n = tcp(p, 4000, 22, 0x10);
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_TCP, p, n) != 0, "ack huerfano");

  // Conexion saliente: SYN -> SYN/ACK -> datos.
  n = tcp(p, 40000, 80, 0x02);
  TEST_ASSERT_EQ(out_pkt(ME, PEER, IP_PROTO_TCP, p, n), 0);
  n = tcp(p, 80, 40000, 0x12);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);
  n = tcp(p, 80, 40000, 0x10);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);
  // Otro host con los mismos puertos no hereda la conexion.
  n = tcp(p, 80, 40000, 0x10);
  TEST_ASSERT(in_pkt(OTHER, ME, IP_PROTO_TCP, p, n) != 0, "otro host");

  // UDP: respuesta aceptada solo tras la consulta.
  n = udp(p, 5353, 53);
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_UDP, p, n) != 0, "udp sin consulta");
  n = udp(p, 33333, 53);
  TEST_ASSERT_EQ(out_pkt(ME, PEER, IP_PROTO_UDP, p, n), 0);
  n = udp(p, 53, 33333);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_UDP, p, n), 0);

  // DHCP (regla explicita) y ping entrante.
  n = udp(p, 67, 68);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_UDP, p, n), 0);
  n = icmp_echo(p, 8, 7);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_ICMP, p, n), 0);

  // Error ICMP: RELATED solo si corresponde a una conexion nuestra.
  uint8_t e[8 + 20 + 8];
  memset(e, 0, sizeof(e));
  e[0] = 3; e[1] = 3; // destino inalcanzable
  uint8_t *ih = e + 8;
  ih[0] = 0x45; ih[9] = IP_PROTO_UDP;
  put32(ih + 12, ME);
  put32(ih + 16, PEER);
  ih[20] = 33333 >> 8; ih[21] = 33333 & 255; ih[22] = 0; ih[23] = 53;
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_ICMP, e, sizeof(e)), 0);
  ih[21] = 1; // puerto que nunca abrimos
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_ICMP, e, sizeof(e)) != 0,
              "error icmp huerfano");

  // Trafico local nunca se filtra.
  n = tcp(p, 1, 2, 0x02);
  TEST_ASSERT_EQ(in_pkt(0x7F000001u, 0x7F000001u, IP_PROTO_TCP, p, n), 0);
  fw_reset();
}
REGISTER_TEST("net/fw: filtrado con estado (conntrack, RELATED, INVALID)",
              test_fw_stateful);

static void test_fw_rules(void) {
  setup();
  const char *c1 = "policy in drop\nadd in accept proto tcp dport 22 state new\n"
                   "add in accept proto tcp dport 8000-8010 src 10.0.0.0/24\n";
  TEST_ASSERT_EQ(fw_command(c1, strlen(c1)), 0);
  uint8_t p[32];
  size_t n = tcp(p, 5000, 22, 0x02);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);
  n = tcp(p, 5000, 23, 0x02);
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_TCP, p, n) != 0, "puerto 23");
  n = tcp(p, 5000, 8005, 0x02);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);
  TEST_ASSERT(in_pkt(0xC0A80101u, ME, IP_PROTO_TCP, p, n) != 0, "fuera de /24");

  // Insertar al principio una regla drop para el peer, y borrarla.
  const char *c2 = "insert in 1 drop src 10.0.0.2\n";
  TEST_ASSERT_EQ(fw_command(c2, strlen(c2)), 0);
  n = tcp(p, 5000, 22, 0x02);
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_TCP, p, n) != 0, "regla 1 drop");
  TEST_ASSERT_EQ(FWC("del in 1"), 0);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);

  // Errores de sintaxis.
  TEST_ASSERT(FWC("add in accept proto icmp dport 5") != 0, "icmp+puerto");
  TEST_ASSERT(FWC("add in maybe") != 0, "accion");
  TEST_ASSERT(FWC("del in 99") != 0, "del fuera de rango");
  TEST_ASSERT(FWC("add in accept src 1.2.3") != 0, "ip corta");

  // El volcado se puede volver a cargar.
  size_t dl = 0;
  char *d = fw_dump(&dl);
  TEST_ASSERT(d != NULL, "dump");
  if (d) {
    TEST_ASSERT(find_str(d, "add in accept proto tcp dport 22 state new") != NULL,
                "dump regla 22");
    fw_reset();
    TEST_ASSERT_EQ(fw_command(d, dl), 0);
    n = tcp(p, 5000, 23, 0x02);
    TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_TCP, p, n) != 0, "tras restaurar");
    n = tcp(p, 5000, 22, 0x02);
    TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);
    kfree(d);
  }

  // disable abre todo.
  TEST_ASSERT_EQ(FWC("disable"), 0);
  n = tcp(p, 5000, 23, 0x02);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);
  fw_reset();
}
REGISTER_TEST("net/fw: reglas, insertar/borrar, volcado reinyectable",
              test_fw_rules);

static void test_fw_default_profile(void) {
  setup();
  TEST_ASSERT_EQ(FWC("default"), 0);
  uint8_t p[32];
  size_t n = tcp(p, 5000, 8080, 0x02); // puerto cualquiera: pasa
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);
  n = tcp(p, 5000, 22, 0x02);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);
  n = tcp(p, 5000, 445, 0x02); // SMB entrante: bloqueado
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_TCP, p, n) != 0, "smb");
  n = tcp(p, 5000, 3389, 0x02);
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_TCP, p, n) != 0, "rdp");
  n = tcp(p, 5000, 138, 0x02); // dentro del rango 135-139
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_TCP, p, n) != 0, "netbios");
  n = udp(p, 5000, 161);
  TEST_ASSERT(in_pkt(PEER, ME, IP_PROTO_UDP, p, n) != 0, "snmp");
  n = udp(p, 5000, 5353);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_UDP, p, n), 0);
  // Nuestra conexion saliente a un servicio "critico" funciona (la respuesta es ESTABLISHED).
  n = tcp(p, 40001, 445, 0x02);
  TEST_ASSERT_EQ(out_pkt(ME, PEER, IP_PROTO_TCP, p, n), 0);
  n = tcp(p, 445, 40001, 0x12);
  TEST_ASSERT_EQ(in_pkt(PEER, ME, IP_PROTO_TCP, p, n), 0);
  fw_reset();
}
REGISTER_TEST("net/fw: perfil por omision permite todo salvo puertos criticos",
              test_fw_default_profile);
