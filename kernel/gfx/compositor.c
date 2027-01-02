// kernel/gfx/compositor.c
//
// Modelo de concurrencia
// ----------------------
// Solo el hilo del compositor toca window_stack, los items de la taskbar y el
// estado del Dock/barra de menús. Cualquier otro contexto (syscalls de winsrv
// en otras CPUs) publica comandos en una cola FIFO con lock (cmd_post) y el
// compositor los ejecuta al inicio de cada iteración. Lo único compartido con
// otras CPUs son: la cola de comandos, la lista de damage (dmg_lock) y los
// flags de despertar.
//
// Frame
// -----
// Para cada rectángulo dañado: se compone el fondo y las ventanas en el
// backbuffer (empezando por la ventana opaca más alta que lo tapa entero, si
// la hay), se pintan Dock y barra de menús encima y se vuelca a VRAM con el
// cursor mezclado. El volcado se hace con la preempción desactivada para que
// una ventana en movimiento nunca se quede a medio copiar en pantalla.
#include "uiprefs.h"
#include "compositor.h"
#include "../bmp.h"
#include "../drm/kms_present.h"
#include "../boot_console.h"
#include "../boot_splash.h"
#include "../cmdline.h"
#include "../completion.h"
#include "../kthread.h"
#include "../power.h"
#include "../process.h"
#include "../vfs.h"
#include "../gpu_proxy.h"
#include "../heap.h"
#include "../input.h"
#include "../klog.h"
#include "../sched.h"
#include "../serial.h"
#include "../simd.h"
#include "../spinlock.h"
#include "../tarfs.h"
#include "../uaccess.h" /* códigos de error */
#include "../time.h"
#include "../wait.h"
#include "about.h"
#include "cursor.h"
#include "dock.h"
#include "font_manager.h"
#include "gfx.h"
#include "gfx_filter.h"
#include "menubar.h"
#include "notify.h"
#include "osd.h"
#include "../evdev.h"
#include "sysstatus.h"
#include "taskbar.h"
#include "theme.h"
#include "window.h"
#include "winsrv.h"
#include "x86_intrin.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern uint32_t *fb_ptr;
extern uint32_t fb_width;
extern uint32_t fb_height;
extern uint32_t fb_pitch;
extern uint32_t fb_bpp;
extern void fb_flush_rect(const uint32_t *src, uint32_t src_pitch, uint32_t x,
                          uint32_t y, uint32_t w, uint32_t h);

#define SH AURORA_SHADOW_SIZE

static uint32_t *backbuffer = NULL;
/* Cristal de ventanas y barra de menús: desenfoque en vivo de lo que hay
 * debajo (dos pasadas de box blur ~ gaussiana). */
#define GLASS_WIN_BLUR (uip_glass_blur(14))
#define GLASS_WIN_PASSES 3
#define GLASS_WIN_SAT 330
static uint32_t *glass_tmp = NULL;
static size_t glass_tmp_px = 0;
static uint32_t *wallpaper_cache = NULL;
static window_t *window_stack = NULL; /* solo hilo del compositor */
static task_t *compositor_task_ref = NULL;
static tar_node_t *bg_wallpaper_node = NULL;

static int cursor_x = 400, cursor_y = 300;
static cursor_shape_t cursor_shape = CURSOR_ARROW;
static rect_t cursor_drawn = {0, 0, 0, 0}; /* donde está pintado el cursor */

static wait_queue_t compositor_wq = WAIT_QUEUE_INIT(compositor_wq);
static volatile int compositor_has_input = 0;
static volatile int compositor_needs_clock = 0;
static volatile int compositor_dock_dirty = 0;
static volatile int compositor_animating = 0; /* lo lee compositor_frame_tick */
static volatile int compositor_frame_due = 0;

static window_t *drag_window = NULL;
static int drag_offset_x = 0;
static int drag_offset_y = 0;

static window_t *pressed_win = NULL;
static window_btn_state_t pressed_btn = WIN_BTN_NONE;
static int last_mouse_buttons = 0;

/* Icono del Dock pulsado: como en macOS, la acción ocurre al soltar sobre él.
 */
static taskbar_item_t *dock_pressed_item = NULL;

/* Ventana "Acerca de AuroraOS" (una sola instancia). */
static window_t *about_win = NULL;

/* Doble clic en la barra de título = Zoom (como macOS). */
static window_t *title_click_win = NULL;
static uint64_t title_click_tsc = 0;

// Cambio de tamaño en curso. El ratón solo apunta la geometría propuesta; la
// ventana se cambia de verdad una vez por fotograma (resize_apply).
static window_t *resize_window = NULL;
static int resize_edge = 0;
static int resize_origin_x = 0;
static int resize_origin_y = 0;
static rect_t resize_from = {0, 0, 0, 0}; /* geometría al empezar */
static rect_t resize_to = {0, 0, 0, 0};   /* geometría propuesta */
static int resize_moved; /* ya se ha avisado a la app de algún tamaño */

#define RESIZE_EDGE_NONE 0
#define RESIZE_EDGE_RIGHT (1 << 0)
#define RESIZE_EDGE_BOTTOM (1 << 1)
#define RESIZE_EDGE_LEFT (1 << 2)
#define RESIZE_EDGE_TOP (1 << 3)
#define RESIZE_MIN_W 200
#define RESIZE_MIN_H 150
#define RESIZE_MAX WINDOW_MAX_DIM

static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }

static inline void sse_memset32(uint32_t *dest, uint32_t val, size_t count) {
  simd_fill_row(dest, val, count);
}

static inline uint64_t comp_rdtsc(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}
extern uint64_t klog_get_tsc_freq(void);

static inline rect_t win_damage_rect(const window_t *w) {
  return (rect_t){w->x - SH, w->y - SH, w->width + SH * 2, w->height + SH * 2};
}

static inline rect_t screen_rect(void) {
  return (rect_t){0, 0, (int)fb_width, (int)fb_height};
}

/* =========================================================================
 * Lista de damage (hasta DAMAGE_MAX rectángulos, protegida por dmg_lock).
 * Reemplaza al único bounding box global: el reloj de arriba y el hover del
 * Dock de abajo ya no obligan a repintar media pantalla.
 * =======================================================================*/
#define DAMAGE_MAX 12
static rect_t dmg[DAMAGE_MAX];
static int dmg_n = 0;
static spinlock_t dmg_lock;
static volatile int dmg_pending = 0;

static inline int rect_area(rect_t r) { return r.w * r.h; }

void compositor_invalidate_rect(rect_t d) {
  d = rect_clip(d, screen_rect());
  if (d.w <= 0 || d.h <= 0)
    return;

  unsigned long fl = spin_lock_irqsave(&dmg_lock);
  for (int i = 0; i < dmg_n;) {
    rect_t u = rect_bounding_box(dmg[i], d);
    int sum = rect_area(dmg[i]) + rect_area(d);
    if (rect_area(u) <= sum + sum / 4) { /* solapan o casi: fusionar */
      d = u;
      dmg[i] = dmg[--dmg_n];
      i = 0; /* reintentar con el rect ampliado */
    } else {
      i++;
    }
  }
  if (dmg_n == DAMAGE_MAX) { /* desborde: colapsar todo en un rect */
    for (int i = 0; i < dmg_n; i++)
      d = rect_bounding_box(d, dmg[i]);
    dmg_n = 0;
  }
  dmg[dmg_n++] = d;
  dmg_pending = 1;
  spin_unlock_irqrestore(&dmg_lock, fl);

  wake_up_all(&compositor_wq);
}

static int damage_take(rect_t *out) {
  unsigned long fl = spin_lock_irqsave(&dmg_lock);
  int n = dmg_n;
  for (int i = 0; i < n; i++)
    out[i] = dmg[i];
  dmg_n = 0;
  dmg_pending = 0;
  spin_unlock_irqrestore(&dmg_lock, fl);
  return n;
}

void compositor_invalidate_dock(void) {
  compositor_dock_dirty = 1;
  wake_up_all(&compositor_wq);
}

/* Invalida lo que la ventana ocupaba en el último frame y lo que ocupa
 * ahora (animación, movimiento o cambio de aspecto). Hilo del compositor. */
static void invalidate_window(window_t *w) {
  rect_t now = window_visual_rect(w);
  compositor_invalidate_rect(rect_bounding_box(w->last_vis, now));
  w->last_vis = now;
}

/* =========================================================================
 * Cola de comandos (cualquier CPU -> hilo del compositor)
 * =======================================================================*/
typedef enum {
  CMD_ATTACH,
  CMD_CLOSE,
  CMD_MINIMIZE,
  CMD_FOCUS,
  CMD_ICON_BMP,
  CMD_TITLE,
  CMD_MAXIMIZE,   /* value: 1 = maximizar, 0 = restaurar */
  CMD_DOCK_PIN,   /* title = nombre, app_id, symbol, color, value = launch_id */
  CMD_WIN_APP,    /* win + app_id: la ventana pasa al lanzador de esa app */
  CMD_WIN_GRAB,   /* win + value: 0 = mover, otro = RESIZE_EDGE_* (peticion del
                     cliente) */
  CMD_WIN_RESIZE, /* win + value = (ancho << 16) | alto exteriores (peticion del
                     cliente) */
  CMD_WIN_PARENT, /* win + parent (o NULL); value: bit0 modal, bit1 el padre es la
                     ventana del mismo dueño que esté más arriba */
  CMD_WIN_CURSOR, /* win + value = cursor_shape_t sobre el area de cliente */
  CMD_RESTYLE,    /* cambio de pre-ajuste de apariencia o de la barra */
  CMD_THEME_SET,  /* value: 1 = claro, 0 = oscuro (restaurado de /data) */
  CMD_WALLPAPER   /* node: BMP en memoria (kmalloc, lo libera el compositor) o
                     NULL = el del modo; title: ruta (para recordarla) */
} cmd_type_t;

typedef struct {
  uint8_t type;
  window_t *win;
  window_t *parent; /* CMD_WIN_PARENT */
  tar_node_t *node;
  char title[64]; /* CMD_TITLE */
  int value;      /* CMD_MAXIMIZE / CMD_DOCK_PIN */
  char app_id[48];
  char symbol[8];
  uint32_t color;
} comp_cmd_t;

#define CMDQ_SIZE 128
static comp_cmd_t cmdq[CMDQ_SIZE];
static int cq_head = 0, cq_tail = 0;
static volatile int cq_count = 0;
static spinlock_t cmd_lock;

static int cmd_try_post(const comp_cmd_t *c) {
  unsigned long fl = spin_lock_irqsave(&cmd_lock);
  if (cq_count >= CMDQ_SIZE) {
    spin_unlock_irqrestore(&cmd_lock, fl);
    return -1;
  }
  cmdq[cq_head] = *c;
  cq_head = (cq_head + 1) % CMDQ_SIZE;
  cq_count++;
  spin_unlock_irqrestore(&cmd_lock, fl);
  wake_up_all(&compositor_wq);
  return 0;
}

/* Bloqueante: solo para tareas normales (nunca desde el hilo del compositor
 * ni desde IRQ). */
static void update_cursor_shape(void);
static void cmd_post(const comp_cmd_t *c) {
  while (cmd_try_post(c) < 0)
    sched_yield();
}

static int cmd_pop(comp_cmd_t *out) {
  unsigned long fl = spin_lock_irqsave(&cmd_lock);
  if (cq_count == 0) {
    spin_unlock_irqrestore(&cmd_lock, fl);
    return 0;
  }
  *out = cmdq[cq_tail];
  cq_tail = (cq_tail + 1) % CMDQ_SIZE;
  cq_count--;
  spin_unlock_irqrestore(&cmd_lock, fl);
  return 1;
}

/* =========================================================================
 * Diagnóstico de rendimiento por fase
 * =======================================================================*/
#define COMP_FRAME_LOG_INTERVAL 120
enum { PH_BG, PH_WIN, PH_UI, PH_BLIT, PH_N };
static uint64_t g_ph_sum[PH_N];
static uint64_t g_ph_cur[PH_N];
static uint64_t g_frame_cycles_max = 0;
static uint32_t g_frame_count = 0;

/* Presentación por KMS (kms_present.h): flips, tiempo de commit (bloquea hasta
 * el vblank con hardware real), vblanks perdidos y commits fallidos. */
static struct {
  uint32_t flips, fails, missed, frames_kms;
  uint64_t commit_us_sum;
  uint32_t commit_us_max;
} g_kms_st;

static void compositor_report_frame_stats(uint64_t total_cycles) {
  for (int i = 0; i < PH_N; i++) {
    g_ph_sum[i] += g_ph_cur[i];
    g_ph_cur[i] = 0;
  }
  if (total_cycles > g_frame_cycles_max)
    g_frame_cycles_max = total_cycles;
  if (++g_frame_count < COMP_FRAME_LOG_INTERVAL)
    return;

  uint64_t freq = klog_get_tsc_freq();
  if (freq > 0) {
    uint64_t us[PH_N];
    for (int i = 0; i < PH_N; i++)
      us[i] = (g_ph_sum[i] / g_frame_count) * 1000000ULL / freq;
    uint64_t max_us = g_frame_cycles_max * 1000000ULL / freq;
    LOG_DEBUG("[COMP-PERF] avg us: bg=%u win=%u ui=%u blit=%u | max=%u us "
              "(%u frames)",
              (unsigned)us[PH_BG], (unsigned)us[PH_WIN], (unsigned)us[PH_UI],
              (unsigned)us[PH_BLIT], (unsigned)max_us, (unsigned)g_frame_count);
    if (g_kms_st.frames_kms) {
      LOG_DEBUG("[COMP-PERF] KMS: %u flips, %u fallidos, %u vblanks perdidos | "
                "commit avg=%u max=%u us",
                (unsigned)g_kms_st.flips, (unsigned)g_kms_st.fails,
                (unsigned)g_kms_st.missed,
                (unsigned)(g_kms_st.flips
                               ? g_kms_st.commit_us_sum / g_kms_st.flips
                               : 0),
                (unsigned)g_kms_st.commit_us_max);
    } else {
      /* Sin vsync el volcado a VRAM se solapa con el barrido de la pantalla
       * durante `blit` de cada periodo de refresco (16.7 ms a 60 Hz): ese
       * porcentaje es la exposición al parpadeo/tearing del camino GOP. */
      LOG_DEBUG("[COMP-PERF] GOP: volcado sin vsync, exposicion al barrido "
                "%u%% (blit avg %u us de 16667)",
                (unsigned)(us[PH_BLIT] * 100 / 16667), (unsigned)us[PH_BLIT]);
    }
    memset(&g_kms_st, 0, sizeof(g_kms_st));
  }
  for (int i = 0; i < PH_N; i++)
    g_ph_sum[i] = 0;
  g_frame_cycles_max = 0;
  g_frame_count = 0;
}

/* Encaje al arrastrar a un borde: izquierda/derecha = media pantalla,
 * arriba = Zoom. Mientras el cursor está en el borde se ve el hueco. */
enum { SNAP_NONE, SNAP_LEFT, SNAP_RIGHT, SNAP_TOP };
static int g_snap;
static rect_t g_snap_r;

static void draw_snap_preview(uint32_t *dst, int stride, rect_t clip) {
  if (!g_snap)
    return;
  rect_t r = g_snap_r;
  gfx_fill_rounded_rect(dst, stride, clip, r, AURORA_CORNER_RADIUS, 0x26FFFFFF);
  gfx_draw_rounded_border(dst, stride, clip, r, AURORA_CORNER_RADIUS, 0x90FFFFFF);
}

/* =========================================================================
 * Zona útil
 * =======================================================================*/
/* Pantalla de bloqueo activa (ventana WIN_FLAGS_LOCK): tapa todo, esconde el
 * Dock y la barra de menus y se lleva el teclado y el raton. */
static window_t *g_lock_win = NULL;

/* Cortina de arranque: mientras init aun no ha puesto la pantalla de bloqueo
 * (carga lenta del medio) el escritorio no se enseña: ni Dock, ni barra, ni
 * ventanas, ni notificaciones. Se baja con la ventana de bloqueo o con
 * ASYS_LOCK_RELEASE (init: sin bloqueo en esta sesion, o no arranca; aurora-boot: no
 * hay raiz). Nunca por tiempo: en un disco lento los 60 s de antes vencian justo
 * antes del bloqueo y se veia el escritorio sin haber entrado. */
static int g_curtain = 0;

int aurora_locked(void) { return g_lock_win != NULL; }
int aurora_lock_or_curtain(void) { return g_lock_win != NULL || g_curtain; }

/* Logo de arranque durante la cortina (ver boot_splash_handoff): se pinta en
 * g_splash_cache y se usa como fondo; el spinner se redibuja a ~30 fps. */
static uint32_t *g_splash_cache = NULL;
static uint32_t g_splash_w, g_splash_h;
static uint64_t g_splash_last;

int compositor_curtain_active(void) { return g_curtain && !g_lock_win; }

void compositor_lock_release(void) {
  if (!g_curtain)
    return;
  g_curtain = 0;
  compositor_invalidate_rect(screen_rect());
}

/* La pantalla de bloqueo vuelve a la cima de la pila si algo la tapo. */
static void lock_raise(void) {
  window_t *w = g_lock_win;
  if (!w || window_stack == w)
    return;
  if (w->prev)
    w->prev->next = w->next;
  if (w->next)
    w->next->prev = w->prev;
  w->next = window_stack;
  w->prev = NULL;
  if (window_stack)
    window_stack->prev = w;
  window_stack = w;
  invalidate_window(w);
}

int aurora_kiosk(void) {
  static int v = -1;
  if (v < 0) {
    char b[8];
    v = cmdline_get("aur.kiosk", b, sizeof(b)) && b[0] == '1';
  }
  return v;
}
#define MBAR_H (aurora_kiosk() ? 0 : AURORA_MENUBAR_H)

rect_t compositor_work_area(void) {
  int top = MBAR_H;
  int h = (int)fb_height - top - dock_reserved_height();
  return (rect_t){0, top, (int)fb_width, h > 0 ? h : 0};
}

/* =========================================================================
 * Helpers de ventanas (hilo del compositor)
 * =======================================================================*/
static int stack_contains(const window_t *w) {
  for (window_t *x = window_stack; x; x = x->next)
    if (x == w)
      return 1;
  return 0;
}

static void update_menubar_title(void) {
  const char *name = NULL;
  for (window_t *w = window_stack; w; w = w->next) {
    if ((w->flags & WIN_FLAGS_FOCUSED) && !(w->flags & WIN_FLAGS_HIDDEN)) {
      name = w->title;
      break;
    }
  }
  menubar_set_app_name(name);
}

static void do_focus_window(window_t *win);
static void do_minimize_window(window_t *win);
static void do_close_begin(window_t *win);
static void finish_resize(void);
static void begin_resize(window_t *win, int edges);
static void do_toggle_maximize(window_t *win);
static void do_win_app(window_t *win, const char *app_id);
static void open_about_window(void);
static void launch_app(const char *path);

/* Clic en un icono del Dock, como en macOS: activa la app (trae su ventana
 * al frente) o la restaura si estaba minimizada. Nunca minimiza. */
/* Peticiones de lanzamiento (clic en un lanzador sin ventanas) para el
 * proceso de userspace que gestiona las apps Linux (aurora-wayland). */
#define LAUNCHQ_SIZE 8
static uint32_t launchq[LAUNCHQ_SIZE];
static int lq_head, lq_count;
static spinlock_t launch_lock;

static void launch_request(uint32_t id) {
  unsigned long fl = spin_lock_irqsave(&launch_lock);
  if (lq_count < LAUNCHQ_SIZE) {
    launchq[(lq_head + lq_count) % LAUNCHQ_SIZE] = id;
    lq_count++;
  }
  spin_unlock_irqrestore(&launch_lock, fl);
}

/* Capa del escritorio (iconos): la dibuja un proceso de usuario y el
 * compositor la funde sobre el fondo, bajo las ventanas. Los clics sobre el
 * fondo vacio se le devuelven por una cola. */
static uint32_t *desk_px;
static spinlock_t desk_lock;
#define DESKQ_SIZE 16
static uint32_t deskq[DESKQ_SIZE];
static int dq_head, dq_count;

static uint64_t desk_last_tsc;
static int desk_last_x, desk_last_y;

static void desk_event(int kind, int x, int y) {
  if (!desk_px)
    return;
  if (kind == 1) { /* dos pulsaciones seguidas en el mismo sitio: kind 2 (doble clic) */
    uint64_t now = sched_get_ticks(); /* ms de actividad */
    uint64_t dbl = WIN_DOUBLE_CLICK_MS;
    char dv[12];
    if (cmdline_get("aur.dblclick", dv, sizeof(dv))) { /* p. ej. para QEMU sin KVM */
      uint64_t v = 0;
      for (const char *c = dv; *c >= '0' && *c <= '9'; c++)
        v = v * 10 + (uint64_t)(*c - '0');
      if (v)
        dbl = v;
    }
    int dx = x - desk_last_x, dy = y - desk_last_y;
    if (desk_last_tsc && now - desk_last_tsc < dbl && dx > -8 && dx < 8 && dy > -8 && dy < 8) {
      kind = 2;
      desk_last_tsc = 0;
    } else {
      desk_last_tsc = now;
      desk_last_x = x;
      desk_last_y = y;
    }
  }
  unsigned long fl = spin_lock_irqsave(&desk_lock);
  if (dq_count < DESKQ_SIZE) {
    deskq[(dq_head + dq_count) % DESKQ_SIZE] =
        ((uint32_t)kind << 28) | ((uint32_t)(x & 0x3FFF) << 14) | (uint32_t)(y & 0x3FFF);
    dq_count++;
  }
  spin_unlock_irqrestore(&desk_lock, fl);
}

uint32_t compositor_desktop_poll(void) {
  uint32_t v = 0;
  unsigned long fl = spin_lock_irqsave(&desk_lock);
  if (dq_count > 0) {
    v = deskq[dq_head];
    dq_head = (dq_head + 1) % DESKQ_SIZE;
    dq_count--;
  }
  spin_unlock_irqrestore(&desk_lock, fl);
  return v;
}

/* `src`: ARGB (alfa recto) de ancho `sw` ya en memoria del kernel; se copia el
 * rectangulo (rx, ry, rw, rh) y se repinta. */
int compositor_desktop_update(const uint32_t *src, int sw, int sh, int rx, int ry, int rw,
                              int rh) {
  /* src: puntero de usuario a la capa completa (sw x sh) */
  if (!src || sw != (int)fb_width || sh != (int)fb_height)
    return -1;
  if (!desk_px) {
    desk_px = (uint32_t *)kmalloc((size_t)fb_width * fb_height * 4);
    if (!desk_px)
      return -1;
    for (size_t i = 0; i < (size_t)fb_width * fb_height; i++)
      desk_px[i] = 0;
  }
  if (rx < 0) { rw += rx; rx = 0; }
  if (ry < 0) { rh += ry; ry = 0; }
  if (rx + rw > sw) rw = sw - rx;
  if (ry + rh > sh) rh = sh - ry;
  if (rw <= 0 || rh <= 0)
    return 0;
  for (int y = ry; y < ry + rh; y++) {
    size_t off = (size_t)y * sw + rx;
    if (!access_ok((const void *)(src + off), (size_t)rw * 4) ||
        copy_from_user(&desk_px[off], (const void *)(src + off), (size_t)rw * 4) < 0)
      return -2;
  }
  compositor_invalidate_rect((rect_t){rx, ry, rw, rh});
  return 0;
}

uint32_t compositor_pop_launch(void) {
  uint32_t id = 0;
  unsigned long fl = spin_lock_irqsave(&launch_lock);
  if (lq_count > 0) {
    id = launchq[lq_head];
    lq_head = (lq_head + 1) % LAUNCHQ_SIZE;
    lq_count--;
  }
  spin_unlock_irqrestore(&launch_lock, fl);
  return id;
}

static void request_close(window_t *win);
static void picker_open(taskbar_item_t *item);
static void picker_close(void);
static void picker_changed(const taskbar_item_t *item);
static int picker_is_for(const taskbar_item_t *item);

/* Ventana propia en el Dock: los diálogos van con la ventana de la que salen. */
static int is_item_window(const window_t *w, const taskbar_item_t *it) {
  return w->taskbar_item == it && !w->parent && !w->pending_destroy &&
         w->anim_state != WIN_ANIM_CLOSING;
}

int compositor_item_windows(const taskbar_item_t *item) {
  int n = 0;
  for (const window_t *w = window_stack; w; w = w->next)
    n += is_item_window(w, item);
  return n;
}

/* Abre otra ventana (u otra copia) de la app del icono. */
static void item_launch(taskbar_item_t *item) {
  if (item->launch_path && item->launch_path[0])
    launch_app(item->launch_path);
  else if (item->launch_id)
    launch_request(item->launch_id);
  dock_bounce(item);
}

static void taskbar_item_on_click(taskbar_item_t *item) {
  if (!item)
    return;
  if (picker_is_for(item)) { /* segundo clic: se cierra */
    picker_close();
    return;
  }
  /* Con varias ventanas se elige cuál en un panel con sus miniaturas. */
  if (compositor_item_windows(item) > 1) {
    picker_open(item);
    return;
  }
  window_t *only = NULL;
  for (window_t *win = window_stack; win; win = win->next)
    if (win->taskbar_item == item && (!only || is_item_window(win, item)))
      only = win;
  if (only) {
    /* El panel Aplicaciones se abre y se cierra con su icono. */
    if ((only->flags & WIN_FLAGS_OVERLAY) && (only->flags & WIN_FLAGS_FOCUSED))
      request_close(only);
    else
      do_focus_window(only);
    return;
  }
  /* Lanzador fijado (o reciente) sin ventanas: abrir la app. */
  if ((item->pinned || item->recent) && item->launch_path && !item->launching) {
    item->launching = 8000;
    launch_app(item->launch_path);
    dock_bounce(item);
    return;
  }
  if ((item->pinned || item->recent) && item->launch_id && !item->launching) {
    item->launching = 8000; /* hasta que aparezca su ventana (o 8 s) */
    launch_request(item->launch_id);
    dock_bounce(item);
  }
}

static void request_close(window_t *win) {
  if (winsrv_has_window(win))
    winsrv_post_event(win, WINSRV_EV_CLOSE, 0, 0, 0);
  else
    do_close_begin(win);
}

static window_t *focused_window(void) {
  for (window_t *w = window_stack; w; w = w->next)
    if ((w->flags & WIN_FLAGS_FOCUSED) && !(w->flags & WIN_FLAGS_HIDDEN))
      return w;
  return NULL;
}

/* Ventana visible más alta que puede recibir el foco (ni cerrándose ni
 * minimizada), distinta de `except`. */
static window_t *next_focus_candidate(const window_t *except) {
  for (window_t *c = window_stack; c; c = c->next) {
    if (c == except || (c->flags & WIN_FLAGS_HIDDEN) || c->minimized ||
        c->anim_state == WIN_ANIM_CLOSING || c->pending_destroy)
      continue;
    return c;
  }
  return NULL;
}

/* ---- Grupos de ventanas ------------------------------------------------
 * Un diálogo cuelga de la ventana que lo abrió (w->parent): van juntos al
 * frente, al Dock y de vuelta, y el hijo siempre queda encima. Si es modal,
 * además es el único de su grupo que puede usarse hasta que se cierre. */
static window_t *win_root(window_t *w) {
  for (int i = 0; w->parent && i < 32; i++)
    w = w->parent;
  return w;
}

static int win_depth(const window_t *w) {
  int d = 0;
  for (; w->parent && d < 32; w = w->parent)
    d++;
  return d;
}

/* ¿Es `w` la propia `top` o cuelga de ella? */
static int win_under(const window_t *w, const window_t *top) {
  for (int i = 0; w && i < 33; i++, w = w->parent)
    if (w == top)
      return 1;
  return 0;
}

/* La ventana que de verdad puede usarse cuando se pide `win`: ella misma o el
 * diálogo modal que bloquea su grupo. De modal en modal siempre se baja por el
 * árbol, así que termina. */
static window_t *modal_target(window_t *win) {
  window_t *cur = win;
  for (;;) {
    window_t *hit = NULL;
    for (window_t *m = window_stack; m && !hit; m = m->next)
      if (m->modal && m != cur && !m->pending_destroy &&
          m->anim_state != WIN_ANIM_CLOSING && win_root(m) == win_root(cur) &&
          !win_under(cur, m) && (!cur->modal || win_under(m, cur)))
        hit = m;
    if (!hit)
      return cur;
    cur = hit;
  }
}

static void stack_unlink(window_t *w) {
  if (w->prev)
    w->prev->next = w->next;
  else
    window_stack = w->next;
  if (w->next)
    w->next->prev = w->prev;
  w->next = w->prev = NULL;
}

static void stack_push(window_t *w) {
  w->next = window_stack;
  w->prev = NULL;
  if (window_stack)
    window_stack->prev = w;
  window_stack = w;
}

/* Trae al frente el grupo entero de `win`: los padres debajo de sus hijos y la
 * rama de `win` por encima de las demás. */
#define GROUP_MAX 64
static void group_raise(window_t *win) {
  window_t *g[GROUP_MAX];
  int key[GROUP_MAX], n = 0;
  window_t *root = win_root(win);
  for (window_t *w = window_stack; w && n < GROUP_MAX; w = w->next)
    if (win_root(w) == root) {
      key[n] = win_depth(w) + (win_under(w, win) ? 64 : 0);
      g[n++] = w;
    }
  /* g va de arriba a abajo: se ordena (estable) de mayor a menor. */
  for (int i = 1; i < n; i++)
    for (int j = i; j > 0 && key[j] > key[j - 1]; j--) {
      window_t *t = g[j];
      int k = key[j];
      g[j] = g[j - 1];
      key[j] = key[j - 1];
      g[j - 1] = t;
      key[j - 1] = k;
    }
  window_t *top = window_stack;
  int same = 1;
  for (int i = 0; i < n; i++, top = top ? top->next : NULL)
    same &= top == g[i];
  if (same)
    return;
  for (int i = 0; i < n; i++)
    stack_unlink(g[i]);
  for (int i = n - 1; i >= 0; i--) {
    stack_push(g[i]);
    invalidate_window(g[i]);
  }
}

/* ---- Datos de las ventanas para la barra de menús (orden de creación) ---- */
static window_t *win_by_index(int idx) {
  int i = 0;
  for (taskbar_item_t *it = taskbar_items_head(); it; it = it->next) {
    if (it->type != TASKBAR_ITEM_APP_ICON)
      continue;
    /* Un lanzador fijado puede tener varias ventanas (o ninguna). */
    for (window_t *w = window_stack; w; w = w->next)
      if (w->taskbar_item == it && i++ == idx)
        return w;
  }
  return NULL;
}
static int prov_count(void) {
  int n = 0;
  for (window_t *w = window_stack; w; w = w->next)
    if (w->taskbar_item && w->taskbar_item->type == TASKBAR_ITEM_APP_ICON)
      n++;
  return n;
}
static const char *prov_title(int i) {
  window_t *w = win_by_index(i);
  return w ? w->title : "";
}
static int prov_focused(int i) {
  window_t *w = win_by_index(i);
  return w && (w->flags & WIN_FLAGS_FOCUSED);
}
static int prov_has_focused(void) { return focused_window() != NULL; }
/* ¿Sabemos abrir otra ventana de la app de `w`? (lanzador del Dock) */
static int can_relaunch(window_t *w) {
  taskbar_item_t *it = w ? w->taskbar_item : NULL;
  return it && ((it->launch_path && it->launch_path[0]) || it->launch_id);
}
static uint32_t prov_caps(void) {
  window_t *w = focused_window();
  if (!w)
    return 0;
  return w->menu_caps | (can_relaunch(w) ? MENU_CAP_NEW : 0);
}
static const menubar_provider_t k_menu_provider = {
    prov_count, prov_title, prov_focused, prov_has_focused, prov_caps};

static void reload_wallpaper(void);

/* ---- Modo claro/oscuro persistente ------------------------------------
 * Se guarda en /data/aurora-theme ("light"/"dark"). /data puede montarse
 * tarde (USB): un hilo de arranque reintenta durante ~2 min hasta que haya
 * fichero. cmdline `theme=light|dark` manda sobre el fichero. */
#define THEME_FILE "/data/aurora-theme"
#define HOSTNAME_FILE "/data/aurora-hostname"

/* Escribe un fichero de ajuste pequeño en /data (lo crea o lo trunca). */
void compositor_setting_save(const char *path, const char *txt) {
  vfs_node_t *n = vfs_lookup(path);
  if (!n) {
    if (vfs_create(path, 0644) != 0)
      return; /* sin /data: el ajuste solo dura esta sesion */
    n = vfs_lookup(path);
    if (!n)
      return;
  } else {
    vfs_truncate(path, 0);
  }
  if (n->ops && n->ops->write)
    n->ops->write(n, 0, strlen(txt), (void *)txt);
  if (n->ops && n->ops->fsync)
    n->ops->fsync(n);
  vfs_node_free(n);
}

static void theme_save(void) {
  compositor_setting_save(THEME_FILE, theme_is_light() ? "light\n" : "dark\n");
}

/* ---- Fondo de escritorio elegido (Configuracion / Imagenes) ------------
 * /data/aurora-wallpaper guarda la ruta de un BMP (24/32 bits) o queda vacio
 * para el fondo del modo (alba claro / noche oscuro). */
#define WALLPAPER_FILE "/data/aurora-wallpaper"
static tar_node_t *custom_wall;   /* BMP elegido, en memoria; NULL = del modo */
static char custom_wall_path[192];
static spinlock_t wall_path_lock;

/* Lee y valida el BMP de `path` (contexto de proceso: puede bloquear). */
static tar_node_t *wallpaper_load(const char *path) {
  void *buf = NULL;
  size_t len = 0;
  if (vfs_read_all(path, &buf, &len) != 0 || !buf)
    return NULL;
  const uint8_t *d = (const uint8_t *)buf;
  int bpp = len >= 30 ? (d[28] | (d[29] << 8)) : 0;
  if (len < 54 || d[0] != 'B' || d[1] != 'M' || (bpp != 24 && bpp != 32)) {
    kfree(buf);
    return NULL;
  }
  tar_node_t *n = (tar_node_t *)kmalloc(sizeof(*n));
  if (!n) {
    kfree(buf);
    return NULL;
  }
  memset(n, 0, sizeof(*n));
  strncpy(n->name, path, sizeof(n->name) - 1);
  n->data = (uint8_t *)buf;
  n->size = len;
  return n;
}

static void wallpaper_free(tar_node_t *n) {
  if (!n)
    return;
  kfree(n->data);
  kfree(n);
}

int compositor_set_wallpaper(const char *path) {
  tar_node_t *n = NULL;
  if (path && path[0]) {
    n = wallpaper_load(path);
    if (!n)
      return -EINVAL;
  }
  comp_cmd_t c = {.type = CMD_WALLPAPER, .node = n};
  if (path)
    strncpy(c.title, path, sizeof(c.title) - 1);
  cmd_post(&c);
  /* Recordarlo (aquí, en el proceso que lo pide, no en el compositor). */
  char line[200];
  snprintf(line, sizeof(line), "%s\n", path && path[0] ? path : "");
  compositor_setting_save(WALLPAPER_FILE, line);
  unsigned long f = spin_lock_irqsave(&wall_path_lock);
  strncpy(custom_wall_path, path ? path : "", sizeof(custom_wall_path) - 1);
  custom_wall_path[sizeof(custom_wall_path) - 1] = 0;
  spin_unlock_irqrestore(&wall_path_lock, f);
  return 0;
}

int compositor_get_wallpaper(char *out, size_t cap) {
  if (!cap)
    return -EINVAL;
  unsigned long f = spin_lock_irqsave(&wall_path_lock);
  strncpy(out, custom_wall_path, cap - 1);
  out[cap - 1] = 0;
  spin_unlock_irqrestore(&wall_path_lock, f);
  return 0;
}

/* Hilo de arranque: espera a /data (hasta ~2 min) y pide al compositor el
 * modo guardado. cmdline `theme=light|dark` manda sobre el fichero. */
static int theme_restore_thread(void *arg) {
  (void)arg;
  static completion_t never;
  completion_init(&never);
  char val[16] = {0};
  int have = cmdline_get("theme", val, sizeof(val));
  int got_host = 0;
  for (int i = 0; i < 120 && (!have || !got_host); i++) {
    void *buf = NULL;
    size_t len = 0;
    if (!have && vfs_read_all(THEME_FILE, &buf, &len) == 0 && buf) {
      size_t n = len < sizeof(val) - 1 ? len : sizeof(val) - 1;
      memcpy(val, buf, n);
      kfree(buf);
      have = 1;
    }
    /* Nombre del equipo elegido en Configuracion (/data/aurora-hostname). */
    buf = NULL;
    if (!got_host && vfs_read_all(HOSTNAME_FILE, &buf, &len) == 0 && buf) {
      extern char g_hostname[64];
      size_t n = 0;
      const char *h = (const char *)buf;
      while (n < len && n < 63 && h[n] != '\n' && h[n] != '\r' && h[n])
        n++;
      if (n) {
        memcpy(g_hostname, h, n);
        g_hostname[n] = 0;
      }
      kfree(buf);
      got_host = 1;
    }
    if (have && got_host)
      break;
    /* Con /data ya montado (se ve el tema o el nombre) no hace falta esperar
     * al que falte: no existe. */
    if ((have || got_host) && i > 0)
      break;
    if (have || got_host)
      continue;
    wait_for_completion_timeout(&never, 1000);
  }
  if (have) {
    comp_cmd_t c = {.type = CMD_THEME_SET, .value = !strncmp(val, "light", 5)};
    cmd_post(&c);
  }
  /* Fondo elegido en Configuracion. */
  void *wb = NULL;
  size_t wl = 0;
  if ((have || got_host) && vfs_read_all(WALLPAPER_FILE, &wb, &wl) == 0 && wb) {
    char wp[192];
    size_t n = 0;
    const char *t = (const char *)wb;
    while (n < wl && n < sizeof(wp) - 1 && t[n] != '\n' && t[n] != '\r' && t[n])
      n++;
    memcpy(wp, t, n);
    wp[n] = 0;
    kfree(wb);
    if (wp[0]) {
      tar_node_t *node = wallpaper_load(wp);
      if (node) {
        comp_cmd_t c = {.type = CMD_WALLPAPER, .node = node};
        cmd_post(&c);
        unsigned long f = spin_lock_irqsave(&wall_path_lock);
        strncpy(custom_wall_path, wp, sizeof(custom_wall_path) - 1);
        spin_unlock_irqrestore(&wall_path_lock, f);
      }
    }
  }
  return 0;
}

/* Acciones de energia y lanzadores: en un kthread para no bloquear el
 * compositor (el apagado ordenado espera a procesos y discos). */
static int power_thread(void *arg) {
  power_request((power_action_t)(uintptr_t)arg, "menu Aurora");
}

/* Lo que se abre desde el escritorio corre como el usuario de la sesion, no
 * como root: aurora-run --sesion baja privilegios y pone su entorno. */
static void launch_in_session(int argc, const char *const *argv) {
  const char *a[8] = {"/usr/bin/aurora-run", "--sesion"};
  int n = 2;
  for (int i = 0; i < argc && n < 8; i++)
    a[n++] = argv[i];
  if (!process_launch(a[0], n, a)) /* nunca repetir como root */
    LOG_ERR("[GUI] no se pudo abrir %s en la sesion", argv[0]);
}
static int launch_thread(void *arg) {
  const char *argv[] = {(const char *)arg};
  launch_in_session(1, argv);
  return 0;
}

static void launch_app(const char *path) {
  kthread_run(launch_thread, (void *)path, "launch");
}

/* Panel de red: una red con clave abre Configuración en la página Wi-Fi con
 * esa red elegida y el campo de clave listo para escribir. */
static char wifi_ssid_arg[40];
static int wifi_launch_thread(void *arg) {
  (void)arg;
  const char *argv[] = {"/usr/bin/configuracion", "Wi-Fi", "--ssid",
                        wifi_ssid_arg};
  launch_in_session(4, argv);
  return 0;
}
static int sound_launch_thread(void *arg) {
  (void)arg;
  const char *argv[] = {"/usr/bin/configuracion", "Sonido"};
  launch_in_session(2, argv);
  return 0;
}
static void launch_wifi_password(const char *ssid) {
  size_t n = 0;
  for (; ssid && *ssid && n < sizeof(wifi_ssid_arg) - 1; ssid++)
    wifi_ssid_arg[n++] = *ssid;
  wifi_ssid_arg[n] = '\0';
  kthread_run(wifi_launch_thread, NULL, "launch");
}
#define APLICACIONES_APP_ID "aurora.aplicaciones"

/* Aplica el modo (claro/oscuro) a todo lo que dibuja el kernel y avisa a los
 * clientes (la terminal consulta theme_generation() por syscall). */
static void apply_theme_change(void) {
  reload_wallpaper();
  for (int i = 0;; i++) {
    window_t *w = win_by_index(i);
    if (!w)
      break;
    w->dirty = 1; /* repintar marco y contenido con la paleta nueva */
    window_redraw_surface(w);
  }
  if (about_win)
    about_paint(about_win);
  dock_theme_changed();
  menubar_close();
  compositor_invalidate_rect(screen_rect());
}


/* =========================================================================
 * Atajos del escritorio: Alt+Tab (selector de apps) y Super (Aplicaciones)
 *
 * evdev llama a shortcut_key() desde la interrupción del teclado con cada
 * cambio de tecla (códigos KEY_* de Linux, igual para PS/2 y USB). Aquí solo
 * se anotan peticiones; el hilo del compositor las atiende en switcher_tick().
 * =======================================================================*/
#define K_TAB 15
#define K_ESC 1
#define K_LALT 56
#define K_RALT 100
#define K_LCTRL 29
#define K_RCTRL 97
#define K_LSHIFT 42
#define K_RSHIFT 54
#define K_LMETA 125
#define K_RMETA 126
#define SW_MAX 12
#define SW_ICON 72
#define SW_CELL 96
#define SW_PAD 16

static taskbar_item_t *g_apps_item;
static volatile int g_sw_steps;  /* Tabs pendientes (+1 adelante, -1 atrás) */
static volatile int g_sw_commit; /* se soltó Alt */
static volatile int g_sw_cancel; /* Esc */
static volatile int g_super_tap; /* Super pulsada y soltada sola */
static int g_super_down, g_super_clean;

static struct {
  int open;
  int n, sel;
  taskbar_item_t *items[SW_MAX];
  rect_t r;
} g_sw;

static void shortcut_key(uint16_t key, int value) {
  int alt = evdev_key_down(K_LALT) || evdev_key_down(K_RALT);
  int wake = 0;
  if (key == K_LMETA || key == K_RMETA) {
    if (value) {
      if (!g_super_down)
        g_super_clean = 1;
      g_super_down = 1;
    } else {
      if (g_super_down && g_super_clean) {
        g_super_tap = 1;
        wake = 1;
      }
      g_super_down = 0;
    }
  } else if (value && g_super_down) {
    g_super_clean = 0; /* Super+tecla: no es un toque de Super */
  }
  if (key == K_TAB && value && alt) {
    int back = evdev_key_down(K_LSHIFT) || evdev_key_down(K_RSHIFT);
    g_sw_steps += back ? -1 : 1;
    wake = 1;
  } else if ((key == K_LALT || key == K_RALT) && !value) {
    g_sw_commit = 1;
    wake = 1;
  } else if (key == K_ESC && value && alt) {
    g_sw_cancel = 1;
    wake = 1;
  }
  if (wake)
    compositor_invalidate_rect((rect_t){0, 0, 1, 1});
}

static rect_t switcher_rect(int n) {
  int w = SW_PAD * 2 + n * SW_CELL, h = SW_PAD * 2 + SW_CELL + 26;
  return (rect_t){((int)fb_width - w) / 2, ((int)fb_height - h) / 2, w, h};
}

/* Apps con ventanas, en el orden de uso (la del frente primero). */
static int switcher_collect(taskbar_item_t **out) {
  int n = 0;
  for (window_t *w = window_stack; w && n < SW_MAX; w = w->next) {
    taskbar_item_t *it = w->taskbar_item;
    if (!it || (w->flags & WIN_FLAGS_POPUP) || w->pending_destroy ||
        w->anim_state == WIN_ANIM_CLOSING)
      continue;
    int dup = 0;
    for (int i = 0; i < n; i++)
      dup |= out[i] == it;
    if (!dup)
      out[n++] = it;
  }
  return n;
}

static void switcher_close(void) {
  if (!g_sw.open)
    return;
  g_sw.open = 0;
  compositor_invalidate_rect(g_sw.r);
}

/* 1 mientras el selector está abierto (hay que seguir mirando el teclado). */
static int switcher_tick(void) {
  if (g_lock_win || g_curtain) { /* bloqueado: ni Super ni Alt+Tab */
    g_super_tap = 0;
    g_sw_steps = 0;
    g_sw_commit = 0;
    g_sw_cancel = 0;
    return 0;
  }
  if (g_super_tap) {
    g_super_tap = 0;
    if (g_apps_item && !g_sw.open) {
      window_t *f = focused_window();
      if (f && f->taskbar_item == g_apps_item)
        request_close(f); /* segunda pulsación: el panel se va */
      else
        taskbar_item_on_click(g_apps_item);
    }
  }
  if (g_sw_cancel) {
    g_sw_cancel = 0;
    g_sw_steps = 0;
    g_sw_commit = 0;
    switcher_close();
  }
  int steps = g_sw_steps;
  if (steps) {
    g_sw_steps -= steps;
    if (!g_sw.open) {
      g_sw.n = switcher_collect(g_sw.items);
      if (g_sw.n > 0) {
        g_sw.open = 1;
        g_sw.sel = 0;
        g_sw.r = switcher_rect(g_sw.n);
        g_sw_commit = 0; /* el Alt de esta pulsación aún está abajo */
      }
    }
    if (g_sw.open) {
      g_sw.sel = ((g_sw.sel + steps) % g_sw.n + g_sw.n) % g_sw.n;
      compositor_invalidate_rect(g_sw.r);
    }
  }
  if (g_sw.open && (g_sw_commit ||
                    !(evdev_key_down(K_LALT) || evdev_key_down(K_RALT)))) {
    g_sw_commit = 0;
    taskbar_item_t *it = g_sw.items[g_sw.sel];
    switcher_close();
    /* La más reciente a la vista; si están todas en el Dock, la primera. (El
     * item puede haber desaparecido mientras tanto.) */
    window_t *pick = NULL;
    for (window_t *w = window_stack; w; w = w->next)
      if (w->taskbar_item == it && (!pick || (pick->minimized && !w->minimized)))
        pick = w;
    if (pick)
      do_focus_window(pick);
  }
  g_sw_commit = 0;
  return g_sw.open;
}

static int switcher_glass_rects(glass_rect_t *out, int max) {
  if (!g_sw.open || max < 1)
    return 0;
  out[0] = (glass_rect_t){g_sw.r, AURORA_GLASS_BLUR};
  return 1;
}

static void switcher_render(uint32_t *d, int st, rect_t clip) {
  if (!g_sw.open)
    return;
  rect_t r = g_sw.r;
  if (r.x >= clip.x + clip.w || r.y >= clip.y + clip.h || r.x + r.w <= clip.x ||
      r.y + r.h <= clip.y)
    return;
  static uint32_t *scratch;
  static size_t scratch_px;
  size_t need = (size_t)r.w * r.h;
  if (need > scratch_px) {
    if (scratch)
      kfree(scratch);
    scratch = (uint32_t *)kmalloc(need * sizeof(uint32_t));
    scratch_px = scratch ? need : 0;
  }
  gfx_glass_panel(d, st, clip, r, 22, AURORA_MENU_TINT, AURORA_GLASS_BLUR,
                  AURORA_GLASS_SAT, scratch, scratch_px);
  for (int i = 0; i < g_sw.n; i++) {
    taskbar_item_t *it = g_sw.items[i];
    int cx = r.x + SW_PAD + i * SW_CELL, cy = r.y + SW_PAD;
    if (i == g_sw.sel)
      gfx_fill_rounded_rect(d, st, clip, (rect_t){cx, cy, SW_CELL, SW_CELL}, 18,
                            g_theme->menubar_pill);
    int ix = cx + (SW_CELL - SW_ICON) / 2, iy = cy + (SW_CELL - SW_ICON) / 2;
    if (it->dock_icon && it->dock_icon_state == 1)
      gfx_blit_scaled_premul(d, st, clip, ix, iy, SW_ICON, SW_ICON, it->dock_icon,
                             DOCK_ICON_SRC, DOCK_ICON_SRC);
  }
  /* Nombre de la app elegida, centrado bajo los iconos. */
  const char *name = g_sw.items[g_sw.sel]->label;
  int tw = gfx_text_width(name, FONT_ID_MENUBAR);
  int ty = r.y + SW_PAD + SW_CELL + 4;
  gfx_draw_string(d, st, clip, r.x + (r.w - tw) / 2,
                  gfx_text_center_y(FONT_ID_MENUBAR, ty, 22), name,
                  AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR);
}

/* =========================================================================
 * Panel de ventanas del Dock: con varias ventanas de una app, el clic en su
 * icono (o el clic derecho, siempre) enseña una miniatura de cada una, también
 * de las minimizadas, para elegir cuál traer, cerrarla o abrir otra.
 * =======================================================================*/
#define PICK_MAX WINSRV_MAX_WINDOWS
#define PICK_PAD 14
#define PICK_GAP 12
#define PICK_TITLE_H 26
#define PICK_NEW_H 34
#define PICK_X 22 /* lado del botón de cerrar */
#define PICK_NEW PICK_MAX /* g_pick.hover sobre «Nueva ventana» */

static struct {
  taskbar_item_t *item; /* NULL = cerrado */
  rect_t r, newr;       /* newr.w = 0: no se sabe abrir otra */
  int n, tw, th;
  window_t *win[PICK_MAX];
  rect_t cell[PICK_MAX];
  uint32_t *thumb; /* n miniaturas seguidas de tw x th (ARGB) */
  int hover, hover_x;
  int down, down_x; /* dónde se pulsó: la acción ocurre al soltar ahí */
  int grab;         /* la pulsación en curso empezó en el panel */
} g_pick;

static int picker_is_for(const taskbar_item_t *item) {
  return item && g_pick.item == item;
}

static int picker_contains(int x, int y) {
  rect_t r = g_pick.r;
  return g_pick.item && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void picker_close(void) {
  if (!g_pick.item)
    return;
  g_pick.item = NULL;
  g_pick.n = 0;
  if (g_pick.thumb)
    kfree(g_pick.thumb);
  g_pick.thumb = NULL;
  dock_hide_tip(0);
  compositor_invalidate_rect(g_pick.r);
}

/* Miniatura de la superficie ya pintada de la ventana (vale también para las
 * minimizadas): media de cada bloque de píxeles, para que el texto no se
 * convierta en ruido, centrada y con las esquinas redondeadas. */
static void picker_thumb(window_t *w, uint32_t *out, int tw, int th) {
  for (int i = 0; i < tw * th; i++)
    out[i] = 0;
  if (!w->surface || w->width <= 0 || w->height <= 0)
    return;
  int dw = tw, dh = (int)((int64_t)w->height * tw / w->width);
  if (dh > th) {
    dh = th;
    dw = (int)((int64_t)w->width * th / w->height);
  }
  dw = imax(1, dw);
  dh = imax(1, dh);
  int ox = (tw - dw) / 2, oy = (th - dh) / 2;
  gfx_fill_rounded_rect(out, tw, (rect_t){0, 0, tw, th}, (rect_t){ox, oy, dw, dh},
                        8, 0xFFFFFFFF);
  uint32_t bg = AURORA_WIN_BG | 0xFF000000u;
  for (int y = 0; y < dh; y++) {
    int y0 = (int)((int64_t)y * w->height / dh);
    int y1 = imax(y0 + 1, (int)((int64_t)(y + 1) * w->height / dh));
    for (int x = 0; x < dw; x++) {
      uint32_t *o = &out[(y + oy) * tw + x + ox];
      uint32_t mask = *o >> 24;
      if (!mask)
        continue;
      int x0 = (int)((int64_t)x * w->width / dw);
      int x1 = imax(x0 + 1, (int)((int64_t)(x + 1) * w->width / dw));
      uint32_t r = 0, g = 0, b = 0, n = 0;
      int sy = imax(1, (y1 - y0) / 4), sx = imax(1, (x1 - x0) / 4);
      for (int yy = y0; yy < y1; yy += sy)
        for (int xx = x0; xx < x1; xx += sx) {
          uint32_t c = blend_pixel_fast(
              w->surface[(size_t)(yy + SH) * w->surface_w + xx + SH], bg);
          r += (c >> 16) & 255;
          g += (c >> 8) & 255;
          b += c & 255;
          n++;
        }
      *o = (mask << 24) | ((r / n) << 16) | ((g / n) << 8) | (b / n);
    }
  }
}

static void picker_open(taskbar_item_t *item) {
  picker_close();
  if (!item)
    return;
  int n = 0;
  /* La usada más recientemente primero, como Alt+Tab. */
  for (window_t *w = window_stack; w && n < PICK_MAX; w = w->next)
    if (is_item_window(w, item) && !(w->flags & WIN_FLAGS_OVERLAY))
      g_pick.win[n++] = w;
  int can_new = (item->launch_path && item->launch_path[0]) || item->launch_id;
  if (item->fixed)
    can_new = 0; /* Aplicaciones: un solo panel */
  rect_t ir;
  if ((!n && !can_new) || !dock_item_rect(item, &ir))
    return;

  /* Miniaturas tan grandes como quepan, en las filas que hagan falta. */
  int maxw = (int)fb_width - 32;
  int bottom = dock_icons_top() - 12, maxh = bottom - MBAR_H - 12;
  int tw = 208, th = 0, cols = 1, rows = 0, w = 0, h = 0;
  for (;; tw -= 16) {
    th = tw * 5 / 8;
    cols = imax(1, imin(n, (maxw - 2 * PICK_PAD + PICK_GAP) / (tw + PICK_GAP)));
    rows = (n + cols - 1) / cols;
    w = 2 * PICK_PAD + (n ? cols * (tw + PICK_GAP) - PICK_GAP : 0);
    h = 2 * PICK_PAD + rows * (th + PICK_TITLE_H) + imax(0, rows - 1) * PICK_GAP +
        (can_new ? PICK_NEW_H + (n ? 8 : 0) : 0);
    if (h <= maxh || tw <= 80)
      break;
  }
  w = imax(w, 2 * PICK_PAD + 150);
  int x = imax(8, imin(ir.x + ir.w / 2 - w / 2, (int)fb_width - w - 8));
  g_pick.r = (rect_t){x, bottom - h, w, h};
  g_pick.n = n;
  g_pick.tw = tw;
  g_pick.th = th;
  for (int i = 0; i < n; i++) {
    int in_row = imin(cols, n - i / cols * cols); /* última fila centrada */
    int rw = in_row * (tw + PICK_GAP) - PICK_GAP;
    g_pick.cell[i] =
        (rect_t){x + (w - rw) / 2 + (i % cols) * (tw + PICK_GAP),
                 bottom - h + PICK_PAD + (i / cols) * (th + PICK_TITLE_H + PICK_GAP),
                 tw, th + PICK_TITLE_H};
  }
  g_pick.newr = can_new ? (rect_t){x + PICK_PAD, bottom - PICK_PAD - PICK_NEW_H,
                                   w - 2 * PICK_PAD, PICK_NEW_H}
                        : (rect_t){0, 0, 0, 0};
  if (n) {
    g_pick.thumb = (uint32_t *)kmalloc((size_t)n * tw * th * sizeof(uint32_t));
    for (int i = 0; g_pick.thumb && i < n; i++)
      picker_thumb(g_pick.win[i], &g_pick.thumb[(size_t)i * tw * th], tw, th);
  }
  g_pick.hover = g_pick.down = -1;
  g_pick.hover_x = g_pick.down_x = 0;
  g_pick.item = item;
  dock_hide_tip(1);
  compositor_invalidate_rect(g_pick.r);
}

/* Algo cambió en las ventanas de `item` (abrir, cerrar, minimizar). `item` puede
 * haberse liberado ya: solo se compara. */
static void picker_changed(const taskbar_item_t *item) {
  if (!picker_is_for(item))
    return;
  int alive = 0;
  for (taskbar_item_t *i = taskbar_items_head(); i; i = i->next)
    alive |= i == item;
  if (alive && compositor_item_windows(item) > 0)
    picker_open(g_pick.item);
  else
    picker_close();
}

static rect_t picker_x_rect(int i) {
  rect_t c = g_pick.cell[i];
  return (rect_t){c.x + c.w - PICK_X - 4, c.y + 4, PICK_X, PICK_X};
}

static int pt_in(int x, int y, rect_t r) {
  return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

/* Devuelve 1 si el ratón es del panel (encima, o arrastrando desde él). */
static int picker_mouse(uint8_t buttons) {
  int press = (buttons & 1) && !(last_mouse_buttons & 1);
  int release = !(buttons & 1) && (last_mouse_buttons & 1);
  int rpress = (buttons & 2) && !(last_mouse_buttons & 2);

  if (rpress && !menubar_is_open() && !drag_window && !resize_window) {
    taskbar_item_t *it = dock_hit_test(cursor_x, cursor_y);
    if (it) {
      if (picker_is_for(it))
        picker_close();
      else
        picker_open(it);
      return 1;
    }
  }
  if (!g_pick.item) {
    int was = g_pick.grab;
    if (!(buttons & 1))
      g_pick.grab = 0;
    return was; /* se cerró con el botón abajo: ese soltar tampoco es de nadie */
  }

  int inside = picker_contains(cursor_x, cursor_y);
  if ((press || rpress) && !inside) {
    /* Clic fuera: se cierra y el clic sigue su curso. Sobre su propio icono
     * decide taskbar_item_on_click al soltar. */
    if (!picker_is_for(dock_hit_test(cursor_x, cursor_y)))
      picker_close();
    return 0;
  }
  int hv = -1, hx = 0;
  if (inside) {
    for (int i = 0; i < g_pick.n; i++)
      if (pt_in(cursor_x, cursor_y, g_pick.cell[i])) {
        hv = i;
        hx = pt_in(cursor_x, cursor_y, picker_x_rect(i));
      }
    if (g_pick.newr.w && pt_in(cursor_x, cursor_y, g_pick.newr))
      hv = PICK_NEW;
  }
  if (hv != g_pick.hover || hx != g_pick.hover_x) {
    g_pick.hover = hv;
    g_pick.hover_x = hx;
    compositor_invalidate_rect(g_pick.r);
  }
  if (press) {
    g_pick.grab = 1;
    g_pick.down = hv;
    g_pick.down_x = hx;
    return 1;
  }
  if (release && g_pick.grab) {
    g_pick.grab = 0;
    if (hv >= 0 && hv == g_pick.down && hx == g_pick.down_x) {
      if (hv == PICK_NEW) {
        taskbar_item_t *it = g_pick.item;
        picker_close();
        item_launch(it);
      } else if (hx) {
        request_close(modal_target(g_pick.win[hv]));
      } else {
        window_t *w = g_pick.win[hv];
        picker_close();
        do_focus_window(w);
      }
    }
    return 1;
  }
  /* Con el botón abajo desde otro sitio (un icono del Dock arrastrado hasta
   * aquí) la pulsación sigue siendo de quien la empezó. */
  return g_pick.grab || (inside && !(buttons & 1) && !release);
}

static int picker_glass_rects(glass_rect_t *out, int max) {
  if (!g_pick.item || max < 1)
    return 0;
  out[0] = (glass_rect_t){g_pick.r, AURORA_GLASS_BLUR};
  return 1;
}

/* Copia `s` cortada con "..." para que quepa en `maxw` (sin partir UTF-8). */
static void picker_fit(const char *s, char *out, size_t cap, int maxw) {
  strncpy(out, s, cap - 1);
  out[cap - 1] = 0;
  if (gfx_text_width(out, FONT_ID_MAIN_REGULAR) <= maxw)
    return;
  size_t l = strlen(out);
  if (l > cap - 4)
    l = cap - 4;
  while (l > 0) {
    l--;
    while (l > 0 && ((unsigned char)out[l] & 0xC0) == 0x80)
      l--;
    memcpy(out + l, "...", 4);
    if (gfx_text_width(out, FONT_ID_MAIN_REGULAR) <= maxw)
      return;
  }
}

static void picker_render(uint32_t *d, int st, rect_t clip) {
  if (!g_pick.item || !rect_intersects(clip, g_pick.r))
    return;
  rect_t r = g_pick.r;
  static uint32_t *scratch;
  static size_t scratch_px;
  size_t need = (size_t)r.w * r.h;
  if (need > scratch_px) {
    if (scratch)
      kfree(scratch);
    scratch = (uint32_t *)kmalloc(need * sizeof(uint32_t));
    scratch_px = scratch ? need : 0;
  }
  gfx_glass_panel(d, st, clip, r, 18, AURORA_MENU_TINT, AURORA_GLASS_BLUR,
                  AURORA_GLASS_SAT, scratch, scratch_px);
  for (int i = 0; i < g_pick.n; i++) {
    rect_t c = g_pick.cell[i];
    const window_t *w = g_pick.win[i];
    if (i == g_pick.hover)
      gfx_fill_rounded_rect(d, st, clip, rect_grow(c, 5), 12, g_theme->menubar_pill);
    /* Las que están en el Dock, atenuadas. */
    if (g_pick.thumb)
      gfx_blit_scaled_alpha(d, st, clip, c.x, c.y, g_pick.tw, g_pick.th,
                            &g_pick.thumb[(size_t)i * g_pick.tw * g_pick.th],
                            g_pick.tw, g_pick.th, GFX_FILTER_NEAREST,
                            w->minimized ? 130 : 255);
    char t[72];
    picker_fit(w->title, t, sizeof(t), c.w - 8);
    int tw = gfx_text_width(t, FONT_ID_MAIN_REGULAR);
    gfx_draw_string(d, st, clip, c.x + (c.w - tw) / 2,
                    gfx_text_center_y(FONT_ID_MAIN_REGULAR, c.y + g_pick.th + 3,
                                      PICK_TITLE_H - 3),
                    t, w->minimized ? AURORA_TEXT_SECONDARY : AURORA_TEXT_PRIMARY,
                    FONT_ID_MAIN_REGULAR);
    if (i == g_pick.hover) {
      rect_t x = picker_x_rect(i);
      int cx = x.x + x.w / 2, cy = x.y + x.h / 2;
      gfx_fill_circle(d, st, clip, (float)cx, (float)cy, PICK_X / 2.0f,
                      g_pick.hover_x ? AURORA_TL_CLOSE : 0xD0303030);
      for (int k = -4; k <= 4; k++) {
        gfx_blend_rect(d, st, clip, (rect_t){cx + k, cy + k, 2, 1}, 0xFFFFFFFF);
        gfx_blend_rect(d, st, clip, (rect_t){cx + k, cy - k, 2, 1}, 0xFFFFFFFF);
      }
    }
  }
  if (g_pick.newr.w) {
    rect_t b = g_pick.newr;
    gfx_fill_rounded_rect(d, st, clip, b, 10,
                          g_pick.hover == PICK_NEW ? AURORA_ACCENT
                                                   : g_theme->menubar_pill);
    const char *t = "Nueva ventana";
    int tw = gfx_text_width(t, FONT_ID_MAIN_REGULAR);
    gfx_draw_string(d, st, clip, b.x + (b.w - tw) / 2,
                    gfx_text_center_y(FONT_ID_MAIN_REGULAR, b.y, b.h), t,
                    g_pick.hover == PICK_NEW ? AURORA_ACCENT_TEXT
                                             : AURORA_TEXT_PRIMARY,
                    FONT_ID_MAIN_REGULAR);
  }
}

static void run_menu_action(menu_action_t act) {
  window_t *w = focused_window();
  if ((int)act >= MENU_ACT_CMD_BASE) {
    if (w)
      winsrv_post_event(w, WINSRV_EV_MENU, (int)act - MENU_ACT_CMD_BASE, 0, 0);
    return;
  }
  if ((int)act >= MENU_ACT_FOCUS_BASE) {
    window_t *t = win_by_index((int)act - MENU_ACT_FOCUS_BASE);
    if (t)
      do_focus_window(t);
    return;
  }
  switch (act) {
  case MENU_ACT_HIDE_OTHERS:
    for (int i = 0;; i++) {
      window_t *o = win_by_index(i);
      if (!o)
        break;
      if (o != w && !o->minimized)
        do_minimize_window(o);
    }
    if (w)
      do_focus_window(w);
    break;
  case MENU_ACT_QUIT:
    /* Todas las ventanas de la app (mismo icono del Dock), o solo esta. */
    if (w) {
      taskbar_item_t *it = w->taskbar_item;
      for (int i = 0;; i++) {
        window_t *o = win_by_index(i);
        if (!o)
          break;
        if (o != w && it && o->taskbar_item == it)
          request_close(o);
      }
      request_close(w);
    }
    break;
  case MENU_ACT_NEW_WINDOW:
    if (w && can_relaunch(w)) {
      item_launch(w->taskbar_item);
    }
    break;
  case MENU_ACT_ZOOM:
    if (w)
      do_toggle_maximize(w);
    break;
  case MENU_ACT_ABOUT:
    open_about_window();
    break;
  case MENU_ACT_THEME:
    theme_set_light(!theme_is_light());
    apply_theme_change();
    theme_save();
    break;
  case MENU_ACT_LAUNCH_TERMINAL:
    launch_app("/usr/bin/terminal");
    break;
  case MENU_ACT_LAUNCH_TASKMGR:
    launch_app("/usr/bin/taskmgr");
    break;
  case MENU_ACT_LAUNCH_CALC:
    launch_app("/usr/bin/calculadora");
    break;
  case MENU_ACT_LAUNCH_ARCHIVOS:
    launch_app("/usr/bin/archivos");
    break;
  case MENU_ACT_LAUNCH_CONFIG:
    launch_app("/usr/bin/configuracion");
    break;
  case MENU_ACT_LAUNCH_APLICACIONES:
    if (g_apps_item) /* abre o cierra el panel (nunca dos a la vez) */
      taskbar_item_on_click(g_apps_item);
    else
      launch_app("/usr/bin/aplicaciones");
    break;
  case MENU_ACT_LAUNCH_IMAGENES:
    launch_app("/usr/bin/imagenes");
    break;
  case MENU_ACT_LAUNCH_NOTAS:
    launch_app("/usr/bin/notas");
    break;
  case MENU_ACT_SOUND_SETTINGS:
    kthread_run(sound_launch_thread, NULL, "launch");
    break;
  case MENU_ACT_WIFI_PASSWORD:
    launch_wifi_password(menubar_wifi_ssid());
    break;
  case MENU_ACT_RESTART:
    kthread_run(power_thread, (void *)(uintptr_t)POWER_ACTION_RESTART,
                "power");
    break;
  case MENU_ACT_SHUTDOWN:
    kthread_run(power_thread, (void *)(uintptr_t)POWER_ACTION_OFF, "power");
    break;
  case MENU_ACT_MINIMIZE:
    if (w)
      do_minimize_window(w);
    break;
  case MENU_ACT_CLOSE:
    if (w)
      request_close(w);
    break;
  default:
    break;
  }
}

/* Olvida cualquier interacción en curso con `win` (drag, resize, botón). */
static void drop_interaction(window_t *win) {
  if (drag_window == win)
    drag_window = NULL;
  if (pressed_win == win) {
    pressed_win = NULL;
    pressed_btn = WIN_BTN_NONE;
  }
  if (resize_window == win)
    finish_resize();
  if (title_click_win == win)
    title_click_win = NULL;
}

/* Otra ventana de la misma app nace donde la anterior y la taparía entera: se
 * baja un escalón (la barra de título de la otra queda a la vista). */
static void cascade_place(window_t *win) {
  if (win->flags & (WIN_FLAGS_POPUP | WIN_FLAGS_LOCK | WIN_FLAGS_OVERLAY |
                    WIN_FLAGS_NODECORATION))
    return;
  rect_t wa = compositor_work_area();
  int ox = win->x, oy = win->y;
  for (window_t *w = window_stack; w;) {
    if (w->x != win->x || w->y != win->y || w->minimized || w->maximized ||
        (w->flags & WIN_FLAGS_HIDDEN)) {
      w = w->next;
      continue;
    }
    if (win->x + 32 + win->width > wa.x + wa.w ||
        win->y + 32 + win->height > wa.y + wa.h)
      break;
    win->x += 32;
    win->y += 32;
    w = window_stack; /* puede coincidir ahora con otra */
  }
  if (win->x != ox || win->y != oy)
    winsrv_post_event(win, WINSRV_EV_MOVE, win->x, win->y, 0);
}

static void do_attach(window_t *win) {
  if (!win)
    return;
  /* La barra de título nunca debe quedar bajo la barra de menús. */
  if (win->y < MBAR_H && !(win->flags & WIN_FLAGS_LOCK))
    win->y = MBAR_H;
  cascade_place(win);

  stack_push(win);

  if (win->flags & WIN_FLAGS_LOCK) {
    g_lock_win = win;
    g_curtain = 0;
    picker_close();
  }
  if (!(win->flags & (WIN_FLAGS_POPUP | WIN_FLAGS_LOCK)))
    win->taskbar_item =
        taskbar_add_item(TASKBAR_ITEM_APP_ICON, win->title, win->icon_symbol,
                         win->icon_bg_color, taskbar_item_on_click);
  if (win->taskbar_item && win->icon_bmp_node)
    win->taskbar_item->icon_bmp_node = win->icon_bmp_node;

  lock_raise();
  invalidate_window(win);
  dock_invalidate_layout();
  picker_changed(win->taskbar_item);
  dock_bounce(win->taskbar_item); /* la app "se abre" en el Dock */
}

/* "Acerca de AuroraOS": ventana del propio compositor, centrada en la zona
 * útil. Si ya está abierta, se trae al frente. */
static void open_about_window(void) {
  if (about_win && stack_contains(about_win) && !about_win->pending_destroy) {
    do_focus_window(about_win);
    return;
  }
  rect_t wa = compositor_work_area();
  int x = wa.x + (wa.w - ABOUT_W) / 2;
  int y = wa.y + imax(0, (wa.h - ABOUT_H) / 3);
  window_t *w = window_create(x, y, ABOUT_W, ABOUT_H, "Acerca de AuroraOS",
                              WIN_FLAGS_FIXED_SIZE);
  if (!w)
    return;
  win_set_icon_text(w, "@", AURORA_ACCENT);
  about_paint(w);
  about_win = w;
  do_attach(w);
  do_focus_window(w);
}

static void do_close_begin(window_t *win) {
  if (!win)
    return;
  if (win == g_lock_win) /* el escritorio recupera el teclado y el raton ya */
    g_lock_win = NULL;
  window_start_close_animation(win);
  win->pending_destroy = 1;
  drop_interaction(win);
  invalidate_window(win);
  picker_changed(win->taskbar_item);
}

/* Icono del Dock de la ventana: destino del genie. */
static rect_t dock_target(const window_t *win) {
  rect_t r = {0, 0, 0, 0};
  if (win->taskbar_item && !dock_item_rect(win->taskbar_item, &r))
    r = (rect_t){0, 0, 0, 0};
  return r;
}

/* Una sola ventana hacia el Dock. Devuelve 1 si tenía el foco. */
static int minimize_one(window_t *win) {
  drop_interaction(win);
  window_start_minimize_animation(win, dock_target(win));
  int was_focused = (win->flags & WIN_FLAGS_FOCUSED) != 0;
  if (was_focused) {
    win->flags &= ~WIN_FLAGS_FOCUSED;
    win->flags |= WIN_FLAGS_INACTIVE;
    win->dirty = 1;
    winsrv_post_event(win, WINSRV_EV_BLUR, 0, 0, 0);
    taskbar_set_active_item(NULL);
  }
  invalidate_window(win);
  return was_focused;
}

static void do_minimize_window(window_t *win) {
  if (!win || win->anim_state == WIN_ANIM_CLOSING || win->pending_destroy)
    return;
  /* Con un diálogo modal por medio se va el grupo entero: dejar a la vista una
   * ventana que no responde no sirve de nada. */
  if (modal_target(win) != win || win->modal)
    win = win_root(win);
  int was_focused = 0;
  for (window_t *w = window_stack; w; w = w->next) {
    if (w == win || !win_under(w, win) || w->minimized || w->pending_destroy ||
        (w->flags & WIN_FLAGS_HIDDEN) || w->anim_state == WIN_ANIM_CLOSING)
      continue;
    w->min_group = 1;
    was_focused |= minimize_one(w);
  }
  win->min_group = 0;
  if (!win->minimized && !(win->flags & WIN_FLAGS_HIDDEN))
    was_focused |= minimize_one(win);
  dock_invalidate_layout();
  picker_changed(win->taskbar_item);

  /* Como macOS: el foco pasa a la siguiente ventana visible. */
  if (was_focused) {
    window_t *next = next_focus_candidate(win);
    if (next)
      do_focus_window(next);
  }
  update_menubar_title();
}

static void restore_one(window_t *win) {
  if (!win->minimized && !(win->flags & WIN_FLAGS_HIDDEN))
    return;
  /* Vuelve del Dock con el genie inverso. */
  win->flags &= ~WIN_FLAGS_HIDDEN;
  win->min_group = 0;
  window_start_restore_animation(win, dock_target(win));
  win->dirty = 1;
  invalidate_window(win);
}

static void do_focus_window(window_t *win) {
  if (!win)
    return;
  if (win->anim_state == WIN_ANIM_CLOSING || win->pending_destroy)
    return;
  if ((g_lock_win && win != g_lock_win) || (g_curtain && !g_lock_win))
    return; /* con la pantalla de bloqueo (o la cortina), solo ella */

  win = modal_target(win); /* si un diálogo la bloquea, el foco es para él */

  window_t *root = win_root(win);
  for (window_t *w = window_stack; w; w = w->next)
    if ((w->min_group || win_under(win, w)) && win_root(w) == root &&
        !w->pending_destroy && w->anim_state != WIN_ANIM_CLOSING)
      restore_one(w);

  if (window_stack == win && (win->flags & WIN_FLAGS_FOCUSED))
    return;

  group_raise(win);
  if (win->flags & WIN_FLAGS_FOCUSED)
    return; /* ya lo tenía: solo ha subido */

  window_t *old_focus = NULL;
  for (window_t *c = window_stack; c; c = c->next) {
    if (c != win && (c->flags & WIN_FLAGS_FOCUSED)) {
      old_focus = c;
      c->flags &= ~WIN_FLAGS_FOCUSED;
      c->flags |= WIN_FLAGS_INACTIVE;
      c->dirty = 1;
    }
  }

  win->flags |= WIN_FLAGS_FOCUSED;
  win->flags &= ~WIN_FLAGS_INACTIVE;
  win->dirty = 1;

  if (win->taskbar_item)
    taskbar_set_active_item(win->taskbar_item);

  invalidate_window(win);
  if (old_focus)
    invalidate_window(old_focus);

  if (old_focus)
    winsrv_post_event(old_focus, WINSRV_EV_BLUR, 0, 0, 0);
  winsrv_post_event(win, WINSRV_EV_FOCUS, 0, 0, 0);

  dock_invalidate_layout();
  update_menubar_title();
}

/* `win` pasa a colgar de `parent` (o queda suelta). */
/* automatic: 0 = `parent`; 1 = la ventana de delante del mismo proceso; 2 = la de
 * delante, sea de quien sea (nunca modal: es una suposición). */
static void do_set_parent(window_t *win, window_t *parent, int modal, int automatic) {
  if (automatic) {
    parent = NULL;
    modal = modal && automatic == 1;
    for (window_t *w = window_stack; w && !parent; w = w->next)
      if (w != win && !(w->flags & (WIN_FLAGS_POPUP | WIN_FLAGS_LOCK)) &&
          !w->pending_destroy && w->anim_state != WIN_ANIM_CLOSING &&
          !win_under(w, win) && 
          (automatic == 2 ? !w->minimized && !(w->flags & WIN_FLAGS_HIDDEN)
                          : winsrv_same_owner(w, win)))
        parent = w;
  }
  if (parent && (!stack_contains(parent) || win_under(parent, win)))
    parent = NULL; /* ya no existe, o haría un bucle */
  modal = modal && parent;
  if (win->parent == parent && win->modal == modal)
    return;
  win->parent = parent;
  win->modal = modal;
  if (parent) {
    /* Un solo icono en el Dock para la app y sus diálogos. */
    taskbar_item_t *pi = parent->taskbar_item;
    if (pi && pi->app_id[0] && win->taskbar_item && win->taskbar_item != pi &&
        !win->taskbar_item->app_id[0])
      do_win_app(win, pi->app_id);
    window_t *f = focused_window();
    if (f && win_root(f) == win_root(win))
      do_focus_window(f); /* ordena el grupo y, si es modal, le da el foco */
  }
  dock_invalidate_layout();
  picker_changed(win->taskbar_item);
}

static void do_unfocus_all(void) {
  int changed = 0;
  for (window_t *c = window_stack; c; c = c->next) {
    if (c->flags & WIN_FLAGS_FOCUSED) {
      c->flags &= ~WIN_FLAGS_FOCUSED;
      c->flags |= WIN_FLAGS_INACTIVE;
      c->dirty = 1;
      invalidate_window(c);
      winsrv_post_event(c, WINSRV_EV_BLUR, 0, 0, 0);
      changed = 1;
    }
  }
  if (changed) {
    taskbar_set_active_item(NULL);
    dock_invalidate_layout();
    update_menubar_title();
  }
}

/* Destrucción final (tras la animación de cierre). */
/* ---- Recientes del Dock ---- */
#define DOCK_RECENT_MAX 3
#define DOCK_KNOWN_ONLY 0x80000000u
#define MAX_KNOWN 64
static struct {
  uint32_t id;
  char app_id[48];
} g_known[MAX_KNOWN];
static uint32_t g_recent_seq;

static uint32_t known_launcher(const char *app_id) {
  for (int i = 0; i < MAX_KNOWN; i++)
    if (g_known[i].id && !strcmp(g_known[i].app_id, app_id))
      return g_known[i].id;
  return 0;
}

/* Deja como mucho DOCK_RECENT_MAX recientes: se van las más antiguas. */
static void recents_trim(void) {
  for (;;) {
    int n = 0;
    taskbar_item_t *oldest = NULL;
    for (taskbar_item_t *i = taskbar_items_head(); i; i = i->next)
      if (i->recent && i->win_count == 0) {
        n++;
        if (!oldest || i->recent_seq < oldest->recent_seq)
          oldest = i;
      }
    if (n <= DOCK_RECENT_MAX || !oldest)
      break;
    dock_forget(oldest);
    if (dock_pressed_item == oldest)
      dock_pressed_item = NULL;
    taskbar_remove_item_ptr(oldest);
  }
  dock_invalidate_layout();
}

static void do_destroy(window_t *win) {
  if (!win)
    return;
  int was_focused = (win->flags & WIN_FLAGS_FOCUSED) != 0;
  if (win == g_lock_win)
    g_lock_win = NULL;
  drop_interaction(win);
  stack_unlink(win);

  /* Sus diálogos pasan a colgar de la ventana de la que colgaba ella. */
  window_t *parent = win->parent;
  for (window_t *w = window_stack; w; w = w->next)
    if (w->parent == win) {
      w->parent = parent;
      w->modal = w->modal && parent;
    }
  taskbar_item_t *item = win->taskbar_item;

  compositor_invalidate_rect(
      rect_bounding_box(win->last_vis, win_damage_rect(win)));
  if (win == about_win)
    about_win = NULL;
  if (win->taskbar_item && win->taskbar_item->pinned) {
    /* El lanzador fijado se queda; solo se desengancha la ventana. */
    taskbar_item_t *pin = win->taskbar_item;
    if (pin->win_count > 0)
      pin->win_count--;
    if (pin->win_count == 0)
      pin->is_active = 0;
    win->taskbar_item = NULL;
  }
  if (win->taskbar_item && win->taskbar_item->win_count > 1) {
    /* App no fijada con más ventanas abiertas: el icono sigue. */
    win->taskbar_item->win_count--;
    win->taskbar_item = NULL;
  } else if (win->taskbar_item && win->taskbar_item->app_id[0] &&
             (win->taskbar_item->launch_path || win->taskbar_item->launch_id) &&
             !(win->flags & WIN_FLAGS_POPUP)) {
    /* Última ventana de una app no fijada que se sabe relanzar: pasa a la
     * zona de recientes del Dock. */
    taskbar_item_t *it = win->taskbar_item;
    it->win_count = 0;
    it->is_active = 0;
    it->recent = 1;
    it->recent_seq = ++g_recent_seq;
    win->taskbar_item = NULL;
    recents_trim();
  }
  if (win->taskbar_item) {
    dock_forget(win->taskbar_item);
    if (dock_pressed_item == win->taskbar_item)
      dock_pressed_item = NULL;
  }
  window_destroy(win); /* también quita el item de la taskbar */
  dock_invalidate_layout();
  picker_changed(item);

  /* Como en macOS: al cerrar la ventana activa, pasa el foco a la siguiente
   * visible que no se esté cerrando. */
  if (was_focused) {
    /* La app puede cerrarse a la vez que su diálogo: una ventana madre que ya
     * se va no admite el foco, y sin esto no lo tendría nadie. */
    int parent_ok = parent && !parent->minimized && !parent->pending_destroy &&
                    !(parent->flags & WIN_FLAGS_HIDDEN) &&
                    parent->anim_state != WIN_ANIM_CLOSING;
    window_t *next = parent_ok ? parent : next_focus_candidate(NULL);
    if (next)
      do_focus_window(next);
  }
  update_menubar_title();
}

static void do_toggle_maximize(window_t *win) {
  if (!win || win->anim_state != WIN_ANIM_NONE ||
      (win->flags & (WIN_FLAGS_NODECORATION | WIN_FLAGS_FIXED_SIZE)))
    return;

  rect_t wa = compositor_work_area();
  int nx, ny, nw, nh;
  if (win->maximized) {
    nx = win->restore_x;
    ny = win->restore_y;
    nw = win->restore_w;
    nh = win->restore_h;
  } else {
    if (!win->tiled) { /* encajada: se vuelve al tamaño de antes de encajar */
      win->restore_x = win->x;
      win->restore_y = win->y;
      win->restore_w = win->width;
      win->restore_h = win->height;
    }
    win->tiled = 0;
    /* Como el Zoom de macOS: la zona útil con un pequeño margen, para que la
     * sombra y las esquinas sigan viéndose. */
    nx = wa.x + 6;
    ny = wa.y + 4;
    nw = imin(wa.w - 12, RESIZE_MAX);
    nh = imin(wa.h - 8, RESIZE_MAX);
  }

  if (!window_resize(win, nw, nh, 0))
    return; /* falló la reserva: no cambiar nada más */

  win->x = nx;
  win->y = ny;
  win->maximized = !win->maximized;
  win->dirty = 1;
  invalidate_window(win);
  winsrv_post_event(win, WINSRV_EV_RESIZE, win->content_w, win->content_h, 0);
  winsrv_post_event(win, WINSRV_EV_MOVE, nx, ny, 0);
  winsrv_post_event(win, WINSRV_EV_STATE, win->maximized, 0, 0);
}

static rect_t snap_target(int zone) {
  rect_t wa = compositor_work_area();
  int half = (wa.w - 18) / 2;
  if (zone == SNAP_LEFT)
    return (rect_t){wa.x + 6, wa.y + 4, half, wa.h - 8};
  if (zone == SNAP_RIGHT)
    return (rect_t){wa.x + 12 + half, wa.y + 4, wa.w - 18 - half, wa.h - 8};
  return (rect_t){wa.x + 6, wa.y + 4, wa.w - 12, wa.h - 8};
}

static void snap_set(int zone) {
  if (zone == g_snap)
    return;
  if (g_snap)
    compositor_invalidate_rect(g_snap_r);
  g_snap = zone;
  if (zone) {
    g_snap_r = snap_target(zone);
    compositor_invalidate_rect(g_snap_r);
  }
}

/* Coloca `win` en media pantalla (o la maximiza) al soltarla en un borde. */
static void snap_apply(window_t *win, int zone) {
  if (!win || (win->flags & (WIN_FLAGS_NODECORATION | WIN_FLAGS_FIXED_SIZE)))
    return;
  if (zone == SNAP_TOP) {
    if (!win->maximized)
      do_toggle_maximize(win);
    return;
  }
  rect_t t = snap_target(zone);
  if (!win->tiled && !win->maximized) {
    win->restore_x = win->x;
    win->restore_y = win->y;
    win->restore_w = win->width;
    win->restore_h = win->height;
  }
  compositor_invalidate_rect((rect_t){win->x - 40, win->y - 40, win->width + 80,
                                      win->height + 80});
  window_resize(win, imin(t.w, RESIZE_MAX), imin(t.h, RESIZE_MAX), 0);
  win->x = t.x;
  win->y = t.y;
  win->tiled = 1;
  win->maximized = 0;
  win->dirty = 1;
  invalidate_window(win);
  winsrv_post_event(win, WINSRV_EV_RESIZE, win->content_w, win->content_h, 0);
  winsrv_post_event(win, WINSRV_EV_MOVE, win->x, win->y, 0);
}

/* Al arrastrar una ventana encajada vuelve a su tamaño de antes, con el
 * cursor en la misma proporción de la barra de título. */
static void snap_release_size(window_t *win) {
  if (!win->tiled && !win->maximized)
    return;
  win->tiled = 0;
  if (win->restore_w <= 0 || win->restore_h <= 0)
    return;
  int old_w = win->width;
  compositor_invalidate_rect((rect_t){win->x - 40, win->y - 40, win->width + 80,
                                      win->height + 80});
  window_resize(win, win->restore_w, win->restore_h, 0);
  if (old_w > 0)
    drag_offset_x = drag_offset_x * win->width / old_w;
  win->dirty = 1;
  winsrv_post_event(win, WINSRV_EV_RESIZE, win->content_w, win->content_h, 0);
}

/* Fija (o actualiza) un lanzador en el Dock. Con el bit alto de launch_id,
 * userspace solo da a conocer una app instalada (sin fijarla): sirve para
 * relanzarla desde la zona de recientes. */
static void do_dock_pin(const comp_cmd_t *c) {
  if ((uint32_t)c->value & DOCK_KNOWN_ONLY) {
    uint32_t id = (uint32_t)c->value & ~DOCK_KNOWN_ONLY;
    int slot = -1;
    for (int i = 0; i < MAX_KNOWN; i++)
      if (g_known[i].id && !strcmp(g_known[i].app_id, c->app_id)) {
        slot = i;
        break;
      }
    for (int i = 0; slot < 0 && i < MAX_KNOWN; i++)
      if (!g_known[i].id)
        slot = i;
    if (slot >= 0) {
      g_known[slot].id = id;
      strncpy(g_known[slot].app_id, c->app_id, sizeof(g_known[slot].app_id) - 1);
    }
    return;
  }
  taskbar_item_t *it = NULL;
  for (taskbar_item_t *i = taskbar_items_head(); i; i = i->next)
    if (i->pinned && !strcmp(i->app_id, c->app_id)) {
      it = i;
      break;
    }
  if (it && it->fixed)
    return; /* los lanzadores del sistema no se tocan desde userspace */
  if (!it) {
    it = taskbar_add_item(TASKBAR_ITEM_APP_ICON, c->title, c->symbol, c->color,
                          taskbar_item_on_click);
    if (!it)
      return;
    it->pinned = 1;
    strncpy(it->app_id, c->app_id, sizeof(it->app_id) - 1);
  }
  it->launch_id = (uint32_t)c->value;
  if (c->node) {
    it->icon_bmp_node = c->node;
    it->dock_icon_state = 0; /* regenerar con el icono real */
  }
  dock_invalidate_layout();
}

/* La ventana `win` pertenece a la app `app_id`: si hay un lanzador fijado
 * para ella, pasa a colgar de él (un solo icono por app). */
static void do_win_app(window_t *win, const char *app_id) {
  taskbar_item_t *pin = NULL;
  for (taskbar_item_t *i = taskbar_items_head(); i; i = i->next)
    if ((i->pinned || i->recent || (i->app_id[0] && i->win_count > 0)) &&
        i != win->taskbar_item && !strcmp(i->app_id, app_id)) {
      pin = i;
      break;
    }
  if (!pin) {
    /* Primera ventana de una app no fijada: su icono aprende a relanzarla
     * (para la zona de recientes). */
    taskbar_item_t *it = win->taskbar_item;
    if (!it || it->pinned || it->app_id[0])
      return;
    strncpy(it->app_id, app_id, sizeof(it->app_id) - 1);
    it->win_count = 1;
    if (!strncmp(app_id, "aurora.", 7) && app_id[7]) {
      char *b = it->launch_buf;
      memcpy(b, "/usr/bin/", 9);
      strncpy(b + 9, app_id + 7, sizeof(it->launch_buf) - 10);
      it->launch_path = b;
    } else {
      it->launch_id = known_launcher(app_id);
    }
    return;
  }
  if (win->taskbar_item == pin)
    return;
  pin->recent = 0;
  taskbar_item_t *old = win->taskbar_item;
  win->taskbar_item = pin;
  if (old) {
    dock_forget(old);
    if (dock_pressed_item == old)
      dock_pressed_item = NULL;
    taskbar_remove_item_ptr(old);
  }
  pin->win_count++;
  pin->launching = 0;
  if (win->flags & WIN_FLAGS_FOCUSED)
    taskbar_set_active_item(pin);
  dock_invalidate_layout();
  dock_bounce(pin);
}

/* Tamaño pedido por la propia app. */
static void do_client_resize(window_t *win, int w, int h) {
  if (win->maximized || win == resize_window)
    return; /* manda el usuario */
  if (win->anim_state != WIN_ANIM_NONE) { /* se aplica al acabar la animación */
    win->pending_w = w;
    win->pending_h = h;
    return;
  }
  if (w == win->width && h == win->height)
    return;
  if (!window_resize(win, w, h, 0))
    return;
  win->tiled = 0;
  /* Que no crezca hacia fuera de la pantalla si cabe moviéndola. */
  rect_t wa = compositor_work_area();
  if (!(win->flags & WIN_FLAGS_NODECORATION)) {
    int x = imax(wa.x, imin(win->x, wa.x + wa.w - w));
    int y = imax(wa.y, imin(win->y, wa.y + wa.h - h));
    if (x != win->x || y != win->y) {
      win->x = x;
      win->y = y;
      winsrv_post_event(win, WINSRV_EV_MOVE, x, y, 0);
    }
  }
  invalidate_window(win);
  winsrv_post_event(win, WINSRV_EV_RESIZE, win->content_w, win->content_h, 0);
}

static void exec_cmd(const comp_cmd_t *c) {
  switch (c->type) {
  case CMD_ATTACH:
    do_attach(c->win);
    break;
  case CMD_CLOSE:
    if (stack_contains(c->win))
      do_close_begin(c->win);
    break;
  case CMD_MINIMIZE:
    if (stack_contains(c->win))
      do_minimize_window(c->win);
    break;
  case CMD_FOCUS:
    if (stack_contains(c->win))
      do_focus_window(c->win);
    break;
  case CMD_ICON_BMP:
    if (stack_contains(c->win))
      win_set_icon_bmp(c->win, c->node);
    break;
  case CMD_TITLE:
    if (stack_contains(c->win)) {
      memcpy(c->win->title, c->title, sizeof(c->win->title));
      c->win->title[sizeof(c->win->title) - 1] = 0;
      if (c->win->taskbar_item && !c->win->taskbar_item->pinned) {
        strncpy(c->win->taskbar_item->label, c->win->title,
                sizeof(c->win->taskbar_item->label) - 1);
        dock_invalidate_layout();
      }
      c->win->dirty = 1; /* redibuja la barra de titulo */
      invalidate_window(c->win);
      update_menubar_title();
    }
    break;
  case CMD_MAXIMIZE:
    /* do_toggle_maximize alterna y no hace nada durante una animacion (p. ej.
     * la de apertura): se deja pendiente y se aplica al terminar. */
    if (stack_contains(c->win)) {
      if (c->win->anim_state != WIN_ANIM_NONE)
        c->win->pending_max = c->value ? 1 : 2;
      else if (!!c->win->maximized != !!c->value)
        do_toggle_maximize(c->win);
    }
    break;
  case CMD_DOCK_PIN:
    do_dock_pin(c);
    break;
  case CMD_RESTYLE:
    theme_restyle();
    apply_theme_change();
    break;
  case CMD_THEME_SET:
    if (!!(c->value & 1) != theme_is_light()) {
      theme_set_light(c->value & 1);
      apply_theme_change();
    }
    if (c->value & 2) /* pedido por una app (Configuracion): recordarlo */
      theme_save();
    break;
  case CMD_WALLPAPER: {
    tar_node_t *old_wall = custom_wall;
    custom_wall = c->node;
    reload_wallpaper();
    if (bg_wallpaper_node == old_wall)
      bg_wallpaper_node = NULL;
    wallpaper_free(old_wall);
    compositor_invalidate_rect(screen_rect());
    break;
  }
  case CMD_WIN_APP:
    if (stack_contains(c->win))
      do_win_app(c->win, c->app_id);
    break;
  case CMD_WIN_CURSOR:
    if (stack_contains(c->win) && c->value >= 0 && c->value < CURSOR_COUNT) {
      c->win->cursor = (uint8_t)c->value;
      update_cursor_shape();
    }
    break;
  case CMD_WIN_RESIZE:
    /* La app pone su tamaño (diálogo que crece, mínimo mayor...). Las de tamaño
     * fijo también pueden: lo fijo es para el usuario. */
    if (stack_contains(c->win))
      do_client_resize(c->win, (c->value >> 16) & 0xFFFF, c->value & 0xFFFF);
    break;
  case CMD_WIN_PARENT:
    if (stack_contains(c->win))
      do_set_parent(c->win, c->parent, c->value & 1, c->value >> 1);
    break;
  case CMD_WIN_GRAB:
    /* xdg_toplevel.move/resize: solo mientras siga pulsado el boton izquierdo
     * (el cliente lo pide con el serial de ese clic). */
    if (stack_contains(c->win) && (last_mouse_buttons & 0x01) && !drag_window &&
        !resize_window && c->win->anim_state == WIN_ANIM_NONE &&
        !(c->win->flags & (WIN_FLAGS_NODECORATION | WIN_FLAGS_POPUP))) {
      window_t *win = c->win;
      if (c->value == 0) {
        drag_window = win;
        drag_offset_x = cursor_x - win->x;
        drag_offset_y = cursor_y - win->y;
      } else if (!(win->flags & WIN_FLAGS_FIXED_SIZE)) {
        begin_resize(win, c->value);
      }
    }
    break;
  }
}

/* API pública: encola y despierta. */
window_t *compositor_create_window(int x, int y, int w, int h,
                                   const char *title, uint32_t flags) {
  if (flags & WIN_FLAGS_LOCK) { /* pantalla de bloqueo: sin marco, en (0,0) */
    flags |= WIN_FLAGS_NODECORATION;
    x = y = 0;
  } else if (flags & WIN_FLAGS_OVERLAY) { /* panel: bajo la barra, sin marco */
    flags |= WIN_FLAGS_NODECORATION;
    x = 0;
    y = MBAR_H;
  } else if (aurora_kiosk()) { /* instalador: sin marco, centrada en la pantalla */
    flags |= WIN_FLAGS_NODECORATION;
    x = ((int)fb_width - w) / 2;
    y = ((int)fb_height - h) / 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
  }
  window_t *win = window_create(x, y, w, h, title, flags);
  if (!win)
    return NULL;
  comp_cmd_t c = {.type = CMD_ATTACH, .win = win, .node = NULL};
  cmd_post(&c);
  return win;
}
void compositor_close_window(window_t *win) {
  comp_cmd_t c = {.type = CMD_CLOSE, .win = win, .node = NULL};
  cmd_post(&c);
}
void compositor_minimize_window(window_t *win) {
  comp_cmd_t c = {.type = CMD_MINIMIZE, .win = win, .node = NULL};
  cmd_post(&c);
}
void compositor_focus_window(window_t *win) {
  comp_cmd_t c = {.type = CMD_FOCUS, .win = win, .node = NULL};
  cmd_post(&c);
}
void compositor_set_title(window_t *win, const char *title) {
  comp_cmd_t c = {.type = CMD_TITLE, .win = win, .node = NULL};
  strncpy(c.title, title, sizeof(c.title) - 1);
  cmd_post(&c);
}
void compositor_set_maximized(window_t *win, int maximized) {
  comp_cmd_t c = {
      .type = CMD_MAXIMIZE, .win = win, .node = NULL, .value = maximized};
  cmd_post(&c);
}
void compositor_dock_pin(const char *name, const char *app_id,
                         const char *symbol, uint32_t color, uint32_t launch_id,
                         tar_node_t *icon) {
  comp_cmd_t c = {.type = CMD_DOCK_PIN,
                  .node = icon,
                  .color = color,
                  .value = (int)launch_id};
  strncpy(c.title, name, sizeof(c.title) - 1);
  strncpy(c.app_id, app_id, sizeof(c.app_id) - 1);
  strncpy(c.symbol, symbol, sizeof(c.symbol) - 1);
  cmd_post(&c);
}
void compositor_restyle(void) {
  comp_cmd_t c = {.type = CMD_RESTYLE};
  cmd_post(&c);
}
void compositor_request_theme(int light) {
  comp_cmd_t c = {.type = CMD_THEME_SET, .value = (light ? 1 : 0) | 2};
  cmd_post(&c);
}
void compositor_set_app_id(window_t *win, const char *app_id) {
  comp_cmd_t c = {.type = CMD_WIN_APP, .win = win};
  strncpy(c.app_id, app_id, sizeof(c.app_id) - 1);
  cmd_post(&c);
}
void compositor_set_cursor(window_t *win, int shape) {
  comp_cmd_t c = {.type = CMD_WIN_CURSOR, .win = win, .value = shape};
  cmd_post(&c);
}
void compositor_request_resize(window_t *win, int w, int h) {
  comp_cmd_t c = {.type = CMD_WIN_RESIZE, .win = win, .value = (w << 16) | h};
  cmd_post(&c);
}
void compositor_begin_grab(window_t *win, int edges) {
  comp_cmd_t c = {.type = CMD_WIN_GRAB, .win = win, .value = edges};
  cmd_post(&c);
}
void compositor_set_parent(window_t *win, window_t *parent, int modal, int automatic) {
  comp_cmd_t c = {.type = CMD_WIN_PARENT,
                  .win = win,
                  .parent = parent,
                  .value = (modal ? 1 : 0) | (automatic << 1)};
  cmd_post(&c);
}
void compositor_set_icon_bmp(window_t *win, tar_node_t *node) {
  comp_cmd_t c = {.type = CMD_ICON_BMP, .win = win, .node = node};
  cmd_post(&c);
}

/* =========================================================================
 * Cursor (imágenes de cursor.c, mezcladas sobre el backbuffer al volcar)
 * =======================================================================*/
static rect_t cursor_rect(void) {
  const cursor_img_t *c = cursor_get(cursor_shape);
  return (rect_t){cursor_x - c->hot_x, cursor_y - c->hot_y, c->w, c->h};
}

/* El cursor cambió de sitio o de forma: repintar donde estaba y donde está. */
static void cursor_moved(void) {
  rect_t now = cursor_rect();
  if (now.x == cursor_drawn.x && now.y == cursor_drawn.y &&
      now.w == cursor_drawn.w)
    return;
  compositor_invalidate_rect(cursor_drawn);
  compositor_invalidate_rect(now);
  cursor_drawn = now;
}

static void set_cursor_shape(cursor_shape_t s) {
  if (s == cursor_shape)
    return;
  cursor_shape = s;
  compositor_invalidate_rect(cursor_drawn);
  cursor_drawn = (rect_t){0, 0, 0, 0};
  cursor_moved();
}

/* Mezcla el cursor sobre `row` (píxeles x0..x0+n de la fila y, ya copiados del
 * backbuffer). Nunca se lee VRAM. */
static void draw_cursor_row(uint32_t *row, int x0, int n, int y) {
  const cursor_img_t *c = cursor_get(cursor_shape);
  rect_t cr = cursor_rect();
  rect_t r = rect_clip((rect_t){x0, y, n, 1}, cr);
  if (r.w <= 0)
    return;
  const uint32_t *src = &c->px[(y - cr.y) * c->w + (r.x - cr.x)];
  uint32_t *out = &row[r.x - x0];
  for (int x = 0; x < r.w; x++) {
    if (src[x] >> 24)
      out[x] = blend_pixel_fast(src[x], out[x]);
  }
}

static int edges_for_hit(win_hit_t h) {
  switch (h) {
  case WIN_HIT_RESIZE_R:
    return RESIZE_EDGE_RIGHT;
  case WIN_HIT_RESIZE_B:
    return RESIZE_EDGE_BOTTOM;
  case WIN_HIT_RESIZE_BR:
    return RESIZE_EDGE_RIGHT | RESIZE_EDGE_BOTTOM;
  case WIN_HIT_RESIZE_L:
    return RESIZE_EDGE_LEFT;
  case WIN_HIT_RESIZE_T:
    return RESIZE_EDGE_TOP;
  case WIN_HIT_RESIZE_TL:
    return RESIZE_EDGE_TOP | RESIZE_EDGE_LEFT;
  case WIN_HIT_RESIZE_TR:
    return RESIZE_EDGE_TOP | RESIZE_EDGE_RIGHT;
  case WIN_HIT_RESIZE_BL:
    return RESIZE_EDGE_BOTTOM | RESIZE_EDGE_LEFT;
  default:
    return RESIZE_EDGE_NONE;
  }
}

static cursor_shape_t shape_for_edges(int e) {
  int h = e & (RESIZE_EDGE_LEFT | RESIZE_EDGE_RIGHT);
  int v = e & (RESIZE_EDGE_TOP | RESIZE_EDGE_BOTTOM);
  if (h && v) {
    int nwse = (e & RESIZE_EDGE_LEFT) ? (e & RESIZE_EDGE_TOP) != 0
                                      : (e & RESIZE_EDGE_BOTTOM) != 0;
    return nwse ? CURSOR_RESIZE_NWSE : CURSOR_RESIZE_NESW;
  }
  if (h)
    return CURSOR_RESIZE_EW;
  if (v)
    return CURSOR_RESIZE_NS;
  return CURSOR_ARROW;
}

/* Ventana interactiva más alta bajo el cursor y la zona tocada. */
static window_t *window_at_cursor(win_hit_t *hit) {
  for (window_t *w = window_stack; w; w = w->next) {
    if ((w->flags & WIN_FLAGS_HIDDEN) || w->anim_state != WIN_ANIM_NONE)
      continue;
    win_hit_t h = window_hit_test(w, cursor_x, cursor_y);
    if (h != WIN_HIT_NONE) {
      *hit = h;
      return w;
    }
  }
  *hit = WIN_HIT_NONE;
  return NULL;
}

static void update_cursor_shape(void) {
  cursor_shape_t s = CURSOR_ARROW;
  if (resize_window) {
    s = shape_for_edges(resize_edge);
  } else if (!drag_window && !pressed_win && !menubar_is_open() &&
             cursor_y >= MBAR_H && !osd_contains(cursor_x, cursor_y) &&
             !dock_hit_test(cursor_x, cursor_y) &&
             !picker_contains(cursor_x, cursor_y)) {
    win_hit_t h;
    window_t *w = window_at_cursor(&h);
    if (w) {
      /* Bordes de redimension: siempre su cursor. Area de cliente: el que
       * pidio la app. Barra de titulo y botones: la flecha. */
      s = h == WIN_HIT_CLIENT ? (cursor_shape_t)w->cursor
                              : shape_for_edges(edges_for_hit(h));
    }
  }
  set_cursor_shape(s);
}

/* =========================================================================
 * Entrada
 * =======================================================================*/
static void compositor_handle_key(uint8_t scancode, int pressed) {
  if (!pressed)
    return;
  if (menubar_is_open() && scancode == 0x01) { /* Esc cierra el menú */
    menubar_close();
    return;
  }
  if (g_pick.item && scancode == 0x01) {
    picker_close();
    return;
  }
  if (scancode == 0x58) { /* F12: overlay de logs del kernel */
    boot_console_overlay_enable(!boot_console_overlay_enabled());
    compositor_invalidate_rect(screen_rect());
    return;
  }
  if (g_lock_win) { /* pantalla de bloqueo: todo el teclado es suyo */
    winsrv_post_event(g_lock_win, WINSRV_EV_KEY, (int32_t)scancode, 1, 0);
    return;
  }
  if (g_curtain) /* cortina: aun no hay a quien darle el teclado */
    return;
  /* Alt+Tab, y todo mientras el selector de apps está abierto, es del
   * escritorio. (PS/2 manda Tab como 0x0F y USB como 0x2B.) */
  int alt = evdev_key_down(K_LALT) || evdev_key_down(K_RALT);
  if (g_sw.open || g_sw_steps || (alt && (scancode == 0x0F || scancode == 0x2B)))
    return;
  window_t *w = focused_window();
  if (w)
    winsrv_post_event(w, WINSRV_EV_KEY, (int32_t)scancode, 1, 0);
}

// Formato de winsrv_event_t::data para MOUSE:
//   bits 0-7  : botón (0=izq 1=medio 2=der 64=rueda arriba 65=rueda abajo)
//   bit  8    : release (1 = soltar)
//   bit  9    : motion  (1 = movimiento con botón pulsado)
#define MOUSE_BUTTON_LEFT 0u
#define MOUSE_BIT_RELEASE (1u << 8)
#define MOUSE_BIT_MOTION (1u << 9)
#define MOUSE_BIT_CTRL (1u << 10)  /* teclas pulsadas durante el clic */
#define MOUSE_BIT_SHIFT (1u << 11)

static void post_client_mouse(window_t *win, uint32_t data) {
  if (evdev_key_down(K_LCTRL) || evdev_key_down(K_RCTRL))
    data |= MOUSE_BIT_CTRL;
  if (evdev_key_down(K_LSHIFT) || evdev_key_down(K_RSHIFT))
    data |= MOUSE_BIT_SHIFT;
  int tb = window_titlebar_h(win);
  winsrv_post_event(win, WINSRV_EV_MOUSE, cursor_x - win->x,
                    cursor_y - win->y - tb, data);
}

/* Id de semáforo (1 min, 2 max, 3 cerrar) para hover/pressed. */
static int light_id(win_hit_t h) {
  return (h == WIN_HIT_MINIMIZE)   ? 1
         : (h == WIN_HIT_MAXIMIZE) ? 2
         : (h == WIN_HIT_CLOSE)    ? 3
                                   : 0;
}

static void set_pressed_light(window_t *w, int id) {
  if (!w || w->pressed_btn == id)
    return;
  w->pressed_btn = id;
  compositor_invalidate_rect(window_invalidate_controls(w));
}

/* Geometría propuesta del resize según el cursor (sin tocar la ventana). */
static rect_t resize_proposal(void) {
  rect_t f = resize_from;
  int dx = cursor_x - resize_origin_x, dy = cursor_y - resize_origin_y;
  int w = f.w, h = f.h;
  if (resize_edge & RESIZE_EDGE_RIGHT)
    w = f.w + dx;
  if (resize_edge & RESIZE_EDGE_LEFT)
    w = f.w - dx;
  if (resize_edge & RESIZE_EDGE_BOTTOM)
    h = f.h + dy;
  if (resize_edge & RESIZE_EDGE_TOP)
    h = f.h - dy;
  int mw = resize_window ? resize_window->min_w : 0, mh = resize_window ? resize_window->min_h : 0;
  /* Una ventana que ya era más pequeña que el mínimo general no da un salto. */
  w = imax(imax(imin(RESIZE_MIN_W, f.w), mw), imin(w, RESIZE_MAX));
  h = imax(imax(imin(RESIZE_MIN_H, f.h), mh), imin(h, RESIZE_MAX));
  int x = (resize_edge & RESIZE_EDGE_LEFT) ? f.x + f.w - w : f.x;
  int y = f.y;
  if (resize_edge & RESIZE_EDGE_TOP) {
    y = f.y + f.h - h;
    if (y < MBAR_H) { /* el borde superior no pasa la barra */
      y = MBAR_H;
      h = f.y + f.h - y;
    }
  }
  return (rect_t){x, y, w, h};
}

static void begin_resize(window_t *win, int edges) {
  resize_window = win;
  resize_edge = edges;
  resize_moved = 0;
  resize_origin_x = cursor_x;
  resize_origin_y = cursor_y;
  resize_from = (rect_t){win->x, win->y, win->width, win->height};
  resize_to = resize_from;
}

/* Lleva la ventana a la geometría propuesta. Se llama una vez por fotograma,
 * justo antes de pintar: por muchos movimientos que mande el ratón, la ventana
 * y la app cambian de tamaño como mucho al ritmo de la pantalla. */
static void resize_apply(void) {
  window_t *w = resize_window;
  rect_t to = resize_to;
  if (!w || (to.x == w->x && to.y == w->y && to.w == w->width && to.h == w->height))
    return;
  if (to.w != w->width || to.h != w->height) {
    if (!window_resize(w, to.w, to.h, 1))
      return; /* sin memoria: se queda como estaba */
    resize_moved = 1;
    winsrv_post_event(w, WINSRV_EV_RESIZE, w->content_w, w->content_h, 1);
  }
  if (to.x != w->x || to.y != w->y) {
    w->x = to.x;
    w->y = to.y;
    winsrv_post_event(w, WINSRV_EV_MOVE, w->x, w->y, 0);
  }
  w->tiled = 0;
  if (w->maximized) {
    w->maximized = 0;
    winsrv_post_event(w, WINSRV_EV_STATE, 0, 0, 0);
  }
  invalidate_window(w);
}

static void finish_resize(void) {
  window_t *w = resize_window;
  resize_apply();
  resize_window = NULL;
  resize_edge = 0;
  if (!w)
    return;
  window_resize_done(w);
  if (resize_moved) /* tamaño definitivo */
    winsrv_post_event(w, WINSRV_EV_RESIZE, w->content_w, w->content_h, 0);
}

/* Puntero "crudo" para clientes con WIN_FLAGS_RAW_INPUT (p. ej. el servidor
 * Wayland): movimiento y botones sin filtrar sobre el area de cliente. Con un
 * boton pulsado el cliente que lo recibio conserva el puntero (grab). */
static window_t *raw_ptr_win;

static void route_raw_pointer(int mouse_moved, uint8_t buttons) {
  window_t *target = NULL;
  int grab = buttons && raw_ptr_win && stack_contains(raw_ptr_win);
  if (grab) {
    target = raw_ptr_win;
  } else if (!buttons && !drag_window && !resize_window && !pressed_win &&
             !menubar_is_open() && !osd_contains(cursor_x, cursor_y) &&
             !picker_contains(cursor_x, cursor_y) &&
             !notify_mouse_move(cursor_x, cursor_y)) {
    win_hit_t h;
    window_t *w = window_at_cursor(&h);
    if (w && h == WIN_HIT_CLIENT && (w->flags & WIN_FLAGS_RAW_INPUT) &&
        modal_target(w) == w)
      target = w;
  }

  if (raw_ptr_win && target != raw_ptr_win) {
    winsrv_post_event(raw_ptr_win, WINSRV_EV_PTR_LEAVE, 0, 0, 0);
    raw_ptr_win = NULL;
  }
  if (!target)
    return;
  int entered = (raw_ptr_win != target);
  if (entered || mouse_moved || buttons != (uint8_t)last_mouse_buttons) {
    raw_ptr_win = target;
    winsrv_post_event(target, WINSRV_EV_PTR, cursor_x - target->x,
                      cursor_y - target->y - window_titlebar_h(target),
                      buttons & 7u);
  }
}

static void compositor_handle_mouse(int dx, int dy, uint8_t buttons) {
  cursor_x += dx;
  cursor_y += dy;
  if (cursor_x < 0)
    cursor_x = 0;
  if (cursor_x >= (int)fb_width)
    cursor_x = (int)fb_width - 1;
  if (cursor_y < 0)
    cursor_y = 0;
  if (cursor_y >= (int)fb_height)
    cursor_y = (int)fb_height - 1;

  int mouse_moved = (dx != 0 || dy != 0);
  int pressed = buttons & 0x01;
  int released = (last_mouse_buttons & 0x01) && !pressed;

  if (g_curtain && !g_lock_win) { /* cortina: el raton solo mueve el cursor */
    last_mouse_buttons = buttons;
    cursor_moved();
    return;
  }
  if (g_lock_win) { /* pantalla de bloqueo: el raton es solo suyo */
    window_t *lw = g_lock_win;
    if (pressed && !(last_mouse_buttons & 0x01))
      post_client_mouse(lw, MOUSE_BUTTON_LEFT);
    else if (released)
      post_client_mouse(lw, MOUSE_BUTTON_LEFT | MOUSE_BIT_RELEASE);
    else if (pressed && mouse_moved)
      post_client_mouse(lw, MOUSE_BUTTON_LEFT | MOUSE_BIT_MOTION);
    if (mouse_moved || buttons != (uint8_t)last_mouse_buttons)
      winsrv_post_event(lw, WINSRV_EV_PTR, cursor_x - lw->x, cursor_y - lw->y,
                        buttons & 7u);
    last_mouse_buttons = buttons;
    cursor_moved();
    return;
  }

  dock_set_cursor(cursor_x, cursor_y);
  if (picker_mouse(buttons)) { /* el ratón es del panel de ventanas del Dock */
    route_raw_pointer(mouse_moved, 0);
    last_mouse_buttons = buttons;
    update_cursor_shape();
    cursor_moved();
    return;
  }

  /* ---------- 0. Hover: barra de menús ---------- */
  if (mouse_moved) {
    menubar_mouse_move(cursor_x, cursor_y);
    notify_mouse_move(cursor_x, cursor_y);
    osd_mouse_move(cursor_x, cursor_y, pressed);
    if (pressed && menubar_dragging())
      menubar_mouse_drag(cursor_x, cursor_y);
  }
  if (!pressed && menubar_dragging())
    menubar_mouse_release();
  if (!pressed)
    osd_mouse_release();

  /* ---------- 0.5 Hover de los semáforos ---------- */
  for (window_t *w = window_stack; w; w = w->next) {
    int old_btn = w->hover_btn, old_ctrl = w->hover_controls;
    w->hover_btn = 0;
    w->hover_controls = 0;
    if (!(w->flags & WIN_FLAGS_HIDDEN) && w->anim_state == WIN_ANIM_NONE &&
        !menubar_is_open() && !drag_window && !resize_window) {
      if (window_in_controls(w, cursor_x, cursor_y)) {
        w->hover_controls = 1;
        w->hover_btn = light_id(window_hit_test(w, cursor_x, cursor_y));
      }
    }
    if (w->hover_btn != old_btn || w->hover_controls != old_ctrl)
      compositor_invalidate_rect(window_invalidate_controls(w));
  }

  /* ---------- 1. Press izquierdo ---------- */
  if (pressed && !(last_mouse_buttons & 0x01)) {
    menu_action_t act = MENU_ACT_NONE;
    if (osd_mouse_press(cursor_x, cursor_y)) {
      /* indicador de volumen/brillo: se arrastra o silencia */
    } else if (notify_mouse_press(cursor_x, cursor_y)) {
      /* clic en una notificación: se cierra */
    } else if (menubar_mouse_press(cursor_x, cursor_y, &act)) {
      if (act != MENU_ACT_NONE)
        run_menu_action(act);
    } else {
      taskbar_item_t *item = dock_hit_test(cursor_x, cursor_y);
      if (item) {
        dock_pressed_item = item;
        dock_set_pressed(item);
      } else {
        win_hit_t h;
        window_t *win = window_at_cursor(&h);
        if (!win) {
          do_unfocus_all();
          desk_event(1, cursor_x, cursor_y);
        } else if (win_hit_is_resize(h)) {
          do_focus_window(win);
          /* Una app nativa no atiende a esta ventana hasta cerrar el diálogo. */
          if (modal_target(win) == win || (win->flags & WIN_FLAGS_RAW_INPUT))
            begin_resize(win, edges_for_hit(h));
        } else {
          switch (h) {
          case WIN_HIT_CLOSE:
          case WIN_HIT_MINIMIZE:
          case WIN_HIT_MAXIMIZE:
            if (h != WIN_HIT_MINIMIZE && modal_target(win) != win) {
              do_focus_window(win); /* primero hay que cerrar el diálogo */
              break;
            }
            pressed_win = win;
            pressed_btn = (h == WIN_HIT_CLOSE)      ? WIN_BTN_CLOSE_PRESSED
                          : (h == WIN_HIT_MINIMIZE) ? WIN_BTN_MINIMIZE_PRESSED
                                                    : WIN_BTN_MAXIMIZE_PRESSED;
            set_pressed_light(win, light_id(h));
            break;
          case WIN_HIT_TITLEBAR: {
            uint64_t now = comp_rdtsc();
            uint64_t freq = klog_get_tsc_freq();
            uint64_t dbl = freq ? freq * WIN_DOUBLE_CLICK_MS / 1000 : 0;
            do_focus_window(win);
            if (title_click_win == win && now - title_click_tsc < dbl) {
              title_click_win = NULL;
              if (modal_target(win) == win || (win->flags & WIN_FLAGS_RAW_INPUT))
                do_toggle_maximize(win);
            } else {
              title_click_win = win;
              title_click_tsc = now;
              drag_window = win;
              drag_offset_x = cursor_x - win->x;
              drag_offset_y = cursor_y - win->y;
            }
            break;
          }
          case WIN_HIT_CLIENT:
            if (!(win->flags & WIN_FLAGS_POPUP))
              do_focus_window(win);
            if (modal_target(win) == win)
              post_client_mouse(win, MOUSE_BUTTON_LEFT);
            break;
          default:
            break;
          }
        }
      }
    }
  }

  /* ---------- 2. Release ---------- */
  if (released) {
    /* Dock: la acción ocurre al soltar, si se suelta sobre el mismo icono. */
    if (dock_pressed_item) {
      taskbar_item_t *it = dock_pressed_item;
      dock_pressed_item = NULL;
      dock_set_pressed(NULL);
      if (dock_hit_test(cursor_x, cursor_y) == it && it->on_click)
        it->on_click(it);
    }

    if (resize_window) {
      resize_to = resize_proposal();
      finish_resize();
    }

    /* Semáforos: la acción solo se ejecuta si se suelta sobre el mismo. */
    if (pressed_win && pressed_btn != WIN_BTN_NONE) {
      window_t *pw = pressed_win;
      win_hit_t h = window_hit_test(pw, cursor_x, cursor_y);
      set_pressed_light(pw, 0);
      if (pressed_btn == WIN_BTN_CLOSE_PRESSED && h == WIN_HIT_CLOSE) {
        request_close(pw);
      } else if (pressed_btn == WIN_BTN_MINIMIZE_PRESSED &&
                 h == WIN_HIT_MINIMIZE) {
        do_minimize_window(pw);
      } else if (pressed_btn == WIN_BTN_MAXIMIZE_PRESSED &&
                 h == WIN_HIT_MAXIMIZE) {
        do_toggle_maximize(pw);
      }
    }

    /* Release al cliente si el cursor está sobre un área de cliente. */
    for (window_t *win = window_stack; win; win = win->next) {
      if (win->flags & WIN_FLAGS_HIDDEN)
        continue;
      if (window_hit_test(win, cursor_x, cursor_y) == WIN_HIT_CLIENT) {
        if (modal_target(win) == win)
          post_client_mouse(win, MOUSE_BUTTON_LEFT | MOUSE_BIT_RELEASE);
        break;
      }
    }

    if (drag_window && g_snap)
      snap_apply(drag_window, g_snap);
    snap_set(SNAP_NONE);
    drag_window = NULL;
    pressed_win = NULL;
    pressed_btn = WIN_BTN_NONE;
  }

  /* Icono del Dock pulsado: oscurecido solo mientras el cursor siga encima. */
  if (pressed && dock_pressed_item && mouse_moved)
    dock_set_pressed(dock_hit_test(cursor_x, cursor_y) == dock_pressed_item
                         ? dock_pressed_item
                         : NULL);

  /* ---------- 2.5 Semáforo pulsado: oscurecido solo mientras el cursor
   * siga encima, como en macOS ---------- */
  if (pressed && pressed_win && mouse_moved) {
    win_hit_t h = window_hit_test(pressed_win, cursor_x, cursor_y);
    int want = (pressed_btn == WIN_BTN_CLOSE_PRESSED && h == WIN_HIT_CLOSE) ||
                       (pressed_btn == WIN_BTN_MINIMIZE_PRESSED &&
                        h == WIN_HIT_MINIMIZE) ||
                       (pressed_btn == WIN_BTN_MAXIMIZE_PRESSED &&
                        h == WIN_HIT_MAXIMIZE)
                   ? light_id(h)
                   : 0;
    set_pressed_light(pressed_win, want);
  }

  /* ---------- 3. Redimensión en curso: la aplica resize_apply() ---------- */
  if (pressed && resize_window)
    resize_to = resize_proposal();

  /* ---------- 4. Drag por la barra de título ---------- */
  if (pressed && drag_window) {
    int new_x = cursor_x - drag_offset_x;
    int new_y = cursor_y - drag_offset_y;
    new_y = imax(new_y, MBAR_H);    /* no bajo la barra */
    new_y = imin(new_y, (int)fb_height - 40); /* siempre agarrable */
    if (new_x != drag_window->x || new_y != drag_window->y) {
      snap_release_size(drag_window);
      new_x = cursor_x - drag_offset_x;
      drag_window->x = new_x;
      drag_window->y = new_y;
      if (drag_window->maximized)
        winsrv_post_event(drag_window, WINSRV_EV_STATE, 0, 0, 0);
      drag_window->maximized = 0;
      title_click_win = NULL; /* arrastrar no cuenta como clic */
      invalidate_window(drag_window);
      winsrv_post_event(drag_window, WINSRV_EV_MOVE, new_x, new_y, 0);
    }
    int zone = SNAP_NONE;
    if (!(drag_window->flags & (WIN_FLAGS_NODECORATION | WIN_FLAGS_FIXED_SIZE))) {
      if (cursor_x <= 2)
        zone = SNAP_LEFT;
      else if (cursor_x >= (int)fb_width - 3)
        zone = SNAP_RIGHT;
      else if (cursor_y <= 4)
        zone = SNAP_TOP;
    }
    snap_set(zone);
  }

  /* ---------- 5. Motion sobre cliente con botón pulsado ---------- */
  if (pressed && mouse_moved && !drag_window && !resize_window &&
      !pressed_win) {
    for (window_t *win = window_stack; win; win = win->next) {
      if (win->flags & WIN_FLAGS_HIDDEN)
        continue;
      if (window_hit_test(win, cursor_x, cursor_y) == WIN_HIT_CLIENT) {
        if (modal_target(win) == win)
          post_client_mouse(win, MOUSE_BUTTON_LEFT | MOUSE_BIT_MOTION);
        break;
      }
    }
  }

  route_raw_pointer(mouse_moved, buttons);

  last_mouse_buttons = buttons;

  /* ---------- 6. Cursor: forma y posición ---------- */
  update_cursor_shape();
  cursor_moved();
}

/* Rueda del ratón -> botón 64 (arriba) / 65 (abajo) del evento MOUSE de la
 * ventana bajo el cursor, una vez por muesca. Los clientes con
 * WIN_FLAGS_RAW_INPUT (Wayland) leen la rueda de /dev/input por su cuenta. */
static void compositor_handle_wheel(int v) {
  if (!v || g_curtain)
    return;
  if (osd_wheel(cursor_x, cursor_y, v) ||
      (!g_lock_win && menubar_wheel(cursor_x, cursor_y, v)))
    return;
  window_t *target = NULL;
  if (g_lock_win) {
    target = g_lock_win;
  } else if (!menubar_is_open() && !drag_window && !resize_window) {
    win_hit_t h;
    window_t *w = window_at_cursor(&h);
    if (w && h == WIN_HIT_CLIENT && !(w->flags & WIN_FLAGS_RAW_INPUT) &&
        modal_target(w) == w && !picker_contains(cursor_x, cursor_y))
      target = w;
  }
  if (!target)
    return;
  int n = v < 0 ? -v : v;
  if (n > 8)
    n = 8;
  uint32_t data = v > 0 ? 64u : 65u;
  for (int i = 0; i < n; i++)
    post_client_mouse(target, data);
}

/* Procesa hasta EVENT_BUDGET eventos por iteración y funde el movimiento
 * consecutivo del ratón (misma pulsación) en uno solo. Un cambio de botones
 * nunca se funde: se procesa por separado y en orden. Con un ratón USB a
 * 1000 Hz el presupuesto alcanza para varios frames de eventos acumulados. */
#define EVENT_BUDGET 256

/* Duración mínima de un frame con volcado (ms). */
#define COMP_FRAME_MS 16

static void compositor_process_events(void) {
  input_event_t ev;
  int budget = EVENT_BUDGET;
  int mdx = 0, mdy = 0, have_m = 0;

  while (budget-- > 0 && input_pop(&ev)) {
    if (ev.type == INPUT_EV_MOUSE) {
      if (ev.code != (uint8_t)last_mouse_buttons) {
        if (have_m) {
          compositor_handle_mouse(mdx, mdy, (uint8_t)last_mouse_buttons);
          mdx = mdy = have_m = 0;
        }
        compositor_handle_mouse(ev.value, ev.value2, ev.code);
      } else {
        mdx += ev.value;
        mdy += ev.value2;
        have_m = 1;
      }
    } else if (ev.type == INPUT_EV_WHEEL) {
      if (have_m) {
        compositor_handle_mouse(mdx, mdy, (uint8_t)last_mouse_buttons);
        mdx = mdy = have_m = 0;
      }
      compositor_handle_wheel(ev.value);
    } else if (ev.type == INPUT_EV_KEY) {
      if (have_m) {
        compositor_handle_mouse(mdx, mdy, (uint8_t)last_mouse_buttons);
        mdx = mdy = have_m = 0;
      }
      compositor_handle_key(ev.code, ev.value);
    }
  }
  if (have_m)
    compositor_handle_mouse(mdx, mdy, (uint8_t)last_mouse_buttons);

  if (input_pending() > 0) { /* quedan eventos: seguir en la próxima vuelta */
    compositor_has_input = 1;
  }
}

/* =========================================================================
 * Render
 * =======================================================================*/

/* Fondo + ventanas de atrás hacia delante en `e`. Si una ventana opaca tapa
 * `e` entero, se empieza por ella: ni el fondo ni lo que hay debajo se ven
 * (p. ej. el cursor del terminal parpadeando solo recompone el terminal). */
/* Rectángulo en pantalla del cuerpo de una ventana de cristal, o vacío si no
 * lleva cristal (oculta, sin decoración o animándose). */
static rect_t glass_win_rect(const window_t *w) {
  if ((w->flags & WIN_FLAGS_OVERLAY) && !(w->flags & WIN_FLAGS_HIDDEN))
    return rect_clip((rect_t){w->x, w->y, w->width, w->height}, screen_rect());
  if ((w->flags & (WIN_FLAGS_HIDDEN | WIN_FLAGS_NODECORATION)) ||
      w->anim_state != WIN_ANIM_NONE || w->anim_alpha < 255 ||
      w->anim_scale < 256)
    return (rect_t){0, 0, 0, 0};
  if (uiprefs_preset()->glass_alpha_pct <= 0) /* pre-ajuste Solido: sin cristal */
    return (rect_t){0, 0, 0, 0};
  if (w->content_opaque && !(w->flags & WIN_FLAGS_OVERLAY)) /* solo la barra de titulo */
    return rect_clip((rect_t){w->x, w->y + w->anim_dy, w->width, window_titlebar_h(w)},
                     screen_rect());
  return rect_clip((rect_t){w->x, w->y + w->anim_dy, w->width, w->height},
                   screen_rect());
}

static void glass_blur(rect_t clip, rect_t r, int radius, int sat) {
  if (!glass_tmp || r.w <= 0 || r.h <= 0 || !rect_intersects(clip, r))
    return;
  /* Tres pasadas: el box blur triple se parece a una gaussiana (sin los
   * cuadrados que deja una sola pasada sobre puntos brillantes). */
  for (int i = 0; i < GLASS_WIN_PASSES; i++)
    gfx_backdrop_blur_sat(backbuffer, fb_width, clip, r, radius, GLASS_WIN_BLUR,
                          i == 0 ? sat : 256, glass_tmp,
                          glass_tmp_px);
}

/* ¿Tapa `w` todo `e`? Con la cortina o el bloqueo puestos solo cuenta la
 * ventana de bloqueo: las demas no se pintan. */
static int scene_covered_by(const window_t *w, rect_t e) {
  if ((g_curtain || g_lock_win) && w != g_lock_win)
    return 0;
  return window_covers(w, e);
}

static void compose_scene(rect_t e) {
  window_t *cover = NULL;
  for (window_t *w = window_stack; w; w = w->next) {
    if (scene_covered_by(w, e)) {
      cover = w;
      break;
    }
  }

  window_t *curr = cover;
  if (!curr) {
    if (g_splash_cache && g_curtain && !g_lock_win) {
      for (int y = e.y; y < e.y + e.h; y++)
        simd_copy_normal(&backbuffer[y * fb_width + e.x],
                         &g_splash_cache[y * fb_width + e.x], e.w);
    } else if (wallpaper_cache && g_curtain && !g_lock_win) {
      /* Cortina de arranque: el fondo ya oscurecido como lo deja la pantalla de
       * bloqueo (28 %), para que al aparecer esta solo se sumen el reloj y los
       * textos y no haya un salto de brillo. */
      for (int y = e.y; y < e.y + e.h; y++) {
        const uint32_t *sp = &wallpaper_cache[y * fb_width + e.x];
        uint32_t *dp = &backbuffer[y * fb_width + e.x];
        for (int x = 0; x < e.w; x++) {
          uint32_t c = sp[x];
          uint32_t r = (((c >> 16) & 255) * 185) >> 8, g = (((c >> 8) & 255) * 185) >> 8,
                   b = ((c & 255) * 185) >> 8;
          dp[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
      }
    } else if (wallpaper_cache) {
      for (int y = e.y; y < e.y + e.h; y++)
        simd_copy_normal(&backbuffer[y * fb_width + e.x],
                         &wallpaper_cache[y * fb_width + e.x], e.w);
    } else {
      for (int y = e.y; y < e.y + e.h; y++)
        simd_fill_row(&backbuffer[y * fb_width + e.x], 0xFF1E1E2E, e.w);
    }
    if (desk_px && !g_curtain && !g_lock_win) {
      for (int y = e.y; y < e.y + e.h; y++) {
        uint32_t *dst = &backbuffer[y * fb_width + e.x];
        const uint32_t *sp = &desk_px[y * fb_width + e.x];
        for (int x = 0; x < e.w; x++)
          if (sp[x] >> 24)
            dst[x] = blend_pixel_fast(sp[x], dst[x]);
      }
    }
    curr = window_stack;
    while (curr && curr->next)
      curr = curr->next;
  }
  for (; curr; curr = curr->prev) {
    if ((g_curtain || g_lock_win) && curr != g_lock_win)
      continue; /* bloqueado: del escritorio solo se ve el fondo */
    if (!(curr->flags & WIN_FLAGS_HIDDEN) &&
        rect_intersects(e, window_visual_rect(curr))) {
      glass_blur(e, glass_win_rect(curr),
                 (curr->flags & WIN_FLAGS_OVERLAY) ? 0 : AURORA_CORNER_RADIUS, GLASS_WIN_SAT);
      window_render_frame(curr, backbuffer, fb_width, e);
    }
  }
}

/* Backbuffer -> VRAM del rectángulo `clip`, con el cursor encima. Sin
 * preempción: así nunca queda en pantalla media ventana en la posición
 * nueva y media en la vieja durante un quantum entero de otra tarea. */
/* Copia de lo que hay en VRAM (cursor incluido) y fila temporal. Sin vsync, el
 * escaneo de la pantalla (o el refresco de QEMU/KVM) puede caer a mitad del
 * volcado y mostrar media ventana en la posición vieja y media en la nueva
 * (tearing). Solo se escriben en VRAM los píxeles que cambian de verdad: al
 * mover una ventana la mayor parte del rect dañado es idéntica y el volcado
 * es mucho más corto. */
static uint32_t *front_shadow = NULL;
static uint32_t *present_line = NULL;
#define FRONT_UNKNOWN 0x01234567u /* alpha != 0xFF: nunca sale del compositor  \
                                   */
#define PRESENT_GAP                                                            \
  16 /* píxeles iguales que se escriben igual para no partir */

static void present_row_delta(int y, int x0, int n) {
  const uint32_t *src = &backbuffer[y * fb_width + x0];
  uint32_t *line = present_line;
  uint32_t *front = &front_shadow[y * fb_width + x0];
  uint32_t *vram = &fb_ptr[y * fb_pitch + x0];

  rect_t cr = cursor_rect();
  if (y >= cr.y && y < cr.y + cr.h && cr.x < x0 + n && cr.x + cr.w > x0) {
    simd_copy_normal(line, src, (size_t)n);
    draw_cursor_row(line, x0, n, y);
    src = line;
  }

  int i = 0;
  while (i < n) {
    while (i < n && src[i] == front[i])
      i++;
    if (i >= n)
      break;
    int start = i, last = i, same = 0;
    for (; i < n; i++) {
      if (src[i] != front[i]) {
        last = i;
        same = 0;
      } else if (++same >= PRESENT_GAP) {
        break;
      }
    }
    int len = last - start + 1;
    simd_copy_to_vram(&vram[start], &src[start], (size_t)len);
    simd_copy_normal(&front[start], &src[start], (size_t)len);
  }
}

/* ---- Presentación por KMS: doble buffer con page-flip ------------------
 * El compositor pinta en `backbuffer` (RAM) como siempre; con un backend KMS
 * activo los rectángulos dañados se copian además al buffer trasero del
 * driver DRM y al final del frame se presenta con un commit atómico (vblank
 * real) y se intercambian los buffers. El buffer trasero lleva dos frames de
 * retraso: al final de cada frame se le copia también el daño del anterior
 * (`kms_prev`). Si el commit falla (otro maestro DRM, p. ej.) no se
 * intercambia y el daño se acumula en `kms_pending`. */
static const struct drm_lx_kms_ops *kms = NULL; /* solo durante un frame */
static uint32_t *kms_back = NULL;
static uint32_t kms_pitch = 0;
static uint32_t kms_gen_seen = 0;
static rect_t kms_cur, kms_prev, kms_pending;

static rect_t kms_union(rect_t a, rect_t b) {
  if (a.w <= 0 || a.h <= 0)
    return b;
  if (b.w <= 0 || b.h <= 0)
    return a;
  return rect_bounding_box(a, b);
}

static void kms_copy_rect(rect_t clip) {
  rect_t cr = cursor_rect();
  for (int y = clip.y; y < clip.y + clip.h; y++) {
    const uint32_t *src = &backbuffer[y * fb_width + clip.x];
    uint32_t *dst = &kms_back[(size_t)y * kms_pitch + clip.x];
    if (y >= cr.y && y < cr.y + cr.h && cr.x < clip.x + clip.w &&
        cr.x + cr.w > clip.x) {
      simd_copy_normal(present_line, src, (size_t)clip.w);
      draw_cursor_row(present_line, clip.x, clip.w, y);
      src = present_line;
    }
    simd_copy_normal(dst, src, (size_t)clip.w);
    /* `front_shadow` guarda la ultima imagen final presentada (cursor
     * incluido) y solo recibe rectangulos ya terminados. El backbuffer no
     * vale para repasar el daño del frame anterior: compose_scene() repinta
     * fuera del clip (margen del desenfoque del Dock) sin Dock ni menus. */
    simd_copy_normal(&front_shadow[y * fb_width + clip.x], src, (size_t)clip.w);
  }
}

static void kms_copy_prev(rect_t r) {
  for (int y = r.y; y < r.y + r.h; y++)
    simd_copy_normal(&kms_back[(size_t)y * kms_pitch + r.x],
                     &front_shadow[y * fb_width + r.x], (size_t)r.w);
}

static void kms_frame_end(void) {
  rect_t prev = rect_clip(kms_prev, screen_rect());
  if (prev.w > 0 && prev.h > 0)
    kms_copy_prev(prev);
  rect_t d = rect_clip(kms_union(kms_cur, prev), screen_rect());
  int dirty[4] = {d.x, d.y, d.w, d.h};
  uint32_t commit_us = 0, gap = 0;
  int r = kms->flip(dirty, &commit_us, &gap);
  g_kms_st.frames_kms++;
  if (r == 0) {
    g_kms_st.flips++;
    g_kms_st.commit_us_sum += commit_us;
    if (commit_us > g_kms_st.commit_us_max)
      g_kms_st.commit_us_max = commit_us;
    if (gap > 1)
      g_kms_st.missed += gap - 1;
    kms_prev = kms_union(kms_cur, kms_pending);
    kms_pending = (rect_t){0, 0, 0, 0};
  } else {
    g_kms_st.fails++;
    kms_pending = kms_union(kms_pending, kms_cur);
    kms_prev = (rect_t){0, 0, 0, 0};
  }
  if (r == -19 /* -ENODEV */)
    drm_lx_kms_dead();
  kms = NULL;
  drm_lx_kms_end();
}

static void present_rect(rect_t clip) {
  if (!fb_ptr)
    return;
  if (kms) {
    kms_copy_rect(clip);
    kms_cur = kms_union(kms_cur, clip);
    return;
  }
  preempt_disable();
  if (fb_bpp == 24 || !front_shadow || !present_line) {
    for (int y = clip.y; y < clip.y + clip.h; y++) {
      uint32_t *dst = &fb_ptr[y * fb_pitch + clip.x];
      const uint32_t *src = &backbuffer[y * fb_width + clip.x];
      if (fb_bpp ==
          24) /* fb_ptr es un buffer en RAM; fb_flush_rect empaqueta */
        simd_copy_normal(dst, src, clip.w);
      else
        simd_copy_to_vram(dst, src, clip.w);
      draw_cursor_row(dst, clip.x, clip.w, y);
    }
    fb_flush_rect(fb_ptr, fb_pitch, (uint32_t)clip.x, (uint32_t)clip.y,
                  (uint32_t)clip.w, (uint32_t)clip.h);
  } else {
    for (int y = clip.y; y < clip.y + clip.h; y++)
      present_row_delta(y, clip.x, clip.w);
  }
  preempt_enable();
}

static void render_rect(rect_t clip) {
  uint64_t t0 = comp_rdtsc();

  /* Los paneles de cristal (Dock, tooltip, menús) desenfocan lo que tienen
   * debajo: para la parte de cada uno que cae en el clip, el fondo debe estar
   * recién compuesto también en un margen del radio de desenfoque. Solo se
   * compone ese margen extra; el cristal y la UI se pintan y vuelcan solo
   * dentro del clip. */
  glass_rect_t glass[12];
  int ng = dock_glass_rects(glass, 4);
  ng += menubar_glass_rects(glass + ng, 12 - ng);
  ng += notify_glass_rects(glass + ng, 12 - ng);
  ng += switcher_glass_rects(glass + ng, 12 - ng);
  ng += osd_glass_rects(glass + ng, 12 - ng);
  ng += picker_glass_rects(glass + ng, 12 - ng);
  rect_t e = clip;
  for (int i = 0; i < ng; i++) {
    rect_t s = gfx_glass_source_rect(clip, glass[i].r, glass[i].blur);
    if (s.w > 0 && s.h > 0)
      e = rect_bounding_box(e, s);
  }
  /* Ventanas y barra de menús de cristal: lo mismo, dentro de su rectángulo
   * (el desenfoque solo lee píxeles de dentro) con el alcance de las dos
   * pasadas. */
  {
    rect_t bar = {0, 0, (int)fb_width, MBAR_H};
    rect_t s0 = gfx_glass_source_rect(clip, bar, GLASS_WIN_PASSES * GLASS_WIN_BLUR);
    if (s0.w > 0 && s0.h > 0)
      e = rect_bounding_box(e, s0);
    for (window_t *w = window_stack; w; w = w->next) {
      /* Lo que queda debajo de una ventana que tapa todo no se ve: su cristal
       * no debe ampliar la zona a recomponer. */
      if (scene_covered_by(w, e))
        break;
      rect_t s1 = gfx_glass_source_rect(clip, glass_win_rect(w),
                                        GLASS_WIN_PASSES * GLASS_WIN_BLUR);
      if (s1.w > 0 && s1.h > 0)
        e = rect_bounding_box(e, s1);
    }
  }
  e = rect_clip(e, screen_rect());

  /* 1-2. Fondo y ventanas */
  uint64_t t1 = comp_rdtsc();
  compose_scene(e);
  uint64_t t2 = comp_rdtsc();

  /* 3. Dock, barra de menús y marco de resize */
  if (!aurora_kiosk() && !g_lock_win && !g_curtain) {
    glass_blur(clip, (rect_t){0, 0, (int)fb_width, MBAR_H}, 0, AURORA_GLASS_SAT);
    dock_render(backbuffer, fb_width, clip);
    menubar_render(backbuffer, fb_width, clip);
    notify_render(backbuffer, fb_width, clip);
    switcher_render(backbuffer, fb_width, clip);
  }
  osd_render(backbuffer, fb_width, clip); /* tambien sobre la pantalla de bloqueo */
  picker_render(backbuffer, fb_width, clip);
  draw_snap_preview(backbuffer, fb_width, clip);
  /* Overlay de logs del kernel, sobre todo lo demás (solo si está
   * activado: arranque sin splash). */
  boot_console_draw_overlay(backbuffer, fb_width, clip.x, clip.y, clip.w,
                            clip.h);
  uint64_t t3 = comp_rdtsc();

  /* 4. Volcado a VRAM + cursor */
  present_rect(clip);
  gpup_notify_dirty(clip.x, clip.y, clip.w, clip.h);
  uint64_t t4 = comp_rdtsc();

  g_ph_cur[PH_BG] += t1 - t0;
  g_ph_cur[PH_WIN] += t2 - t1;
  g_ph_cur[PH_UI] += t3 - t2;
  g_ph_cur[PH_BLIT] += t4 - t3;
}

static void render_nonempty(int x0, int y0, int x1, int y1) {
  if (x1 > x0 && y1 > y0)
    render_rect((rect_t){x0, y0, x1 - x0, y1 - y0});
}

/* Quita de `a` la franja que ocupa `g` y devuelve el trozo mayor que queda. */
static rect_t rect_cut(rect_t a, rect_t g) {
  int ax1 = a.x + a.w, ay1 = a.y + a.h;
  rect_t c[4] = {{a.x, a.y, a.w, g.y - a.y},
                 {a.x, g.y + g.h, a.w, ay1 - (g.y + g.h)},
                 {a.x, a.y, g.x - a.x, a.h},
                 {g.x + g.w, a.y, ax1 - (g.x + g.w), a.h}};
  rect_t best = {0, 0, 0, 0};
  for (int i = 0; i < 4; i++)
    if (c[i].w > 0 && c[i].h > 0 && rect_area(c[i]) > rect_area(best))
      best = c[i];
  return best;
}

/* Un fotograma de Firefox daña todo su contenido, esquinas y zona del Dock
 * incluidas. Entero obligaria a recomponer fondo, ventanas de debajo y sus
 * desenfoques; partido, la zona opaca (casi todo) es una simple copia y solo
 * los bordes pasan por el camino completo. Cada trozo se compone por separado
 * igual que cualquier otro rectangulo dañado. */
static void render_damage(rect_t r) {
  if (rect_area(r) >= 128 * 128 && !g_curtain && !g_lock_win) {
    for (window_t *w = window_stack; w; w = w->next) {
      if (w->flags & WIN_FLAGS_HIDDEN)
        continue;
      if (w->content_opaque) /* al dia: el contenido puede dejar de ser opaco */
        window_redraw_surface(w);
      rect_t in = rect_clip(window_opaque_rect(w), r);
      if (in.w <= 0 || in.h <= 0)
        continue;
      if (!aurora_kiosk()) {
        glass_rect_t g[12];
        int ng = dock_glass_rects(g, 4);
        ng += menubar_glass_rects(g + ng, 12 - ng);
        ng += notify_glass_rects(g + ng, 12 - ng);
        ng += switcher_glass_rects(g + ng, 12 - ng);
        ng += osd_glass_rects(g + ng, 12 - ng);
        ng += picker_glass_rects(g + ng, 12 - ng);
        for (int i = 0; i < ng; i++)
          if (rect_intersects(in, g[i].r))
            in = rect_cut(in, g[i].r);
      }
      if (rect_area(in) * 2 < rect_area(r))
        break;
      int x1 = r.x + r.w, y1 = r.y + r.h, ix1 = in.x + in.w, iy1 = in.y + in.h;
      render_rect(in);
      render_nonempty(r.x, r.y, x1, in.y);
      render_nonempty(r.x, iy1, x1, y1);
      render_nonempty(r.x, in.y, in.x, iy1);
      render_nonempty(ix1, in.y, x1, iy1);
      return;
    }
  }
  render_rect(r);
}

/* Devuelve 1 si se pintó algo. */
static int compositor_render(void) {
  rect_t list[DAMAGE_MAX];
  /* Backend KMS nuevo o retirado: historial de buffers invalido, repintar
   * entero (y, al volver al GOP, rehacer el volcado diferencial). */
  uint32_t gen = drm_lx_kms_generation();
  if (gen != kms_gen_seen) {
    kms_gen_seen = gen;
    kms_prev = kms_pending = (rect_t){0, 0, 0, 0};
    if (front_shadow)
      for (size_t i = 0; i < (size_t)fb_width * fb_height; i++)
        front_shadow[i] = FRONT_UNKNOWN;
    compositor_invalidate_rect(screen_rect());
  }
  int n = damage_take(list);
  if (n == 0)
    return 0;

  /* Backend KMS: toma el buffer trasero para todo el frame. */
  kms = (fb_bpp == 32 && present_line && front_shadow) ? drm_lx_kms_begin((int)fb_width,
                                                          (int)fb_height)
                                       : NULL;
  if (kms) {
    kms_back = kms->back(&kms_pitch);
    if (!kms_back) {
      kms = NULL;
      drm_lx_kms_end();
    }
  }
  kms_cur = (rect_t){0, 0, 0, 0};

  uint64_t t0 = comp_rdtsc();
  for (int i = 0; i < n; i++) {
    rect_t r = rect_clip(list[i], screen_rect());
    if (r.w > 0 && r.h > 0)
      render_damage(r);
  }
  if (kms)
    kms_frame_end();
  compositor_report_frame_stats(comp_rdtsc() - t0);
  return 1;
}

/* =========================================================================
 * Animaciones
 * =======================================================================*/
static int compositor_has_active_animations(void) {
  for (window_t *w = window_stack; w; w = w->next)
    if (w->anim_state != WIN_ANIM_NONE)
      return 1;
  return 0;
}

static int compositor_tick_animations(int dt_ms) {
  window_t *w = window_stack;
  while (w) {
    window_t *next = w->next;
    if (w->anim_state != WIN_ANIM_NONE) {
      /* El destino del genie sigue al icono (el Dock puede estar animando la
       * magnificación). */
      if (w->anim_state == WIN_ANIM_MINIMIZING ||
          w->anim_state == WIN_ANIM_RESTORING) {
        rect_t t = dock_target(w);
        if (t.w > 0)
          w->genie_to = t;
      }
      window_advance_animation(w, dt_ms);

      if (w->anim_state == WIN_ANIM_NONE) {
        if (w->pending_destroy) {
          w->pending_destroy = 0;
          do_destroy(w);
          w = next;
          continue;
        }
        if (w->anim_alpha == 0 && !(w->flags & WIN_FLAGS_HIDDEN)) {
          w->flags |= WIN_FLAGS_HIDDEN; /* fin del minimizado */
          w->flags &= ~WIN_FLAGS_FOCUSED;
          w->flags |= WIN_FLAGS_INACTIVE;
          w->dirty = 1;
        }
        if (w->pending_max) {
          int want = w->pending_max == 1;
          w->pending_max = 0;
          if (!(w->flags & WIN_FLAGS_HIDDEN) && !!w->maximized != want)
            do_toggle_maximize(w);
        }
        if (w->pending_w && !(w->flags & WIN_FLAGS_HIDDEN)) {
          int pw = w->pending_w, ph = w->pending_h;
          w->pending_w = w->pending_h = 0;
          do_client_resize(w, pw, ph);
        }
      }
      invalidate_window(w);
    }
    w = next;
  }
  return compositor_has_active_animations();
}

/* =========================================================================
 * Despertar y bucle principal
 * =======================================================================*/
static bool cond_never(void *arg) {
  (void)arg;
  return false;
}

static bool cond_work(void *arg) {
  (void)arg;
  return compositor_has_input || compositor_needs_clock ||
         compositor_dock_dirty || cq_count > 0 || dmg_pending;
}

/* Con animaciones en curso no despertamos por el daño que genera el propio
 * compositor, solo por entrada/comandos o por el siguiente frame. */
static bool cond_urgent_or_frame(void *arg) {
  (void)arg;
  return compositor_has_input || compositor_needs_clock ||
         compositor_dock_dirty || cq_count > 0 || compositor_frame_due;
}

void compositor_notify_event(void) {
  compositor_has_input = 1;
  wake_up_all(&compositor_wq);
}

void compositor_notify_clock_tick(void) {
  compositor_needs_clock = 1;
  wake_up_all(&compositor_wq);
}

void compositor_frame_tick(void) {
  if (!compositor_animating)
    return;
  if (tick_count & (g_uip_power_save ? 31 : 15)) /* 62 fps (31 con ahorro de energia) */
    return;
  compositor_frame_due = 1;
  wake_up_all(&compositor_wq);
}

/* Fondo que el splash descubre al terminar (reveal): el mismo que pinta la cortina de
 * arranque (fondo oscurecido como la pantalla de bloqueo), para que no haya un paso
 * intermedio de color plano entre el splash y el escritorio. */
/* Devuelve 1 mientras el logo se anima: el bucle no debe dormirse esperando
 * eventos (sin esto el spinner se congelaba hasta mover el raton). */
static int compositor_splash_tick(void) {
  if (!g_curtain || g_lock_win) {
    if (g_splash_cache) {
      LOG_INFO("[COMP] fin del logo de arranque (%s)", g_lock_win ? "bloqueo" : "cortina bajada");
      kfree(g_splash_cache);
      g_splash_cache = NULL;
    }
    if (boot_splash_handed_off())
      boot_splash_release();
    return 0;
  }
  if (!boot_splash_handed_off())
    return 0;
  if (!g_splash_cache || g_splash_w != fb_width || g_splash_h != fb_height) {
    if (g_splash_cache)
      kfree(g_splash_cache);
    g_splash_cache = (uint32_t *)kmalloc((size_t)fb_width * fb_height * 4);
    if (!g_splash_cache ||
        boot_splash_render_full(g_splash_cache, fb_width, fb_height, fb_width)) {
      if (g_splash_cache)
        kfree(g_splash_cache);
      g_splash_cache = NULL;
      boot_splash_release();
      LOG_WARN("[COMP] sin logo de arranque en la cortina (memoria o tamano)");
      compositor_invalidate_rect((rect_t){0, 0, (int)fb_width, (int)fb_height});
      return 0;
    }
    g_splash_w = fb_width;
    g_splash_h = fb_height;
    LOG_INFO("[COMP] logo de arranque en la cortina (%ux%u)", (unsigned)fb_width,
             (unsigned)fb_height);
    compositor_invalidate_rect((rect_t){0, 0, (int)fb_width, (int)fb_height});
    return 1;
  }
  uint64_t now = comp_rdtsc(), hz = klog_get_tsc_freq();
  if (hz && now - g_splash_last < hz / 30)
    return 1;
  g_splash_last = now;
  int32_t x, y, w, h;
  if (boot_splash_render_spinner(g_splash_cache, fb_width, &x, &y, &w, &h) == 0)
    compositor_invalidate_rect((rect_t){x, y, w, h});
  return 1;
}

void compositor_render_boot_desktop(uint32_t *fb, uint32_t w, uint32_t h, uint32_t pitch) {
  if (!fb || !wallpaper_cache)
    return;
  for (uint32_t y = 0; y < h; y++) {
    uint32_t *dp = fb + (size_t)y * pitch;
    for (uint32_t x = 0; x < w; x++) {
      uint32_t c = (x < fb_width && y < fb_height) ? wallpaper_cache[y * fb_width + x] : 0xFF000000u;
      if (g_curtain) {
        uint32_t r = (((c >> 16) & 255) * 185) >> 8, g = (((c >> 8) & 255) * 185) >> 8,
                 b = ((c & 255) * 185) >> 8;
        c = 0xFF000000u | (r << 16) | (g << 8) | b;
      }
      dp[x] = c;
    }
  }
}

void compositor_init(void) {
  spin_init(&dmg_lock);
  spin_init(&cmd_lock);
  font_manager_init();
  cursor_init();

  compositor_has_input = 0;
  compositor_needs_clock = 0;

  size_t size = (size_t)fb_width * fb_height * sizeof(uint32_t);
  backbuffer = (uint32_t *)kmalloc(size);
  if (!backbuffer) {
    LOG_ERR("[COMPOSITOR] ERROR CRITICO: No se pudo alojar el Backbuffer");
    return;
  }

  glass_tmp = (uint32_t *)kmalloc(size);
  glass_tmp_px = glass_tmp ? (size_t)fb_width * fb_height : 0;

  if (fb_bpp == 32) {
    front_shadow = (uint32_t *)kmalloc(size);
    present_line = (uint32_t *)kmalloc((size_t)fb_width * sizeof(uint32_t));
    if (!present_line)
      front_shadow = NULL;
    if (front_shadow)
      for (size_t i = 0; i < (size_t)fb_width * fb_height; i++)
        front_shadow[i] = FRONT_UNKNOWN;
  }

  LOG_INFO(
      "[COMPOSITOR] Motor grafico con aceleracion SIMD SSE2 inicializado.");
  taskbar_init();
  winsrv_init();
  dock_init((int)fb_width, (int)fb_height);
  menubar_init((int)fb_width, (int)fb_height);
  notify_init((int)fb_width, (int)fb_height);
  osd_init((int)fb_width);
  levels_start();
  {
    char b[8];
    /* Con la raiz en el medio (root=) init lanza el bloqueo; aur.lock=0 lo quita. */
    if (cmdline_get("root", b, sizeof(b)) && !(cmdline_get("aur.lock", b, sizeof(b)) && b[0] == '0')) {
      g_curtain = 1;
    }
  }
  menubar_set_provider(&k_menu_provider);
  /* Aplicaciones: primer icono del Dock, fijo (no se puede quitar). Abre la
   * app que muestra y lanza todas las apps instaladas; su ventana se agrupa
   * en este icono por el app_id. */
  {
    taskbar_item_t *it = taskbar_add_item(TASKBAR_ITEM_APP_ICON, "Aplicaciones",
                                          "::", 0xFF1C2340, taskbar_item_on_click);
    if (it) {
      it->pinned = 1;
      it->fixed = 1;
      it->launch_path = "/usr/bin/aplicaciones";
      strncpy(it->app_id, APLICACIONES_APP_ID, sizeof(it->app_id) - 1);
      it->icon_bmp_node = tar_find_file("system/icons/app-aplicaciones.bmp");
      g_apps_item = it;
    }
  }
  evdev_shortcut_hook = shortcut_key;
  /* Apps nativas fijadas tras Aplicaciones. Sus ventanas se agrupan en el
   * icono por el app_id "aurora.<ejecutable>" (winsrv lo pone al crearlas). */
  {
    static const struct {
      const char *name, *sym, *path, *id, *icon;
      uint32_t color;
    } k_pins[] = {
        {"Archivos", "Ar", "/usr/bin/archivos", "aurora.archivos",
         "system/icons/app-archivos.bmp", 0xFF1C2340},
        {"Terminal", ">_", "/usr/bin/terminal", "aurora.terminal",
         "system/icons/app-terminal.bmp", 0xFF1C2340},
        {"Notas", "No", "/usr/bin/notas", "aurora.notas",
         "system/icons/app-notas.bmp", 0xFF1C2340},
        {"Imágenes", "Im", "/usr/bin/imagenes", "aurora.imagenes",
         "system/icons/app-imagenes.bmp", 0xFF1C2340},
        {"Configuración", "Cf", "/usr/bin/configuracion", "aurora.configuracion",
         "system/icons/app-configuracion.bmp", 0xFF1C2340},
    };
    for (size_t i = 0; i < sizeof(k_pins) / sizeof(k_pins[0]); i++) {
      taskbar_item_t *it = taskbar_add_item(TASKBAR_ITEM_APP_ICON, k_pins[i].name,
                                            k_pins[i].sym, k_pins[i].color,
                                            taskbar_item_on_click);
      if (!it)
        continue;
      it->pinned = 1;
      it->launch_path = k_pins[i].path;
      strncpy(it->app_id, k_pins[i].id, sizeof(it->app_id) - 1);
      it->icon_bmp_node = tar_find_file(k_pins[i].icon);
    }
  }
  taskbar_refresh_clock();
  kthread_run(theme_restore_thread, NULL, "theme-restore");

  bg_wallpaper_node = tar_find_file(theme_is_light()
                                        ? "system/wallpapers/aurora-amanecer.bmp"
                                        : "system/wallpapers/aurora-viva.bmp");

  wallpaper_cache = (uint32_t *)kmalloc(size);
  if (wallpaper_cache) {
    /* [FIX] kmalloc no zeroa. Si el BMP tiene alpha=0 en algunos píxeles
     * (típico de BMPs generados desde JPEG), blend_pixel devuelve el dst
     * sin tocarlo, y ese dst es basura del heap. En QEMU suele ser cero,
     * en VirtualBox es ruido. Inicializamos a negro opaco: los píxeles
     * con alpha=0 quedan negros en vez de basura. */
    for (size_t i = 0; i < (size_t)fb_width * fb_height; i++)
      wallpaper_cache[i] = 0xFF000000;

    int drawn = 0;
    if (bg_wallpaper_node) {
      rect_t full_clip = {0, 0, (int)fb_width, (int)fb_height};
      if (bmp_draw_scaled(bg_wallpaper_node, wallpaper_cache, fb_width,
                          full_clip, 0, 0, fb_width, fb_height) == 0) {
        drawn = 1;
      }
    }
    if (!drawn) {
      for (int y = 0; y < (int)fb_height; y++) {
        int t = (y * 256) / (int)fb_height;
        uint32_t top = 0xFF060612;
        uint32_t bot = 0xFF12102A;
        uint32_t base = ((uint32_t)(((top >> 24) & 0xFF) * (256 - t) / 256 +
                                    ((bot >> 24) & 0xFF) * t / 256)
                         << 24) |
                        ((uint32_t)(((top >> 16) & 0xFF) * (256 - t) / 256 +
                                    ((bot >> 16) & 0xFF) * t / 256)
                         << 16) |
                        ((uint32_t)(((top >> 8) & 0xFF) * (256 - t) / 256 +
                                    ((bot >> 8) & 0xFF) * t / 256)
                         << 8) |
                        (uint32_t)(((top & 0xFF) * (256 - t) / 256 +
                                    (bot & 0xFF) * t / 256));
        sse_memset32(&wallpaper_cache[y * fb_width], base, fb_width);
      }

      struct {
        int yc;
        int amp;
        uint32_t color;
        int thick;
      } bands[] = {
          {(int)fb_height * 28 / 100, 40, 0x1800D4FF, 120},
          {(int)fb_height * 42 / 100, 55, 0x147C4DFF, 140},
          {(int)fb_height * 55 / 100, 70, 0x10FF4DD2, 160},
      };
      for (int b = 0; b < 3; b++) {
        for (int y = 0; y < (int)fb_height; y++) {
          int dy = y - bands[b].yc;
          if (dy < -bands[b].thick || dy > bands[b].thick)
            continue;
          for (int x = 0; x < (int)fb_width; x++) {
            int wave = (x * 6 / (int)fb_width) * 2;
            int offset = (dy + ((x / 32) % 3) * 3 - 3 + wave);
            int ad = offset < 0 ? -offset : offset;
            if (ad > bands[b].thick)
              continue;
            int a = (bands[b].thick - ad) * 255 / bands[b].thick;
            int alpha = ((bands[b].color >> 24) & 0xFF) * a / 255;
            if (alpha <= 1)
              continue;
            uint32_t c =
                ((uint32_t)alpha << 24) | (bands[b].color & 0x00FFFFFF);
            wallpaper_cache[y * fb_width + x] =
                blend_pixel_fast(c, wallpaper_cache[y * fb_width + x]);
          }
        }
      }
    }
  }

  cursor_drawn = cursor_rect();
  compositor_invalidate_rect(screen_rect());
}


static void reload_wallpaper_inner(void);
/* Vuelve a pintar el fondo según el modo actual. Si falta el BMP se deja el
 * anterior. */
static void reload_wallpaper(void) {
  reload_wallpaper_inner();
}

static void reload_wallpaper_inner(void) {
  rect_t clip = {0, 0, (int)fb_width, (int)fb_height};
  if (custom_wall && wallpaper_cache &&
      bmp_draw_scaled(custom_wall, wallpaper_cache, fb_width, clip, 0, 0,
                      fb_width, fb_height) == 0) {
    bg_wallpaper_node = custom_wall;
    return;
  }
  tar_node_t *n = tar_find_file(theme_is_light()
                                    ? "system/wallpapers/aurora-amanecer.bmp"
                                    : "system/wallpapers/aurora-viva.bmp");
  if (!n || !wallpaper_cache)
    return;
  rect_t full_clip = {0, 0, (int)fb_width, (int)fb_height};
  if (bmp_draw_scaled(n, wallpaper_cache, fb_width, full_clip, 0, 0, fb_width,
                      fb_height) == 0)
    bg_wallpaper_node = n;
}

void compositor_thread(void) {
  compositor_task_ref = sched_current();
  LOG_INFO("[COMP] Compositor thread started");
  sysstatus_start(); /* red y batería para la barra de menús */

  uint64_t tsc_freq = klog_get_tsc_freq();
  uint64_t last_tsc = comp_rdtsc();

  while (1) {
    if (!compositor_animating) {
      wait_event(&compositor_wq, cond_work, NULL);
      last_tsc = comp_rdtsc();
    } else {
      /* El timeout (20 ticks) es solo una red de seguridad por si el hook
       * compositor_frame_tick() no estuviera instalado en time_tick(). */
      wait_event_timeout(&compositor_wq, cond_urgent_or_frame, NULL, 20);
    }
    compositor_frame_due = 0;
    uint64_t frame_tsc = comp_rdtsc();

    /* 1. Comandos de otras CPUs (crear/cerrar/enfocar/icono) */
    comp_cmd_t cmd;
    while (cmd_pop(&cmd))
      exec_cmd(&cmd);

    /* 2. Entrada */
    if (compositor_has_input) {
      compositor_has_input = 0;
      compositor_process_events();
    }

    /* 3. Reloj */
    if (compositor_needs_clock) {
      compositor_needs_clock = 0;
      taskbar_refresh_clock();
      menubar_clock_changed();
    }
    if (compositor_dock_dirty) {
      compositor_dock_dirty = 0;
      dock_invalidate_layout();
    }

    /* 4. Tiempo monotónico (TSC), independiente del ritmo de eventos */
    uint64_t now_tsc = comp_rdtsc();
    int dt = tsc_freq > 0 ? (int)(((now_tsc - last_tsc) * 1000) / tsc_freq) : 1;
    last_tsc = now_tsc;
    dt = imax(1, imin(dt, 33));

    /* 5. Animaciones, Dock y barra de menús. El Dock va después: si una
     * ventana se destruye aquí, su item desaparece y dock_update rehace los
     * slots antes de pintar (el genie usa los del frame anterior, que solo
     * compara por puntero). */
    int win_anim = compositor_tick_animations(dt);
    int dock_anim = dock_update(dt);
    int menu_anim = menubar_tick(dt);
    int splash_anim = compositor_splash_tick();
    int notif_anim = notify_tick(dt);
    int sw_open = switcher_tick();
    int osd_anim = osd_tick(dt);

    rect_t r;
    if (dock_take_damage(&r))
      compositor_invalidate_rect(r);
    if (menubar_take_damage(&r))
      compositor_invalidate_rect(r);

    resize_apply();

    /* 6. Render */
    int rendered = compositor_render();

    compositor_animating = (win_anim || dock_anim || menu_anim || notif_anim || sw_open || osd_anim || splash_anim) ? 1 : 0;

    /* Ritmo de frames (~62 fps). Sin esto, con un ratón a 1000 Hz cada
     * evento provoca un volcado a VRAM y, si el frame tarda, el compositor
     * escribe VRAM sin pausa: el escaneo de pantalla siempre pilla una
     * ventana a medias (cortes al arrastrar). Durante la pausa los eventos se
     * acumulan en la cola y se funden en un solo movimiento. */
    if (rendered && tsc_freq > 0) {
      uint64_t spent_ms = (comp_rdtsc() - frame_tsc) * 1000 / tsc_freq;
      if (spent_ms < COMP_FRAME_MS)
        wait_event_timeout(&compositor_wq, cond_never, NULL,
                           COMP_FRAME_MS - spent_ms);
    }
  }
}

/* Fotogramas presentados por KMS (kernel/hangdump.c vigila que avance). */
uint32_t compositor_kms_flips(void) { return g_kms_st.flips; }
