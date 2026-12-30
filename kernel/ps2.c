// kernel/ps2.c
// Driver PS/2 (teclado + ratón) con tarea dedicada.
//
// Los IRQ handlers sólo leen bytes del puerto y los empujan a un buffer
// circular. La tarea ps2_thread procesa los bytes, produce eventos de
// input normalizados y (para teclado) traduce a ASCII para el TTY.

#include "acpi_hotkeys.h"
#include "cmdline.h"
#include "ps2.h"
#include "idt.h"
#include "evdev.h"
#include "input.h"
#include "aur_bus.h"
#include "klog.h"
#include "power.h"
#include "sched.h"
#include "serial.h"
#include "tty.h" // [TTY]
#include "vfs.h"
#include "wait.h"
#include <stdint.h>

// ===========================================================================
// Utilidades de puerto
// ===========================================================================
static inline uint8_t inb(uint16_t port) {
  uint8_t ret;
  __asm__ volatile("inb %1, %0" : "=a"(ret) : "dN"(port));
  return ret;
}

static inline void outb(uint16_t port, uint8_t val) {
  __asm__ volatile("outb %0, %1" : : "a"(val), "dN"(port));
}

static inline void io_wait(void) { outb(0x80, 0x00); }

static int wait_input_buffer_empty(void) {
  for (int i = 0; i < 50000; i++) {
    if (!(inb(0x64) & 0x02))
      return 1;
    io_wait();
  }
  return 0;
}

static int wait_output_buffer_full(void) {
  for (int i = 0; i < 50000; i++) {
    if (inb(0x64) & 0x01)
      return 1;
    io_wait();
  }
  return 0;
}

static void drain_output(void) {
  int i = 0;
  while ((inb(0x64) & 0x01) && i++ < 64) {
    (void)inb(0x60);
    io_wait();
  }
}

// ===========================================================================
// Buffers de bytes crudos
// ===========================================================================
#define PS2_BYTE_QUEUE_SIZE 512

static volatile uint8_t byte_queue[PS2_BYTE_QUEUE_SIZE];
static volatile uint8_t byte_is_mouse[PS2_BYTE_QUEUE_SIZE];
static volatile uint16_t byte_head = 0;
static volatile uint16_t byte_tail = 0;

static wait_queue_t ps2_wq;

static bool ps2_has_byte(void *arg) {
  (void)arg;
  return byte_tail != byte_head;
}

// ===========================================================================
// IRQ handlers
// ===========================================================================
static void ps2_enqueue(uint8_t data, int is_mouse) {
  uint16_t next = (byte_head + 1) % PS2_BYTE_QUEUE_SIZE;
  if (next != byte_tail) {
    byte_queue[byte_head] = data;
    byte_is_mouse[byte_head] = (uint8_t)is_mouse;
    byte_head = next;
    wake_up_all(&ps2_wq);
  }
}

static void ps2_irq_common(int is_mouse) {
  uint8_t status = inb(0x64);
  if (!(status & 0x01))
    return;
  if ((status & 0x20) != (is_mouse ? 0x20 : 0))
    return;

  ps2_enqueue(inb(0x60), is_mouse);
}

// [FASE 5.5] Bytes crudos que entrega ps2.aur por /dev/inputproxy. En modo
// usuario no se instalan los handlers de IRQ, así que el único productor de
// la cola es el proceso driver (un único propietario, ver input_proxy.c).
void ps2_feed(int is_mouse, const uint8_t *data, size_t len) {
  for (size_t i = 0; i < len; i++)
    ps2_enqueue(data[i], is_mouse);
}

// [FASE 5.5] Modo "PS/2 en Ring 3". Si existe /usr/lib/aur/ps2.user (initrd,
// ver `make PS2_USER=1`), el kernel no toca el i8042: lo hace ps2.aur. El
// kernel conserva la traducción scancode -> TTY/input. Se evalúa una vez.
int ps2_user_mode(void) {
  static int cached = -1;
  if (cached < 0) {
    vfs_node_t *n = vfs_lookup("/usr/lib/aur/ps2.user");
    cached = n ? 1 : 0;
    if (n)
      vfs_node_free(n);
  }
  return cached;
}

static void ps2_keyboard_irq(void) { ps2_irq_common(0); }
static void ps2_mouse_irq(void) { ps2_irq_common(1); }

// ===========================================================================
// Estado del ratón
// ===========================================================================
static int mouse_cycle = 0;
static uint8_t mouse_packet[3];
static int mouse_has_wheel; // IntelliMouse (ID 3): paquetes de 4 bytes

// ===========================================================================
// Traducción scancode → ASCII
//
// [FIX-TTY] El backspace envía 0x7F (DEL), no 0x08 (BS). El driver de
// teclado Linux hace lo mismo, y musl/ash esperan 0x7F como VERASE.
// Con 0x08, ash no reconoce el byte como "erase" (su cc[VERASE] es 0x7F)
// y lo inserta literal → aparecía basura tipo `]` o `J`.
// ===========================================================================
extern volatile uint64_t tick_count;

// Tabla Set 1 sin shift.
static const char scancode_ascii[128] = {
    0,   27,   '1',  '2', '3',  '4', '5', '6', '7', '8', '9', '0', '-',
    '=', 0x7F, '\t', 'q', 'w',  'e', 'r', 't', 'y', 'u', 'i', 'o', 'p',
    '[', ']',  '\r', 0,   'a',  's', 'd', 'f', 'g', 'h', 'j', 'k', 'l',
    ';', '\'', '`',  0,   '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',',
    '.', '/',  0,    '*', 0,    ' ', 0,   0,   0,   0,   0,   0,
    // Resto (0x40-0x7F): 0
};

static const char scancode_ascii_shift[128] = {
    0,   27,   '!',  '@', '#', '$', '%', '^', '&', '*', '(', ')', '_',
    '+', 0x7F, '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P',
    '{', '}',  '\r', 0,   'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L',
    ':', '"',  '~',  0,   '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<',
    '>', '?',  0,    '*', 0,   ' ', 0,   0,   0,   0,   0,   0,
};

// [6.1] Secuencias ANSI para teclas extendidas (0xE0 + code). Mismos
// códigos que emite un terminal Linux xterm con TERM=linux. Los
// consumidores reales son vi, less, top, ash (edición de línea).
static const char *ps2_extended_seq(uint8_t code) {
  switch (code) {
  case 0x48:
    return "\x1b[A"; // Up
  case 0x50:
    return "\x1b[B"; // Down
  case 0x4D:
    return "\x1b[C"; // Right
  case 0x4B:
    return "\x1b[D"; // Left
  case 0x47:
    return "\x1b[H"; // Home
  case 0x4F:
    return "\x1b[F"; // End
  case 0x49:
    return "\x1b[5~"; // Page Up
  case 0x51:
    return "\x1b[6~"; // Page Down
  case 0x53:
    return "\x1b[3~"; // Delete
  case 0x52:
    return "\x1b[2~"; // Insert
  case 0x57:
    return "\x1b[23~"; // F11
  case 0x58:
    return "\x1b[24~"; // F12
  case 0x1C:
    return "\r"; // Keypad Enter
  case 0x35:
    return "/"; // Keypad /
  default:
    return NULL;
  }
}

// [6.1] Secuencias ANSI para teclas no extendidas que no son ASCII:
// F1-F10, que en Set 1 van con scancodes propios (0x3B-0x44).
static const char *ps2_plain_seq(uint8_t code) {
  switch (code) {
  case 0x3B:
    return "\x1bOP"; // F1
  case 0x3C:
    return "\x1bOQ"; // F2
  case 0x3D:
    return "\x1bOR"; // F3
  case 0x3E:
    return "\x1bOS"; // F4
  case 0x3F:
    return "\x1b[15~"; // F5
  case 0x40:
    return "\x1b[17~"; // F6
  case 0x41:
    return "\x1b[18~"; // F7
  case 0x42:
    return "\x1b[19~"; // F8
  case 0x43:
    return "\x1b[20~"; // F9
  case 0x44:
    return "\x1b[21~"; // F10
  default:
    return NULL;
  }
}

static int left_shift_pressed = 0;
static int right_shift_pressed = 0;
static int ctrl_pressed = 0;
static int alt_pressed = 0;

// [6.1] Prefijo 0xE0 (scancode extendido). Set 1 usa 0xE0 delante de
// las teclas que no caben en la tabla original: flechas, Home/End,
// Page Up/Down, Delete, Insert, F11/F12, teclado numérico extendido.
// Cuando llega 0xE0 marcamos este flag; el siguiente byte se decodifica
// contra la tabla extendida en vez de la normal.
static int extended_pending = 0;

// ===========================================================================
// Procesamiento de bytes → eventos de input + TTY
// ===========================================================================
static void process_keyboard_byte(uint8_t sc) {
  int pressed = !(sc & 0x80);
  uint8_t code = sc & 0x7F;

  // [6.1] Prefijo de scancode extendido. Consumir y esperar el
  // siguiente byte. No emitimos ningún evento al input subsystem por
  // el 0xE0 en sí; el code real llega en la siguiente iteración.
  if (sc == 0xE0) {
    extended_pending = 1;
    return;
  }

  // evdev: pulsaciones y liberaciones con prefijo extendido (0xE1 ignorado).
  if (sc != 0xE1)
    evdev_ps2_key(code, extended_pending, pressed);
  if (evdev_ps2_is_media(code, extended_pending)) {
    extended_pending = 0; // E0 2E (bajar volumen) no es una 'c' para el TTY
    return;
  }
  if (!extended_pending && code == 0x6E && acpi_hotkeys_fn_key())
    return; // tecla Fn de los Toshiba TOS1900

  // [6.1] Publicar evento en input subsystem solo en press. Es lo que
  // consume el compositor (aunque hoy solo mira el ratón; el teclado
  // va por tty). En release no hay evento.
  if (pressed) {
    input_event_t ev;
    ev.type = INPUT_EV_KEY;
    ev.code = code;
    ev.value = 1;
    ev.value2 = 0;
    ev.timestamp = (uint32_t)tick_count;
    input_push(&ev);
  }

  // Modificadores: se actualizan tanto en press como en release.
  if (code == 0x2A) {
    left_shift_pressed = pressed;
    extended_pending = 0;
    return;
  }
  if (code == 0x36) {
    right_shift_pressed = pressed;
    extended_pending = 0;
    return;
  }
  if (code == 0x1D) {
    ctrl_pressed = pressed;
    extended_pending = 0;
    return;
  }
  if (code == 0x38) { // Alt / AltGr (con o sin prefijo E0)
    alt_pressed = pressed;
    extended_pending = 0;
    return;
  }

  // Todo lo demás solo importa en press.
  if (!pressed) {
    extended_pending = 0;
    return;
  }

  // Ctrl-Alt-Supr (Supr = 0x53, con o sin E0)
  if (code == 0x53 && ctrl_pressed && alt_pressed) {
    extended_pending = 0;
    power_cad();
    return;
  }

  // Alt+Tab y Esc del selector de apps son del escritorio, no del TTY.
  if (!extended_pending && evdev_key_is_shortcut(code)) {
    return;
  }

  tty_t *tty = tty_console();
  if (!tty) {
    extended_pending = 0;
    return;
  }

  // [6.1] Secuencias ANSI. Se procesan antes que la traducción ASCII
  // porque el code puede coincidir con una letra (0x48 = 'H' sin E0,
  // 0x47 = 'G' sin E0, etc.): la única diferencia es el prefijo 0xE0,
  // que extended_pending ya ha capturado.
  const char *seq =
      extended_pending ? ps2_extended_seq(code) : ps2_plain_seq(code);
  extended_pending = 0;

  if (seq) {
    // Emitir cada byte de la secuencia al TTY. El terminal app los
    // reenvía al master PTY, el slave los entrega al proceso lector
    // (shell, vi, less, top).
    for (const char *p = seq; *p; p++)
      tty_receive_char(tty, *p);
    return;
  }

  // Traducción ASCII normal (letras, dígitos, símbolos, espacio...).
  int shift_pressed = left_shift_pressed || right_shift_pressed;
  char c = shift_pressed ? scancode_ascii_shift[code] : scancode_ascii[code];
  if (c == 0)
    return;

  if (tty_clip_shortcut(c, ctrl_pressed, shift_pressed))
    return;

  // [Ctrl] Convención ASCII: Ctrl+letra → 0x01..0x1A.
  if (ctrl_pressed) {
    char lower = c;
    if (lower >= 'A' && lower <= 'Z')
      lower = (char)(lower + 32);
    if (lower >= 'a' && lower <= 'z')
      c = (char)(lower - 'a' + 1);
  }

  tty_receive_char(tty, c);
}

void ps2_set_mouse_wheel(int on) {
  mouse_has_wheel = on;
  mouse_cycle = 0;
}

// ===========================================================================
// Touchpad Synaptics (PS/2): modo absoluto "W" para poder hacer scroll con dos
// dedos y tocar para hacer clic. Un touchpad Synaptics en modo normal solo
// manda movimiento y botones, por eso la rueda no funcionaba. Se detecta con
// la consulta de identificacion (byte 2 = 0x47); cualquier otro raton sigue
// por el camino de siempre. `ps2.synaptics=0` en la linea del kernel lo apaga.
// ===========================================================================
static int syn_mode;       // 1 = touchpad Synaptics en modo absoluto
static uint8_t syn_buf[6];
static int syn_idx;
static int syn_touch;      // hay dedo apoyado (z suficiente)
static int syn_fingers;    // 1 = un dedo, 2 = dos dedos
static int syn_px, syn_py; // ultima posicion
static int syn_acc_x, syn_acc_y; // resto de la conversion a pixeles (1/8)
static int syn_scroll_x, syn_scroll_y; // acumulado de scroll
static int syn_packets;    // paquetes desde que se apoyo el dedo
static int syn_moved;      // movimiento total (para distinguir un toque)
static int syn_maxfingers; // maximo de dedos durante el toque
static int syn_tap_btn;    // 1 = hay que soltar el boton de un toque
static int syn_clickpad;   // pad sin botones fisicos: el clic derecho es una zona inferior derecha
static int syn_multi;      // el pad informa de dos dedos (W=0)
static int syn_edge;       // el dedo empezo en el borde derecho: scroll de un dedo
static uint8_t syn_stick_btn; // botones de la palanca (pass-through)
static int syn_held;       // boton mantenido (se decide al pulsar y no cambia)

static int mouse_cmd(uint8_t b) {
  for (int tries = 0; tries < 3; tries++) {
    wait_input_buffer_empty();
    outb(0x64, 0xD4);
    wait_input_buffer_empty();
    outb(0x60, b);
    for (int t = 0; t < 20000; t++) {
      uint8_t st = inb(0x64);
      if (st & 0x01) {
        uint8_t v = inb(0x60);
        if (v == 0xFA)
          return 1;
        if (v == 0xFE)
          break; // reenviar
      }
      io_wait();
    }
  }
  return 0;
}

static int mouse_read_byte(uint8_t *out) {
  for (int t = 0; t < 20000; t++) {
    if (inb(0x64) & 0x01) {
      *out = inb(0x60);
      return 1;
    }
    io_wait();
  }
  return 0;
}

static int syn_sliced(uint8_t arg) {
  if (!mouse_cmd(0xE6))
    return 0;
  for (int i = 6; i >= 0; i -= 2)
    if (!mouse_cmd(0xE8) || !mouse_cmd((arg >> i) & 3))
      return 0;
  return 1;
}

static int syn_query(uint8_t q, uint8_t out[3]) {
  if (!syn_sliced(q) || !mouse_cmd(0xE9))
    return 0;
  for (int i = 0; i < 3; i++)
    if (!mouse_read_byte(&out[i]))
      return 0;
  return 1;
}

// Devuelve 1 si el touchpad es Synaptics y quedo en modo absoluto.
static int syn_try_init(void) {
  char v[8];
  if (cmdline_get("ps2.synaptics", v, sizeof(v)) && v[0] == '0')
    return 0;
  uint8_t id[3] = {0, 0, 0};
  if (!syn_query(0x00, id) || id[1] != 0x47)
    return 0;
  uint8_t caps[3] = {0, 0, 0};
  int have_caps = syn_query(0x02, caps);
  LOG_INFO("[PS2] Synaptics: id=%02x %02x %02x caps=%02x %02x %02x (%s)", id[0], id[1], id[2],
           caps[0], caps[1], caps[2], have_caps ? "ok" : "sin caps");
  // Modo: absoluto + W (ancho del dedo: distingue uno de dos dedos).
  if (!syn_sliced(0x81) || !mouse_cmd(0xF3) || !mouse_cmd(20)) {
    LOG_WARN("[PS2] Synaptics: no acepto el modo absoluto; sigo como raton normal");
    mouse_cmd(0xF6); // valores por omision
    return 0;
  }
  syn_mode = 1;
  syn_idx = 0;
  return 1;
}

// ps2.aur (modo usuario) ya dejo el touchpad en modo absoluto: pasar a
// interpretar paquetes de 6 bytes.
void ps2_set_synaptics(int on) {
  syn_clickpad = (on & 2) != 0;
  syn_multi = (on & 4) != 0;
  syn_held = 0;
  syn_mode = on ? 1 : 0;
  syn_idx = 0;
  mouse_cycle = 0;
}

static void mouse_emit(int dx, int dy, uint8_t btn, int wheel, int hwheel) {
  input_event_t ev;
  ev.type = INPUT_EV_MOUSE;
  ev.code = btn;
  ev.value = (int16_t)dx;
  ev.value2 = (int16_t)dy;
  ev.timestamp = (uint32_t)tick_count;
  input_push(&ev);
  evdev_mouse_report((int16_t)dx, (int16_t)dy, btn);
  if (wheel || hwheel) {
    evdev_mouse_wheel(wheel, hwheel);
    if (wheel) {
      input_event_t wev = {.type = INPUT_EV_WHEEL,
                           .value = (int16_t)wheel,
                           .timestamp = (uint32_t)tick_count};
      input_push(&wev);
    }
  }
}

static int syn_abs(int v) { return v < 0 ? -v : v; }

static void syn_packet(const uint8_t *b) {
  int w = ((b[0] & 0x30) >> 2) | ((b[0] & 0x04) >> 1) | ((b[3] & 0x04) >> 2);
  int x = b[4] | ((b[1] & 0x0F) << 8) | ((b[3] & 0x10) << 8);
  int y = b[5] | ((b[1] & 0xF0) << 4) | ((b[3] & 0x20) << 7);
  int z = b[2];
  if (w == 3) {
    // Pass-through: paquete PS/2 de la palanca (o raton externo) dentro del
    // Synaptics. Sus botones se mantienen hasta el siguiente paquete suyo.
    int dx = b[4] - ((b[1] & 0x10) ? 256 : 0);
    int dy = b[5] - ((b[1] & 0x20) ? 256 : 0);
    syn_stick_btn = (uint8_t)(b[1] & 0x07);
    mouse_emit(dx, -dy, syn_stick_btn, 0, 0);
    return;
  }
  uint8_t btn = (uint8_t)((b[0] & 0x01) | ((b[0] & 0x02) ? 0x02 : 0));
  if (syn_clickpad && ((b[0] ^ b[3]) & 0x01))
    btn |= 0x01; // el clic fisico de un ClickPad llega como XOR de los bits izquierdos
  if (btn & 0x01) {
    // ClickPad: no hay boton derecho; se decide por la zona donde esta el dedo al pulsar
    // (esquina inferior derecha = derecho, parte baja central = medio). Ejes tipicos de
    // Synaptics: x 1472..5472, y 1408..4448 (y crece hacia arriba).
    if (syn_clickpad && !syn_held) {
      if (y < 2000 && x > 4000)
        syn_held = 0x02;
      else if (y < 2000 && x > 3000)
        syn_held = 0x04;
      else
        syn_held = 0x01;
    }
    if (syn_clickpad)
      btn = (uint8_t)((btn & ~0x01) | syn_held);
  } else {
    syn_held = 0;
  }
  btn |= syn_stick_btn;
  int touching = z >= 25;
  // w: 0 = dos dedos, 1 = tres o mas, 2 = otros usos; >= 4 un dedo (cuanto mas
  // ancho mas grande). Los valores 1 y 2 se tratan como un dedo.
  int fingers = (w == 0 && syn_multi) ? 2 : 1;

  if (!touching) {
    if (syn_touch) { // se levanto el dedo: un toque corto = clic izquierdo
      if (syn_maxfingers == 1 && syn_packets <= 30 && syn_moved < 200 && !btn) {
        mouse_emit(0, 0, 1, 0, 0);
        syn_tap_btn = 1;
      }
    }
    syn_touch = 0;
    syn_edge = 0;
    syn_fingers = 0;
    syn_scroll_x = syn_scroll_y = 0;
    syn_acc_x = syn_acc_y = 0;
    if (syn_tap_btn) { // soltar el boton en el paquete siguiente
      syn_tap_btn = 0;
      mouse_emit(0, 0, 0, 0, 0);
    } else if (btn) {
      mouse_emit(0, 0, btn, 0, 0);
    } else {
      mouse_emit(0, 0, 0, 0, 0);
    }
    return;
  }
  if (!syn_touch) {
    syn_touch = 1;
    syn_fingers = fingers;
    syn_px = x;
    syn_py = y;
    syn_packets = 0;
    syn_moved = 0;
    syn_maxfingers = fingers;
    syn_acc_x = syn_acc_y = 0;
    syn_scroll_x = syn_scroll_y = 0;
    syn_edge = !syn_multi && x > 5000 && y > 1900; // sin multitoque: borde derecho = scroll
    mouse_emit(0, 0, btn, 0, 0);
    return;
  }
  syn_packets++;
  if (fingers != syn_fingers) { // cambio de dedos: la posicion salta; se reengancha
    syn_fingers = fingers;
    syn_px = x;
    syn_py = y;
    syn_scroll_x = syn_scroll_y = 0;
    if (fingers > syn_maxfingers)
      syn_maxfingers = fingers;
    mouse_emit(0, 0, btn, 0, 0);
    return;
  }
  int ddx = x - syn_px, ddy = y - syn_py;
  syn_px = x;
  syn_py = y;
  if (syn_abs(ddx) > 800 || syn_abs(ddy) > 800) { // salto espurio
    mouse_emit(0, 0, btn, 0, 0);
    return;
  }
  syn_moved += syn_abs(ddx) + syn_abs(ddy);
  if (fingers == 2 || syn_edge) {
    // Scroll: unos 250 puntos del touchpad por muesca. Dedos hacia arriba =
    // contenido hacia abajo (como una rueda hacia el usuario).
    syn_scroll_y += ddy;
    syn_scroll_x += ddx;
    int wheel = 0, hwheel = 0;
    while (syn_scroll_y >= 250) {
      wheel -= 1;
      syn_scroll_y -= 250;
    }
    while (syn_scroll_y <= -250) {
      wheel += 1;
      syn_scroll_y += 250;
    }
    while (syn_scroll_x >= 250) {
      hwheel += 1;
      syn_scroll_x -= 250;
    }
    while (syn_scroll_x <= -250) {
      hwheel -= 1;
      syn_scroll_x += 250;
    }
    mouse_emit(0, 0, btn, wheel, hwheel);
    return;
  }
  // Un dedo: movimiento (el eje Y del touchpad crece hacia arriba), 3/8 de pixel por punto.
  syn_acc_x += ddx * 3;
  syn_acc_y += -ddy * 3;
  int dx = syn_acc_x / 8, dy = syn_acc_y / 8;
  syn_acc_x -= dx * 8;
  syn_acc_y -= dy * 8;
  mouse_emit(dx, dy, btn, 0, 0);
}

static void syn_byte(uint8_t data) {
  if (syn_idx == 0 && (data & 0xC8) != 0x80)
    return; // fuera de sincronia
  if (syn_idx == 3 && (data & 0xC8) != 0xC0) {
    syn_idx = ((data & 0xC8) == 0x80) ? 1 : 0;
    if (syn_idx)
      syn_buf[0] = data;
    return;
  }
  syn_buf[syn_idx++] = data;
  if (syn_idx == 6) {
    syn_idx = 0;
    syn_packet(syn_buf);
  }
}

static void process_mouse_byte(uint8_t data) {
  if (syn_mode) {
    syn_byte(data);
    return;
  }
  switch (mouse_cycle) {
  case 0:
    if (data & 0x08) {
      mouse_packet[0] = data;
      mouse_cycle = 1;
    }
    break;
  case 1:
    mouse_packet[1] = data;
    mouse_cycle = 2;
    break;
  case 2:
    mouse_packet[2] = data;
    if (mouse_has_wheel) {
      mouse_cycle = 3; // falta el byte Z
      break;
    }
    /* fallthrough */
  case 3: {
    int wheel = 0;
    if (mouse_cycle == 3) {
      int z = data & 0x0F; // desplazamiento en los 4 bits bajos, con signo
      if (z & 0x08)
        z -= 16;
      wheel = -z; // PS/2: + = hacia el usuario; evdev: + = hacia arriba
    }
    mouse_cycle = 0;

    if (mouse_packet[0] & 0xC0)
      break;

    int16_t raw_x = mouse_packet[1];
    int16_t raw_y = mouse_packet[2];
    if (mouse_packet[0] & 0x10)
      raw_x |= 0xFF00;
    if (mouse_packet[0] & 0x20)
      raw_y |= 0xFF00;
    raw_y = -raw_y;
    uint8_t btn = mouse_packet[0] & 0x07;

    input_event_t ev;
    ev.type = INPUT_EV_MOUSE;
    ev.code = btn;
    ev.value = raw_x;
    ev.value2 = raw_y;
    ev.timestamp = (uint32_t)tick_count;
    input_push(&ev);
    evdev_mouse_report(raw_x, raw_y, btn);
    if (wheel) {
      evdev_mouse_wheel(wheel, 0);
      input_event_t wev = {.type = INPUT_EV_WHEEL,
                           .value = (int16_t)wheel,
                           .timestamp = (uint32_t)tick_count};
      input_push(&wev); // compositor: rueda hacia las apps nativas
    }
    break;
  }
  }
}

// ===========================================================================
// Tarea dedicada
// ===========================================================================
static void ps2_thread(void) {
  LOG_INFO("[PS2] Tarea de procesamiento iniciada");

  while (1) {
    wait_event(&ps2_wq, ps2_has_byte, NULL);

    while (byte_tail != byte_head) {
      uint8_t b = byte_queue[byte_tail];
      int is_mouse = byte_is_mouse[byte_tail];
      byte_tail = (byte_tail + 1) % PS2_BYTE_QUEUE_SIZE;

      if (is_mouse)
        process_mouse_byte(b);
      else
        process_keyboard_byte(b);
    }
  }
}

// ===========================================================================
// Init del driver
// ===========================================================================
static int ps2_init_impl(void) {
  LOG_INFO("[PS2] Inicializando controlador PS/2...");

  wait_queue_init(&ps2_wq);

  if (ps2_user_mode()) {
    if (aur_bus_launch("/usr/lib/aur/ps2.aur") == 0) {
      LOG_INFO("[PS2] modo usuario activo, cediendo el i8042 a ps2.aur");
      if (!sched_create_task(ps2_thread)) {
        LOG_ERR("[PS2] No se pudo crear la tarea de procesamiento");
        return -1;
      }
      return 0;
    }
    LOG_WARN("[PS2] no se pudo lanzar ps2.aur; usando el driver de kernel");
  }

  wait_input_buffer_empty();
  outb(0x64, 0xA8);
  drain_output();

  wait_input_buffer_empty();
  outb(0x64, 0x20);
  if (wait_output_buffer_full()) {
    uint8_t cmd = inb(0x60);
    cmd |= 0x03;
    cmd &= ~0x30;
    wait_input_buffer_empty();
    outb(0x64, 0x60);
    wait_input_buffer_empty();
    outb(0x60, cmd);
  }

  int synaptics = syn_try_init();
  // Secuencia magica del IntelliMouse (sample rate 200, 100, 80) y lectura del
  // ID: 3 = el raton tiene rueda y envia paquetes de 4 bytes.
  if (!synaptics) {
    static const uint8_t magic[] = {0xF3, 200, 0xF3, 100, 0xF3, 80, 0xF2};
    int ok = 1;
    for (unsigned i = 0; i < sizeof(magic) && ok; i++) {
      wait_input_buffer_empty();
      outb(0x64, 0xD4);
      wait_input_buffer_empty();
      outb(0x60, magic[i]);
      ok = 0;
      for (int t = 0; t < 10000; t++) {
        uint8_t s = inb(0x64);
        if ((s & 0x01) && (s & 0x20)) {
          ok = inb(0x60) == 0xFA;
          break;
        }
        io_wait();
      }
    }
    if (ok) {
      for (int t = 0; t < 10000; t++) {
        uint8_t s = inb(0x64);
        if ((s & 0x01) && (s & 0x20)) {
          mouse_has_wheel = inb(0x60) == 3;
          break;
        }
        io_wait();
      }
    }
    if (mouse_has_wheel)
      LOG_INFO("[PS2] IntelliMouse detectado (rueda)");
  }

  int retries = 3, ack_ok = 0;
  while (retries--) {
    wait_input_buffer_empty();
    outb(0x64, 0xD4);
    wait_input_buffer_empty();
    outb(0x60, 0xF4);

    for (int i = 0; i < 10000; i++) {
      uint8_t s = inb(0x64);
      if ((s & 0x01) && (s & 0x20)) {
        if (inb(0x60) == 0xFA) {
          ack_ok = 1;
          break;
        }
      }
      io_wait();
    }
    if (ack_ok)
      break;
  }
  if (ack_ok)
    LOG_INFO("[PS2] Mouse habilitado (ACK 0xF4)");
  else
    LOG_WARN("[PS2] Mouse no respondió al comando 0xF4");

  irq_install_handler(1, ps2_keyboard_irq);
  irq_install_handler(12, ps2_mouse_irq);

  if (!sched_create_task(ps2_thread)) {
    LOG_ERR("[PS2] No se pudo crear la tarea de procesamiento");
    return -1;
  }

  return 0;
}

struct driver ps2_driver = {
    .name = "ps2",
    .depends = NULL, // sin deps
    .init = ps2_init_impl,
    .shutdown = NULL,
};