// aurora-bt: cliente HCI sobre /dev/hciN (Plan_Bluetooth.md B2).
//   aurora-bt [-d /dev/hci0] info          inicializa el controlador y muestra version, direccion y nombre
//   aurora-bt [-d /dev/hci0] scan [seg]    busca dispositivos BR/EDR (inquiry) y LE; seg por omision 8
//   aurora-bt [-d /dev/hci0] daemon        inicializa, repite el escaneo cada 30 s y escribe /run/aurora-bt/devices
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

static int fd = -1;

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

int main(int argc, char **argv) {
  const char *dev = "/dev/hci0";
  int a = 1;
  if (a + 1 < argc && !strcmp(argv[a], "-d")) { dev = argv[a + 1]; a += 2; }
  const char *c = a < argc ? argv[a] : "info";
  fd = open(dev, O_RDWR);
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
    return 0;
  } else if (!strcmp(c, "daemon")) {
    static struct found f[64];
    mkdir("/run", 0755);
    mkdir("/run/aurora-bt", 0755);
    if (init_ctrl(0)) return 1;
    for (;;) {
      int n = scan(f, 64, 8);
      FILE *o = fopen("/run/aurora-bt/devices.tmp", "w");
      if (o) { show(f, n, o); fclose(o); rename("/run/aurora-bt/devices.tmp", "/run/aurora-bt/devices"); }
      sleep(30);
    }
  }
  fprintf(stderr, "uso: aurora-bt [-d /dev/hciN] info|scan [seg]|daemon\n");
  return 2;
}
