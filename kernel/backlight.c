// kernel/backlight.c — registro de proveedores de brillo y ACPI video.
// Ver backlight.h.
#include "backlight.h"
#include "acpi_aml.h"
#include "acpi_hotkeys.h"
#include "cmdline.h"
#include "heap.h"
#include "klog.h"
#include "kthread.h"
#include "mutex.h"
#include "spinlock.h"
#include "string.h"
#include "gfx/compositor.h"
#include "sysfs_dyn.h"
#include "wait.h"

#define KBL_MAX 10

typedef struct {
  int used;
  char name[24];
  int type, max;
  kbl_ops_t ops;
  void *ctx;
  int published;
  int cached; // ultimo valor conocido (para lectura sin tocar el hardware)
} kbl_t;

static kbl_t g_bl[KBL_MAX];
static spinlock_t g_lock;
static volatile uint32_t g_gen;
static int g_inited;
static int g_started;
static wait_queue_t g_wq;
static volatile int g_pending = -1; // porcentaje pedido, -1 = nada
static volatile int g_want = -1;    // porcentaje elegido por el usuario
static volatile int g_refresh;      // hay proveedores nuevos sin leer
static mutex_t g_set_mutex;

static void kbl_init_once(void) {
  if (g_inited)
    return;
  g_inited = 1;
  spin_init(&g_lock);
  wait_queue_init(&g_wq);
  mutex_init(&g_set_mutex);
}

// El brillo cambio sin que lo pidiera el panel: repinta el deslizador si se ve.
static void kbl_changed(void) {
  g_gen++;
  compositor_notify_clock_tick();
}

static int active(void);

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ---------------- /sys/class/backlight de los proveedores propios ---------------- */
enum { A_BRIGHTNESS, A_MAX, A_ACTUAL, A_TYPE };

static long sysfs_show(void *ctx, char *buf, size_t size) {
  int id = (int)((intptr_t)ctx >> 8), attr = (int)((intptr_t)ctx & 0xFF);
  if (id < 0 || id >= KBL_MAX || !g_bl[id].used)
    return -19;
  kbl_t *b = &g_bl[id];
  int v;
  switch (attr) {
  case A_MAX:
    return snprintf(buf, size, "%d\n", b->max);
  case A_TYPE:
    return snprintf(buf, size, "%s\n",
                    b->type == KBL_RAW ? "raw" : b->type == KBL_PLATFORM ? "platform" : "firmware");
  default:
    v = b->ops.get ? b->ops.get(b->ctx) : b->cached;
    if (v < 0)
      v = b->cached;
    return snprintf(buf, size, "%d\n", v);
  }
}

static long sysfs_store(void *ctx, const char *buf, size_t len) {
  int id = (int)((intptr_t)ctx >> 8);
  if (id < 0 || id >= KBL_MAX || !g_bl[id].used)
    return -19;
  kbl_t *b = &g_bl[id];
  long v = 0;
  size_t i = 0;
  while (i < len && (buf[i] == ' ' || buf[i] == '\t'))
    i++;
  if (i >= len || buf[i] < '0' || buf[i] > '9')
    return -22;
  for (; i < len && buf[i] >= '0' && buf[i] <= '9'; i++)
    v = v * 10 + (buf[i] - '0');
  if (v > b->max)
    return -22;
  if (!b->ops.set || b->ops.set(b->ctx, (int)v))
    return -5;
  b->cached = (int)v;
  if (id == active())
    g_want = kbl_get_percent();
  kbl_changed();
  return (long)len;
}

static void publish_sysfs(int id) {
  static const sysfs_dyn_attr_ops_t ro = {sysfs_show, NULL};
  static const sysfs_dyn_attr_ops_t rw = {sysfs_show, sysfs_store};
  char p[96];
  const char *n = g_bl[id].name;
  snprintf(p, sizeof(p), "class/backlight/%s/brightness", n);
  sysfs_dyn_add_attr(p, &rw, (void *)(intptr_t)((id << 8) | A_BRIGHTNESS), 0644);
  snprintf(p, sizeof(p), "class/backlight/%s/actual_brightness", n);
  sysfs_dyn_add_attr(p, &ro, (void *)(intptr_t)((id << 8) | A_ACTUAL), 0444);
  snprintf(p, sizeof(p), "class/backlight/%s/max_brightness", n);
  sysfs_dyn_add_attr(p, &ro, (void *)(intptr_t)((id << 8) | A_MAX), 0444);
  snprintf(p, sizeof(p), "class/backlight/%s/type", n);
  sysfs_dyn_add_attr(p, &ro, (void *)(intptr_t)((id << 8) | A_TYPE), 0444);
}

/* ---------------- registro ---------------- */
int kbl_register(const char *name, int type, int max, const kbl_ops_t *ops, void *ctx,
                 int published) {
  kbl_init_once();
  if (!name || !ops || max <= 0)
    return -22;
  unsigned long fl = spin_lock_irqsave(&g_lock);
  int id = -1;
  for (int i = 0; i < KBL_MAX; i++)
    if (!g_bl[i].used) {
      id = i;
      break;
    }
  if (id < 0) {
    spin_unlock_irqrestore(&g_lock, fl);
    return -12;
  }
  kbl_t *b = &g_bl[id];
  memset(b, 0, sizeof(*b));
  strncpy(b->name, name, sizeof(b->name) - 1);
  b->type = type;
  b->max = max;
  b->ops = *ops;
  b->ctx = ctx;
  b->published = published;
  b->cached = -1;
  b->used = 1;
  spin_unlock_irqrestore(&g_lock, fl);
  if (!published)
    publish_sysfs(id);
  // El valor inicial lo lee el hilo: aqui el driver puede tener sus cerrojos.
  g_refresh = 1;
  g_gen++;
  wake_up_all(&g_wq);
  LOG_INFO("[backlight] %s (tipo %d, max %d)", name, type, max);
  return id;
}

void kbl_unregister(int id) {
  if (id < 0 || id >= KBL_MAX || !g_bl[id].used)
    return;
  unsigned long fl = spin_lock_irqsave(&g_lock);
  g_bl[id].used = 0;
  spin_unlock_irqrestore(&g_lock, fl);
  mutex_lock(&g_set_mutex); // espera a que acabe una escritura en curso
  mutex_unlock(&g_set_mutex);
  if (!g_bl[id].published) {
    char p[64];
    snprintf(p, sizeof(p), "class/backlight/%s", g_bl[id].name);
    sysfs_dyn_remove_tree(p);
  }
  g_gen++;
}

void kbl_note(int id, int val) {
  if (id < 0 || id >= KBL_MAX || !g_bl[id].used || g_bl[id].cached == val)
    return;
  g_bl[id].cached = val;
  if (id == active())
    g_want = kbl_get_percent();
  kbl_changed();
}

uint32_t kbl_generation(void) { return g_gen; }

// Proveedor activo, con el orden de Linux (video_detect.c): el nativo del driver
// grafico, luego ACPI video y por ultimo el del fabricante.
static int rank(int type) {
  return type == KBL_RAW ? 0 : type == KBL_FIRMWARE ? 1 : 2;
}
static int active(void) {
  int best = -1;
  for (int i = 0; i < KBL_MAX; i++)
    if (g_bl[i].used && (best < 0 || rank(g_bl[i].type) < rank(g_bl[best].type)))
      best = i;
  return best;
}

int kbl_present(void) { return active() >= 0; }

int kbl_get_percent(void) {
  int id = active();
  if (id < 0)
    return -1;
  kbl_t *b = &g_bl[id];
  int v = b->cached; // sin tocar el hardware: tambien se llama desde el teclado (IRQ)
  if (v < 0)
    return -1;
  return clamp((v * 100 + b->max / 2) / b->max, 0, 100);
}

int kbl_set_percent(int pct) {
  int id = active();
  if (id < 0)
    return -19;
  g_pending = g_want = clamp(pct, 5, 100);
  g_bl[id].cached = (g_pending * g_bl[id].max + 50) / 100; // la barra se mueve al instante
  g_gen++;
  wake_up_all(&g_wq);
  return 0;
}

int kbl_wanted(void) { return g_want; }

void kbl_restore(int pct) {
  if (pct >= 0 && g_want < 0 && kbl_set_percent(pct))
    g_want = clamp(pct, 5, 100); // sin proveedor aun: se aplica al registrarlo
}

int kbl_step(int dir) {
  int p = kbl_get_percent();
  if (p < 0)
    return -19;
  int id = active();
  int max = id >= 0 ? g_bl[id].max : 100;
  int step = max < 10 ? (100 + max - 1) / max : 10; // al menos un nivel
  // Con cached ya actualizado, varias pulsaciones seguidas se acumulan.
  int rc = kbl_set_percent(p + (dir > 0 ? step : -step));
  compositor_notify_clock_tick();
  return rc;
}

static bool has_work(void *a) {
  (void)a;
  return g_pending >= 0 || g_refresh;
}

static int worker(void *arg) {
  (void)arg;
  for (;;) {
    wait_event(&g_wq, has_work, NULL);
    if (g_refresh) {
      g_refresh = 0;
      mutex_lock(&g_set_mutex);
      for (int i = 0; i < KBL_MAX; i++)
        if (g_bl[i].used && g_bl[i].cached < 0 && g_bl[i].ops.get) {
          int v = g_bl[i].ops.get(g_bl[i].ctx);
          if (g_bl[i].cached < 0)
            g_bl[i].cached = v;
        }
      mutex_unlock(&g_set_mutex);
      int id = active();
      if (id >= 0 && g_want >= 0 && g_pending < 0) {
        g_pending = g_want;
        g_bl[id].cached = (g_want * g_bl[id].max + 50) / 100;
      }
      kbl_changed();
    }
    int pct = g_pending;
    g_pending = -1; // si llega otro valor durante la escritura, se aplica en la vuelta siguiente
    int id = active();
    if (pct < 0 || id < 0)
      continue;
    kbl_t *b = &g_bl[id];
    int v = (pct * b->max + 50) / 100;
    if (v < 1)
      v = 1;
    mutex_lock(&g_set_mutex);
    if (b->used) { // con el mutex: kbl_unregister lo espera antes de liberar ctx
      int rc = b->ops.set ? b->ops.set(b->ctx, v) : -19;
      if (rc) {
        LOG_WARN("[backlight] %s: escribir %d/%d fallo (%d)", b->name, v, b->max, rc);
        v = b->ops.get ? b->ops.get(b->ctx) : -1;
      }
      // Escribir puede tardar (AML, SMI): si mientras tanto se pidio otro valor,
      // la barra ya muestra ese y no debe volver a este, ya viejo.
      if (g_pending < 0 && v >= 0)
        b->cached = v;
    }
    mutex_unlock(&g_set_mutex);
    kbl_changed();
  }
  return 0;
}

/* ---------------- ACPI video (_BCL / _BCM / _BQC) ---------------- */
#define ACPI_BL_MAX_LEVELS 64
typedef struct {
  char path[96];
  int levels[ACPI_BL_MAX_LEVELS];
  int nlevels; // ordenados, sin los dos primeros (AC/bateria)
  int max;
  int cur;
  int has_bqc;
} acpi_bl_t;
#define ACPI_BL_MAX 4
static acpi_bl_t g_acpi[ACPI_BL_MAX];

static int acpi_get(void *ctx) {
  acpi_bl_t *a = ctx;
  if (!a->has_bqc)
    return a->cur;
  char p[110];
  snprintf(p, sizeof(p), "%s._BQC", a->path);
  aml_scratch_begin();
  aml_object_t *r = aml_eval(p);
  int v = r ? (int)aml_to_integer(r) : -1;
  aml_scratch_end();
  if (v < 0 || v > 1000)
    return a->cur;
  return a->cur = v;
}

static int acpi_set(void *ctx, int val) {
  acpi_bl_t *a = ctx;
  // Ajusta al nivel declarado mas cercano: la tabla manda, como en Linux.
  int best = a->levels[0];
  for (int i = 0; i < a->nlevels; i++) {
    int d = a->levels[i] > val ? a->levels[i] - val : val - a->levels[i];
    int bd = best > val ? best - val : val - best;
    if (d < bd)
      best = a->levels[i];
  }
  char p[110];
  snprintf(p, sizeof(p), "%s._BCM", a->path);
  uint64_t arg = (uint64_t)best;
  aml_scratch_begin();
  aml_object_t *r = aml_eval_int_args(p, &arg, 1);
  aml_scratch_end();
  if (!r)
    return -5;
  a->cur = best;
  return 0;
}

// Panel interno segun _ADR (ACPI 6 B.4.2: tipo 4 = digital interno; 0x110 es el
// codigo heredado de los portatiles antiguos). Sin _ADR no se sabe: 0.
static int acpi_is_internal(const char *path) {
  char p[110];
  uint64_t adr = 0;
  snprintf(p, sizeof(p), "%s._ADR", path);
  aml_scratch_begin();
  int rc = aml_get_integer(p, &adr);
  aml_scratch_end();
  return !rc && (((adr >> 8) & 0xF) == 4 || (adr & 0xFFFF) == 0x110);
}

static int acpi_load(acpi_bl_t *a, const char *path) {
  memset(a, 0, sizeof(*a));
  strncpy(a->path, path, sizeof(a->path) - 1);
  char p[110];
  snprintf(p, sizeof(p), "%s._BCL", a->path);
  aml_scratch_begin();
  aml_object_t *r = aml_eval(p);
  int cnt = r && r->type == AML_PACKAGE ? aml_package_count(r) : 0;
  for (int i = 2; i < cnt && a->nlevels < ACPI_BL_MAX_LEVELS; i++) {
    int v = (int)aml_to_integer(r->package.elems[i]);
    if (v >= 0 && v <= 1000)
      a->levels[a->nlevels++] = v;
  }
  aml_scratch_end();
  if (a->nlevels < 2)
    return -1;
  for (int i = 1; i < a->nlevels; i++) { // insercion
    int v = a->levels[i], j = i - 1;
    for (; j >= 0 && a->levels[j] > v; j--)
      a->levels[j + 1] = a->levels[j];
    a->levels[j + 1] = v;
  }
  a->max = a->levels[a->nlevels - 1];
  snprintf(p, sizeof(p), "%s._BQC", a->path);
  a->has_bqc = aml_method_exists(p);
  a->cur = a->max;
  return a->max > 0 ? 0 : -1;
}

// Todas las salidas con _BCL/_BCM. Primero los paneles internos: entre
// proveedores del mismo tipo manda el primero que se registra.
static void acpi_probe(void) {
  char paths[8][96];
  char opt[8];
  if (cmdline_get("acpi.video", opt, sizeof(opt)) && !strcmp(opt, "0"))
    return;
  int n = aml_find_backlight(paths, 8), used = 0;
  static const kbl_ops_t ops = {acpi_get, acpi_set};
  for (int pass = 1; pass >= 0; pass--)
    for (int k = 0; k < n && used < ACPI_BL_MAX; k++) {
      if (acpi_is_internal(paths[k]) != pass || acpi_load(&g_acpi[used], paths[k]))
        continue;
      acpi_bl_t *a = &g_acpi[used];
      char name[24];
      snprintf(name, sizeof(name), "acpi_video%d", used);
      int id = kbl_register(name, KBL_FIRMWARE, a->max, &ops, a, 0);
      if (id < 0)
        return;
      used++;
      g_bl[id].cached = acpi_get(a);
      LOG_INFO("[backlight] ACPI video %s: %d niveles, max %d%s", a->path, a->nlevels, a->max,
               pass ? " (panel interno)" : "");
    }
}

/* aur.fakebl=1: panel simulado (pruebas del Centro de control y de sysfs en QEMU).
 * aur.fakebl=N con N > 1: cada escritura tarda N ms, como el AML de algunos portatiles. */
static int g_fake_val = 80, g_fake_ms;
static bool never(void *a) { (void)a; return false; }
static int fake_get(void *ctx) { (void)ctx; return g_fake_val; }
static int fake_set(void *ctx, int v) {
  (void)ctx;
  if (g_fake_ms)
    wait_event_timeout(&g_wq, never, NULL, (uint64_t)g_fake_ms); // tick de 1 ms
  g_fake_val = v;
  return 0;
}

void backlight_start(void) {
  kbl_init_once();
  if (g_started)
    return;
  g_started = 1;
  acpi_probe();
  acpi_hotkeys_start(); // teclas del EC/BIOS y brillo de Toshiba
  char fb[8];
  if (cmdline_get("aur.fakebl", fb, sizeof(fb)) > 0 && fb[0] >= '1' && fb[0] <= '9') {
    int ms = 0;
    for (const char *q = fb; *q >= '0' && *q <= '9'; q++)
      ms = ms * 10 + (*q - '0');
    g_fake_ms = ms > 1 ? ms : 0;
    static const kbl_ops_t fops = {fake_get, fake_set};
    int id = kbl_register("fake_backlight", KBL_RAW, 100, &fops, NULL, 0);
    if (id >= 0)
      g_bl[id].cached = g_fake_val;
  }
  kthread_run(worker, NULL, "backlight");
}

