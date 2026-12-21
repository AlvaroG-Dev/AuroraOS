// drivers/aur/ps2/ps2.c
//
// [FASE 5.5] ps2.aur — driver del controlador i8042 (teclado + ratón PS/2)
// en Ring 3.
//
// Usa solo primitivas de usuario:
//   - Puertos : /dev/inputproxy (INPUTP_PORT_IN/OUT; el kernel solo deja
//               tocar 0x60 y 0x64)
//   - IRQ     : /dev/irq/1 (teclado) y /dev/irq/12 (ratón) con epoll
//   - Entrada : INPUTP_FEED entrega al kernel los bytes crudos; la
//               traducción scancode -> TTY/input sigue en el kernel.
//
// Solo actúa si existe /usr/lib/aur/ps2.user (ver `make PS2_USER=1`); sin
// él, el driver de kernel ps2.c sigue siendo el dueño del controlador.
// Sale con código 0 en ese caso para que el supervisor no lo relance.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <unistd.h>

// ============================================================================
// ABI con el kernel (copia de kernel/aur.h: el toolchain de userland no ve
// los headers del kernel)
// ============================================================================
#define INPUTP_PORT_IN 0x600
#define INPUTP_PORT_OUT 0x601
#define INPUTP_FEED 0x602
#define INPUTP_MOUSE_WHEEL 0x603

#define AUR_INPUT_KBD 0
#define AUR_INPUT_MOUSE 1
#define AUR_INPUT_MAX_FEED 64

struct aur_input_port {
  uint16_t port;
  uint8_t value;
  uint8_t _pad;
};
struct aur_input_feed {
  uint32_t kind;
  uint32_t len;
  uint8_t data[AUR_INPUT_MAX_FEED];
};
struct aur_irq_event {
  uint32_t irq;
  uint32_t count;
};

_Static_assert(sizeof(struct aur_input_port) == 4, "ABI aur_input_port");
_Static_assert(sizeof(struct aur_input_feed) == 72, "ABI aur_input_feed");

#define MARKER_PATH "/usr/lib/aur/ps2.user"

#define PS2_DATA 0x60
#define PS2_STATUS 0x64 // lectura: estado; escritura: comando
#define ST_OBF 0x01     // byte disponible en 0x60
#define ST_IBF 0x02     // el controlador aún no ha leído la entrada
#define ST_AUX 0x20     // el byte viene del ratón

static int g_io = -1;

static int port_in(uint16_t port) {
  struct aur_input_port p = {.port = port};
  if (ioctl(g_io, INPUTP_PORT_IN, &p) < 0)
    return -1;
  return p.value;
}

static int port_out(uint16_t port, uint8_t val) {
  struct aur_input_port p = {.port = port, .value = val};
  return ioctl(g_io, INPUTP_PORT_OUT, &p);
}

static int wait_ibf_clear(void) {
  for (int i = 0; i < 5000; i++) {
    int s = port_in(PS2_STATUS);
    if (s < 0)
      return 0;
    if (!(s & ST_IBF))
      return 1;
    usleep(20);
  }
  return 0;
}

static int wait_obf_set(void) {
  for (int i = 0; i < 5000; i++) {
    int s = port_in(PS2_STATUS);
    if (s < 0)
      return 0;
    if (s & ST_OBF)
      return 1;
    usleep(20);
  }
  return 0;
}

static void drain_output(void) {
  for (int i = 0; i < 64; i++) {
    int s = port_in(PS2_STATUS);
    if (s < 0 || !(s & ST_OBF))
      return;
    port_in(PS2_DATA);
  }
}

static int ctl_cmd(uint8_t cmd) {
  return wait_ibf_clear() ? port_out(PS2_STATUS, cmd) : -1;
}

static int ctl_data(uint8_t val) {
  return wait_ibf_clear() ? port_out(PS2_DATA, val) : -1;
}

// Lee un byte del ratón (-1 si no llega).
static int mouse_read_byte(void) {
  for (int i = 0; i < 2000; i++) {
    int s = port_in(PS2_STATUS);
    if (s >= 0 && (s & ST_OBF) && (s & ST_AUX))
      return port_in(PS2_DATA);
    usleep(20);
  }
  return -1;
}

// Misma secuencia que el driver de kernel: habilita el puerto auxiliar,
// activa IRQ de teclado y ratón, y manda "enable data reporting" (0xF4) al
// ratón.
static int mcmd(uint8_t b) {
  for (int tries = 0; tries < 3; tries++) {
    ctl_cmd(0xD4);
    ctl_data(b);
    for (int i = 0; i < 2000; i++) {
      int s = port_in(PS2_STATUS);
      if (s >= 0 && (s & ST_OBF)) {
        int v = port_in(PS2_DATA);
        if (v == 0xFA)
          return 1;
        if (v == 0xFE)
          break;
      }
      usleep(20);
    }
  }
  return 0;
}

static int syn_sliced(uint8_t arg) {
  if (!mcmd(0xE6))
    return 0;
  for (int i = 6; i >= 0; i -= 2)
    if (!mcmd(0xE8) || !mcmd((arg >> i) & 3))
      return 0;
  return 1;
}

static int syn_query(uint8_t q, int out[3]) {
  if (!syn_sliced(q) || !mcmd(0xE9))
    return 0;
  for (int i = 0; i < 3; i++)
    if ((out[i] = mouse_read_byte()) < 0)
      return 0;
  return 1;
}

static int g_syn_flags = 2;
// Mensaje a stderr y a /run/ps2-aur.log (el registro del kernel se llena enseguida y las
// lineas de arranque se pierden: aurora-diag-pc lee este fichero).
static void plog(const char *fmt, ...) {
  char b[300];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof(b), fmt, ap);
  va_end(ap);
  fprintf(stderr, "%s\n", b);
  FILE *f = fopen("/run/ps2-aur.log", "a");
  if (!f)
    f = fopen("/tmp/ps2-aur.log", "a");
  if (f) {
    fprintf(f, "%s\n", b);
    fclose(f);
  }
}

// ============================================================================
// Touchpads ALPS (protocolos V3 "Pinnacle", V3 "Rushmore" y V7), portado de
// drivers/input/mouse/alps.c de Linux. El touchpad queda en modo absoluto y
// cada paquete de 6 bytes se traduce aqui a un paquete Synaptics equivalente
// (x, y, presion, dedos, botones): asi el kernel aplica los mismos gestos que
// a un Synaptics (toque = clic, dos dedos = scroll, zona derecha de un
// ClickPad = clic derecho) sin saber nada de ALPS.
// ============================================================================
enum { ALPS_NONE, ALPS_V3, ALPS_V3R, ALPS_V7 };
static int g_alps;           // protocolo activo (0 = no es ALPS o no se pudo)
static int g_alps_buttonpad; // V7 sin botones fisicos (todo el pad hace clic)
static uint8_t g_alps_pkt[6];
static int g_alps_idx;
static uint8_t g_alps_multi[6]; // V3: paquete de posicion que precede al de mapa de bits
static int g_alps_have_multi;
static int g_alps_btn;          // ultimos botones conocidos (V3: el paquete de mapa no los trae)

// Orden PS/2 con parametro opcional y bytes de respuesta (como ps2_command de Linux).
static int alps_cmd(uint8_t cmd, int has_param, uint8_t param, int nresp, uint8_t *resp) {
  if (!mcmd(cmd))
    return -1;
  if (has_param && !mcmd(param))
    return -1;
  for (int i = 0; i < nresp; i++) {
    int b = mouse_read_byte();
    if (b < 0)
      return -1;
    resp[i] = (uint8_t)b;
  }
  return 0;
}

// Informe E6/E7/EC: E8 00, tres veces la orden y E9 (3 bytes).
static int alps_rpt(int init_setres, uint8_t rep, uint8_t out[3]) {
  out[0] = out[1] = out[2] = 0xff;
  if (init_setres && alps_cmd(0xE8, 1, 0x00, 0, NULL))
    return -1;
  for (int i = 0; i < 3; i++)
    if (alps_cmd(rep, 0, 0, 0, NULL))
      return -1;
  return alps_cmd(0xE9, 0, 0, 3, out);
}

// Tabla de "nibbles" de V3/V7: cada valor 0..f es una orden PS/2.
static int alps_nibble(int n) {
  static const uint8_t rate[] = {0x0a, 0x14, 0x28, 0x3c, 0x50, 0x64, 0xc8};
  uint8_t dummy[1];
  switch (n) {
  case 0x0: return alps_cmd(0xF0, 0, 0, 0, NULL);
  case 0x1: return alps_cmd(0xF6, 0, 0, 0, NULL);
  case 0x2: return alps_cmd(0xE7, 0, 0, 0, NULL);
  case 0xa: return alps_cmd(0xF2, 0, 0, 1, dummy);
  case 0xf: return alps_cmd(0xE6, 0, 0, 0, NULL);
  default:
    if (n >= 3 && n <= 9)
      return alps_cmd(0xF3, 1, rate[n - 3], 0, NULL);
    return alps_cmd(0xE8, 1, (uint8_t)(n - 0xb), 0, NULL); // b..e
  }
}

static int alps_set_addr(int addr) {
  if (alps_cmd(0xEC, 0, 0, 0, NULL))
    return -1;
  for (int i = 12; i >= 0; i -= 4)
    if (alps_nibble((addr >> i) & 0xf))
      return -1;
  return 0;
}

static int alps_read_reg(int addr) {
  uint8_t r[3];
  if (alps_set_addr(addr) || alps_cmd(0xE9, 0, 0, 3, r))
    return -1;
  if (((r[0] << 8) | r[1]) != addr)
    return -1;
  return r[2];
}

static int alps_write_cur(int v) { // escribe en la direccion recien leida
  return alps_nibble((v >> 4) & 0xf) || alps_nibble(v & 0xf) ? -1 : 0;
}

static int alps_write_reg(int addr, int v) {
  return alps_set_addr(addr) ? -1 : alps_write_cur(v);
}

static int alps_enter_cmd(void) {
  uint8_t id[3];
  if (alps_rpt(0, 0xEC, id))
    return -1;
  if (id[0] == 0x73)
    return 0;
  if (id[0] == 0x88 && (id[1] == 0x07 || id[1] == 0x08 || (id[1] & 0xf0) == 0xb0 ||
                        (id[1] & 0xf0) == 0xc0))
    return 0;
  return -1;
}

static void alps_exit_cmd(void) { alps_cmd(0xEA, 0, 0, 0, NULL); }

static int alps_init_v7(void) {
  int r;
  if (alps_enter_cmd() || alps_read_reg(0xc2d9) < 0)
    goto err;
  if (alps_write_reg(0xc2c9, 0x64))
    goto err;
  if ((r = alps_read_reg(0xc2c4)) < 0 || alps_write_cur(r | 0x02))
    goto err;
  alps_exit_cmd();
  return 0;
err:
  alps_exit_cmd();
  return -1;
}

static int alps_init_rushmore(void) {
  int r;
  if (alps_enter_cmd() || alps_read_reg(0xc2d9) < 0 || alps_write_reg(0xc2cb, 0x00))
    goto err;
  if ((r = alps_read_reg(0xc2c6)) < 0 || alps_write_cur(r & 0xfd))
    goto err;
  if (alps_write_reg(0xc2c9, 0x64))
    goto err;
  if ((r = alps_read_reg(0xc2c4)) < 0 || alps_write_cur(r | 0x02)) // modo absoluto
    goto err;
  alps_exit_cmd();
  return 0;
err:
  alps_exit_cmd();
  return -1;
}

static int alps_init_pinnacle(void) {
  int r;
  if (alps_enter_cmd())
    goto err;
  if ((r = alps_read_reg(0x0004)) < 0 || alps_write_cur(r | 0x06)) // modo absoluto
    goto err;
  if ((r = alps_read_reg(0x0006)) < 0 || alps_write_cur(r | 0x01))
    goto err;
  if ((r = alps_read_reg(0x0007)) < 0 || alps_write_cur(r | 0x01))
    goto err;
  if (alps_read_reg(0x0144) < 0 || alps_write_cur(0x04))
    goto err;
  if (alps_read_reg(0x0159) < 0 || alps_write_cur(0x03))
    goto err;
  if (alps_read_reg(0x0163) < 0 || alps_write_reg(0x0163, 0x03))
    goto err;
  if (alps_read_reg(0x0162) < 0 || alps_write_reg(0x0162, 0x04))
    goto err;
  alps_exit_cmd();
  return alps_cmd(0xF3, 1, 0x64, 0, NULL);
err:
  alps_exit_cmd();
  return -1;
}

// Devuelve 1 si el touchpad es ALPS y quedo en modo absoluto.
static int alps_init(void) {
  uint8_t e6[3], e7[3], ec[3];
  FILE *cf = fopen("/proc/cmdline", "r");
  if (cf) { // `ps2.alps=0` en la linea del kernel: dejarlo como raton PS/2 normal
    char line[2048];
    int off = fgets(line, sizeof(line), cf) && strstr(line, "ps2.alps=0");
    fclose(cf);
    if (off)
      return 0;
  }
  mcmd(0xF6);
  if (alps_rpt(1, 0xE6, e6)) {
    plog("ps2.aur: sin informe E6: raton PS/2 normal");
    return 0;
  }
  if ((e6[0] & 0xf8) != 0 || e6[1] != 0 || (e6[2] != 10 && e6[2] != 100)) {
    plog("ps2.aur: no es ALPS (E6=%02x %02x %02x): modo PS/2 normal", e6[0], e6[1], e6[2]);
    return 0;
  }
  if (alps_rpt(1, 0xE7, e7) || alps_rpt(1, 0xEC, ec)) {
    alps_exit_cmd();
    plog("ps2.aur: ALPS sin informes E7/EC: modo PS/2 normal");
    return 0;
  }
  alps_exit_cmd();
  int proto = ALPS_NONE;
  const char *name = "desconocido";
  if (ec[0] == 0x88 && ((ec[1] & 0xf0) == 0xb0 || (ec[1] & 0xf0) == 0xc0)) {
    proto = ALPS_V7;
    name = "V7";
  } else if (ec[0] == 0x88 && ec[1] == 0x08) {
    proto = ALPS_V3R;
    name = "V3 Rushmore";
  } else if (ec[0] == 0x88 && ec[1] == 0x07 && ec[2] >= 0x90 && ec[2] <= 0x9d) {
    proto = ALPS_V3;
    name = "V3 Pinnacle";
  }
  plog("ps2.aur: touchpad ALPS %s (E6=%02x %02x %02x E7=%02x %02x %02x EC=%02x %02x %02x)", name,
       e6[0], e6[1], e6[2], e7[0], e7[1], e7[2], ec[0], ec[1], ec[2]);
  if (proto == ALPS_NONE) {
    plog("ps2.aur: protocolo ALPS no soportado: modo PS/2 normal");
    mcmd(0xF6);
    return 0;
  }
  int rc = proto == ALPS_V7 ? alps_init_v7() : proto == ALPS_V3R ? alps_init_rushmore() : alps_init_pinnacle();
  if (rc) {
    plog("ps2.aur: ALPS %s no entro en modo absoluto: modo PS/2 normal", name);
    mcmd(0xFF); // reset: vuelve a raton relativo
    for (int i = 0; i < 2; i++)
      mouse_read_byte();
    mcmd(0xF6);
    return 0;
  }
  g_alps = proto;
  g_alps_buttonpad = proto == ALPS_V7 && ec[1] != 0xba;
  g_alps_idx = 0;
  plog("ps2.aur: ALPS %s en modo absoluto%s", name, g_alps_buttonpad ? " (ClickPad)" : "");
  return 1;
}

// Paquete Synaptics equivalente (ver syn_packet en kernel/ps2.c). x,y en
// unidades Synaptics (x 1472..5472, y 1408..4448, y hacia arriba).
static void alps_emit_syn(struct aur_input_feed *f, int x, int y, int z, int fingers, int btn) {
  int w = fingers >= 2 ? 0 : 4;
  uint8_t b[6];
  b[0] = (uint8_t)(0x80 | ((w & 0x0c) << 2) | ((w & 0x02) << 1) | (btn & 0x03));
  b[1] = (uint8_t)((((y >> 8) & 0x0f) << 4) | ((x >> 8) & 0x0f));
  b[2] = (uint8_t)z;
  b[3] = (uint8_t)(0xc0 | (((x >> 12) & 1) << 4) | (((y >> 12) & 1) << 5) | ((w & 1) << 2));
  b[4] = (uint8_t)(x & 0xff);
  b[5] = (uint8_t)(y & 0xff);
  for (int i = 0; i < 6 && f->len < AUR_INPUT_MAX_FEED; i++)
    f->data[f->len++] = b[i];
}

// Pasa de coordenadas ALPS (0..xmax, 0..ymax con y hacia abajo) a Synaptics.
static void alps_report(struct aur_input_feed *f, int x, int y, int xmax, int ymax, int z,
                        int fingers, int btn) {
  int sx = 1472 + (x * 4000) / xmax;
  int sy = 1408 + ((ymax - y) * 3040) / ymax;
  if (sx < 0) sx = 0;
  if (sy < 0) sy = 0;
  if (!fingers)
    z = 0;
  alps_emit_syn(f, sx, sy, z, fingers, btn);
}

static void alps_packet_v7(struct aur_input_feed *f, const uint8_t *p) {
  if (p[0] == 0x48 && (p[4] & 0x47) == 0x06) {
    // Palanca (trackstick) y sus botones (los de encima del touchpad). Se
    // manda como paquete Synaptics "pass-through" (w = 3) con el paquete
    // PS/2 relativo dentro: botones en b[1], dx/dy en b[4]/b[5].
    int x = (int)(signed char)((p[2] & 0xbf) | ((p[3] & 0x10) << 2));
    int y = (int)(signed char)((p[3] & 0x07) | (p[4] & 0xb8) | ((p[3] & 0x20) << 1));
    uint8_t b[6];
    b[0] = 0x84; // w = 3
    b[1] = (uint8_t)(0x08 | (p[1] & 0x07) | (x < 0 ? 0x10 : 0) | (y < 0 ? 0x20 : 0));
    b[2] = 0;
    b[3] = 0xc4;
    b[4] = (uint8_t)x;
    b[5] = (uint8_t)y;
    for (int i = 0; i < 6 && f->len < AUR_INPUT_MAX_FEED; i++)
      f->data[f->len++] = b[i];
    return;
  }
  int id;
  if (p[4] & 0x40)
    id = 1; // TWO
  else if (p[4] & 0x01)
    id = 2; // MULTI
  else if ((p[0] & 0x10) && !(p[4] & 0x43))
    return; // NEW: discontinuidad, se ignora como en Linux
  else if (p[1] == 0x00 && p[4] == 0x00) {
    alps_report(f, 0, 0, 0xfff, 0x7ff, 0, 0, 0); // IDLE: sin dedos ni botones
    g_alps_btn = 0;
    return;
  } else
    return;
  int x0 = ((p[2] & 0x80) << 4) | ((p[2] & 0x3f) << 5) | ((p[3] & 0x30) >> 1) | (p[3] & 0x07);
  int y0 = (p[1] << 3) | (p[0] & 0x07);
  int x1 = ((p[3] & 0x80) << 4) | ((p[4] & 0x80) << 3) | ((p[4] & 0x3f) << 4);
  int y1 = ((p[5] & 0x80) << 3) | ((p[5] & 0x3f) << 4);
  if (id == 1) {
    x1 &= ~0x000f;
    y1 |= 0x000f;
    if (y1 == 0x7ff && x1 == 0xff0)
      x1 = 0, y1 = 0x7ff; // falso segundo dedo
  } else {
    x1 &= ~0x003f;
    y1 &= ~0x0020;
    y1 |= (p[4] & 0x02) << 4;
    y1 |= 0x001f;
  }
  y0 = 0x7ff - y0;
  y1 = 0x7ff - y1;
  int n = (x0 || y0) + (x1 || y1);
  if (id == 2)
    n = 3 + (p[5] & 0x03);
  if (n == 1 && !x0 && !y0) {
    x0 = x1;
    y0 = y1;
  }
  int btn = (p[0] & 0x80) ? 1 : 0;
  if (!g_alps_buttonpad) {
    if (p[0] & 0x20) btn |= 2;
    if (p[0] & 0x10) btn |= 4;
  }
  g_alps_btn = btn;
  alps_report(f, x0, y0, 0xfff, 0x7ff, n ? 64 : 0, n > 2 ? 2 : n, btn);
}

static void alps_packet_v3(struct aur_input_feed *f, const uint8_t *p) {
  if (p[5] == 0x3f)
    return; // palanca
  int rush = g_alps == ALPS_V3R;
  int first_mp = !!(p[4] & 0x40);
  int is_mp = rush ? !!(p[5] & 0x40) : !!(p[0] & 0x40);
  if (is_mp) {
    // Mapa de bits tras un paquete de posicion: indica cuantos dedos hay.
    if (!g_alps_have_multi)
      return;
    g_alps_have_multi = 0;
    int fingers = rush ? (((p[5] & 3) > ((p[5] >> 2) & 3) ? (p[5] & 3) : ((p[5] >> 2) & 3)) + 1)
                       : (p[5] & 3) + 1;
    const uint8_t *q = g_alps_multi;
    int x = ((q[1] & 0x7f) << 4) | ((q[4] & 0x30) >> 2) | ((q[0] & 0x30) >> 4);
    int y = ((q[2] & 0x7f) << 4) | (q[4] & 0x0f);
    int z = q[5] & 0x7f;
    alps_report(f, x, y, 2000, 1400, z < 30 ? 30 : z, fingers > 2 ? 2 : fingers, g_alps_btn);
    return;
  }
  if (!g_alps_have_multi && first_mp) {
    memcpy(g_alps_multi, p, 6);
    g_alps_have_multi = 1;
    return;
  }
  g_alps_have_multi = 0;
  int x = ((p[1] & 0x7f) << 4) | ((p[4] & 0x30) >> 2) | ((p[0] & 0x30) >> 4);
  int y = ((p[2] & 0x7f) << 4) | (p[4] & 0x0f);
  int z = p[5] & 0x7f;
  int btn = (p[3] & 0x01) | ((p[3] & 0x02) ? 2 : 0) | ((p[3] & 0x04) ? 4 : 0);
  g_alps_btn = btn;
  if (x && y && !z)
    return; // z = 0 suelto en mitad de un trazo
  alps_report(f, x, y, 2000, 1400, z ? (z < 30 ? 30 : z) : 0, z ? 1 : 0, btn);
}

// Un byte del raton en modo ALPS: arma el paquete de 6 y lo traduce.
static void alps_byte(struct aur_input_feed *f, uint8_t b) {
  int v7 = g_alps == ALPS_V7;
  if (g_alps_idx == 0) {
    if (v7 ? (b & 0x48) != 0x48 : (b & 0x8f) != 0x8f)
      return; // fuera de sincronia (o paquete PS/2 suelto)
  } else if (!v7 && (b & 0x80)) {
    g_alps_idx = 0; // los bytes 2..6 llevan el bit 7 a 0
    return;
  } else if (v7) {
    int n = g_alps_idx + 1;
    if ((n == 3 && (b & 0x40) != 0x40) || (n == 4 && (b & 0x48) != 0x48) ||
        (n == 6 && (b & 0x40) != 0)) {
      g_alps_idx = 0;
      return;
    }
  }
  g_alps_pkt[g_alps_idx++] = b;
  if (g_alps_idx < 6)
    return;
  g_alps_idx = 0;
  if (v7)
    alps_packet_v7(f, g_alps_pkt);
  else
    alps_packet_v3(f, g_alps_pkt);
}

// Touchpad Synaptics: modo absoluto con W para tener scroll de dos dedos y
// toque = clic. `ps2.synaptics=0` en la linea del kernel lo desactiva.
static int synaptics_init(void) {
  FILE *f = fopen("/proc/cmdline", "r");
  if (f) {
    char line[2048];
    int off = fgets(line, sizeof(line), f) && strstr(line, "ps2.synaptics=0");
    fclose(f);
    if (off)
      return 0;
  }
  int id[3] = {0, 0, 0};
  if (!syn_query(0x00, id) || id[1] != 0x47) {
    plog("ps2.aur: el raton no es Synaptics (id=%02x %02x %02x)", id[0], id[1], id[2]);
    return 0;
  }
  int caps[3] = {0, 0, 0};
  syn_query(0x02, caps);
  // Capacidades extendidas: la 0x0C dice si es un ClickPad (sin botones fisicos).
  int ex0c[3] = {0, 0, 0};
  int nreq = (caps[0] >> 4) & 7;
  if ((caps[0] & 0x80) && nreq >= 4)
    syn_query(0x0C, ex0c);
  int clickpad = (ex0c[0] & 0x10) != 0;
  int multi = (caps[1] & 0x20) != 0;
  plog("ps2.aur: Synaptics id=%02x %02x %02x caps=%02x %02x %02x ex0c=%02x %02x %02x clickpad=%d multidedo=%d",
       id[0], id[1], id[2], caps[0], caps[1], caps[2], ex0c[0], ex0c[1], ex0c[2], clickpad,
       multi);
  g_syn_flags = 2 | (clickpad ? 4 : 0) | (multi ? 8 : 0);
  if (!syn_sliced(0x81) || !mcmd(0xF3) || !mcmd(20)) {
    mcmd(0xF6);
    return 0;
  }
  return 1;
}

static void i8042_init(void) {
  ctl_cmd(0xA8); // habilitar puerto auxiliar
  drain_output();

  ctl_cmd(0x20); // leer command byte
  if (wait_obf_set()) {
    int cfg = port_in(PS2_DATA);
    if (cfg >= 0) {
      cfg |= 0x03;  // IRQ1 + IRQ12
      cfg &= ~0x30; // relojes de ambos puertos activos
      ctl_cmd(0x60);
      ctl_data((uint8_t)cfg);
    }
  }

  // Secuencia magica del IntelliMouse (sample rate 200, 100, 80) y lectura del
  // ID: 3 = tiene rueda y los paquetes pasan a ser de 4 bytes.
  static const uint8_t magic[] = {0xF3, 200, 0xF3, 100, 0xF3, 80, 0xF2};
  int ok = 1;
  // Si la BIOS dejo el raton enviando datos, las respuestas se mezclarian con ellos.
  mcmd(0xF5);
  drain_output();
  int syn = synaptics_init();
  if (syn) {
    ioctl(g_io, INPUTP_MOUSE_WHEEL, g_syn_flags);
    ok = 0;
  } else if (alps_init()) {
    // El kernel recibe paquetes Synaptics traducidos: multitoque siempre (dos dedos =
    // scroll); ClickPad si el V7 no tiene botones fisicos.
    ioctl(g_io, INPUTP_MOUSE_WHEEL, 2 | 8 | (g_alps_buttonpad ? 4 : 0));
    ok = 0;
  }
  for (unsigned i = 0; i < sizeof(magic) && ok; i++) {
    ctl_cmd(0xD4);
    ctl_data(magic[i]);
    ok = mouse_read_byte() == 0xFA;
  }
  if (ok && mouse_read_byte() == 3) {
    ioctl(g_io, INPUTP_MOUSE_WHEEL, 1);
    plog("ps2.aur: IntelliMouse detectado (rueda)");
  }

  int ack = 0;
  for (int retry = 0; retry < 3 && !ack; retry++) {
    ctl_cmd(0xD4); // siguiente byte -> ratón
    ctl_data(0xF4);
    for (int i = 0; i < 2000; i++) {
      int s = port_in(PS2_STATUS);
      if (s >= 0 && (s & ST_OBF) && (s & ST_AUX)) {
        if (port_in(PS2_DATA) == 0xFA) {
          ack = 1;
          break;
        }
      }
      usleep(20);
    }
  }
  plog("ps2.aur: raton %s", ack ? "habilitado (ACK 0xF4)" : "sin ACK");
}

// Vacía el controlador entregando al kernel lo que haya. Los bytes de teclado
// y de ratón se agrupan por tipo y se envían en lotes para ahorrar syscalls.
static int pump(void) {
  struct aur_input_feed f;
  memset(&f, 0, sizeof(f));
  int total = 0;

  for (int budget = 0; budget < 256; budget++) {
    int s = port_in(PS2_STATUS);
    if (s < 0)
      return -1;
    if (!(s & ST_OBF))
      break;
    int b = port_in(PS2_DATA);
    if (b < 0)
      return -1;
    uint32_t kind = (s & ST_AUX) ? AUR_INPUT_MOUSE : AUR_INPUT_KBD;

    if (f.len && (f.kind != kind || f.len + 6 > AUR_INPUT_MAX_FEED)) {
      if (ioctl(g_io, INPUTP_FEED, &f) < 0)
        return -1;
      f.len = 0;
    }
    if (f.len == 0)
      f.kind = kind;
    if (g_alps && kind == AUR_INPUT_MOUSE)
      alps_byte(&f, (uint8_t)b); // traduce a Synaptics (0 o 6 bytes)
    else
      f.data[f.len++] = (uint8_t)b;
    total++;
  }
  if (f.len) {
    if (ioctl(g_io, INPUTP_FEED, &f) < 0)
      return -1;
  }
  return total;
}

static int open_irq(int n) {
  char path[32];
  snprintf(path, sizeof(path), "/dev/irq/%d", n);
  return open(path, O_RDONLY);
}

int main(void) {
  if (access(MARKER_PATH, F_OK) != 0) {
    // Modo kernel: nada que hacer. Código 0 = salida voluntaria.
    return 0;
  }

  g_io = open("/dev/inputproxy", O_RDWR);
  if (g_io < 0) {
    perror("ps2.aur: /dev/inputproxy");
    return 1;
  }

  int irq_kbd = open_irq(1);
  int irq_mouse = open_irq(12);
  if (irq_kbd < 0 || irq_mouse < 0) {
    perror("ps2.aur: /dev/irq");
    return 1;
  }

  i8042_init();
  drain_output();

  int ep = epoll_create1(0);
  if (ep < 0) {
    perror("ps2.aur: epoll_create1");
    return 1;
  }
  struct epoll_event ev = {.events = EPOLLIN};
  ev.data.fd = irq_kbd;
  epoll_ctl(ep, EPOLL_CTL_ADD, irq_kbd, &ev);
  ev.data.fd = irq_mouse;
  epoll_ctl(ep, EPOLL_CTL_ADD, irq_mouse, &ev);

  fprintf(stderr, "ps2.aur: listo (IRQ 1 y 12)\n");

  for (;;) {
    struct epoll_event out[2];
    // Timeout corto: si una IRQ se pierde (edge) el siguiente latido recoge
    // lo que haya en el controlador.
    int n = epoll_wait(ep, out, 2, 100);
    if (n < 0 && errno != EINTR) {
      perror("ps2.aur: epoll_wait");
      return 1;
    }
    for (int i = 0; i < n; i++) {
      struct aur_irq_event e;
      if (read(out[i].data.fd, &e, sizeof(e)) < 0 && errno != EINTR)
        perror("ps2.aur: read irq");
    }
    if (pump() < 0) {
      perror("ps2.aur: pump");
      return 1;
    }
  }
}
