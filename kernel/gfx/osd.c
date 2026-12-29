// kernel/gfx/osd.c — indicador de volumen y brillo. Ver osd.h.
//
// Las teclas (kernel/evdev.c) y la rueda solo apuntan que hay que mostrarlo;
// el hilo del compositor lo anima en osd_tick(). Se queda 1,6 s desde el ultimo
// cambio (el tiempo se para con el raton encima) y se puede arrastrar. Tambien
// sale en la pantalla de bloqueo.
#include "osd.h"
#include "../audio_ctl.h"
#include "../backlight.h"
#include "../heap.h"
#include "compositor.h"
#include "gfx_filter.h"
#include "menubar.h"
#include "theme.h"

extern int snprintf(char *buf, size_t size, const char *fmt, ...);

#define O_W 288
#define O_H 60
#define O_RADIUS 18
#define O_GAP 10 /* bajo la barra de menús */
#define O_SHOW_MS 1600
#define O_SLIDE_MS 180
#define O_BAR_X 52 /* barra: desde la izquierda de la pastilla */
#define O_BAR_R 22 /* y margen derecho */

static volatile int g_req; /* OSD_* pedido, 0 = nada */
static struct {
  int sw;
  int kind;  /* OSD_* visible, 0 = nada */
  int slide; /* 0..256 */
  int age_ms, leaving, hover, drag;
  int fill; /* relleno pintado, en 1/256 de punto porcentual */
  int pct, mute;
} O;
static uint32_t *g_scratch;

void osd_init(int screen_w) {
  O.sw = screen_w;
  g_scratch = (uint32_t *)kmalloc((size_t)(O_W + 64) * (O_H + 64) * sizeof(uint32_t));
}

void osd_show(int kind) {
  g_req = kind;
  compositor_notify_event();
}

/* ---------------- Niveles ---------------- */
static int level_get(int kind) {
  return kind == OSD_VOLUME ? (ksnd_present() ? ksnd_get_volume() : -1) : kbl_get_percent();
}

void osd_level_set(int kind, int pct) {
  pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
  if (kind == OSD_BRIGHTNESS) {
    kbl_set_percent(pct);
    return;
  }
  if (!ksnd_present())
    return;
  ksnd_set_volume(pct);
  if (pct > 0 && ksnd_get_mute() == 1)
    ksnd_set_mute(0);
}

void osd_level_step(int kind, int steps) {
  if (kind == OSD_BRIGHTNESS) {
    for (int i = 0; i < (steps < 0 ? -steps : steps) && i < 8; i++)
      kbl_step(steps > 0 ? 1 : -1);
    return;
  }
  int v = level_get(kind);
  if (v >= 0) /* a multiplos de 5, como las teclas */
    osd_level_set(kind, steps > 0 ? v / 5 * 5 + steps * 5 : (v + 4) / 5 * 5 + steps * 5);
}

/* ---------------- Geometria ---------------- */
static rect_t osd_rect(void) {
  int inv = 256 - O.slide, ease = 256 - inv * inv / 256; /* ease-out */
  int y1 = MENUBAR_H + O_GAP, y0 = MENUBAR_H - O_H - 8;
  return (rect_t){(O.sw - O_W) / 2, y0 + (y1 - y0) * ease / 256, O_W, O_H};
}

/* Todo su recorrido, sombra incluida. Nunca pisa la barra de menús. */
static rect_t osd_area(void) {
  return (rect_t){(O.sw - O_W) / 2 - 2, MENUBAR_H, O_W + 4, O_GAP + O_H + 4};
}

int osd_contains(int x, int y) {
  rect_t r = osd_rect();
  return O.kind && !O.leaving && y >= MENUBAR_H && x >= r.x && x < r.x + r.w && y >= r.y &&
         y < r.y + r.h;
}

/* ---------------- Animacion ---------------- */
int osd_tick(int dt_ms) {
  int req = g_req;
  if (req) {
    g_req = 0;
    if (compositor_curtain_active() || aurora_kiosk() || menubar_shows_level(req)) {
      req = 0;
    } else {
      if (O.kind != req) {
        int v = level_get(req);
        O.fill = (v < 0 ? 0 : v) * 256;
        O.drag = 0;
      }
      if (!O.kind)
        O.slide = 0;
      O.kind = req;
      O.age_ms = 0;
      O.leaving = 0;
      compositor_invalidate_rect(osd_area());
    }
  }
  if (!O.kind)
    return 0;
  int dirty = 0;
  int pct = level_get(O.kind), mute = O.kind == OSD_VOLUME && ksnd_get_mute() == 1;
  if (pct != O.pct || mute != O.mute) {
    O.pct = pct;
    O.mute = mute;
    dirty = 1;
  }
  int target = (pct < 0 ? 0 : pct) * 256;
  if (O.fill != target) { /* la barra corre hasta el valor en ~100 ms */
    int d = target - O.fill, step = d * dt_ms / 45;
    if (O.drag || step == 0 || (d > 0 ? step > d : step < d))
      step = d;
    O.fill += step;
    dirty = 1;
  }
  int step = dt_ms * 256 / O_SLIDE_MS;
  step = step < 1 ? 1 : step;
  if (O.leaving) {
    O.slide -= step;
    dirty = 1;
    if (O.slide <= 0) {
      O.kind = 0;
      O.hover = 0;
    }
  } else if (O.slide < 256) {
    O.slide = O.slide + step > 256 ? 256 : O.slide + step;
    dirty = 1;
  } else if (!O.hover && !O.drag) {
    O.age_ms += dt_ms;
    if (O.age_ms >= O_SHOW_MS)
      O.leaving = 1;
  }
  if (dirty)
    compositor_invalidate_rect(osd_area());
  return 1;
}

/* ---------------- Raton ---------------- */
static void drag_to(int x) {
  rect_t r = osd_rect();
  int x0 = r.x + O_BAR_X, x1 = r.x + r.w - O_BAR_R;
  osd_level_set(O.kind, (x - x0) * 100 / (x1 - x0));
}

void osd_mouse_move(int x, int y, int pressed) {
  O.hover = osd_contains(x, y);
  if (O.hover)
    O.age_ms = 0;
  if (O.drag && pressed)
    drag_to(x);
}

int osd_mouse_press(int x, int y) {
  if (!osd_contains(x, y))
    return 0;
  if (O.pct < 0)
    return 1;
  if (x < osd_rect().x + O_BAR_X - 10) {
    if (O.kind == OSD_VOLUME)
      ksnd_set_mute(ksnd_get_mute() != 1);
    return 1;
  }
  O.drag = 1;
  drag_to(x);
  return 1;
}

void osd_mouse_release(void) { O.drag = 0; }

int osd_wheel(int x, int y, int v) {
  if (!osd_contains(x, y))
    return 0;
  osd_level_step(O.kind, v);
  O.age_ms = 0;
  return 1;
}

/* ---------------- Dibujo ---------------- */
int osd_glass_rects(glass_rect_t *out, int max) {
  if (!O.kind || max < 1)
    return 0;
  out[0] = (glass_rect_t){osd_rect(), AURORA_GLASS_BLUR};
  return 1;
}

void osd_render(uint32_t *d, int st, rect_t clip) {
  if (!O.kind)
    return;
  rect_t c = rect_clip(clip, osd_area());
  rect_t r = osd_rect();
  if (c.w <= 0 || c.h <= 0)
    return;
  gfx_glass_panel(d, st, c, r, O_RADIUS, AURORA_MENU_TINT, AURORA_GLASS_BLUR, AURORA_GLASS_SAT,
                  g_scratch, g_scratch ? (size_t)(O_W + 64) * (O_H + 64) : 0);
  uint32_t ink = g_theme->light ? 0xFF1C1C1E : 0xFFFFFFFF;
  int vol = O.kind == OSD_VOLUME, off = O.pct < 0, dim = O.mute || off;
  if (vol)
    menubar_draw_speaker(d, st, c, r.x + 16, r.y + O_H / 2 - 11.9f, 1.4f, O.pct, dim, ink);
  else
    menubar_draw_sun(d, st, c, r.x + 28.0f, r.y + O_H / 2.0f, 1.3f, ink);
  char val[16];
  if (off)
    val[0] = 0;
  else if (O.mute)
    snprintf(val, sizeof(val), "Silencio");
  else
    snprintf(val, sizeof(val), "%d %%", O.pct);
  int tx = r.x + O_BAR_X - 4, ty = gfx_text_center_y(FONT_ID_MENUBAR, r.y + 11, 18);
  gfx_draw_string(d, st, c, tx, gfx_text_center_y(FONT_ID_MENUBAR_BOLD, r.y + 11, 18),
                  off ? (vol ? "Sin dispositivo de sonido" : "Sin control de brillo")
                      : (vol ? "Volumen" : "Brillo"),
                  AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR_BOLD);
  gfx_draw_string(d, st, c, r.x + r.w - O_BAR_R + 4 - gfx_text_width(val, FONT_ID_MENUBAR), ty, val,
                  AURORA_TEXT_SECONDARY, FONT_ID_MENUBAR);
  float x0 = (float)(r.x + O_BAR_X), x1 = (float)(r.x + r.w - O_BAR_R), y = r.y + 42.0f;
  gfx_draw_capsule(d, st, c, x0, y, x1, y, 4.0f, g_theme->light ? 0x24000000 : 0x2EFFFFFF);
  if (!off && O.fill > 0)
    gfx_draw_capsule(d, st, c, x0, y, x0 + (x1 - x0) * (float)O.fill / 25600.0f, y, 4.0f,
                     dim ? ((ink & 0x00FFFFFF) | 0x70000000) : uip_level_color());
}
