// aurora-bt: cliente HCI sobre /dev/hciN (Plan_Bluetooth.md B2).
//   aurora-bt [-d /dev/hci0] info          inicializa el controlador y muestra version, direccion y nombre
//   aurora-bt [-d /dev/hci0] scan [seg]    busca dispositivos BR/EDR (inquiry) y LE; seg por omision 8
//   aurora-bt [-d /dev/hci0] daemon        servicio: espera /dev/hci0, reconecta los dispositivos emparejados
//                                          (los llama y acepta sus llamadas) y reenvia sus informes
//   aurora-bt list                         dispositivos emparejados y cual esta conectado (lee /run/aurora-bt/state)
//   aurora-bt forget AA:BB:CC:DD:EE:FF     olvida un dispositivo emparejado (borra su clave)
//   aurora-bt [-d /dev/hci0] connect AA:BB:CC:DD:EE:FF [pin]
//                                          empareja (SSP "just works" o PIN, 0000 por omision), abre los
//                                          canales L2CAP de HID y reenvia teclado/raton a /dev/hidinject
// Las tramas son H4: un byte de tipo + trama HCI, una por read()/write().
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>

#define H4_CMD 1
#define H4_EVT 4

#define OP(ogf, ocf) ((uint16_t)(((ogf) << 10) | (ocf)))
#define OP_RESET OP(3, 0x03)
#define OP_SET_EVENT_MASK OP(3, 0x01)
#define OP_READ_LOCAL_NAME OP(3, 0x14)
#define OP_WRITE_SCAN_ENABLE OP(3, 0x1a)
#define OP_WRITE_INQUIRY_MODE OP(3, 0x45)
#define OP_READ_LOCAL_VERSION OP(4, 0x01)
#define OP_READ_BD_ADDR OP(4, 0x09)
#define OP_INQUIRY OP(1, 0x01)
#define OP_LE_SET_SCAN_PARAM OP(8, 0x0b)
#define OP_LE_SET_SCAN_ENABLE OP(8, 0x0c)

#define PAUSE_FILE "/run/aurora-bt/pause"
static int fd = -1;
static void unpause(void) { unlink(PAUSE_FILE); }

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

static int send_cmd(uint16_t op, const void *p, int n) {
  uint8_t b[260];
  b[0] = H4_CMD;
  b[1] = op & 0xff;
  b[2] = op >> 8;
  b[3] = n;
  if (n)
    memcpy(b + 4, p, n);
  return write(fd, b, 4 + n) == 4 + n ? 0 : -1;
}

// Lee una trama; devuelve su longitud (sin el byte de tipo) o <0 / 0 si vence el plazo.
static int read_evt(uint8_t *buf, int cap, int ms) {
  struct pollfd pf = { fd, POLLIN, 0 };
  uint8_t tmp[300];
  if (poll(&pf, 1, ms) <= 0)
    return 0;
  int n = read(fd, tmp, sizeof(tmp));
  if (n < 3 || tmp[0] != H4_EVT)
    return n < 0 ? n : 0;
  n -= 1;
  if (n > cap)
    n = cap;
  memcpy(buf, tmp + 1, n);
  return n;
}

// Lee una trama de cualquier tipo: *type = 4 evento / 2 ACL; devuelve su longitud.
static int read_frame(uint8_t *buf, int cap, int ms, int *type) {
  struct pollfd pf = { fd, POLLIN, 0 };
  uint8_t tmp[1100];
  if (poll(&pf, 1, ms) <= 0)
    return 0;
  int n = read(fd, tmp, sizeof(tmp));
  if (n < 2)
    return n < 0 ? n : 0;
  *type = tmp[0];
  n -= 1;
  if (n > cap)
    n = cap;
  memcpy(buf, tmp + 1, n);
  return n;
}

// Manda un comando y espera su Command Complete; copia los parametros de retorno.
static int cmd(uint16_t op, const void *p, int n, uint8_t *ret, int retcap) {
  if (send_cmd(op, p, n) < 0)
    return -1;
  double end = now() + 5;
  uint8_t e[260];
  while (now() < end) {
    int l = read_evt(e, sizeof(e), 200);
    if (l < 2)
      continue;
    if (e[0] == 0x0e && l >= 6 && (e[3] | e[4] << 8) == op) {
      int rl = l - 5;
      if (ret && rl > 0)
        memcpy(ret, e + 5, rl < retcap ? rl : retcap);
      return e[5] ? -(int)e[5] : 0;  // status HCI
    }
    if (e[0] == 0x0f && l >= 6 && (e[4] | e[5] << 8) == op && e[2])
      return -(int)e[2];
  }
  return -ETIMEDOUT;
}

static void baddr(char *s, const uint8_t *a) {
  sprintf(s, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
}

static const char *cls_name(const uint8_t *c) {
  switch ((c[1] & 0x1f)) {
  case 1: return "ordenador";
  case 2: return "telefono";
  case 4: return "audio/video";
  case 5:
    if ((c[0] & 0xc0) == 0x40) return "teclado";
    if ((c[0] & 0xc0) == 0x80) return "raton";
    return "periferico HID";
  case 6: return "imagen";
  default: return "otro";
  }
}

static int init_ctrl(int verbose) {
  uint8_t r[260];
  int st = cmd(OP_RESET, NULL, 0, r, sizeof(r));
  if (st) { fprintf(stderr, "aurora-bt: reset falla (%d)\n", st); return -1; }
  uint8_t mask[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f };
  cmd(OP_SET_EVENT_MASK, mask, 8, r, sizeof(r));
  uint8_t mode = 1;  // inquiry con RSSI
  cmd(OP_WRITE_INQUIRY_MODE, &mode, 1, r, sizeof(r));
  if (verbose) {
    char a[20];
    memset(r, 0, sizeof(r));
    if (cmd(OP_READ_LOCAL_VERSION, NULL, 0, r, sizeof(r)) == 0)
      printf("HCI version %u, revision 0x%04x, LMP %u, fabricante 0x%04x\n", r[1],
             r[2] | r[3] << 8, r[4], r[5] | r[6] << 8);
    memset(r, 0, sizeof(r));
    if (cmd(OP_READ_BD_ADDR, NULL, 0, r, sizeof(r)) == 0) {
      baddr(a, r + 1);
      printf("Direccion %s\n", a);
    }
    memset(r, 0, sizeof(r));
    if (cmd(OP_READ_LOCAL_NAME, NULL, 0, r, sizeof(r)) == 0)
      printf("Nombre \"%.60s\"\n", (char *)(r + 1));
  }
  return 0;
}

struct found { char addr[20]; char kind[16]; int rssi; char name[40]; };

static int add(struct found *f, int n, int max, const char *addr, const char *kind, int rssi,
               const char *name) {
  for (int i = 0; i < n; i++)
    if (!strcmp(f[i].addr, addr)) {
      f[i].rssi = rssi;
      if (name && *name) snprintf(f[i].name, sizeof(f[i].name), "%s", name);
      return n;
    }
  if (n == max) return n;
  snprintf(f[n].addr, sizeof(f[n].addr), "%s", addr);
  snprintf(f[n].kind, sizeof(f[n].kind), "%s", kind);
  f[n].rssi = rssi;
  snprintf(f[n].name, sizeof(f[n].name), "%s", name ? name : "");
  return n + 1;
}

static int scan(struct found *f, int max, int secs) {
  int n = 0;
  uint8_t r[260];
  uint8_t inq[5] = { 0x33, 0x8b, 0x9e, (uint8_t)(secs * 100 / 128 > 48 ? 48 : secs * 100 / 128 + 1), 0 };
  uint8_t sp[7] = { 1, 0x10, 0, 0x10, 0, 0, 0 };  // activo, 10 ms
  cmd(OP_LE_SET_SCAN_PARAM, sp, 7, r, sizeof(r));
  uint8_t on[2] = { 1, 0 };
  cmd(OP_LE_SET_SCAN_ENABLE, on, 2, r, sizeof(r));
  if (send_cmd(OP_INQUIRY, inq, 5) < 0)
    return 0;
  double end = now() + secs + 2;
  int done = 0;
  uint8_t e[260];
  while (now() < end && !done) {
    int l = read_evt(e, sizeof(e), 300);
    if (l < 2) continue;
    char a[20];
    switch (e[0]) {
    case 0x01: done = 1; break;  // Inquiry Complete
    case 0x22: {                 // Inquiry Result with RSSI
      int c = e[2];
      for (int i = 0; i < c && 3 + (i + 1) * 14 <= l; i++) {
        const uint8_t *p = e + 3 + i * 14;
        baddr(a, p);
        n = add(f, n, max, a, cls_name(p + 8), (int8_t)p[13], NULL);
      }
      break;
    }
    case 0x02: {  // Inquiry Result sin RSSI
      int c = e[2];
      for (int i = 0; i < c && 3 + (i + 1) * 14 <= l; i++) {
        const uint8_t *p = e + 3 + i * 14;
        baddr(a, p);
        n = add(f, n, max, a, cls_name(p + 9), 0, NULL);
      }
      break;
    }
    case 0x3e:  // LE Meta: advertising report
      if (l >= 12 && e[2] == 0x02) {
        const uint8_t *p = e + 4;  // evt_type, addr_type, addr[6], len, data
        int dl = p[8];
        char nm[40] = "";
        for (int o = 0; o + 1 < dl && o + 9 + 1 < l;) {
          int fl = p[9 + o];
          if (!fl) break;
          if ((p[10 + o] == 0x09 || p[10 + o] == 0x08) && fl > 1) {
            int k = fl - 1 > 39 ? 39 : fl - 1;
            memcpy(nm, p + 11 + o, k);
            nm[k] = 0;
          }
          o += fl + 1;
        }
        baddr(a, p + 2);
        n = add(f, n, max, a, "LE", (int8_t)p[9 + dl], nm);
      }
      break;
    }
  }
  uint8_t off[2] = { 0, 0 };
  cmd(OP_LE_SET_SCAN_ENABLE, off, 2, r, sizeof(r));
  return n;
}

static void show(const struct found *f, int n, FILE *o) {
  for (int i = 0; i < n; i++)
    fprintf(o, "%s  %-12s  %4d dBm  %s\n", f[i].addr, f[i].kind, f[i].rssi, f[i].name);
}


// ------------------------------------------------------------------ conexion + HID
static int hidfd = -1;
static int once;
static uint8_t peer[6];
static uint16_t acl_handle;

// Claves de enlace: /data/aurora-bt/keys si /data es escribible (persiste), si no /run/aurora-bt/keys.
static const char *keyfile(int i) {
  if (i == 0) {
    mkdir("/data/aurora-bt", 0700);
    return "/data/aurora-bt/keys";
  }
  mkdir("/run", 0755);
  mkdir("/run/aurora-bt", 0700);
  return "/run/aurora-bt/keys";
}

static int key_load(const char *addr, uint8_t key[16]) {
  char a[32], h[40];
  int ok = 0;
  for (int k = 0; k < 2 && !ok; k++) {
    FILE *f = fopen(keyfile(k), "r");
    if (!f) continue;
    while (fscanf(f, "%31s %39s", a, h) == 2)
      if (!strcmp(a, addr) && strlen(h) == 32) {
        for (int i = 0; i < 16; i++) { unsigned v; sscanf(h + 2 * i, "%2x", &v); key[i] = v; }
        ok = 1;
      }
    fclose(f);
  }
  return ok;
}

static void key_store(const char *addr, const uint8_t key[16]) {
  for (int k = 0; k < 2; k++) {
    FILE *f = fopen(keyfile(k), "a");
    if (!f) continue;
    fprintf(f, "%s ", addr);
    for (int i = 0; i < 16; i++) fprintf(f, "%02x", key[i]);
    fprintf(f, "\n");
    if (fclose(f) == 0) return;
  }
  fprintf(stderr, "aviso: no se pudo guardar la clave de enlace\n");
}

static int parse_addr(const char *s, uint8_t *a) {
  unsigned v[6];
  if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[5], &v[4], &v[3], &v[2], &v[1], &v[0]) != 6) return -1;
  for (int i = 0; i < 6; i++) a[i] = v[i];
  return 0;
}

// /run/aurora-bt/state: "<direccion conectada o ->\n" para que Configuracion/barra lo lean.
// /run/aurora-bt/pair-status: ultima fase de un emparejado, para Configuracion.
static void pair_status(const char *msg) {
  FILE *o = fopen("/run/aurora-bt/pair-status", "w");
  if (!o) return;
  fprintf(o, "%s\n", msg);
  fclose(o);
}

static void write_state(const char *addr) {
  FILE *o = fopen("/run/aurora-bt/state.tmp", "w");
  if (!o) return;
  fprintf(o, "%s\n", addr && *addr ? addr : "-");
  fclose(o);
  rename("/run/aurora-bt/state.tmp", "/run/aurora-bt/state");
}

static void send_acl(uint16_t cid, const void *p, int n) {
  uint8_t b[1 + 4 + 4 + 1000];
  b[0] = 2;
  b[1] = acl_handle & 0xff;
  b[2] = (acl_handle >> 8) & 0x0f;  // PB=00 inicio, BC=00
  b[3] = (n + 4) & 0xff;
  b[4] = (n + 4) >> 8;
  b[5] = n & 0xff;
  b[6] = n >> 8;
  b[7] = cid & 0xff;
  b[8] = cid >> 8;
  memcpy(b + 9, p, n);
  if (write(fd, b, 9 + n) < 0) perror("acl");
}

static void sig(uint8_t code, uint8_t id, const void *p, int n) {
  uint8_t b[64];
  b[0] = code; b[1] = id; b[2] = n & 0xff; b[3] = n >> 8;
  memcpy(b + 4, p, n);
  send_acl(1, b, 4 + n);
}

struct chan { uint16_t local, remote; int cfg_in, cfg_out; };
static struct chan ctl = { 0x40, 0, 0, 0 }, intr = { 0x41, 0, 0, 0 };

static void l2_connect(uint16_t psm, struct chan *c, uint8_t id) {
  uint8_t p[4] = { psm & 0xff, psm >> 8, c->local & 0xff, c->local >> 8 };
  sig(0x02, id, p, 4);
}

static int setup_ctrl(void) {
  uint8_t r[260];
  if (init_ctrl(0)) return 1;
  uint8_t sspm = 1;
  cmd(OP(3, 0x56), &sspm, 1, r, sizeof(r));          // Write Simple Pairing Mode
  uint8_t sc = 2;                                    // conectable (page scan): reconexion desde el dispositivo
  cmd(OP_WRITE_SCAN_ENABLE, &sc, 1, r, sizeof(r));
  return 0;
}

// Una sesion con un dispositivo. incoming=0: lo llamamos (addr_in). incoming=1: esperamos hasta
// wait_s segundos a que nos llame un dispositivo emparejado. Devuelve 3 si nadie llamo.
static int hid_session(const char *addr_in, const char *pin, int incoming, int wait_s) {
  uint8_t key[16];
  char addrs[20] = "";
  if (addr_in) snprintf(addrs, sizeof(addrs), "%s", addr_in);
  acl_handle = 0;
  ctl = (struct chan){ 0x40, 0, 0, 0 };
  intr = (struct chan){ 0x41, 0, 0, 0 };
  int step = 0, plen = pin ? (int)strlen(pin) : 4;
  if (plen > 16) plen = 16;
  const char *use_pin = pin ? pin : "0000";
  if (hidfd < 0) hidfd = open("/dev/hidinject", O_WRONLY);
  if (hidfd < 0) fprintf(stderr, "aurora-bt: sin /dev/hidinject (los informes solo se mostraran)\n");
  uint8_t cc[13];
  memcpy(cc, peer, 6);
  cc[6] = 0x18; cc[7] = 0xcc;  // tipos de paquete DM1 DH1 DM3 DH3 DM5 DH5
  cc[8] = 1; cc[9] = 0; cc[10] = cc[11] = 0; cc[12] = 1;
  if (!incoming) {
    printf("Conectando con %s...\n", addrs);
    unlink("/run/aurora-bt/passkey");
    pair_status("conectando");
    if (send_cmd(OP(1, 0x05), cc, 13) < 0) return 1;
  }
  double end = now() + (incoming ? wait_s : 60);
  int reports = 0;
  uint8_t e[1100];
  while (now() < end) {
    int type = 0;
    int l = read_frame(e, sizeof(e), 300, &type);
    if (l < 2) continue;
    if (type == 4) {
      switch (e[0]) {
      case 0x04:  // Connection Request (un dispositivo nos llama)
        if (!incoming || e[11] != 1 || key_load((baddr(addrs, e + 2), addrs), key) == 0) {
          uint8_t b[7]; memcpy(b, e + 2, 6); b[6] = 0x0f;  // rechazar: dispositivo no emparejado
          send_cmd(OP(1, 0x0a), b, 7);
          addrs[0] = 0;
          break;
        }
        memcpy(peer, e + 2, 6);
        { uint8_t b[7]; memcpy(b, peer, 6); b[6] = 1; send_cmd(OP(1, 0x09), b, 7); }
        printf("Llamada de %s\n", addrs);
        end = now() + 60;
        break;
      case 0x03:  // Connection Complete
        if (e[2]) {
          if (!incoming) { fprintf(stderr, "conexion rechazada (0x%02x)\n", e[2]); pair_status("error: no responde"); }
          return 1;
        }
        acl_handle = (e[3] | e[4] << 8) & 0x0fff;
        printf("Enlace ACL abierto (handle %u)\n", acl_handle);
        if (!incoming) { uint8_t h[2] = { acl_handle & 0xff, acl_handle >> 8 }; send_cmd(OP(1, 0x11), h, 2); }
        step = 1;
        end = now() + 60;
        break;
      case 0x17:  // Link Key Request
        if (key_load(addrs, key)) {
          uint8_t b[22]; memcpy(b, peer, 6); memcpy(b + 6, key, 16);
          send_cmd(OP(1, 0x0b), b, 22);
        } else
          send_cmd(OP(1, 0x0c), peer, 6);
        break;
      case 0x16: {  // PIN Code Request
        uint8_t b[23] = { 0 }; memcpy(b, peer, 6); b[6] = plen; memcpy(b + 7, use_pin, plen);
        send_cmd(OP(1, 0x0d), b, 23);
        break;
      }
      case 0x31: {  // IO Capability Request: NoInputNoOutput, enlazar sin MITM
        uint8_t b[9]; memcpy(b, peer, 6); b[6] = 0; b[7] = 0; b[8] = 0x04;  // DisplayOnly
        send_cmd(OP(1, 0x2b), b, 9);
        break;
      }
      case 0x33:  // User Confirmation Request: "just works"
        send_cmd(OP(1, 0x2c), peer, 6);
        break;
      case 0x3b: {  // Passkey Notification: hay que teclearlo en el teclado
        uint32_t pk = e[8] | e[9] << 8 | e[10] << 16 | (uint32_t)e[11] << 24;
        printf("Teclea %06u en el teclado y pulsa Enter\n", pk);
        FILE *o = fopen("/run/aurora-bt/passkey", "w");
        if (o) { fprintf(o, "%06u\n", pk); fclose(o); }
        break;
      }
      case 0x34:  // Passkey Request: no hay forma de teclearlo aqui todavia
        send_cmd(OP(1, 0x2e), peer, 6);
        break;
      case 0x18:  // Link Key Notification
        memcpy(key, e + 8, 16);
        key_store(addrs, key);
        printf("Clave de enlace guardada\n");
        break;
      case 0x06:  // Authentication Complete
        if (e[2]) { fprintf(stderr, "emparejado falla (0x%02x)\n", e[2]); pair_status("error: emparejado rechazado"); return 1; }
        if (!incoming) { uint8_t b[3] = { acl_handle & 0xff, acl_handle >> 8, 1 }; send_cmd(OP(1, 0x13), b, 3); }
        break;
      case 0x08:  // Encryption Change
        if (e[2]) { fprintf(stderr, "cifrado falla (0x%02x)\n", e[2]); return 1; }
        printf("Enlace autenticado y cifrado\n");
        write_state(addrs);
        step = 2;
        if (!incoming) l2_connect(0x11, &ctl, 1);
        break;
      case 0x05:  // Disconnection Complete
        printf("Desconectado (motivo 0x%02x)\n", e[5]);
        write_state("-");
        return reports ? 0 : 1;
      }
    } else if (type == 2 && l >= 8) {
      int dl = e[2] | e[3] << 8;
      const uint8_t *L = e + 4;  // l2cap: len(2) cid(2) payload
      if (dl < 4 || l < 4 + dl) continue;
      int pl = L[0] | L[1] << 8;
      uint16_t cid = L[2] | L[3] << 8;
      const uint8_t *P = L + 4;
      if (cid == 1 && pl >= 4) {
        uint8_t code = P[0], id = P[1];
        const uint8_t *d = P + 4;
        if (code == 0x02) {  // Connection Request del dispositivo (reconexion)
          uint16_t psm = d[0] | d[1] << 8, scid = d[2] | d[3] << 8;
          struct chan *c = psm == 0x11 ? &ctl : &intr;
          uint8_t rs[8] = { c->local & 0xff, c->local >> 8, scid & 0xff, scid >> 8, 0, 0, 0, 0 };
          uint8_t cq[4] = { scid & 0xff, scid >> 8, 0, 0 };
          if (psm != 0x11 && psm != 0x13) rs[0] = rs[1] = 0, rs[4] = 2;  // PSM no soportado
          else c->remote = scid;
          sig(0x03, id, rs, 8);
          if (!rs[4]) sig(0x04, 0x20 + id, cq, 4);
        } else if (code == 0x03) {  // Connection Response
          uint16_t dcid = d[0] | d[1] << 8, scid = d[2] | d[3] << 8, res = d[4] | d[5] << 8;
          struct chan *c = scid == ctl.local ? &ctl : &intr;
          if (res) { fprintf(stderr, "L2CAP: conexion %u rechazada (%u)\n", scid, res); return 1; }
          c->remote = dcid;
          uint8_t cq[4] = { dcid & 0xff, dcid >> 8, 0, 0 };
          sig(0x04, 2, cq, 4);
        } else if (code == 0x04) {  // Configuration Request del dispositivo
          uint16_t dcid = d[0] | d[1] << 8;
          struct chan *c = dcid == ctl.local ? &ctl : &intr;
          uint8_t cr[6] = { c->remote & 0xff, c->remote >> 8, 0, 0, 0, 0 };
          sig(0x05, id, cr, 6);
          c->cfg_in = 1;
        } else if (code == 0x05) {  // Configuration Response a la nuestra
          uint16_t scid = d[0] | d[1] << 8;
          struct chan *c = scid == ctl.local ? &ctl : &intr;
          c->cfg_out = 1;
        }
        if (step >= 2 && step < 3 && ctl.cfg_in && ctl.cfg_out) {
          uint8_t sp = 0x70;  // SET_PROTOCOL: Boot
          send_acl(ctl.remote, &sp, 1);
          step = 3;
        }
        if (step >= 3 && step < 5 && intr.cfg_in && intr.cfg_out) {
          printf("Canales HID abiertos. Reenviando informes (Ctrl+C para salir)\n");
          unlink("/run/aurora-bt/passkey");
          pair_status("listo");
          step = 5;
          end = now() + 100000;
        }
      } else if (cid == ctl.local && step == 3) {
        if (pl >= 1 && P[0] != 0) fprintf(stderr, "aviso: SET_PROTOCOL respondio 0x%02x\n", P[0]);
        if (!incoming) l2_connect(0x13, &intr, 3);
        step = 4;
      } else if (cid == intr.local && pl >= 4 && P[0] == 0xa1) {
        char out[20];
        int n = pl - 1;
        if (n == 8 || n == 9) { out[0] = 'K'; memcpy(out + 1, P + 1 + (n == 9), 8); n = 8; }
        else if (n >= 3 && n <= 4) { out[0] = 'M'; memcpy(out + 1, P + 1, n); }
        else continue;
        reports++;
        if (hidfd >= 0) { if (write(hidfd, out, n + 1) < 0) perror("hidinject"); }
        else printf("informe %c: %02x %02x %02x\n", out[0], out[1], out[2], out[3]);
      }
    }
    if (step == 5 && reports >= 0 && once && reports >= 4) {
      printf("BT-FIN %d informes\n", reports);
      return 0;
    }
  }
  if (incoming && step == 0) return 3;
  fprintf(stderr, "aurora-bt: tiempo agotado\n");
  pair_status("error: tiempo agotado");
  return 1;
}

// Direcciones con clave guardada (emparejadas), sin repetir.
static int known(char addrs[][20], int max) {
  int n = 0;
  for (int k = 0; k < 2; k++) {
    FILE *f = fopen(keyfile(k), "r");
    char a[32], h[40];
    if (!f) continue;
    while (n < max && fscanf(f, "%31s %39s", a, h) == 2) {
      int dup = 0;
      for (int i = 0; i < n; i++) dup |= !strcmp(addrs[i], a);
      if (!dup && strlen(a) == 17) snprintf(addrs[n++], 20, "%s", a);
    }
    fclose(f);
  }
  return n;
}

int main(int argc, char **argv) {
  const char *dev = "/dev/hci0";
  int a = 1;
  if (a + 1 < argc && !strcmp(argv[a], "-d")) { dev = argv[a + 1]; a += 2; }
  const char *c = a < argc ? argv[a] : "info";
  signal(SIGPIPE, SIG_IGN);
  mkdir("/run", 0755);
  mkdir("/run/aurora-bt", 0755);
  for (int i = a + 1; i < argc; i++)
    if (!strcmp(argv[i], "--once")) once = 1;
  if (!strcmp(c, "list")) {
    char ad[16][20], cur[32] = "-";
    FILE *f = fopen("/run/aurora-bt/state", "r");
    if (f) { if (fscanf(f, "%31s", cur) != 1) strcpy(cur, "-"); fclose(f); }
    int n = known(ad, 16);
    for (int i = 0; i < n; i++)
      printf("%s  %s\n", ad[i], strcmp(ad[i], cur) ? "emparejado" : "conectado");
    if (!n) printf("ningun dispositivo emparejado\n");
    return 0;
  }
  if (!strcmp(c, "forget")) {
    if (a + 1 >= argc) { fprintf(stderr, "uso: aurora-bt forget AA:BB:CC:DD:EE:FF\n"); return 2; }
    int removed = 0;
    for (int k = 0; k < 2; k++) {
      const char *path = keyfile(k);
      FILE *f = fopen(path, "r");
      if (!f) continue;
      char tmp[64], line[128], buf[8192] = "";
      snprintf(tmp, sizeof(tmp), "%s.tmp", path);
      while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, argv[a + 1], strlen(argv[a + 1]))) { removed++; continue; }
        if (strlen(buf) + strlen(line) < sizeof(buf)) strcat(buf, line);
      }
      fclose(f);
      FILE *o = fopen(tmp, "w");
      if (!o) continue;
      fputs(buf, o);
      if (fclose(o) == 0) rename(tmp, path);
    }
    printf(removed ? "Olvidado %s\n" : "%s no estaba emparejado\n", argv[a + 1]);
    return removed ? 0 : 1;
  }
  if (!strcmp(c, "daemon")) {
    // Sin controlador todavia: esperar a que aparezca el dispositivo (modulo cargado / dongle conectado).
    while ((fd = open(dev, O_RDWR)) < 0)
      sleep(5);
    write_state("-");
    for (int tries = 0; setup_ctrl() && tries < 20; tries++)
      sleep(3);
    for (;;) {
      // Otra instancia (aurora-bt connect/scan) pide el controlador: soltarlo hasta que termine.
      if (access(PAUSE_FILE, F_OK) == 0) {
        close(fd);
        while (access(PAUSE_FILE, F_OK) == 0)
          sleep(1);
        while ((fd = open(dev, O_RDWR)) < 0)
          sleep(2);
        setup_ctrl();
      }
      char ad[16][20];
      int n = known(ad, 16);
      for (int i = 0; i < n; i++) {
        if (parse_addr(ad[i], peer)) continue;
        int r = hid_session(ad[i], NULL, 0, 0);
        if (once && r == 0) return 0;
      }
      int r = hid_session(NULL, NULL, 1, 5);
      if (r == 3) sleep(2);
      if (once && r == 0) return 0;
    }
  }
  fd = open(dev, O_RDWR);
  if (fd < 0 && errno == EBUSY) {
    // El servicio lo tiene abierto: pedirle que lo suelte.
    int pf = open(PAUSE_FILE, O_WRONLY | O_CREAT, 0644);
    if (pf >= 0) close(pf);
    atexit(unpause);
    for (int i = 0; i < 40 && fd < 0; i++) {
      sleep(1);
      fd = open(dev, O_RDWR);
    }
  }
  if (fd < 0) { fprintf(stderr, "aurora-bt: no abre %s: %s\n", dev, strerror(errno)); return 1; }
  if (!strcmp(c, "info")) {
    return init_ctrl(1) ? 1 : 0;
  } else if (!strcmp(c, "scan")) {
    int secs = a + 1 < argc ? atoi(argv[a + 1]) : 8;
    if (secs < 1) secs = 8;
    static struct found f[64];
    if (init_ctrl(0)) return 1;
    int n = scan(f, 64, secs);
    printf("%d dispositivos\n", n);
    show(f, n, stdout);
    FILE *o = fopen("/run/aurora-bt/scan.tmp", "w");
    if (o) { show(f, n, o); fclose(o); rename("/run/aurora-bt/scan.tmp", "/run/aurora-bt/scan.txt"); }
    return 0;
  }
  if (!strcmp(c, "connect") || !strcmp(c, "pair")) {
    if (a + 1 >= argc || parse_addr(argv[a + 1], peer)) {
      fprintf(stderr, "uso: aurora-bt connect AA:BB:CC:DD:EE:FF [pin]\n");
      return 2;
    }
    const char *pin = NULL;
    for (int i = a + 2; i < argc; i++)
      if (strcmp(argv[i], "--once")) pin = argv[i];
    if (setup_ctrl()) return 1;
    return hid_session(argv[a + 1], pin, 0, 0);
  }
  fprintf(stderr, "uso: aurora-bt [-d /dev/hciN] info|scan [seg]|daemon|connect addr [pin]\n");
  return 2;
}
