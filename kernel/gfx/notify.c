// Notificaciones del escritorio: burbujas de cristal arriba a la derecha.
//
// Cualquier hilo puede llamar a notify_post() (syscall ASYS_NOTIFY, avisos del
// sistema); la burbuja se crea en una cola y el hilo del compositor la anima
// en notify_tick(). Entran deslizándose desde la derecha, se quedan 5 s (el
// tiempo se para mientras el ratón está encima) y salen por la derecha. Un
// clic la cierra. Con "No molestar" activo no se muestran.
#include "uiprefs.h"
#include "notify.h"
#include "../bmp.h"
#include "../heap.h"
#include "../spinlock.h"
#include "../string.h"
#include "../tarfs.h"
#include "../vfs.h"
#include "compositor.h"
#include "gfx_filter.h"
#include "menubar.h"
#include "theme.h"
#include "../rtc.h"

#define N_MAX 3      /* visibles a la vez */
#define NQ_MAX 8     /* pendientes */
#define N_W 356
#define N_H 74
#define N_GAP 10
#define N_MARGIN 12
#define N_RADIUS 16
#define N_ICON 40
#define N_ICON_SRC 64
#define N_SHOW_MS 5000
#define N_SLIDE_MS 260

typedef struct {
  char app[32];
  char title[64];
  char body[128];
  uint32_t *icon; /* N_ICON_SRC^2, alfa premultiplicado, o NULL */
} notif_t;

typedef struct {
  int used;
  notif_t n;
  int age_ms;   /* tiempo mostrada (sin contar el hover) */
  int slide;    /* 0..256: 256 = en su sitio */
  int leaving;  /* saliendo */
  int y_cur;    /* posición vertical animada (sube al cerrarse otra) */
} slot_t;

static slot_t g_slot[N_MAX];
static notif_t g_q[NQ_MAX];
static int g_qn;
static spinlock_t g_qlock = {.locked = 0};
static int g_sw, g_sh;
static int g_hover = -1;
static uint32_t *g_scratch;
static size_t g_scratch_px;

static void copy_str(char *d, size_t cap, const char *s) {
  size_t i = 0;
  while (s && s[i] && i + 1 < cap) {
    d[i] = s[i];
    i++;
  }
  /* no dejar un carácter UTF-8 a medias */
  while (i > 0 && ((unsigned char)d[i - 1] & 0xC0) == 0x80 && s[i] &&
         ((unsigned char)s[i] & 0xC0) == 0x80)
    i--;
  if (i > 0 && ((unsigned char)d[i - 1] & 0xC0) == 0xC0 && s && s[i])
    i--;
  d[i] = '\0';
}

/* Decodifica el icono a una baldosa redondeada (premultiplicada). */
static uint32_t *load_icon(const char *path) {
  tar_node_t tmp_node, *node = NULL;
  void *buf = NULL;
  size_t size = 0;
  /* Iconos del sistema: directamente del initrd (sin pasar por la VFS). */
  if (path && !strncmp(path, "/system/", 8))
    node = tar_find_file(path + 1);
  if (!node && path && path[0] == '/' && vfs_read_all(path, &buf, &size) == 0) {
    memset(&tmp_node, 0, sizeof(tmp_node));
    tmp_node.data = (uint8_t *)buf;
    tmp_node.size = size;
    node = &tmp_node;
  }
  if (!node)
    node = tar_find_file("system/icons/app-generic.bmp");
  uint32_t *px = NULL;
  if (node) {
    px = (uint32_t *)kmalloc(N_ICON_SRC * N_ICON_SRC * sizeof(uint32_t));
    if (px && bmp_draw_icon_scaled(node, px, N_ICON_SRC, N_ICON_SRC) != 0) {
      kfree(px);
      px = NULL;
    }
  }
  if (buf)
    kfree(buf);
  if (!px)
    return NULL;
  /* Recorte a la forma de baldosa de Aurora (radio 9/40) y alfa premultiplicado. */
  uint32_t *mask = (uint32_t *)kzalloc(N_ICON_SRC * N_ICON_SRC * sizeof(uint32_t));
  if (mask) {
    rect_t c = {0, 0, N_ICON_SRC, N_ICON_SRC};
    gfx_fill_rounded_rect(mask, N_ICON_SRC, c, c, N_ICON_SRC * 9 / 40, 0xFFFFFFFF);
  }
  for (int i = 0; i < N_ICON_SRC * N_ICON_SRC; i++) {
    uint32_t p = px[i];
    uint32_t a = p >> 24;
    if (mask)
      a = a * (mask[i] >> 24) / 255;
    uint32_t r = ((p >> 16) & 0xFF) * a / 255, g = ((p >> 8) & 0xFF) * a / 255,
             b = (p & 0xFF) * a / 255;
    px[i] = (a << 24) | (r << 16) | (g << 8) | b;
  }
  if (mask)
    kfree(mask);
  return px;
}

void notify_init(int screen_w, int screen_h) {
  g_sw = screen_w;
  g_sh = screen_h;
  g_scratch_px = (size_t)(N_W + 64) * (N_H + 64);
  g_scratch = (uint32_t *)kmalloc(g_scratch_px * sizeof(uint32_t));
  if (!g_scratch)
    g_scratch_px = 0;
}

/* Historial (el más reciente al final), visible en el panel del reloj. Se
 * guarda también con "No molestar", como en macOS. */
static notify_hist_t g_hist[NOTIFY_HIST_MAX];
static int g_hist_n;
static uint32_t g_hist_gen;

int notify_history(notify_hist_t *out, int max) {
  unsigned long f = spin_lock_irqsave(&g_qlock);
  int n = 0;
  for (int i = g_hist_n - 1; i >= 0 && n < max; i--)
    out[n++] = g_hist[i];
  spin_unlock_irqrestore(&g_qlock, f);
  return n;
}

void notify_history_clear(void) {
  unsigned long f = spin_lock_irqsave(&g_qlock);
  g_hist_n = 0;
  g_hist_gen++;
  spin_unlock_irqrestore(&g_qlock, f);
}

uint32_t notify_history_gen(void) { return g_hist_gen; }

void notify_post(const char *app, const char *title, const char *body,
                 const char *icon_path) {
  notif_t n;
  memset(&n, 0, sizeof(n));
  copy_str(n.app, sizeof(n.app), app && app[0] ? app : "AuroraOS");
  copy_str(n.title, sizeof(n.title), title);
  copy_str(n.body, sizeof(n.body), body);
  /* Una sola línea de cuerpo: los saltos de línea pasan a espacios. */
  for (char *p = n.body; *p; p++)
    if (*p == '\n' || *p == '\t' || *p == '\r')
      *p = ' ';
  {
    notify_hist_t h;
    memset(&h, 0, sizeof(h));
    copy_str(h.app, sizeof(h.app), n.app);
    copy_str(h.title, sizeof(h.title), n.title);
    copy_str(h.body, sizeof(h.body), n.body);
    rtc_datetime_t now;
    if (local_read_datetime(&now)) {
      h.hour = now.hour;
      h.min = now.minute;
    } else {
      h.hour = -1;
    }
    unsigned long f = spin_lock_irqsave(&g_qlock);
    if (g_hist_n == NOTIFY_HIST_MAX) {
      for (int i = 1; i < NOTIFY_HIST_MAX; i++)
        g_hist[i - 1] = g_hist[i];
      g_hist_n--;
    }
    g_hist[g_hist_n++] = h;
    g_hist_gen++;
    spin_unlock_irqrestore(&g_qlock, f);
  }
  if (menubar_dnd())
    return;
  n.icon = load_icon(icon_path);
  unsigned long f = spin_lock_irqsave(&g_qlock);
  if (g_qn < NQ_MAX) {
    g_q[g_qn++] = n;
    n.icon = NULL;
  }
  spin_unlock_irqrestore(&g_qlock, f);
  if (n.icon)
    kfree(n.icon); /* cola llena: se descarta */
  /* Despierta al compositor. */
  compositor_invalidate_rect((rect_t){g_sw - N_W - N_MARGIN, MENUBAR_H, N_W, 4});
}

static int slot_target_y(int i) {
  /* Orden de llegada: la más antigua arriba. */
  int k = 0;
  for (int j = 0; j < i; j++)
    if (g_slot[j].used)
      k++;
  return MENUBAR_H + N_MARGIN + k * (N_H + N_GAP);
}

static rect_t slot_rect(int i) {
  slot_t *s = &g_slot[i];
  int t = s->slide, inv = 256 - t;
  int ease = 256 - inv * inv / 256; /* ease-out */
  int x_in = g_sw - N_W - N_MARGIN;
  int x = g_sw + 8 - (g_sw + 8 - x_in) * ease / 256;
  return (rect_t){x, s->y_cur, N_W, N_H};
}

static rect_t all_rect(void) {
  return (rect_t){g_sw - N_W - N_MARGIN - 24, MENUBAR_H,
                  N_W + N_MARGIN + 24, N_MAX * (N_H + N_GAP) + N_MARGIN + 24};
}

int notify_tick(int dt_ms) {
  if (aurora_lock_or_curtain()) /* se quedan en la cola hasta que se entre al escritorio */
    return 0;
  /* Recoger pendientes en huecos libres (y compactar). */
  unsigned long f = spin_lock_irqsave(&g_qlock);
  for (int i = 0; i < N_MAX && g_qn > 0; i++) {
    if (g_slot[i].used)
      continue;
    slot_t *s = &g_slot[i];
    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->n = g_q[0];
    for (int k = 1; k < g_qn; k++)
      g_q[k - 1] = g_q[k];
    g_qn--;
    s->y_cur = -1;
  }
  spin_unlock_irqrestore(&g_qlock, f);

  int any = 0, moved = 0;
  for (int i = 0; i < N_MAX; i++) {
    slot_t *s = &g_slot[i];
    if (!s->used)
      continue;
    any = 1;
    int ty = slot_target_y(i);
    if (s->y_cur < 0)
      s->y_cur = ty;
    if (s->y_cur != ty) { /* sube a ocupar el hueco */
      int d = ty - s->y_cur;
      int step = d / 4;
      if (step == 0)
        step = d > 0 ? 1 : -1;
      s->y_cur += step;
      moved = 1;
    }
    int step = dt_ms * 256 / N_SLIDE_MS;
    if (step < 1)
      step = 1;
    if (s->leaving) {
      s->slide -= step;
      moved = 1;
      if (s->slide <= 0) {
        if (s->n.icon)
          kfree(s->n.icon);
        s->used = 0;
        if (g_hover == i)
          g_hover = -1;
      }
    } else if (s->slide < 256) {
      s->slide += step;
      if (s->slide > 256)
        s->slide = 256;
      moved = 1;
    } else if (g_hover != i) {
      s->age_ms += dt_ms;
      if (s->age_ms >= N_SHOW_MS)
        s->leaving = 1;
    }
  }
  if (moved)
    compositor_invalidate_rect(all_rect());
  return any;
}

int notify_glass_rects(glass_rect_t *out, int max) {
  int n = 0;
  for (int i = 0; i < N_MAX && n < max; i++)
    if (g_slot[i].used)
      out[n++] = (glass_rect_t){slot_rect(i), AURORA_GLASS_BLUR};
  return n;
}

static int slot_at(int x, int y) {
  for (int i = 0; i < N_MAX; i++) {
    if (!g_slot[i].used || g_slot[i].leaving)
      continue;
    rect_t r = slot_rect(i);
    if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h)
      return i;
  }
  return -1;
}

int notify_mouse_move(int x, int y) {
  int h = slot_at(x, y);
  if (h != g_hover) {
    g_hover = h;
    compositor_invalidate_rect(all_rect());
  }
  return h >= 0;
}

int notify_mouse_press(int x, int y) {
  int h = slot_at(x, y);
  if (h < 0)
    return 0;
  g_slot[h].leaving = 1;
  compositor_invalidate_rect(all_rect());
  return 1;
}

/* Texto recortado con "..." para que quepa en maxw. */
static void draw_fit(uint32_t *d, int st, rect_t c, int x, int y, int maxw,
                     const char *s, uint32_t col, font_id_t f) {
  char buf[160];
  if (gfx_text_width(s, f) <= maxw) {
    gfx_draw_string(d, st, c, x, y, s, col, f);
    return;
  }
  int n = 0;
  while (s[n] && n < (int)sizeof(buf) - 4)
    n++;
  while (n > 0) {
    int k = n;
    while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80)
      k--;
    for (int i = 0; i < k; i++)
      buf[i] = s[i];
    while (k > 0 && buf[k - 1] == ' ')
      k--;
    buf[k] = '.'; /* la fuente de la barra no trae "…" */
    buf[k + 1] = '.';
    buf[k + 2] = '.';
    buf[k + 3] = 0;
    if (gfx_text_width(buf, f) <= maxw)
      break;
    n = k - 1;
  }
  gfx_draw_string(d, st, c, x, y, buf, col, f);
}

void notify_render(uint32_t *d, int st, rect_t clip) {
  for (int i = 0; i < N_MAX; i++) {
    slot_t *s = &g_slot[i];
    if (!s->used)
      continue;
    rect_t r = slot_rect(i);
    rect_t c = rect_clip(clip, (rect_t){0, 0, g_sw, g_sh});
    if (r.x >= c.x + c.w || r.y >= c.y + c.h || r.x + r.w <= c.x ||
        r.y + r.h <= c.y)
      continue;
    rect_t vis = rect_clip(r, (rect_t){0, 0, g_sw, g_sh});
    gfx_glass_panel(d, st, c, vis, N_RADIUS, AURORA_MENU_TINT, AURORA_GLASS_BLUR,
                    AURORA_GLASS_SAT,
                    ((size_t)vis.w * vis.h <= g_scratch_px) ? g_scratch : NULL,
                    g_scratch_px);
    int ix = r.x + 14, iy = r.y + (N_H - N_ICON) / 2;
    if (s->n.icon)
      gfx_blit_scaled_premul(d, st, c, ix, iy, N_ICON, N_ICON, s->n.icon,
                             N_ICON_SRC, N_ICON_SRC);
    int tx = ix + N_ICON + 12, tw = r.x + r.w - 14 - tx;
    /* Tres líneas: app y "ahora" (secundario), título (negrita), cuerpo. */
    int lh = 17, top = r.y + (N_H - 3 * lh) / 2 - 1;
    const char *when = "ahora";
    int ww = gfx_text_width(when, FONT_ID_MENUBAR);
    draw_fit(d, st, c, tx, gfx_text_center_y(FONT_ID_MENUBAR, top, lh), tw - ww - 10,
             s->n.app, AURORA_TEXT_SECONDARY, FONT_ID_MENUBAR);
    if (g_hover != i)
      gfx_draw_string(d, st, c, r.x + r.w - 14 - ww,
                      gfx_text_center_y(FONT_ID_MENUBAR, top, lh), when,
                      AURORA_TEXT_SECONDARY, FONT_ID_MENUBAR);
    draw_fit(d, st, c, tx, gfx_text_center_y(FONT_ID_MENUBAR_BOLD, top + lh, lh), tw,
             s->n.title, AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR_BOLD);
    if (s->n.body[0])
      draw_fit(d, st, c, tx, gfx_text_center_y(FONT_ID_MENUBAR, top + 2 * lh, lh), tw,
               s->n.body, AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR);
    if (g_hover == i) { /* cerrar: botón neutro arriba a la derecha, sobre "ahora" */
      float cx = r.x + r.w - 24.0f, cy = r.y + 20.0f;
      gfx_fill_circle(d, st, c, cx, cy, 11.0f, g_theme->light ? 0x26000000 : 0x38FFFFFF);
      gfx_draw_capsule(d, st, c, cx - 4, cy - 4, cx + 4, cy + 4, 0.9f, AURORA_TEXT_PRIMARY);
      gfx_draw_capsule(d, st, c, cx - 4, cy + 4, cx + 4, cy - 4, 0.9f, AURORA_TEXT_PRIMARY);
    }
  }
}
