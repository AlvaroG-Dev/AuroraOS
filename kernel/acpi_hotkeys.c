// kernel/acpi_hotkeys.c — teclas de funcion que llegan por ACPI.
//
// En un portatil las teclas Fn+brillo/volumen no siempre son scancodes: el EC
// levanta SCI_EVT, el SO lee el numero de consulta y ejecuta _Qxx, y ese metodo
// hace Notify() sobre un dispositivo:
//   - salida de video (0x85..0x89): subir/bajar brillo (ACPI 6, B.7);
//   - dispositivo de Toshiba (TOS1900/TOS620x, 0x80): hay que preguntarle a la
//     BIOS que tecla fue. Parte de brillo y teclas de toshiba_acpi de Linux.
//
// Los avisos se encolan y los atiende un hilo propio: Notify llega con el
// interprete AML en marcha y no se puede evaluar otro metodo desde ahi.
#include "acpi_hotkeys.h"
#include "ksymtab.h"
#include "acpi_aml.h"
#include "backlight.h"
#include "cmdline.h"
#include "evdev.h"
#include "klog.h"
#include "kthread.h"
#include "sched.h"
#include "spinlock.h"
#include "string.h"
#include "wait.h"

enum { EV_NOTIFY, EV_QUERY, EV_FN };
typedef struct {
  int kind;
  uint32_t value;
  char path[96];
} hk_ev_t;

#define HK_RING 32
static hk_ev_t g_ring[HK_RING];
static volatile unsigned g_head, g_tail;
static spinlock_t g_lock;
static wait_queue_t g_wq;
static int g_started;
static char g_ec_path[96];
static int g_logged;

static void push(int kind, uint32_t value, const char *path) {
  if (!g_started)
    return;
  unsigned long fl = spin_lock_irqsave(&g_lock);
  if (g_head - g_tail < HK_RING) {
    hk_ev_t *e = &g_ring[g_head % HK_RING];
    e->kind = kind;
    e->value = value;
    e->path[0] = 0;
    if (path) {
      strncpy(e->path, path, sizeof(e->path) - 1);
      e->path[sizeof(e->path) - 1] = 0;
    }
    g_head++;
  }
  spin_unlock_irqrestore(&g_lock, fl);
  wake_up_all(&g_wq);
}

static void on_notify(const char *path, uint32_t value) {
  push(EV_NOTIFY, value, path);
}

void acpi_hotkeys_set_ec(const char *path) {
  strncpy(g_ec_path, path, sizeof(g_ec_path) - 1);
}

void acpi_hotkeys_query(int q) { push(EV_QUERY, (uint32_t)q, NULL); }

/* ---------------- Toshiba (HCI/SCI) ---------------- */
#define HCI_SET 0xff00
#define HCI_GET 0xfe00
#define SCI_OPEN 0xf100
#define SCI_CLOSE 0xf200
#define SCI_GET 0xf300
#define TOS_SUCCESS 0x0000
#define TOS_SUCCESS2 0x0001
#define TOS_OPEN_CLOSE_OK 0x0044
#define TOS_FAILURE 0x1000
#define TOS_NOT_SUPPORTED 0x8000
#define TOS_ALREADY_OPEN 0x8100
#define TOS_FIFO_EMPTY 0x8c00
#define HCI_TR_BACKLIGHT 0x0005
#define HCI_SYSTEM_EVENT 0x0016
#define HCI_HOTKEY_EVENT 0x001e
#define HCI_LCD_BRIGHTNESS 0x002a
#define HCI_SYSTEM_INFO 0xc000
#define SCI_KBD_FUNCTION_KEYS 0x0522
#define HOTKEY_ENABLE 0x09
#define HOTKEY_ENABLE_QUICKSTART 0x05
#define HOTKEY_SPECIAL_FUNCTIONS 0x10
#define LCD_SHIFT 13 // 3 bits altos de 16: 8 niveles
#define LCD_LEVELS 8

static struct {
  int present;
  char path[96];
  char hci[110];    // GHCI o SPFC
  char info[110];   // metodo INFO, vacio si no hay
  char ntfy[110];   // NTFY del EC, vacio si no hay
  int sys_event;    // las teclas se leen con HCI_SYSTEM_EVENT
  int alt_keymap;   // teclado nuevo ("Special Functions")
  int tr_backlight; // panel transflectivo: un nivel mas
} g_tos;

static uint32_t tci(uint32_t op, uint32_t reg, uint32_t a, uint32_t out[6]) {
  uint64_t in[6] = {op, reg, a, 0, 0, 0};
  uint32_t rc = TOS_FAILURE;
  memset(out, 0, 6 * sizeof(out[0]));
  aml_scratch_begin();
  aml_object_t *r = aml_eval_int_args(g_tos.hci, in, 6);
  if (r && r->type == AML_PACKAGE && r->package.count >= 1 &&
      r->package.count <= 6) {
    for (uint32_t i = 0; i < r->package.count; i++)
      out[i] = (uint32_t)aml_to_integer(r->package.elems[i]);
    rc = out[0];
  }
  aml_scratch_end();
  return rc;
}

static uint32_t hci_write(uint32_t reg, uint32_t v) {
  uint32_t out[6];
  return tci(HCI_SET, reg, v, out);
}

static uint32_t hci_read(uint32_t reg, uint32_t *v) {
  uint32_t out[6];
  uint32_t rc = tci(HCI_GET, reg, 0, out);
  *v = out[2];
  return rc;
}

static int tos_get(void *ctx) {
  (void)ctx;
  uint32_t v;
  int extra = 0;
  if (g_tos.tr_backlight) {
    if (hci_read(HCI_TR_BACKLIGHT, &v) != TOS_SUCCESS)
      return -5;
    if (v)
      return 0;
    extra = 1;
  }
  if (hci_read(HCI_LCD_BRIGHTNESS, &v) != TOS_SUCCESS)
    return -5;
  return extra + (int)((v & 0xFFFF) >> LCD_SHIFT);
}

static int tos_set(void *ctx, int val) {
  (void)ctx;
  if (g_tos.tr_backlight) {
    // set_tr_backlight_status(!value) escribe el valor negado.
    if (hci_write(HCI_TR_BACKLIGHT, val ? 1 : 0) != TOS_SUCCESS)
      return -5;
    if (val)
      val--;
  }
  return hci_write(HCI_LCD_BRIGHTNESS, (uint32_t)val << LCD_SHIFT) == TOS_SUCCESS
             ? 0
             : -5;
}

typedef struct {
  uint16_t code, key;
} keymap_t;
static const keymap_t tos_keys[] = {
    {0x9e, 247 /* RFKILL */},      {0x101, LKEY_MUTE},
    {0x102, 419 /* ZOOMOUT */},    {0x103, 418 /* ZOOMIN */},
    {0x10f, 15 /* TAB */},         {0x12c, 228 /* KBDILLUMTOGGLE */},
    {0x139, 420 /* ZOOMRESET */},  {0x13b, 152 /* COFFEE */},
    {0x13c, 236 /* BATTERY */},    {0x13d, 142 /* SLEEP */},
    {0x13e, 205 /* SUSPEND */},    {0x13f, 227 /* SWITCHVIDEOMODE */},
    {0x140, LKEY_BRIGHTNESSDOWN},  {0x141, LKEY_BRIGHTNESSUP},
    {0x142, 238 /* WLAN */},       {0x143, 0x212 /* TOUCHPAD_TOGGLE */},
    {0x17f, 0x1d0 /* FN */},       {0xb05, 149 /* PROG2 */},
    {0xb06, 150 /* WWW */},        {0xb07, 155 /* MAIL */},
    {0xb30, 128 /* STOP */},       {0xb31, 165 /* PREVIOUSSONG */},
    {0xb32, 163 /* NEXTSONG */},   {0xb33, 164 /* PLAYPAUSE */},
    {0xb5a, 226 /* MEDIA */},      {0, 0}};
static const keymap_t tos_keys_alt[] = {
    {0x102, 419}, {0x103, 418},
    {0x12c, 228}, {0x139, 420},
    {0x13c, LKEY_BRIGHTNESSDOWN}, {0x13d, LKEY_BRIGHTNESSUP},
    {0x13e, 227}, {0x13f, 0x212},
    {0x157, LKEY_MUTE}, {0x158, 238}, {0, 0}};

static void tos_key(uint32_t code) {
  if (code == 0x100 || (code & 0x80))
    return; // solo pulsaciones
  for (const keymap_t *k = g_tos.alt_keymap ? tos_keys_alt : tos_keys; k->code; k++)
    if (k->code == code) {
      evdev_kbd_tap(k->key);
      return;
    }
  if (g_logged++ < 60)
    LOG_INFO("[toshiba] tecla desconocida 0x%x", code);
}

static void tos_process(void) {
  if (g_tos.info[0]) {
    uint64_t v = 0;
    aml_scratch_begin();
    int rc = aml_get_integer(g_tos.info, &v);
    aml_scratch_end();
    if (!rc && v)
      tos_key((uint32_t)v);
    return;
  }
  if (!g_tos.sys_event)
    return;
  for (int retries = 3, n = 0; retries > 0 && n < 16; n++) {
    uint32_t v, rc = hci_read(HCI_SYSTEM_EVENT, &v);
    if (rc == TOS_FIFO_EMPTY)
      break;
    if (rc == TOS_SUCCESS) {
      tos_key(v);
      continue;
    }
    if (rc == TOS_NOT_SUPPORTED)
      hci_write(HCI_SYSTEM_EVENT, 1); // a veces se desactivan solos
    retries--;
  }
}

static void tos_init(void) {
  static const char *const hids[] = {"TOS6200", "TOS6207", "TOS6208", "TOS1900"};
  // 59142400-C6A3-40FA-BADB-8A2652834100: teclas por WMI, no por HCI.
  static const uint8_t wmi[16] = {0x00, 0x24, 0x14, 0x59, 0xA3, 0xC6, 0xFA, 0x40,
                                  0xBA, 0xDB, 0x8A, 0x26, 0x52, 0x83, 0x41, 0x00};
  unsigned i;
  for (i = 0; i < 4; i++)
    if (!aml_find_hid(hids[i], g_tos.path, sizeof(g_tos.path)))
      break;
  if (i == 4)
    return;
  snprintf(g_tos.hci, sizeof(g_tos.hci), "%s.GHCI", g_tos.path);
  if (!aml_method_exists(g_tos.hci))
    snprintf(g_tos.hci, sizeof(g_tos.hci), "%s.SPFC", g_tos.path);
  if (!aml_method_exists(g_tos.hci)) {
    LOG_INFO("[toshiba] %s en %s sin GHCI/SPFC", hids[i], g_tos.path);
    return;
  }
  g_tos.present = 1;

  uint32_t out[6], v, special = 0;
  int fkeys = 0;
  uint32_t rc = tci(SCI_OPEN, 0, 0, out);
  if (rc == TOS_OPEN_CLOSE_OK || rc == TOS_ALREADY_OPEN || rc == TOS_NOT_SUPPORTED) {
    rc = tci(SCI_GET, SCI_KBD_FUNCTION_KEYS, 0, out);
    fkeys = rc == TOS_SUCCESS || rc == TOS_SUCCESS2;
    special = out[2];
    tci(SCI_CLOSE, 0, 0, out);
  }

  int keys = 0;
  char p[110];
  snprintf(p, sizeof(p), "%s.ENAB", g_tos.path);
  if (aml_wmi_has_guid(wmi)) {
    LOG_INFO("[toshiba] teclas por WMI: las da la BIOS, no el HCI");
  } else if (aml_method_exists(p)) {
    aml_scratch_begin();
    aml_eval(p);
    aml_scratch_end();
    // Como toshiba_acpi con hci_hotkey_quickstart=-1 en modelos sin apuntar.
    rc = hci_write(HCI_HOTKEY_EVENT,
                   fkeys && special ? HOTKEY_SPECIAL_FUNCTIONS : HOTKEY_ENABLE);
    if (rc != TOS_FAILURE && rc != TOS_NOT_SUPPORTED) {
      uint32_t type = 0;
      if (tci(HCI_GET, HCI_SYSTEM_INFO, 3, out) == TOS_SUCCESS)
        type = out[3];
      g_tos.alt_keymap = type != 0x10 && fkeys;
      snprintf(g_tos.info, sizeof(g_tos.info), "%s.INFO", g_tos.path);
      if (!aml_method_exists(g_tos.info)) {
        g_tos.info[0] = 0;
        g_tos.sys_event = hci_write(HCI_SYSTEM_EVENT, 1) == TOS_SUCCESS;
      }
      keys = g_tos.info[0] || g_tos.sys_event;
      snprintf(p, sizeof(p), "%s.NTFY", g_ec_path);
      if (keys && g_ec_path[0] && aml_method_exists(p))
        strcpy(g_tos.ntfy, p);
    }
  }

  // Brillo: solo si se puede leer y escribir, como hace Linux.
  g_tos.tr_backlight = hci_read(HCI_TR_BACKLIGHT, &v) == TOS_SUCCESS;
  int b = tos_get(NULL), bl = 0;
  if (b >= 0) {
    if (g_tos.tr_backlight && b == 0)
      b = 1;
    if (!tos_set(NULL, b)) {
      static const kbl_ops_t ops = {tos_get, tos_set};
      bl = kbl_register("toshiba", KBL_PLATFORM,
                        LCD_LEVELS - 1 + g_tos.tr_backlight, &ops, NULL, 0) >= 0;
    }
  }
  LOG_INFO("[toshiba] %s en %s: brillo %s, teclas %s%s%s", hids[i], g_tos.path,
           bl ? "si" : "no", keys ? "si" : "no",
           g_tos.alt_keymap ? " (teclado nuevo)" : "",
           g_tos.ntfy[0] ? " (NTFY)" : "");
}

int acpi_hotkeys_fn_key(void) {
  if (!g_tos.ntfy[0])
    return 0;
  push(EV_FN, 0, NULL);
  return 1;
}

/* ---------------- hilo ---------------- */
// 1 si `path` es una salida de video: tiene _BCM o cuelga de una GPU con _DOS.
static int is_video_output(const char *path) {
  char p[110];
  snprintf(p, sizeof(p), "%s._BCM", path);
  if (aml_method_exists(p))
    return 1;
  snprintf(p, sizeof(p), "%s", path);
  int dot = -1;
  for (int i = 0; p[i]; i++)
    if (p[i] == '.')
      dot = i;
  if (dot < 0)
    return 0;
  strcpy(p + dot, "._DOS");
  return aml_method_exists(p);
}

static void handle_notify(const char *path, uint32_t v) {
  if (g_logged++ < 60)
    LOG_INFO("[ACPI] Notify(%s, 0x%x)", path, v);
  if (g_tos.present && v == 0x80 && !strcmp(path, g_tos.path)) {
    tos_process();
    return;
  }
  if (v < 0x85 || v > 0x89 || !is_video_output(path))
    return;
  int pct;
  switch (v) {
  case 0x86:
    evdev_kbd_tap(LKEY_BRIGHTNESSUP);
    break;
  case 0x87:
    evdev_kbd_tap(LKEY_BRIGHTNESSDOWN);
    break;
  case 0x85: // recorrer: al llegar arriba vuelve al minimo
    pct = kbl_get_percent();
    if (pct >= 100)
      kbl_set_percent(5);
    else
      evdev_kbd_tap(LKEY_BRIGHTNESSUP);
    break;
  default: // 0x88 minimo, 0x89 apagar: nunca se deja el panel a oscuras
    kbl_set_percent(5);
    break;
  }
}

// Drivers que quieren los avisos de su propio dispositivo (Notify(DEV, valor)).
#define HK_LISTENERS 8
static struct {
  char path[96];
  void (*fn)(void *data, uint32_t value);
  void *data;
} g_listeners[HK_LISTENERS];

int acpi_notify_listen(const char *path, void (*fn)(void *, uint32_t),
                       void *data) {
  if (!path || !fn || strlen(path) >= sizeof(g_listeners[0].path))
    return -1;
  unsigned long fl = spin_lock_irqsave(&g_lock);
  int r = -1;
  for (int i = 0; i < HK_LISTENERS && r; i++)
    if (!g_listeners[i].fn) {
      strcpy(g_listeners[i].path, path);
      g_listeners[i].data = data;
      g_listeners[i].fn = fn;
      r = 0;
    }
  spin_unlock_irqrestore(&g_lock, fl);
  return r;
}

void acpi_notify_unlisten(const char *path, void (*fn)(void *, uint32_t)) {
  unsigned long fl = spin_lock_irqsave(&g_lock);
  for (int i = 0; i < HK_LISTENERS; i++)
    if (g_listeners[i].fn == fn && !strcmp(g_listeners[i].path, path))
      g_listeners[i].fn = NULL;
  spin_unlock_irqrestore(&g_lock, fl);
}

KEXPORT_SYMBOL(acpi_notify_listen);
KEXPORT_SYMBOL(acpi_notify_unlisten);

static bool tell_listeners(const char *path, uint32_t value) {
  bool any = false;
  for (int i = 0; i < HK_LISTENERS; i++) {
    unsigned long fl = spin_lock_irqsave(&g_lock);
    void (*fn)(void *, uint32_t) = g_listeners[i].fn;
    void *data = g_listeners[i].data;
    bool mine = fn && !strcmp(g_listeners[i].path, path);
    spin_unlock_irqrestore(&g_lock, fl);
    if (mine) {
      fn(data, value);
      any = true;
    }
  }
  return any;
}

static bool has_event(void *a) {
  (void)a;
  return g_head != g_tail;
}

static int hotkeys_thread(void *arg) {
  (void)arg;
  tos_init();
  for (;;) {
    wait_event(&g_wq, has_event, NULL);
    unsigned long fl = spin_lock_irqsave(&g_lock);
    hk_ev_t e = g_ring[g_tail % HK_RING];
    g_tail++;
    spin_unlock_irqrestore(&g_lock, fl);
    char p[110];
    switch (e.kind) {
    case EV_QUERY:
      snprintf(p, sizeof(p), "%s._Q%02X", g_ec_path, e.value);
      if (g_ec_path[0] && aml_method_exists(p)) {
        aml_scratch_begin();
        aml_eval(p);
        aml_scratch_end();
      }
      break;
    case EV_FN:
      aml_scratch_begin();
      aml_eval(g_tos.ntfy);
      aml_scratch_end();
      break;
    default:
      if (!tell_listeners(e.path, e.value))
        handle_notify(e.path, e.value);
    }
  }
  return 0;
}

void acpi_hotkeys_start(void) {
  char v[8];
  if (g_started)
    return;
  if (cmdline_get("acpi.hotkeys", v, sizeof(v)) && !strcmp(v, "0")) {
    LOG_INFO("[ACPI] teclas de funcion desactivadas por acpi.hotkeys=0");
    return;
  }
  spin_init(&g_lock);
  wait_queue_init(&g_wq);
  g_started = 1;
  aml_set_notify_handler(on_notify);
  if (!kthread_run(hotkeys_thread, NULL, "acpi-hotkeys"))
    g_started = 0;
}
