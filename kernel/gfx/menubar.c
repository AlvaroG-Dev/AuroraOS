// kernel/gfx/menubar.c
#include "uiprefs.h"
#include "menubar.h"
#include "brand.h"
#include "../audio_ctl.h"
#include "osd.h"
#include "../backlight.h"
#include "../heap.h"
#include "font_manager.h"
#include "taskbar.h"
#include "theme.h"
#include "sysstatus.h"
#include "notify.h"
#include "../rtc.h"
#include "../sched.h"
#include "../pmm.h"
#include "../smp_boot.h"
#include "../string.h"
#include <stddef.h>

extern int snprintf(char *buf, size_t size, const char *fmt, ...);

#define ORB_X 16
#define ORB_D 14
#define TITLE_GAP 22   /* separación entre títulos de menú */
#define PILL_PAD 11     /* relleno del resaltado alrededor del título */
#define MENU_MIN_W 210
#define MENU_PAD 7
#define ITEM_H 28
#define SEP_H 11
#define MAX_DYN 16

typedef struct {
  const char *label; /* NULL = separador */
  menu_action_t act;
  uint32_t need; /* 0 siempre; NEED_FOCUS o bits MENU_CAP_* de la ventana activa */
  const char *keys; /* atajo que se muestra a la derecha, o NULL */
} item_t;
#define NEED_FOCUS 0x80000000u

typedef struct {
  const char *title; /* NULL = orbe */
  const item_t *items;
  int n;
  int dynamic; /* añade la lista de ventanas */
} menu_t;

static const item_t k_aurora[] = {{"Acerca de AuroraOS", MENU_ACT_ABOUT, 0, NULL},
                                  {"Configuración...", MENU_ACT_LAUNCH_CONFIG, 0, NULL},
                                  {"Modo claro / oscuro", MENU_ACT_THEME, 0, NULL},
                                  {NULL, MENU_ACT_NONE, 0, NULL},
                                  {"Reiniciar", MENU_ACT_RESTART, 0, NULL},
                                  {"Apagar", MENU_ACT_SHUTDOWN, 0, NULL}};
static const item_t k_apps[] = {
    {"Todas las aplicaciones", MENU_ACT_LAUNCH_APLICACIONES, 0, NULL},
    {NULL, MENU_ACT_NONE, 0, NULL},
    {"Archivos", MENU_ACT_LAUNCH_ARCHIVOS, 0, NULL},
    {"Terminal", MENU_ACT_LAUNCH_TERMINAL, 0, NULL},
    {"Monitor de rendimiento", MENU_ACT_LAUNCH_TASKMGR, 0, NULL},
    {"Calculadora", MENU_ACT_LAUNCH_CALC, 0, NULL},
    {"Notas", MENU_ACT_LAUNCH_NOTAS, 0, NULL},
    {"Imágenes", MENU_ACT_LAUNCH_IMAGENES, 0, NULL},
    {"Configuración", MENU_ACT_LAUNCH_CONFIG, 0, NULL},
    {NULL, MENU_ACT_NONE, 0, NULL},
    {"Acerca de AuroraOS", MENU_ACT_ABOUT, 0, NULL}};
static const item_t k_app[] = {
    {"Acerca de AuroraOS", MENU_ACT_ABOUT, 0, NULL},
    {NULL, MENU_ACT_NONE, 0, NULL},
    {"Ocultar", MENU_ACT_MINIMIZE, NEED_FOCUS, NULL},
    {"Ocultar las demás", MENU_ACT_HIDE_OTHERS, NEED_FOCUS, NULL},
    {NULL, MENU_ACT_NONE, 0, NULL},
    {"Salir", MENU_ACT_QUIT, NEED_FOCUS, NULL}};
static const item_t k_file[] = {
    {"Nuevo", MENU_ACT_CMD_BASE + MENU_CMD_NEW, MENU_CAP_NEWDOC, "Ctrl N"},
    {"Abrir...", MENU_ACT_CMD_BASE + MENU_CMD_OPEN, MENU_CAP_OPEN, "Ctrl O"},
    {NULL, MENU_ACT_NONE, 0, NULL},
    {"Guardar", MENU_ACT_CMD_BASE + MENU_CMD_SAVE, MENU_CAP_SAVE, "Ctrl S"},
    {"Guardar como...", MENU_ACT_CMD_BASE + MENU_CMD_SAVEAS, MENU_CAP_SAVEAS, "Ctrl Mayús S"},
    {NULL, MENU_ACT_NONE, 0, NULL},
    {"Cambiar nombre", MENU_ACT_CMD_BASE + MENU_CMD_RENAME, MENU_CAP_RENAME, "F2"},
    {"Eliminar", MENU_ACT_CMD_BASE + MENU_CMD_DELETE, MENU_CAP_DELETE, "Supr"},
    {"Actualizar", MENU_ACT_CMD_BASE + MENU_CMD_REFRESH, MENU_CAP_REFRESH, "F5"},
    {NULL, MENU_ACT_NONE, 0, NULL},
    {"Nueva ventana", MENU_ACT_NEW_WINDOW, MENU_CAP_NEW, NULL},
    {"Cerrar ventana", MENU_ACT_CLOSE, NEED_FOCUS, NULL}};
static const item_t k_edit[] = {
    {"Deshacer", MENU_ACT_CMD_BASE + MENU_CMD_UNDO, MENU_CAP_UNDO, "Ctrl Z"},
    {NULL, MENU_ACT_NONE, 0, NULL},
    {"Cortar", MENU_ACT_CMD_BASE + MENU_CMD_CUT, MENU_CAP_CUT, "Ctrl X"},
    {"Copiar", MENU_ACT_CMD_BASE + MENU_CMD_COPY, MENU_CAP_COPY, "Ctrl C"},
    {"Pegar", MENU_ACT_CMD_BASE + MENU_CMD_PASTE, MENU_CAP_PASTE, "Ctrl V"},
    {NULL, MENU_ACT_NONE, 0, NULL},
    {"Seleccionar todo", MENU_ACT_CMD_BASE + MENU_CMD_SELALL, MENU_CAP_SELALL,
     "Ctrl A"}};
static const item_t k_window[] = {{"Minimizar", MENU_ACT_MINIMIZE, NEED_FOCUS, NULL},
                                  {"Zoom", MENU_ACT_ZOOM, NEED_FOCUS, NULL}};
static const item_t k_help[] = {{"Acerca de AuroraOS", MENU_ACT_ABOUT, 0, NULL}};

#define NITEMS(a) (int)(sizeof(a) / sizeof((a)[0]))
/* 0 orbe, 1 app (negrita, su título es dinámico), 2.. menús fijos */
static const menu_t k_menus[] = {
    {NULL, k_aurora, NITEMS(k_aurora), 0},
    {NULL, k_app, NITEMS(k_app), 0},
    {"Ir", k_apps, NITEMS(k_apps), 0},
    {"Archivo", k_file, NITEMS(k_file), 0},
    {"Edición", k_edit, NITEMS(k_edit), 0},
    {"Ventana", k_window, NITEMS(k_window), 1},
    {"Ayuda", k_help, NITEMS(k_help), 0},
};
#define NMENUS ((int)(sizeof(k_menus) / sizeof(k_menus[0])))

static struct {
  int sw, sh;
  int open;  /* índice de menú abierto o -1 */
  int hover; /* fila resaltada o -1 */
  int hover_t; /* título bajo el cursor + 1 (0 = ninguno) */
  char app[64];
  int dirty;
  rect_t pending;
  uint32_t *scratch;
  size_t scratch_px;
  const menubar_provider_t *prov;

  /* instantánea de la lista de ventanas, tomada al abrir "Ventana" */
  int dyn_n;
  char dyn_title[MAX_DYN][40];
  int dyn_focus[MAX_DYN];
} M;

static inline int imax(int a, int b) { return a > b ? a : b; }

static rect_t bar_rect(void) { return (rect_t){0, 0, M.sw, MENUBAR_H}; }

static void mark(rect_t r) {
  if (r.w <= 0 || r.h <= 0)
    return;
  M.pending = M.dirty ? rect_bounding_box(M.pending, r) : r;
  M.dirty = 1;
}

/* Fundido de entrada de menús y paneles (0..256). Se guarda lo que hay debajo
 * antes de pintar el panel y luego se mezcla con la opacidad del momento. */
#define FADE_MS 140
static int g_fade = 256;
static uint32_t *g_fadebuf;
static size_t g_fadebuf_px;
static rect_t g_fade_r;

static void fade_start(void) { g_fade = 0; }

static int fade_save(uint32_t *d, int st, rect_t clip, rect_t r) {
  if (g_fade >= 256)
    return 0;
  int x0 = r.x > clip.x ? r.x : clip.x, y0 = r.y > clip.y ? r.y : clip.y;
  int x1 = r.x + r.w < clip.x + clip.w ? r.x + r.w : clip.x + clip.w;
  int y1 = r.y + r.h < clip.y + clip.h ? r.y + r.h : clip.y + clip.h;
  if (x1 <= x0 || y1 <= y0)
    return 0;
  size_t n = (size_t)(x1 - x0) * (size_t)(y1 - y0);
  if (n > g_fadebuf_px) {
    if (g_fadebuf)
      kfree(g_fadebuf);
    g_fadebuf = (uint32_t *)kmalloc(n * sizeof(uint32_t));
    g_fadebuf_px = g_fadebuf ? n : 0;
    if (!g_fadebuf)
      return 0;
  }
  g_fade_r = (rect_t){x0, y0, x1 - x0, y1 - y0};
  for (int y = y0; y < y1; y++)
    for (int x = x0; x < x1; x++)
      g_fadebuf[(size_t)(y - y0) * g_fade_r.w + (x - x0)] = d[(size_t)y * st + x];
  return 1;
}

static void fade_apply(uint32_t *d, int st) {
  /* ease-out: rápido al principio, suave al final */
  int t = g_fade, inv = 256 - t;
  int a = 256 - (inv * inv / 256) * inv / 256;
  rect_t r = g_fade_r;
  for (int y = r.y; y < r.y + r.h; y++)
    for (int x = r.x; x < r.x + r.w; x++) {
      uint32_t o = g_fadebuf[(size_t)(y - r.y) * r.w + (x - r.x)];
      uint32_t n = d[(size_t)y * st + x];
      uint32_t rr = (((o >> 16) & 0xFF) * (256 - a) + ((n >> 16) & 0xFF) * a) >> 8;
      uint32_t gg = (((o >> 8) & 0xFF) * (256 - a) + ((n >> 8) & 0xFF) * a) >> 8;
      uint32_t bb = ((o & 0xFF) * (256 - a) + (n & 0xFF) * a) >> 8;
      d[(size_t)y * st + x] = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
    }
}

/* ===================================================================
 * Zona de estado (derecha): red, batería, sonido, centro de control y
 * fecha/hora, con sus paneles de cristal (red, centro de control,
 * calendario, batería).
 * =================================================================== */
enum { IT_NONE = -1, IT_CLOCK, IT_CC, IT_DND, IT_NET, IT_BAT, IT_VOL, IT_CPU, IT_RAM, IT_COUNT };
enum { POP_NONE = 0, POP_NET, POP_CC, POP_CAL, POP_BAT, POP_VOL };

#define BAR_IC 20     /* lado de los iconos de la barra */
#define BAR_K (BAR_IC / 16.0f) /* los iconos se dibujan en una caja de 16 */
#define SLOT_W 38
#define ITEM_GAP 2   /* hueco entre iconos de la zona de estado */
#define BAT_PAD 10   /* margen del texto y la pila dentro de su baldosa */
#define BAT_TXT_GAP 6
#define BAT_ICON_W 33 /* (cuerpo 23 + punta 2 + 1 de aire) x BAR_K */
#define POP_PAD 12
#define NET_ROW_H 32
#define NET_MAX_ROWS 32
/* Las cabeceras de panel ("Red", mes...) se suben un poco para que el
 * margen visual sobre la letra iguale al de los lados. */
#define POP_HEAD_TOP (POP_PAD - 4)

static struct {
  int pop;         /* panel abierto */
  int hover_item;  /* icono de la barra bajo el cursor */
  int hover_row;   /* fila/control bajo el cursor dentro del panel */
  int dnd;         /* No molestar */
  int drag;        /* deslizador del Centro de control arrastrándose (H_CC_BRI/H_CC_VOL) */
  uint32_t gen;    /* sysstatus_generation() ya pintada */
  sys_status_t st; /* copia del estado para este frame */
  int cal_y, cal_m; /* mes mostrado en el calendario */
  char ssid_pending[33];
  rect_t item_r[IT_COUNT];
} S = {.pop = POP_NONE, .hover_item = IT_NONE, .hover_row = -1};

const char *menubar_wifi_ssid(void) { return S.ssid_pending; }

static uint32_t ic_color(void) {
  return g_theme->light ? 0xFF1C1C1E : 0xFFFFFFFF;
}
static uint32_t with_alpha(uint32_t c, uint32_t a) {
  return (c & 0x00FFFFFF) | (a << 24);
}
static float mb_sqrtf(float x) {
  float r;
  __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x));
  return r;
}
static float clampf(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

static void put_px(uint32_t *dst, int stride, rect_t clip, int x, int y,
                   uint32_t color, float cov) {
  if (cov <= 0.0f || x < clip.x || y < clip.y || x >= clip.x + clip.w ||
      y >= clip.y + clip.h)
    return;
  uint32_t a = (uint32_t)((float)(color >> 24) * clampf(cov) + 0.5f);
  if (a)
    dst[y * stride + x] = blend_pixel_fast(with_alpha(color, a), dst[y * stride + x]);
}

/* Arco de anillo (radio r, semiancho hw) con centro (cx, cy) abierto hacia
 * "arriba" (dir 0) o "derecha" (dir 1), en una cuña de ±45°. */
static void draw_arc(uint32_t *dst, int stride, rect_t clip, float cx, float cy,
                     float r, float hw, int dir, uint32_t color) {
  int x0 = (int)(cx - r - hw - 2), x1 = (int)(cx + r + hw + 2);
  int y0 = (int)(cy - r - hw - 2), y1 = (int)(cy + r + hw + 2);
  for (int y = y0; y <= y1; y++)
    for (int x = x0; x <= x1; x++) {
      float dx = (float)x + 0.5f - cx, dy = (float)y + 0.5f - cy;
      float along = dir == 0 ? -dy : dx, across = dir == 0 ? dx : dy;
      if (along <= 0.0f)
        continue;
      float ac = across < 0 ? -across : across;
      float cov_ang = clampf((along - ac) * 0.7071f + 0.5f);
      float d = mb_sqrtf(dx * dx + dy * dy) - r;
      float cov_r = clampf(hw + 0.5f - (d < 0 ? -d : d));
      put_px(dst, stride, clip, x, y, color, cov_ang * cov_r);
    }
}

/* Icono Wi-Fi: punto y dos arcos; `bars` (0..3) a color pleno, el resto
 * atenuado. (x, y) = esquina superior izquierda de una caja de 16x16. */
static void icon_wifi(uint32_t *d, int st, rect_t c, int x, int y, float k,
                      int bars, uint32_t col) {
  uint32_t dim = with_alpha(col, (col >> 24) * 30 / 100);
  float cx = (float)x + 8.0f * k, cy = (float)y + 13.6f * k;
  draw_arc(d, st, c, cx, cy, 1.6f * k, 1.6f * k, 0, bars >= 1 ? col : dim);
  draw_arc(d, st, c, cx, cy, 6.4f * k, 1.0f * k, 0, bars >= 2 ? col : dim);
  draw_arc(d, st, c, cx, cy, 10.8f * k, 1.0f * k, 0, bars >= 3 ? col : dim);
}

/* Trazo fino en coordenadas de la caja de 16x16 del icono. */
static void ic_line(uint32_t *d, int st, rect_t c, int x, int y, float k, float x0,
                    float y0, float x1, float y1, uint32_t col) {
  gfx_draw_capsule(d, st, c, x + x0 * k, y + y0 * k, x + x1 * k, y + y1 * k,
                   0.65f * k, col);
}

/* Icono de red cableada: pantalla con su pie, en trazo fino. */
static void icon_ethernet(uint32_t *d, int st, rect_t c, int x, int y, float k,
                          uint32_t col) {
  ic_line(d, st, c, x, y, k, 2.0f, 3.0f, 14.0f, 3.0f, col);
  ic_line(d, st, c, x, y, k, 2.0f, 10.5f, 14.0f, 10.5f, col);
  ic_line(d, st, c, x, y, k, 1.5f, 3.5f, 1.5f, 10.0f, col);
  ic_line(d, st, c, x, y, k, 14.5f, 3.5f, 14.5f, 10.0f, col);
  ic_line(d, st, c, x, y, k, 8.0f, 11.0f, 8.0f, 13.5f, col);
  ic_line(d, st, c, x, y, k, 5.0f, 13.8f, 11.0f, 13.8f, col);
}

/* Altavoz con 0..2 ondas (o tachado si mute). */
static void icon_speaker(uint32_t *d, int st, rect_t c, float x, float y, float k,
                         int waves, uint32_t col) {
  gfx_fill_rounded_rect(d, st, c,
                        (rect_t){(int)(x + 1 * k + .5f), (int)(y + 6 * k + .5f),
                                 (int)(4 * k + .5f), (int)(5 * k + .5f)},
                        1, col);
  gfx_fill_triangle(d, st, c, x + 3.5f * k, y + 8.5f * k, x + 9.0f * k,
                    y + 3.0f * k, x + 9.0f * k, y + 14.0f * k, col);
  if (waves >= 1)
    draw_arc(d, st, c, x + 8.5f * k, y + 8.5f * k, 3.2f * k, 0.75f * k, 1, col);
  if (waves >= 2)
    draw_arc(d, st, c, x + 8.5f * k, y + 8.5f * k, 6.2f * k, 0.75f * k, 1, col);
  if (waves < 0) { /* aspa */
    gfx_draw_capsule(d, st, c, x + 11.2f * k, y + 6.3f * k, x + 15.6f * k,
                     y + 10.7f * k, 0.8f * k, col);
    gfx_draw_capsule(d, st, c, x + 15.6f * k, y + 6.3f * k, x + 11.2f * k,
                     y + 10.7f * k, 0.8f * k, col);
  }
}

/* k: tamaño, 1 = el de la barra (17 px). */
void menubar_draw_speaker(uint32_t *d, int st, rect_t c, float x, float y, float k,
                          int pct, int muted, uint32_t col) {
  icon_speaker(d, st, c, x, y, k, muted ? -1 : pct > 50 ? 2 : pct > 0 ? 1 : 0, col);
}

void menubar_draw_sun(uint32_t *d, int st, rect_t c, float cx, float cy, float k,
                      uint32_t col) {
  static const float ox[8] = {6.4f, 4.5f, 0, -4.5f, -6.4f, -4.5f, 0, 4.5f};
  static const float oy[8] = {0, 4.5f, 6.4f, 4.5f, 0, -4.5f, -6.4f, -4.5f};
  gfx_fill_circle(d, st, c, cx, cy, 3.6f * k, col);
  for (int i = 0; i < 8; i++)
    gfx_fill_circle(d, st, c, cx + ox[i] * k, cy + oy[i] * k, 1.0f * k, col);
}

/* Centro de control: dos reguladores en trazo fino. */
static void icon_cc(uint32_t *d, int st, rect_t c, int x, int y, float k,
                    uint32_t col) {
  ic_line(d, st, c, x, y, k, 1.5f, 5.0f, 14.5f, 5.0f, col);
  ic_line(d, st, c, x, y, k, 1.5f, 11.0f, 14.5f, 11.0f, col);
  gfx_fill_circle(d, st, c, x + 10.5f * k, y + 5.0f * k, 2.4f * k, col);
  gfx_fill_circle(d, st, c, x + 5.5f * k, y + 11.0f * k, 2.4f * k, col);
}

/* Luna (No molestar): disco menos un disco desplazado. */
static void icon_moon(uint32_t *d, int st, rect_t c, float cx, float cy, float r,
                      uint32_t col) {
  for (int y = (int)(cy - r - 1); y <= (int)(cy + r + 1); y++)
    for (int x = (int)(cx - r - 1); x <= (int)(cx + r + 1); x++) {
      float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
      float a = clampf(r + 0.5f - mb_sqrtf(dx * dx + dy * dy));
      float ex = dx - r * 0.55f, ey = dy + r * 0.45f;
      float b = clampf(mb_sqrtf(ex * ex + ey * ey) - r * 0.8f + 0.5f);
      put_px(d, st, c, x, y, col, a * b);
    }
}

/* Medio disco (modo claro/oscuro): aro + mitad izquierda rellena. */
static void icon_contrast(uint32_t *d, int st, rect_t c, float cx, float cy,
                          float r, uint32_t col) {
  for (int y = (int)(cy - r - 1); y <= (int)(cy + r + 1); y++)
    for (int x = (int)(cx - r - 1); x <= (int)(cx + r + 1); x++) {
      float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
      float dist = mb_sqrtf(dx * dx + dy * dy);
      float disk = clampf(r + 0.5f - dist);
      float ring = clampf(1.0f - (dist > r - 0.7f ? dist - (r - 0.7f) : (r - 0.7f) - dist));
      float half = clampf(0.5f - dx);
      float cov = ring > disk * half ? ring : disk * half;
      put_px(d, st, c, x, y, col, cov);
    }
}

/* Engranaje (Configuración). */
static void icon_gear(uint32_t *d, int st, rect_t c, float cx, float cy, float r,
                      uint32_t col) {
  static const float k[8][2] = {{1, 0}, {0.7071f, 0.7071f}, {0, 1},
                                {-0.7071f, 0.7071f}, {-1, 0},
                                {-0.7071f, -0.7071f}, {0, -1},
                                {0.7071f, -0.7071f}};
  for (int i = 0; i < 8; i++)
    gfx_draw_capsule(d, st, c, cx + k[i][0] * r * 0.55f, cy + k[i][1] * r * 0.55f,
                     cx + k[i][0] * r * 0.92f, cy + k[i][1] * r * 0.92f,
                     r * 0.17f, col);
  for (int y = (int)(cy - r); y <= (int)(cy + r); y++)
    for (int x = (int)(cx - r); x <= (int)(cx + r); x++) {
      float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
      float dist = mb_sqrtf(dx * dx + dy * dy);
      float cov = clampf(r * 0.72f + 0.5f - dist) * clampf(dist - r * 0.3f + 0.5f);
      put_px(d, st, c, x, y, col, cov);
    }
}

/* Encendido: arco abierto arriba + barra. */
static void icon_power(uint32_t *d, int st, rect_t c, float cx, float cy, float r,
                       uint32_t col) {
  for (int y = (int)(cy - r - 2); y <= (int)(cy + r + 2); y++)
    for (int x = (int)(cx - r - 2); x <= (int)(cx + r + 2); x++) {
      float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
      float dd = mb_sqrtf(dx * dx + dy * dy) - r;
      float cov = clampf(1.4f - (dd < 0 ? -dd : dd));
      float ax = dx < 0 ? -dx : dx;
      float gap = clampf((ax - (-dy) * 0.6f) * 0.8f + 0.5f); /* hueco arriba */
      if (dy > 0)
        gap = 1.0f;
      put_px(d, st, c, x, y, col, cov * gap);
    }
  gfx_draw_capsule(d, st, c, cx, cy - r - 1.0f, cx, cy - 1.0f, 1.0f, col);
}

/* Reiniciar: arco casi completo + punta de flecha. */
static void icon_restart(uint32_t *d, int st, rect_t c, float cx, float cy,
                         float r, uint32_t col) {
  for (int y = (int)(cy - r - 2); y <= (int)(cy + r + 2); y++)
    for (int x = (int)(cx - r - 2); x <= (int)(cx + r + 2); x++) {
      float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
      float dd = mb_sqrtf(dx * dx + dy * dy) - r;
      float cov = clampf(1.4f - (dd < 0 ? -dd : dd));
      if (dx > 0 && dy < 0 && dx > -dy * 0.4f) /* hueco arriba a la derecha */
        cov *= clampf(0.5f - (dx + dy * 0.4f) * 0.6f);
      put_px(d, st, c, x, y, col, cov);
    }
  gfx_fill_triangle(d, st, c, cx + 1.0f, cy - r - 3.5f, cx + 5.0f, cy - r,
                    cx + 1.0f, cy - r + 3.5f, col);
}

/* Candado pequeño (redes con clave). */
static void icon_lock(uint32_t *d, int st, rect_t c, int x, int y, uint32_t col) {
  gfx_fill_rounded_rect(d, st, c, (rect_t){x, y + 5, 9, 7}, 2, col);
  draw_arc(d, st, c, x + 4.5f, y + 5.5f, 2.8f, 0.8f, 0, col);
  gfx_draw_capsule(d, st, c, x + 1.7f, y + 3.5f, x + 1.7f, y + 5.5f, 0.8f, col);
  gfx_draw_capsule(d, st, c, x + 7.3f, y + 3.5f, x + 7.3f, y + 5.5f, 0.8f, col);
}

static void icon_battery(uint32_t *d, int st, rect_t c, int x, int y, int pct,
                         int charging, uint32_t col) {
  uint32_t edge = with_alpha(col, (col >> 24) * 55 / 100);
  rect_t body = {x, y + 3, 28, 14};
  gfx_draw_rounded_border(d, st, c, body, 4, edge);
  gfx_fill_rounded_rect(d, st, c, (rect_t){x + 29, y + 7, 2, 6}, 1, edge);
  int w = (24 * (pct < 0 ? 0 : pct) + 50) / 100;
  if (w < 3)
    w = 3;
  uint32_t fill = charging ? AURORA_ACCENT : (pct <= 20 ? 0xFFFF453A : col);
  gfx_fill_rounded_rect(d, st, c, (rect_t){x + 2, y + 5, w, 10}, 2, fill);
}

/* ---------------- Disposición de la zona de estado ---------------- */
static void join_datetime(char *out, size_t cap);

static int bat_text(char *p) {
  int v = S.st.bat_percent, k = 0;
  if (v >= 100)
    p[k++] = '1', p[k++] = '0', p[k++] = '0';
  else {
    if (v >= 10)
      p[k++] = (char)('0' + v / 10);
    p[k++] = (char)('0' + v % 10);
  }
  p[k++] = ' ';
  p[k++] = '%';
  p[k] = 0;
  return gfx_text_width(p, FONT_ID_BAR);
}

/* Uso de CPU (%) desde la llamada anterior (una por segundo) y memoria usada,
 * para los elementos opcionales de la barra (Configuracion > Barra superior). */
static int g_cpu_pct;
static char g_cpu_txt[16], g_ram_txt[24];
static void sample_load(void) {
  static uint64_t pb, pi, last;
  uint64_t now = sched_get_ticks();
  if (last && now - last < 900)
    return; /* status_layout tambien se llama al pulsar: no rehacer la media */
  last = now;
  uint64_t b = 0, i = 0;
  int n = smp_online_cpus();
  for (int c = 0; c < n && c < 64; c++) {
    b += sched_cpu_busy_ticks(c);
    i += sched_cpu_idle_ticks(c);
  }
  uint64_t db = b - pb, di = i - pi;
  pb = b;
  pi = i;
  if (db + di)
    g_cpu_pct = (int)(db * 100 / (db + di));
  int v = g_cpu_pct, k = 0;
  char *t = g_cpu_txt;
  t[k++] = 'C', t[k++] = 'P', t[k++] = 'U', t[k++] = ' ';
  if (v >= 100)
    t[k++] = '1', t[k++] = '0', t[k++] = '0';
  else {
    if (v >= 10)
      t[k++] = (char)('0' + v / 10);
    t[k++] = (char)('0' + v % 10);
  }
  t[k++] = '%';
  t[k] = 0;
  /* Memoria de verdad en uso: sin la cache de disco, que se devuelve sola. */
  extern size_t bc_cache_bytes(void);
  uint64_t tot = pmm_total_usable_pages(), fr = pmm_free_pages_count() + bc_cache_bytes() / 4096;
  uint64_t used10 = tot > fr ? (tot - fr) * 4096ULL * 10 / (1024ULL * 1024 * 1024) : 0;
  k = 0;
  t = g_ram_txt;
  t[k++] = 'R', t[k++] = 'A', t[k++] = 'M', t[k++] = ' ';
  if (used10 >= 100)
    t[k++] = (char)('0' + used10 / 100 % 10);
  t[k++] = (char)('0' + used10 / 10 % 10);
  t[k++] = ',';
  t[k++] = (char)('0' + used10 % 10);
  t[k++] = ' ', t[k++] = 'G', t[k++] = 'B';
  t[k] = 0;
}

static void status_layout(void) {
  sysstatus_get(&S.st);
  uint32_t fl = g_uip_bar;
  if (fl & (UIP_BAR_CPU | UIP_BAR_RAM))
    sample_load();
  for (int i = 0; i < IT_COUNT; i++)
    S.item_r[i] = (rect_t){0, 0, 0, 0};
  char buf[48];
  join_datetime(buf, sizeof(buf));
  int x = M.sw - 8;
  int w = gfx_text_width(buf, FONT_ID_BAR) + 16;
  x -= w;
  S.item_r[IT_CLOCK] = (rect_t){x, 5, w, MENUBAR_H - 10};
  x -= ITEM_GAP + SLOT_W;
  S.item_r[IT_CC] = (rect_t){x, 5, SLOT_W, MENUBAR_H - 10};
  if (S.dnd) {
    x -= ITEM_GAP + SLOT_W;
    S.item_r[IT_DND] = (rect_t){x, 5, SLOT_W, MENUBAR_H - 10};
  }
  if (fl & UIP_BAR_NET) {
    x -= ITEM_GAP + SLOT_W;
    S.item_r[IT_NET] = (rect_t){x, 5, SLOT_W, MENUBAR_H - 10};
  }
  if (S.st.bat_present && (fl & UIP_BAR_BAT)) {
    char tmp[12];
    int bw = 2 * BAT_PAD + BAT_ICON_W;
    if (fl & UIP_BAR_BATPCT)
      bw += bat_text(tmp) + BAT_TXT_GAP;
    x -= ITEM_GAP + bw;
    S.item_r[IT_BAT] = (rect_t){x, 5, bw, MENUBAR_H - 10};
  }
  if (S.st.audio_present && (fl & UIP_BAR_VOL)) {
    x -= ITEM_GAP + SLOT_W;
    S.item_r[IT_VOL] = (rect_t){x, 5, SLOT_W, MENUBAR_H - 10};
  }
  if (fl & UIP_BAR_RAM) {
    int w2 = gfx_text_width(g_ram_txt, FONT_ID_BAR) + 16;
    x -= ITEM_GAP + w2;
    S.item_r[IT_RAM] = (rect_t){x, 5, w2, MENUBAR_H - 10};
  }
  if (fl & UIP_BAR_CPU) {
    int w2 = gfx_text_width("CPU 100%", FONT_ID_BAR) + 16; /* ancho fijo: no baila */
    x -= ITEM_GAP + w2;
    S.item_r[IT_CPU] = (rect_t){x, 5, w2, MENUBAR_H - 10};
  }
}

static int item_at(int x, int y) {
  if (y < 0 || y >= MENUBAR_H)
    return IT_NONE;
  for (int i = 0; i < IT_COUNT; i++) {
    rect_t r = S.item_r[i];
    if (r.w > 0 && x >= r.x && x < r.x + r.w)
      return i;
  }
  return IT_NONE;
}

/* ---------------- Paneles ---------------- */
static int net_rows(void) {
  int n = S.st.nnets;
  /* tantas filas como quepan en pantalla (cabecera, Ethernet y ajustes aparte) */
  int fit = (M.sh - MENUBAR_H - 230) / NET_ROW_H;
  if (fit < 4)
    fit = 4;
  if (n > fit)
    n = fit;
  return n > NET_MAX_ROWS ? NET_MAX_ROWS : n;
}

static int days_in_month(int y, int m) {
  static const int k[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2 && ((y % 4 == 0 && y % 100) || y % 400 == 0))
    return 29;
  return k[m - 1];
}
static int weekday_mon0(int y, int m, int d) { /* 0 = lunes */
  static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  int yy = y - (m < 3);
  int wd = (yy + yy / 4 - yy / 100 + yy / 400 + t[m - 1] + d) % 7; /* 0 = dom */
  return (wd + 6) % 7;
}
static int cal_rows(void) {
  int first = weekday_mon0(S.cal_y, S.cal_m, 1);
  return (first + days_in_month(S.cal_y, S.cal_m) + 6) / 7;
}

#define CAL_CELL_W 36
#define CAL_CELL_H 30
#define CC_W 344
#define CC_TILE_H 58
#define CC_SLIDER_H 68

/* Notificaciones bajo el calendario. */
#define NOTIF_SHOW 4
#define NOTIF_ROW_H 44
static int notif_count(void) {
  notify_hist_t h[NOTIF_SHOW];
  return notify_history(h, NOTIF_SHOW);
}
static int notif_section_h(void) {
  int n = notif_count();
  return 9 + 30 + (n ? n * NOTIF_ROW_H : 28);
}

static int pop_height(int p) {
  switch (p) {
  case POP_NET: {
    int h = POP_HEAD_TOP + 30 + 9; /* título + separador */
    if (S.st.eth_up)
      h += NET_ROW_H;
    if (S.st.wifi_off || S.st.wifi_state == SYS_WIFI_NONE)
      h += NET_ROW_H;
    else
      h += 24 + (net_rows() ? net_rows() : 1) * NET_ROW_H;
    /* las filas con resaltado quedan a 6 px de todos los bordes */
    return h + 9 + (NET_ROW_H - 4) + 6;
  }
  case POP_CC:
    return POP_PAD + 2 * CC_TILE_H + 8 + 2 * (CC_SLIDER_H + 8) + 44 + POP_PAD;
  case POP_CAL:
    return POP_HEAD_TOP + 34 + 22 + cal_rows() * CAL_CELL_H + 4 + notif_section_h() +
           POP_PAD;
  case POP_BAT:
    return POP_HEAD_TOP + 30 + 9 + 22 + 28 + 6;
  case POP_VOL:
    return POP_PAD + CC_SLIDER_H + 6 + 22 + 9 + 28 + 6;
  }
  return 0;
}
static int pop_width(int p) {
  switch (p) {
  case POP_NET: return 300;
  case POP_CC: return CC_W;
  case POP_CAL: return 7 * CAL_CELL_W + 2 * POP_PAD + 4;
  case POP_BAT: return 250;
  case POP_VOL: return 300;
  }
  return 0;
}
static int pop_anchor(int p) {
  switch (p) {
  case POP_NET: return IT_NET;
  case POP_CC: return IT_CC;
  case POP_CAL: return IT_CLOCK;
  case POP_BAT: return IT_BAT;
  case POP_VOL: return IT_VOL;
  }
  return IT_NONE;
}
static rect_t pop_rect(void) {
  if (S.pop == POP_NONE)
    return (rect_t){0, 0, 0, 0};
  int an = pop_anchor(S.pop);
  if (an < 0 || an >= IT_COUNT)
    return (rect_t){0, 0, 0, 0};
  rect_t a = S.item_r[an];
  int w = pop_width(S.pop), h = pop_height(S.pop);
  int x = a.x + a.w - w;
  if (S.pop == POP_NET || S.pop == POP_BAT || S.pop == POP_VOL)
    x = a.x + a.w / 2 - w / 2;
  if (x + w > M.sw - 8)
    x = M.sw - w - 8;
  if (x < 8)
    x = 8;
  return (rect_t){x, MENUBAR_H + 4, w, h};
}

static void status_mark(void) {
  mark(bar_rect());
  if (S.pop != POP_NONE)
    mark(pop_rect());
}

static void pop_close(void) {
  if (S.pop == POP_NONE)
    return;
  mark(pop_rect());
  S.pop = POP_NONE;
  S.hover_row = -1;
  mark(bar_rect());
}

static void pop_open(int p) {
  int was = S.pop != POP_NONE || M.open >= 0;
  pop_close();
  S.pop = p;
  if (!was)
    fade_start();
  S.hover_row = -1;
  if (p == POP_CAL) {
    rtc_datetime_t now;
    if (local_read_datetime(&now) && now.month >= 1 && now.month <= 12) {
      S.cal_y = now.year;
      S.cal_m = now.month;
    } else if (!S.cal_y) {
      S.cal_y = 2026;
      S.cal_m = 1;
    }
  }
  if (p == POP_NET && !S.st.wifi_off)
    sysstatus_wifi_cmd("scan");
  status_mark();
}

/* --- geometría de filas/controles de cada panel (para hover y clic) --- */
typedef struct {
  rect_t r;
  int id;
} hit_t;
#define MAX_HITS 24
enum {
  H_NET_TOGGLE = 1, H_NET_ROW = 100, H_NET_SETTINGS = 2,
  H_CC_WIFI = 10, H_CC_THEME, H_CC_DND, H_CC_CONFIG, H_CC_RESTART, H_CC_OFF,
  H_CC_BRI, H_CC_VOL,
  H_CAL_PREV = 20, H_CAL_NEXT, H_CAL_TODAY, H_CAL_CLEAR,
  H_BAT_SETTINGS = 30, H_VOL_SETTINGS,
};

static int pop_hits(hit_t *h) {
  rect_t p = pop_rect();
  int n = 0, x = p.x + 6, w = p.w - 12;
  int y = p.y + POP_PAD;
  switch (S.pop) {
  case POP_NET: {
    y = p.y + POP_HEAD_TOP;
    h[n++] = (hit_t){{p.x + p.w - POP_PAD - 40, y + 3, 40, 24}, H_NET_TOGGLE};
    y += 30 + 9;
    if (S.st.eth_up)
      y += NET_ROW_H;
    if (S.st.wifi_off || S.st.wifi_state == SYS_WIFI_NONE) {
      y += NET_ROW_H;
    } else {
      y += 24;
      int rows = net_rows();
      for (int i = 0; i < rows && n < MAX_HITS - 1; i++, y += NET_ROW_H)
        h[n++] = (hit_t){{x, y, w, NET_ROW_H}, H_NET_ROW + i};
      if (!rows)
        y += NET_ROW_H;
    }
    y += 9;
    h[n++] = (hit_t){{x, y, w, NET_ROW_H - 4}, H_NET_SETTINGS};
    break;
  }
  case POP_CC: {
    int tw = (p.w - 2 * POP_PAD - 8) / 2;
    int x0 = p.x + POP_PAD, x1 = x0 + tw + 8;
    h[n++] = (hit_t){{x0, y, tw, CC_TILE_H}, H_CC_WIFI};
    h[n++] = (hit_t){{x1, y, tw, CC_TILE_H}, H_CC_THEME};
    y += CC_TILE_H + 8;
    h[n++] = (hit_t){{x0, y, tw, CC_TILE_H}, H_CC_DND};
    h[n++] = (hit_t){{x1, y, tw, CC_TILE_H}, H_CC_CONFIG};
    y += CC_TILE_H + 8 + 2 * (CC_SLIDER_H + 8);
    h[n++] = (hit_t){{x0, y, tw, 36}, H_CC_RESTART};
    h[n++] = (hit_t){{x1, y, tw, 36}, H_CC_OFF};
    {
      int sy = p.y + POP_PAD + 2 * (CC_TILE_H + 8);
      h[n++] = (hit_t){{x0, sy, p.w - 2 * POP_PAD, CC_SLIDER_H}, H_CC_BRI};
      h[n++] = (hit_t){{x0, sy + CC_SLIDER_H + 8, p.w - 2 * POP_PAD, CC_SLIDER_H}, H_CC_VOL};
    }
    break;
  }
  case POP_CAL: {
    /* Flechas centradas sobre las columnas S y D. */
    int gx = p.x + POP_PAD + 2, hy = p.y + POP_HEAD_TOP;
    h[n++] = (hit_t){{gx + 5 * CAL_CELL_W + CAL_CELL_W / 2 - 13, hy + 2, 26, 26},
                     H_CAL_PREV};
    h[n++] = (hit_t){{gx + 6 * CAL_CELL_W + CAL_CELL_W / 2 - 13, hy + 2, 26, 26},
                     H_CAL_NEXT};
    h[n++] = (hit_t){{gx, hy, 150, 30}, H_CAL_TODAY};
    if (notif_count()) {
      int ny = p.y + POP_HEAD_TOP + 34 + 22 + cal_rows() * CAL_CELL_H + 4 + 9;
      h[n++] = (hit_t){{p.x + p.w - POP_PAD - 64, ny, 64, 30}, H_CAL_CLEAR};
    }
    break;
  }
  case POP_BAT:
    y = p.y + POP_HEAD_TOP + 30 + 9 + 22;
    h[n++] = (hit_t){{x, y, w, 28}, H_BAT_SETTINGS};
    break;
  case POP_VOL:
    h[n++] = (hit_t){{p.x + POP_PAD, y, p.w - 2 * POP_PAD, CC_SLIDER_H}, H_CC_VOL};
    h[n++] = (hit_t){{x, p.y + p.h - 6 - 28, w, 28}, H_VOL_SETTINGS};
    break;
  }
  return n;
}

static int pop_hit_at(int x, int y) {
  hit_t h[MAX_HITS];
  int n = pop_hits(h);
  for (int i = 0; i < n; i++)
    if (x >= h[i].r.x && x < h[i].r.x + h[i].r.w && y >= h[i].r.y &&
        y < h[i].r.y + h[i].r.h)
      return h[i].id;
  return -1;
}

static int in_rect(rect_t r, int x, int y) {
  return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

/* Cápsula del deslizador: de r.x+pad+rad a r.x+r.w-pad-rad (ver cc_slider). */
#define CC_SL_PAD 14
#define CC_SL_RAD 10
static int slider_pct_at(rect_t r, int x) {
  int x0 = r.x + CC_SL_PAD + CC_SL_RAD, x1 = r.x + r.w - CC_SL_PAD - CC_SL_RAD;
  int v = (x - x0) * 100 / (x1 - x0);
  return v < 0 ? 0 : v > 100 ? 100 : v;
}

static rect_t slider_rect(int id) {
  hit_t h[MAX_HITS];
  int n = pop_hits(h);
  for (int i = 0; i < n; i++)
    if (h[i].id == id)
      return h[i].r;
  return (rect_t){0, 0, 0, 0};
}

static void slider_apply(int id, int x) {
  int pct = slider_pct_at(slider_rect(id), x);
  osd_level_set(id == H_CC_BRI ? OSD_BRIGHTNESS : OSD_VOLUME, pct);
  mark(pop_rect());
  mark(bar_rect()); /* el icono de volumen */
}

void menubar_mouse_drag(int x, int y) {
  (void)y;
  if (S.drag && S.pop != POP_NONE)
    slider_apply(S.drag, x);
}

void menubar_mouse_release(void) { S.drag = 0; }

int menubar_dragging(void) { return S.drag != 0; }

int menubar_shows_level(int kind) {
  return S.pop == POP_CC || (S.pop == POP_VOL && kind == OSD_VOLUME);
}

int menubar_wheel(int x, int y, int v) {
  if (aurora_kiosk())
    return 0;
  if (M.open < 0 && item_at(x, y) == IT_VOL) {
    osd_level_step(OSD_VOLUME, v);
    osd_show(OSD_VOLUME);
    status_mark();
    return 1;
  }
  if (S.pop == POP_NONE)
    return 0;
  int id = pop_hit_at(x, y);
  if (id != H_CC_BRI && id != H_CC_VOL)
    return 0;
  osd_level_step(id == H_CC_BRI ? OSD_BRIGHTNESS : OSD_VOLUME, v);
  status_mark();
  return 1;
}

/* Clic dentro del panel. Devuelve la acción para el compositor. */
static menu_action_t pop_click(int x, int y) {
  int id = pop_hit_at(x, y);
  switch (id) {
  case H_NET_TOGGLE:
  case H_CC_WIFI:
    sysstatus_set_wifi_off(!S.st.wifi_off);
    S.st.wifi_off = !S.st.wifi_off;
    status_mark();
    return MENU_ACT_NONE;
  case H_NET_SETTINGS:
  case H_CC_CONFIG:
  case H_BAT_SETTINGS:
    pop_close();
    return MENU_ACT_LAUNCH_CONFIG;
  case H_VOL_SETTINGS:
    pop_close();
    return MENU_ACT_SOUND_SETTINGS;
  case H_CC_THEME:
    pop_close();
    return MENU_ACT_THEME;
  case H_CC_DND:
    S.dnd = !S.dnd;
    status_mark();
    status_layout();
    status_mark();
    return MENU_ACT_NONE;
  case H_CC_BRI:
  case H_CC_VOL:
    /* El altavoz del extremo silencia; el resto de la tarjeta es la barra. */
    if (id == H_CC_VOL && ksnd_present() &&
        x < slider_rect(id).x + CC_SL_PAD + 2 * CC_SL_RAD &&
        y > slider_rect(id).y + CC_SLIDER_H / 2) {
      ksnd_set_mute(ksnd_get_mute() != 1);
      status_mark();
      return MENU_ACT_NONE;
    }
    S.drag = id;
    slider_apply(id, x);
    return MENU_ACT_NONE;
  case H_CC_RESTART:
    pop_close();
    return MENU_ACT_RESTART;
  case H_CC_OFF:
    pop_close();
    return MENU_ACT_SHUTDOWN;
  case H_CAL_PREV:
  case H_CAL_NEXT:
    mark(pop_rect());
    S.cal_m += id == H_CAL_NEXT ? 1 : -1;
    if (S.cal_m > 12) {
      S.cal_m = 1;
      S.cal_y++;
    } else if (S.cal_m < 1) {
      S.cal_m = 12;
      S.cal_y--;
    }
    mark(pop_rect());
    return MENU_ACT_NONE;
  case H_CAL_TODAY:
    pop_open(POP_CAL);
    return MENU_ACT_NONE;
  case H_CAL_CLEAR: {
    rect_t old = pop_rect();
    notify_history_clear();
    mark(old); /* el panel encoge: repintar lo que deja libre */
    mark(pop_rect());
    return MENU_ACT_NONE;
  }
  default:
    break;
  }
  if (id >= H_NET_ROW && id < H_NET_ROW + NET_MAX_ROWS) {
    const sys_wifi_net_t *w = &S.st.nets[id - H_NET_ROW];
    int k = 0;
    for (; w->ssid[k] && k < 32; k++)
      S.ssid_pending[k] = w->ssid[k];
    S.ssid_pending[k] = '\0';
    int same = S.st.wifi_state == SYS_WIFI_CONNECTED;
    for (int j = 0; same && j < 33; j++) {
      if (S.st.wifi_ssid[j] != w->ssid[j])
        same = 0;
      if (!w->ssid[j])
        break;
    }
    if (same)
      return MENU_ACT_NONE;
    pop_close();
    if (w->secure)
      return MENU_ACT_WIFI_PASSWORD; /* Configuración > Wi-Fi con la clave */
    char cmd[64] = "connect\t";
    int o = 8;
    for (int j = 0; w->ssid[j] && o < 60; j++)
      cmd[o++] = w->ssid[j];
    cmd[o++] = '\t';
    cmd[o] = '\0';
    sysstatus_wifi_cmd(cmd);
  }
  return MENU_ACT_NONE;
}

/* ---------------- Render de la zona de estado ---------------- */
static void text_at(uint32_t *d, int st, rect_t c, int x, int top, int h,
                    const char *s, uint32_t col, font_id_t f) {
  gfx_draw_string(d, st, c, x, gfx_text_center_y(f, top, h), s, col, f);
}

static int cap_height(font_id_t f) {
  const font_aa_t *fa = font_manager_get(f);
  return fa ? font_aa_cap_height(fa) : 9;
}
/* Texto con la parte alta de las mayúsculas exactamente en `cap_top`. */
static void text_cap(uint32_t *d, int st, rect_t c, int x, int cap_top,
                     const char *s, uint32_t col, font_id_t f) {
  int ch = cap_height(f);
  text_at(d, st, c, x, cap_top, ch, s, col, f);
}
/* Copia `s` en `out` recortándola con "..." para que quepa en `maxw`. */
static const char *fit_text(const char *s, int maxw, font_id_t f, char *out,
                            int cap) {
  if (gfx_text_width(s, f) <= maxw)
    return s;
  int n = 0;
  while (s[n] && n < cap - 4)
    n++;
  while (n > 0) {
    int k = 0;
    for (; k < n; k++)
      out[k] = s[k];
    /* no cortar en mitad de un carácter UTF-8 */
    while (k > 0 && ((unsigned char)out[k - 1] & 0xC0) == 0x80)
      k--;
    if (k > 0 && ((unsigned char)out[k - 1] & 0xC0) == 0xC0)
      k--;
    out[k] = '.', out[k + 1] = '.', out[k + 2] = '.', out[k + 3] = 0;
    if (gfx_text_width(out, f) <= maxw)
      return out;
    n = k - 1;
  }
  out[0] = 0;
  return out;
}

static int net_icon_bars(void) {
  if (S.st.wifi_state != SYS_WIFI_CONNECTED)
    return 0;
  return sysstatus_bars(S.st.wifi_signal);
}

static void status_render(uint32_t *d, int st, rect_t c) {
  uint32_t col = ic_color();
  for (int i = 0; i < IT_COUNT; i++) {
    rect_t r = S.item_r[i];
    if (r.w <= 0)
      continue;
    int active = (S.pop != POP_NONE && pop_anchor(S.pop) == i) ||
                 (S.hover_item == i && M.open < 0);
    if (active)
      gfx_fill_rounded_rect(d, st, c, r, 7,
                            S.pop != POP_NONE && pop_anchor(S.pop) == i
                                ? AURORA_MENUBAR_PILL
                                : with_alpha(AURORA_MENUBAR_PILL,
                                             (AURORA_MENUBAR_PILL >> 24) * 2 / 3));
    int ix = r.x + (r.w - BAR_IC) / 2, iy = (MENUBAR_H - BAR_IC) / 2;
    switch (i) {
    case IT_CLOCK: {
      char buf[48];
      join_datetime(buf, sizeof(buf));
      const char *t = taskbar_clock_time_str();
      int tw = t ? gfx_text_width(t, FONT_ID_BAR) : 0;
      size_t n = strlen(buf), tn = t ? strlen(t) : 0;
      if (tn < n)
        buf[n - tn] = '\0'; /* fecha aparte, en tono secundario */
      else
        buf[0] = '\0';
      text_at(d, st, c, r.x + 8, 0, MENUBAR_H, buf, AURORA_TEXT_SECONDARY,
              FONT_ID_BAR);
      if (t)
        text_at(d, st, c, r.x + r.w - 8 - tw, 0, MENUBAR_H, t, AURORA_TEXT_PRIMARY,
                FONT_ID_BAR);
      break;
    }
    case IT_CC:
      icon_cc(d, st, c, ix, iy, BAR_K, col);
      break;
    case IT_DND:
      icon_moon(d, st, c, ix + BAR_IC / 2.0f, iy + BAR_IC / 2.0f, 7.0f, col);
      break;
    case IT_NET:
      if (S.st.wifi_state == SYS_WIFI_NONE || S.st.wifi_off) {
        if (S.st.eth_up)
          icon_ethernet(d, st, c, ix, iy, BAR_K, col);
        else if (S.st.wifi_off)
          icon_wifi(d, st, c, ix, iy, BAR_K, 0, with_alpha(col, 0x90));
        else
          icon_ethernet(d, st, c, ix, iy, BAR_K, with_alpha(col, 0x60));
      } else if (S.st.wifi_state == SYS_WIFI_CONNECTED) {
        icon_wifi(d, st, c, ix, iy, BAR_K, net_icon_bars(), col);
      } else if (S.st.eth_up) {
        icon_ethernet(d, st, c, ix, iy, BAR_K, col);
      } else {
        icon_wifi(d, st, c, ix, iy, BAR_K, 0, col);
      }
      break;
    case IT_BAT: {
      char p[12];
      int v = S.st.bat_percent;
      int bx = r.x + BAT_PAD;
      if (g_uip_bar & UIP_BAR_BATPCT) {
        int tw = bat_text(p);
        text_at(d, st, c, r.x + BAT_PAD, 0, MENUBAR_H, p, AURORA_TEXT_PRIMARY,
                FONT_ID_BAR);
        bx += tw + BAT_TXT_GAP;
      }
      icon_battery(d, st, c, bx, iy, v, S.st.bat_charging, col);
      break;
    }
    case IT_VOL:
      menubar_draw_speaker(d, st, c, ix, iy, BAR_K, ksnd_get_volume(),
                           ksnd_get_mute() == 1, col);
      break;
    case IT_CPU:
      text_at(d, st, c, r.x + 8, 0, MENUBAR_H, g_cpu_txt, AURORA_TEXT_PRIMARY,
              FONT_ID_BAR);
      break;
    case IT_RAM:
      text_at(d, st, c, r.x + 8, 0, MENUBAR_H, g_ram_txt, AURORA_TEXT_PRIMARY,
              FONT_ID_BAR);
      break;
    }
  }
}

static uint32_t sep_color(void) {
  return g_theme->light ? 0x1E000000 : 0x26FFFFFF;
}
static uint32_t hover_color(void) {
  return g_theme->light ? 0x12000000 : 0x16FFFFFF;
}

static void draw_switch(uint32_t *d, int st, rect_t c, int x, int y, int on) {
  gfx_draw_capsule(d, st, c, x + 10.0f, y + 11.0f, x + 26.0f, y + 11.0f, 10.0f,
                   on ? AURORA_ACCENT : (g_theme->light ? 0x30000000 : 0x40FFFFFF));
  gfx_fill_circle(d, st, c, on ? x + 26.0f : x + 10.0f, y + 11.0f, 8.5f,
                  0xFFFFFFFF);
}

/* Círculo con glifo (botones del centro de control y del panel de red). */
static void round_badge(uint32_t *d, int st, rect_t c, float cx, float cy,
                        int on) {
  gfx_fill_circle(d, st, c, cx, cy, 14.0f, on ? AURORA_ACCENT
                                              : (g_theme->light ? 0x22000000
                                                                : 0x30FFFFFF));
}
static uint32_t badge_glyph(int on) {
  return on ? AURORA_ACCENT_TEXT : ic_color();
}

static void render_net(uint32_t *d, int st, rect_t c, rect_t p) {
  int x = p.x + POP_PAD, y = p.y + POP_HEAD_TOP;
  text_at(d, st, c, x + 4, y, 30, S.st.wifi_state == SYS_WIFI_NONE ? "Red" : "Wi-Fi",
          AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR_BOLD);
  if (S.st.wifi_state != SYS_WIFI_NONE)
    draw_switch(d, st, c, p.x + p.w - POP_PAD - 40, y + 4, !S.st.wifi_off);
  y += 30;
  gfx_blend_rect(d, st, c, (rect_t){x, y + 4, p.w - 2 * POP_PAD, 1}, sep_color());
  y += 9;
  if (S.st.eth_up) {
    round_badge(d, st, c, x + 16.0f, y + NET_ROW_H / 2.0f, 1);
    icon_ethernet(d, st, c, x + 8, y + NET_ROW_H / 2 - 8, 1.0f, AURORA_ACCENT_TEXT);
    text_at(d, st, c, x + 40, y, NET_ROW_H, "Ethernet", AURORA_TEXT_PRIMARY,
            FONT_ID_MENUBAR);
    int tw = gfx_text_width("Conectado", FONT_ID_MENUBAR);
    text_at(d, st, c, p.x + p.w - POP_PAD - tw - 4, y, NET_ROW_H, "Conectado",
            AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
    y += NET_ROW_H;
  }
  if (S.st.wifi_state == SYS_WIFI_NONE) {
    text_at(d, st, c, x + 4, y, NET_ROW_H, "No hay ninguna tarjeta Wi-Fi",
            AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
    y += NET_ROW_H;
  } else if (S.st.wifi_off) {
    text_at(d, st, c, x + 4, y, NET_ROW_H, "Wi-Fi desactivado",
            AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
    y += NET_ROW_H;
  } else {
    const char *sub = S.st.wifi_state == SYS_WIFI_SCANNING     ? "Buscando redes..."
                      : S.st.wifi_state == SYS_WIFI_CONNECTING ? "Conectando..."
                      : S.st.wifi_state == SYS_WIFI_FAILED     ? "No se pudo conectar"
                                                               : "Redes";
    text_at(d, st, c, x + 4, y, 24, sub, AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
    y += 24;
    int rows = net_rows();
    for (int i = 0; i < rows; i++, y += NET_ROW_H) {
      const sys_wifi_net_t *w = &S.st.nets[i];
      int conn = S.st.wifi_state == SYS_WIFI_CONNECTED;
      for (int j = 0; conn && j < 33; j++) {
        if (S.st.wifi_ssid[j] != w->ssid[j])
          conn = 0;
        if (!w->ssid[j])
          break;
      }
      rect_t rr = {p.x + 6, y, p.w - 12, NET_ROW_H};
      if (S.hover_row == H_NET_ROW + i)
        gfx_fill_rounded_rect(d, st, c, rr, 8, hover_color());
      round_badge(d, st, c, x + 16.0f, y + NET_ROW_H / 2.0f, conn);
      icon_wifi(d, st, c, x + 8, y + NET_ROW_H / 2 - 9, 1.0f, sysstatus_bars(w->signal),
                badge_glyph(conn));
      char name[34];
      int k = 0;
      for (; w->ssid[k] && k < 33; k++)
        name[k] = w->ssid[k];
      name[k] = 0;
      text_at(d, st, c, x + 40, y, NET_ROW_H, name, AURORA_TEXT_PRIMARY,
              conn ? FONT_ID_MENUBAR_BOLD : FONT_ID_MENUBAR);
      if (w->secure)
        icon_lock(d, st, c, p.x + p.w - POP_PAD - 13, y + NET_ROW_H / 2 - 7,
                  with_alpha(ic_color(), 0x99));
    }
    if (!rows) {
      text_at(d, st, c, x + 4, y, NET_ROW_H, "No se ve ninguna red",
              AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
      y += NET_ROW_H;
    }
  }
  gfx_blend_rect(d, st, c, (rect_t){x, y + 4, p.w - 2 * POP_PAD, 1}, sep_color());
  y += 9;
  rect_t sr = {p.x + 6, y, p.w - 12, NET_ROW_H - 4};
  if (S.hover_row == H_NET_SETTINGS)
    gfx_fill_rounded_rect(d, st, c, sr, 8, hover_color());
  text_at(d, st, c, x + 4, y, NET_ROW_H - 4, "Ajustes de red...",
          AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR);
}

static uint32_t card_color(void) {
  return g_theme->light ? 0x3CFFFFFF : 0x14FFFFFF;
}

/* Baldosa: círculo de 28 px a 14 px del borde y bloque de texto (una o dos
 * líneas) centrado en vertical por la altura real de las letras. */
static void cc_tile(uint32_t *d, int st, rect_t c, rect_t r, int on, int hover,
                    int glyph, const char *title, const char *sub) {
  gfx_fill_rounded_rect(d, st, c, r, 12, card_color());
  if (hover)
    gfx_fill_rounded_rect(d, st, c, r, 12, hover_color());
  float bx = r.x + 28.0f, by = r.y + r.h / 2.0f;
  round_badge(d, st, c, bx, by, on);
  uint32_t g = badge_glyph(on);
  switch (glyph) {
  case 0: icon_wifi(d, st, c, (int)bx - 8, (int)by - 9, 1.0f, on ? 3 : 0, g); break;
  case 1: icon_contrast(d, st, c, bx, by, 6.5f, g); break;
  case 2: icon_moon(d, st, c, bx, by, 6.5f, g); break;
  case 3: icon_gear(d, st, c, bx, by, 8.0f, g); break;
  }
  int tx = r.x + 52, maxw = r.x + r.w - 12 - tx;
  char b1[48], b2[48];
  int c1 = cap_height(FONT_ID_MENUBAR_BOLD), c2 = cap_height(FONT_ID_MENUBAR);
  const char *t = fit_text(title, maxw, FONT_ID_MENUBAR_BOLD, b1, sizeof(b1));
  if (!sub) {
    text_cap(d, st, c, tx, r.y + (r.h - c1) / 2, t, AURORA_TEXT_PRIMARY,
             FONT_ID_MENUBAR_BOLD);
    return;
  }
  const int gap = 7; /* de la base del título a la parte alta del subtítulo */
  int top = r.y + (r.h - (c1 + gap + c2)) / 2;
  text_cap(d, st, c, tx, top, t, AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR_BOLD);
  text_cap(d, st, c, tx, top + c1 + gap,
           fit_text(sub, maxw, FONT_ID_MENUBAR, b2, sizeof(b2)),
           AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
}

/* Tarjeta con título y barra: mismo margen (14 px) arriba, abajo y a los
 * lados, medido sobre la letra y sobre la cápsula. */
static void cc_slider(uint32_t *d, int st, rect_t c, rect_t r, const char *title,
                      const char *note, int icon, int pct, int muted, int hover) {
  gfx_fill_rounded_rect(d, st, c, r, 12, card_color());
  if (hover)
    gfx_fill_rounded_rect(d, st, c, r, 12, hover_color());
  const int pad = CC_SL_PAD;
  text_cap(d, st, c, r.x + pad, r.y + pad, title, AURORA_TEXT_PRIMARY,
           FONT_ID_MENUBAR_BOLD);
  const float rad = (float)CC_SL_RAD;
  float ty = r.y + r.h - pad - rad;
  float tx0 = r.x + pad + rad, tx1 = r.x + r.w - pad - rad;
  gfx_draw_capsule(d, st, c, tx0, ty, tx1, ty, rad,
                   g_theme->light ? 0x14000000 : 0x1AFFFFFF);
  int active = pct >= 0;
  if (active) { /* valor a la derecha del título */
    char v[16];
    if (muted)
      snprintf(v, sizeof(v), "Silencio");
    else
      snprintf(v, sizeof(v), "%d %%", pct);
    text_cap(d, st, c, r.x + r.w - pad - gfx_text_width(v, FONT_ID_MENUBAR),
             r.y + pad, v, AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
  }
  if (active) { /* relleno hasta el valor: la cápsula incluye el icono */
    float xk = tx0 + (tx1 - tx0) * (float)pct / 100.0f;
    gfx_draw_capsule(d, st, c, tx0, ty, xk, ty, rad,
                     muted ? with_alpha(ic_color(), 0x50) : uip_level_color());
  }
  uint32_t ig = muted ? ic_color() : active ? AURORA_ACCENT_TEXT : with_alpha(ic_color(), 0x70);
  if (icon == 0) { /* sol */
    gfx_fill_circle(d, st, c, tx0, ty, 3.2f, ig);
    if (active) { /* rayos */
      static const float ox[8] = {5.4f, 3.8f, 0, -3.8f, -5.4f, -3.8f, 0, 3.8f};
      static const float oy[8] = {0, 3.8f, 5.4f, 3.8f, 0, -3.8f, -5.4f, -3.8f};
      for (int k = 0; k < 8; k++)
        gfx_fill_circle(d, st, c, tx0 + ox[k], ty + oy[k], 0.9f, ig);
    }
  } else {
    menubar_draw_speaker(d, st, c, (int)tx0 - 8, (int)ty - 8, 1.0f, pct, muted, ig);
  }
  if (!active) {
    int ch = cap_height(FONT_ID_MENUBAR);
    int nw = gfx_text_width(note, FONT_ID_MENUBAR);
    text_cap(d, st, c, r.x + (r.w - nw) / 2, (int)(ty - ch / 2.0f + 0.5f), note,
             AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
  }
}

static void cc_button(uint32_t *d, int st, rect_t c, rect_t r, int hover,
                      int which, const char *label) {
  gfx_fill_rounded_rect(d, st, c, r, 12, card_color());
  if (hover)
    gfx_fill_rounded_rect(d, st, c, r, 12, hover_color());
  int lw = gfx_text_width(label, FONT_ID_MENUBAR);
  int x = r.x + (r.w - lw - 24) / 2;
  float cy = r.y + r.h / 2.0f;
  if (which == 0)
    icon_restart(d, st, c, x + 7.0f, cy, 5.5f, ic_color());
  else
    icon_power(d, st, c, x + 7.0f, cy + 0.5f, 5.5f, ic_color());
  text_at(d, st, c, x + 24, r.y, r.h, label, AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR);
}

static void render_cc(uint32_t *d, int st, rect_t c, rect_t p) {
  hit_t h[MAX_HITS];
  int n = pop_hits(h);
  (void)n;
  const char *wsub = S.st.wifi_state == SYS_WIFI_NONE ? "Sin tarjeta"
                     : S.st.wifi_off                  ? "Desactivado"
                     : S.st.wifi_state == SYS_WIFI_CONNECTED
                         ? S.st.wifi_ssid
                         : "Sin conexión";
  int won = S.st.wifi_state == SYS_WIFI_CONNECTED && !S.st.wifi_off;
  cc_tile(d, st, c, h[0].r, won, S.hover_row == H_CC_WIFI, 0, "Wi-Fi", wsub);
  cc_tile(d, st, c, h[1].r, !g_theme->light, S.hover_row == H_CC_THEME, 1,
          "Modo oscuro", g_theme->light ? "Desactivado" : "Activado");
  cc_tile(d, st, c, h[2].r, S.dnd, S.hover_row == H_CC_DND, 2, "No molestar",
          S.dnd ? "Activado" : "Desactivado");
  cc_tile(d, st, c, h[3].r, 0, S.hover_row == H_CC_CONFIG, 3, "Configuración",
          NULL);
  int y = h[2].r.y + CC_TILE_H + 8;
  rect_t sr = {p.x + POP_PAD, y, p.w - 2 * POP_PAD, CC_SLIDER_H};
  cc_slider(d, st, c, sr, "Pantalla", "Sin control de brillo", 0,
            kbl_present() ? kbl_get_percent() : -1, 0, S.hover_row == H_CC_BRI);
  sr.y += CC_SLIDER_H + 8;
  cc_slider(d, st, c, sr, "Sonido", "Sin dispositivo de sonido", 1,
            ksnd_present() ? ksnd_get_volume() : -1, ksnd_get_mute() == 1,
            S.hover_row == H_CC_VOL);
  cc_button(d, st, c, h[4].r, S.hover_row == H_CC_RESTART, 0, "Reiniciar");
  cc_button(d, st, c, h[5].r, S.hover_row == H_CC_OFF, 1, "Apagar");
}

static void render_cal(uint32_t *d, int st, rect_t c, rect_t p) {
  static const char *const k_mon[] = {"enero", "febrero", "marzo", "abril",
                                      "mayo", "junio", "julio", "agosto",
                                      "septiembre", "octubre", "noviembre",
                                      "diciembre"};
  int x = p.x + POP_PAD + 2, y = p.y + POP_HEAD_TOP;
  char title[40];
  int k = 0;
  for (const char *s = k_mon[S.cal_m - 1]; *s && k < 20; s++)
    title[k++] = *s;
  title[k++] = ' ';
  int yv = S.cal_y;
  char yy[6];
  int yn = 0;
  do {
    yy[yn++] = (char)('0' + yv % 10);
    yv /= 10;
  } while (yv && yn < 5);
  while (yn)
    title[k++] = yy[--yn];
  title[k] = 0;
  if (title[0] >= 'a' && title[0] <= 'z')
    title[0] = (char)(title[0] - 32);
  /* El título empieza donde la letra de la primera columna (L). */
  int lw = gfx_text_width("L", FONT_ID_MENUBAR);
  text_at(d, st, c, x + (CAL_CELL_W - lw) / 2, y, 30, title, AURORA_TEXT_PRIMARY,
          FONT_ID_MENUBAR_BOLD);
  /* flechas, centradas sobre las columnas S y D */
  uint32_t ac = ic_color();
  float ax = x + 5 * CAL_CELL_W + CAL_CELL_W / 2.0f, ay = y + 15.0f;
  if (S.hover_row == H_CAL_PREV)
    gfx_fill_circle(d, st, c, ax, ay, 12.0f, hover_color());
  gfx_draw_capsule(d, st, c, ax + 2.0f, ay - 5.0f, ax - 3.0f, ay, 1.0f, ac);
  gfx_draw_capsule(d, st, c, ax - 3.0f, ay, ax + 2.0f, ay + 5.0f, 1.0f, ac);
  ax += CAL_CELL_W;
  if (S.hover_row == H_CAL_NEXT)
    gfx_fill_circle(d, st, c, ax, ay, 12.0f, hover_color());
  gfx_draw_capsule(d, st, c, ax - 2.0f, ay - 5.0f, ax + 3.0f, ay, 1.0f, ac);
  gfx_draw_capsule(d, st, c, ax + 3.0f, ay, ax - 2.0f, ay + 5.0f, 1.0f, ac);
  y += 34;
  static const char *const k_wd[] = {"L", "M", "X", "J", "V", "S", "D"};
  for (int i = 0; i < 7; i++) {
    int tw = gfx_text_width(k_wd[i], FONT_ID_MENUBAR);
    text_at(d, st, c, x + i * CAL_CELL_W + (CAL_CELL_W - tw) / 2, y, 20, k_wd[i],
            AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
  }
  y += 22;
  rtc_datetime_t now;
  int td = 0;
  if (local_read_datetime(&now) && now.year == S.cal_y && now.month == S.cal_m)
    td = now.day;
  int first = weekday_mon0(S.cal_y, S.cal_m, 1);
  int nd = days_in_month(S.cal_y, S.cal_m);
  for (int day = 1; day <= nd; day++) {
    int cell = first + day - 1;
    int cx = x + (cell % 7) * CAL_CELL_W, cy = y + (cell / 7) * CAL_CELL_H;
    char s[3];
    int k2 = 0;
    if (day >= 10)
      s[k2++] = (char)('0' + day / 10);
    s[k2++] = (char)('0' + day % 10);
    s[k2] = 0;
    uint32_t col = (cell % 7) >= 5 ? AURORA_TEXT_SECONDARY : AURORA_TEXT_PRIMARY;
    if (day == td) {
      gfx_fill_circle(d, st, c, cx + CAL_CELL_W / 2.0f, cy + CAL_CELL_H / 2.0f,
                      12.5f, AURORA_ACCENT);
      col = AURORA_ACCENT_TEXT;
    }
    int tw = gfx_text_width(s, day == td ? FONT_ID_MENUBAR_BOLD : FONT_ID_MENUBAR);
    text_at(d, st, c, cx + (CAL_CELL_W - tw) / 2, cy, CAL_CELL_H, s, col,
            day == td ? FONT_ID_MENUBAR_BOLD : FONT_ID_MENUBAR);
  }

  /* ---- Notificaciones recientes ---- */
  y += cal_rows() * CAL_CELL_H + 4;
  gfx_blend_rect(d, st, c, (rect_t){p.x + POP_PAD, y + 4, p.w - 2 * POP_PAD, 1},
                 sep_color());
  y += 9;
  notify_hist_t h[NOTIF_SHOW];
  int n = notify_history(h, NOTIF_SHOW);
  int lx = p.x + POP_PAD + 4, rx = p.x + p.w - POP_PAD - 4;
  text_at(d, st, c, lx, y, 30, "Notificaciones", AURORA_TEXT_PRIMARY,
          FONT_ID_MENUBAR_BOLD);
  if (n) {
    const char *cl = "Borrar";
    int cw = gfx_text_width(cl, FONT_ID_MENUBAR);
    text_at(d, st, c, rx - cw, y, 30, cl,
            S.hover_row == H_CAL_CLEAR ? AURORA_TEXT_PRIMARY : AURORA_TEXT_SECONDARY,
            FONT_ID_MENUBAR);
  }
  y += 30;
  if (!n) {
    text_at(d, st, c, lx, y, 24, "No hay notificaciones", AURORA_TEXT_TERTIARY,
            FONT_ID_MENUBAR);
    return;
  }
  for (int i = 0; i < n; i++, y += NOTIF_ROW_H) {
    char tm[8] = "";
    if (h[i].hour >= 0) {
      tm[0] = (char)('0' + h[i].hour / 10);
      tm[1] = (char)('0' + h[i].hour % 10);
      tm[2] = ':';
      tm[3] = (char)('0' + h[i].min / 10);
      tm[4] = (char)('0' + h[i].min % 10);
      tm[5] = 0;
    }
    int tw = gfx_text_width(tm, FONT_ID_MENUBAR);
    char buf[140];
    /* Línea 1: título (la app si no hay título) y la hora. */
    const char *t1 = h[i].title[0] ? h[i].title : h[i].app;
    text_at(d, st, c, lx, y + 2, 20,
            fit_text(t1, rx - lx - tw - 10, FONT_ID_MENUBAR_BOLD, buf, sizeof(buf)),
            AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR_BOLD);
    text_at(d, st, c, rx - tw, y + 2, 20, tm, AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
    /* Línea 2: app · cuerpo. */
    char l2[180];
    int k = 0;
    for (const char *q = h[i].app; *q && k < 60; q++)
      l2[k++] = *q;
    if (h[i].body[0]) {
      const char *dot = " - ";
      for (const char *q = dot; *q; q++)
        l2[k++] = *q;
      for (const char *q = h[i].body; *q && k < (int)sizeof(l2) - 1; q++)
        l2[k++] = *q;
    }
    l2[k] = 0;
    text_at(d, st, c, lx, y + 21, 20,
            fit_text(l2, rx - lx, FONT_ID_MENUBAR, buf, sizeof(buf)),
            AURORA_TEXT_SECONDARY, FONT_ID_MENUBAR);
  }
}

static void render_bat(uint32_t *d, int st, rect_t c, rect_t p) {
  int x = p.x + POP_PAD, y = p.y + POP_HEAD_TOP;
  text_at(d, st, c, x + 4, y, 30, "Batería", AURORA_TEXT_PRIMARY,
          FONT_ID_MENUBAR_BOLD);
  char pc[8];
  int v = S.st.bat_percent, k = 0;
  if (v >= 100)
    pc[k++] = '1', pc[k++] = '0', pc[k++] = '0';
  else {
    if (v >= 10)
      pc[k++] = (char)('0' + v / 10);
    pc[k++] = (char)('0' + v % 10);
  }
  pc[k++] = ' ', pc[k++] = '%', pc[k] = 0;
  int tw = gfx_text_width(pc, FONT_ID_MENUBAR_BOLD);
  text_at(d, st, c, p.x + p.w - POP_PAD - tw - 4, y, 30, pc,
          AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR_BOLD);
  y += 30;
  gfx_blend_rect(d, st, c, (rect_t){x, y + 4, p.w - 2 * POP_PAD, 1}, sep_color());
  y += 9;
  text_at(d, st, c, x + 4, y, 20,
          S.st.bat_charging ? "Cargando" : "Con batería",
          AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
  y += 22;
  rect_t sr = {p.x + 6, y, p.w - 12, 28};
  if (S.hover_row == H_BAT_SETTINGS)
    gfx_fill_rounded_rect(d, st, c, sr, 8, hover_color());
  text_at(d, st, c, x + 4, y, 28, "Ajustes de energía...", AURORA_TEXT_PRIMARY,
          FONT_ID_MENUBAR);
}

/* Volumen: la misma barra que el centro de control, el dispositivo y ajustes. */
static void render_vol(uint32_t *d, int st, rect_t c, rect_t p) {
  int x = p.x + POP_PAD, y = p.y + POP_PAD, w = p.w - 2 * POP_PAD;
  char b[48];
  cc_slider(d, st, c, (rect_t){x, y, w, CC_SLIDER_H}, "Sonido",
            "Sin dispositivo de sonido", 1,
            ksnd_present() ? ksnd_get_volume() : -1, ksnd_get_mute() == 1,
            S.hover_row == H_CC_VOL);
  y += CC_SLIDER_H + 6;
  int lw = gfx_text_width("Salida", FONT_ID_MENUBAR);
  text_at(d, st, c, x + 4, y, 22, "Salida", AURORA_TEXT_TERTIARY, FONT_ID_MENUBAR);
  const char *dev = fit_text(ksnd_name(), w - lw - 24, FONT_ID_MENUBAR, b, sizeof(b));
  text_at(d, st, c, x + w - 4 - gfx_text_width(dev, FONT_ID_MENUBAR), y, 22, dev,
          AURORA_TEXT_PRIMARY, FONT_ID_MENUBAR);
  y += 22;
  gfx_blend_rect(d, st, c, (rect_t){x, y + 4, w, 1}, sep_color());
  y += 9;
  rect_t sr = {p.x + 6, y, p.w - 12, 28};
  if (S.hover_row == H_VOL_SETTINGS)
    gfx_fill_rounded_rect(d, st, c, sr, 8, hover_color());
  text_at(d, st, c, x + 4, y, 28, "Ajustes de sonido...", AURORA_TEXT_PRIMARY,
          FONT_ID_MENUBAR);
}

static void pop_render(uint32_t *d, int st, rect_t c) {
  if (S.pop == POP_NONE)
    return;
  rect_t p = pop_rect();
  if (!rect_intersects(c, p))
    return;
  gfx_glass_panel(d, st, c, p, 16, AURORA_MENU_TINT, AURORA_GLASS_BLUR,
                  AURORA_GLASS_SAT,
                  ((size_t)p.w * p.h <= M.scratch_px) ? M.scratch : NULL,
                  M.scratch_px);
  switch (S.pop) {
  case POP_NET: render_net(d, st, c, p); break;
  case POP_CC: render_cc(d, st, c, p); break;
  case POP_CAL: render_cal(d, st, c, p); break;
  case POP_BAT: render_bat(d, st, c, p); break;
  case POP_VOL: render_vol(d, st, c, p); break;
  }
}

/* ---------------- Disposición de los títulos ---------------- */
static const char *menu_title(int m) {
  if (m == 1)
    return M.app[0] ? M.app : "Aurora";
  return k_menus[m].title;
}

static font_id_t menu_font(int m) {
  return m == 1 ? FONT_ID_BAR_BOLD : FONT_ID_BAR;
}

/* x y ancho del texto de cada título. El orbe es el 0. */
static void layout(int *tx, int *tw) {
  tx[0] = ORB_X;
  tw[0] = ORB_D;
  int x = ORB_X + ORB_D + TITLE_GAP;
  for (int m = 1; m < NMENUS; m++) {
    tx[m] = x;
    tw[m] = gfx_text_width(menu_title(m), menu_font(m));
    x += tw[m] + TITLE_GAP;
  }
}

static int title_at(int x, int y) {
  if (y < 0 || y >= MENUBAR_H)
    return -1;
  int tx[NMENUS], tw[NMENUS];
  layout(tx, tw);
  for (int m = 0; m < NMENUS; m++)
    if (x >= tx[m] - PILL_PAD && x < tx[m] + tw[m] + PILL_PAD)
      return m;
  return -1;
}

/* ---------------- Menú desplegable ---------------- */
static int has_focus(void) {
  return M.prov && M.prov->has_focused && M.prov->has_focused();
}

/* ¿Se puede usar la fila? Los bits MENU_CAP_* los declara la app con foco. */
static int item_enabled(const item_t *it) {
  if (!it->need)
    return 1;
  if (!has_focus())
    return 0;
  if (it->need == NEED_FOCUS)
    return 1;
  uint32_t caps = M.prov && M.prov->focused_caps ? M.prov->focused_caps() : 0;
  return (caps & it->need) != 0;
}

static int menu_height(int m) {
  int h = MENU_PAD * 2;
  for (int i = 0; i < k_menus[m].n; i++)
    h += k_menus[m].items[i].label ? ITEM_H : SEP_H;
  if (k_menus[m].dynamic && M.dyn_n > 0)
    h += SEP_H + M.dyn_n * ITEM_H;
  return h;
}

static int menu_width(int m) {
  int w = MENU_MIN_W;
  for (int i = 0; i < k_menus[m].n; i++)
    if (k_menus[m].items[i].label)
      w = imax(w, gfx_text_width(k_menus[m].items[i].label,
                                 FONT_ID_MENUBAR) + 44 +
                      (k_menus[m].items[i].keys
                           ? gfx_text_width(k_menus[m].items[i].keys,
                                            FONT_ID_MENUBAR) + 28
                           : 0));
  if (k_menus[m].dynamic)
    for (int i = 0; i < M.dyn_n; i++)
      w = imax(w, gfx_text_width(M.dyn_title[i], FONT_ID_MENUBAR) + 52);
  return w;
}

static rect_t menu_rect(int m) {
  int tx[NMENUS], tw[NMENUS];
  layout(tx, tw);
  int x = tx[m] - PILL_PAD - 4;
  int w = menu_width(m);
  if (x + w > M.sw - 8)
    x = M.sw - w - 8;
  if (x < 6)
    x = 6;
  return (rect_t){x, MENUBAR_H + 2, w, menu_height(m)};
}

/* Fila (índice lógico) bajo y; -1 si es separador o fuera. Las filas fijas van
 * primero; después, separador + ventanas (índice = n + 1 + i). */
static int row_at(int m, int x, int y) {
  rect_t mr = menu_rect(m);
  if (x < mr.x || x >= mr.x + mr.w || y < mr.y + MENU_PAD ||
      y >= mr.y + mr.h - MENU_PAD)
    return -1;
  int cy = mr.y + MENU_PAD, row = 0;
  for (int i = 0; i < k_menus[m].n; i++, row++) {
    int h = k_menus[m].items[i].label ? ITEM_H : SEP_H;
    if (y >= cy && y < cy + h)
      return k_menus[m].items[i].label ? row : -1;
    cy += h;
  }
  if (k_menus[m].dynamic && M.dyn_n > 0) {
    cy += SEP_H;
    row++; /* el separador ocupa un índice lógico */
    for (int i = 0; i < M.dyn_n; i++, row++) {
      if (y >= cy && y < cy + ITEM_H)
        return row;
      cy += ITEM_H;
    }
  }
  return -1;
}

static void snapshot_windows(void) {
  M.dyn_n = 0;
  if (!M.prov || !M.prov->window_count)
    return;
  int n = M.prov->window_count();
  if (n > MAX_DYN)
    n = MAX_DYN;
  for (int i = 0; i < n; i++) {
    const char *t = M.prov->window_title(i);
    int k = 0;
    while (t && t[k] && k < 39) {
      M.dyn_title[i][k] = t[k];
      k++;
    }
    M.dyn_title[i][k] = '\0';
    M.dyn_focus[i] = M.prov->window_is_focused(i);
  }
  M.dyn_n = n;
}

static void open_menu(int m) {
  /* Al pasar de un menú a otro con uno ya abierto no hay fundido (como en
   * macOS); solo al abrir el primero. */
  if (M.open < 0 && S.pop == POP_NONE)
    fade_start();
  pop_close();
  if (M.open >= 0)
    mark(menu_rect(M.open));
  M.open = m;
  M.hover = -1;
  if (k_menus[m].dynamic)
    snapshot_windows();
  else
    M.dyn_n = 0;
  mark(bar_rect());
  mark(menu_rect(m));
}

/* ---------------- API ---------------- */
int menubar_dnd(void) { return S.dnd; }

void menubar_init(int screen_w, int screen_h) {
  M.sw = screen_w;
  M.sh = screen_h;
  M.open = -1;
  M.hover = -1;
  M.app[0] = '\0';
  size_t bar_px = (size_t)screen_w * MENUBAR_H;
  M.scratch_px = bar_px > (size_t)(440 * 560) ? bar_px : (size_t)(440 * 560);
  M.scratch = (uint32_t *)kmalloc(M.scratch_px * sizeof(uint32_t));
  if (!M.scratch)
    M.scratch_px = 0; /* sin desenfoque: solo tinte */
  mark(bar_rect());
}

void menubar_set_provider(const menubar_provider_t *p) { M.prov = p; }

void menubar_set_app_name(const char *name) {
  char tmp[64];
  int i = 0;
  while (name && name[i] && i < 63) {
    tmp[i] = name[i];
    i++;
  }
  tmp[i] = '\0';
  int same = 1;
  for (int k = 0; k < 64; k++) {
    if (tmp[k] != M.app[k]) {
      same = 0;
      break;
    }
    if (!tmp[k])
      break;
  }
  if (same)
    return;
  for (int k = 0; k < 64; k++) {
    M.app[k] = tmp[k];
    if (!tmp[k])
      break;
  }
  mark(bar_rect());
  if (M.open >= 0)
    menubar_close(); /* el layout cambió bajo el menú abierto */
}

void menubar_clock_changed(void) {
  uint32_t g = sysstatus_generation();
  /* Se recoloca cada segundo: el ancho del reloj cambia con los segundos, la
   * CPU/RAM y las opciones de la barra (Configuracion). */
  S.gen = g;
  status_mark(); /* zona/panel anteriores */
  status_layout();
  status_mark();
}

int menubar_glass_rects(glass_rect_t *out, int max) {
  int n = 0;
  if (M.open >= 0 && n < max)
    out[n++] = (glass_rect_t){menu_rect(M.open), AURORA_GLASS_BLUR};
  if (S.pop != POP_NONE && n < max)
    out[n++] = (glass_rect_t){pop_rect(), AURORA_GLASS_BLUR};
  return n;
}

rect_t menubar_get_damage_rect(void) {
  rect_t r = bar_rect();
  if (M.open >= 0)
    r = rect_bounding_box(r, menu_rect(M.open));
  if (S.pop != POP_NONE)
    r = rect_bounding_box(r, pop_rect());
  return r;
}

int menubar_tick(int dt_ms) {
  if (g_fade >= 256)
    return 0;
  if (M.open < 0 && S.pop == POP_NONE) {
    g_fade = 256;
    return 0;
  }
  int step = 256 * (dt_ms > 0 ? dt_ms : 16) / FADE_MS;
  g_fade += step < 1 ? 1 : step;
  if (g_fade > 256)
    g_fade = 256;
  mark(M.open >= 0 ? menu_rect(M.open) : pop_rect());
  return 1;
}

int menubar_take_damage(rect_t *out) {
  if (!M.dirty)
    return 0;
  M.dirty = 0;
  *out = M.pending;
  return 1;
}

int menubar_is_open(void) { return M.open >= 0 || S.pop != POP_NONE; }

void menubar_close(void) {
  pop_close();
  if (M.open < 0)
    return;
  mark(menu_rect(M.open)); /* repintar donde estaba el menú */
  M.open = -1;
  M.hover = -1;
  mark(bar_rect());
}

int menubar_mouse_move(int x, int y) {
  if (aurora_kiosk())
    return 0;
  int it = M.open < 0 ? item_at(x, y) : IT_NONE;
  if (it != S.hover_item) {
    S.hover_item = it;
    mark(bar_rect());
  }
  int ht = M.open < 0 ? title_at(x, y) + 1 : 0;
  if (ht != M.hover_t) {
    M.hover_t = ht;
    mark(bar_rect());
  }
  if (S.pop != POP_NONE) {
    rect_t pr = pop_rect();
    int hr = in_rect(pr, x, y) ? pop_hit_at(x, y) : -1;
    if (hr != S.hover_row) {
      S.hover_row = hr;
      mark(pr);
    }
    if (in_rect(pr, x, y))
      return 1;
  }
  if (M.open >= 0) {
    int t = title_at(x, y);
    if (t >= 0 && t != M.open) { /* como macOS: cambia de menú al pasar */
      open_menu(t);
    } else {
      int h = row_at(M.open, x, y);
      if (h != M.hover) {
        M.hover = h;
        mark(menu_rect(M.open));
      }
    }
  }
  rect_t mr = M.open >= 0 ? menu_rect(M.open) : (rect_t){0, 0, 0, 0};
  int in_menu = M.open >= 0 && x >= mr.x && x < mr.x + mr.w && y >= mr.y &&
                y < mr.y + mr.h;
  return (y >= 0 && y < MENUBAR_H) || in_menu;
}

/* Acción de la fila lógica `row` del menú m, o NONE si está deshabilitada. */
static menu_action_t row_action(int m, int row) {
  int fixed = k_menus[m].n;
  if (row < fixed) {
    const item_t *it = &k_menus[m].items[row];
    if (!item_enabled(it))
      return MENU_ACT_NONE;
    return it->act;
  }
  int di = row - fixed - 1; /* -1 por el separador */
  if (di >= 0 && di < M.dyn_n)
    return (menu_action_t)(MENU_ACT_FOCUS_BASE + di);
  return MENU_ACT_NONE;
}

int menubar_mouse_press(int x, int y, menu_action_t *act) {
  if (act)
    *act = MENU_ACT_NONE;
  if (aurora_kiosk())
    return 0;

  if (M.open >= 0) {
    int m = M.open;
    int row = row_at(m, x, y);
    menu_action_t a = row >= 0 ? row_action(m, row) : MENU_ACT_NONE;
    int t = title_at(x, y);
    if (t == m) { /* clic en su propio título: cierra */
      menubar_close();
      return 1;
    }
    if (a == MENU_ACT_NONE && row >= 0)
      return 1; /* fila deshabilitada: el menú sigue abierto */
    if (act)
      *act = a;
    menubar_close();
    return 1; /* un clic con el menú abierto nunca llega a las ventanas */
  }

  if (S.pop != POP_NONE) {
    rect_t pr = pop_rect();
    if (in_rect(pr, x, y)) {
      menu_action_t a = pop_click(x, y);
      if (act)
        *act = a;
      return 1;
    }
    int anchor = pop_anchor(S.pop);
    int it = item_at(x, y);
    pop_close();
    if (it == anchor || !(y >= 0 && y < MENUBAR_H))
      return 1; /* clic fuera: solo cierra */
  }

  if (y >= 0 && y < MENUBAR_H) {
    status_layout();
    int it = item_at(x, y);
    if (it != IT_NONE) {
      int p = it == IT_CLOCK ? POP_CAL
              : it == IT_NET ? POP_NET
              : it == IT_BAT ? POP_BAT
              : it == IT_VOL ? POP_VOL
                             : POP_CC;
      pop_open(p);
      return 1;
    }
    int t = title_at(x, y);
    if (t >= 0)
      open_menu(t);
    return 1;
  }
  return 0;
}

/* ---------------- Render ---------------- */
static void join_datetime(char *out, size_t cap) {
  /* Como macOS: "vie 24 oct  17:06". Si el RTC aún no dio fecha, solo la
   * hora. */
  const char *d = taskbar_clock_menubar_date_str();
  const char *t = taskbar_clock_time_str();
  size_t n = 0;
  while (d && *d && n < cap - 1)
    out[n++] = *d++;
  if (n && t && *t) {
    if (n < cap - 1)
      out[n++] = ' ';
    if (n < cap - 1)
      out[n++] = ' ';
  }
  while (t && *t && n < cap - 1)
    out[n++] = *t++;
  out[n] = '\0';
}

void menubar_render(uint32_t *dst, int stride, rect_t clip) {
  rect_t bar = bar_rect();
  if (!rect_intersects(clip, menubar_get_damage_rect()))
    return;

  /* Barra de cristal, del mismo material que el Dock: el compositor ya ha
   * desenfocado lo que hay debajo; aquí van el tinte y un filo casi invisible. */
  gfx_blend_rect(dst, stride, clip, bar, g_theme->bar_tint);
  gfx_blend_rect(dst, stride, clip, (rect_t){bar.x, bar.y + bar.h - 1, bar.w, 1},
                 g_theme->light ? 0x14101830 : 0x12FFFFFF);

  int tx[NMENUS], tw[NMENUS];
  layout(tx, tw);

  /* Realce del título abierto o, más tenue, del señalado. */
  int hl = M.open >= 0 ? M.open : M.hover_t - 1;
  if (hl >= 0) {
    int pw = tw[hl] + PILL_PAD * 2;
    gfx_fill_rounded_rect(
        dst, stride, clip,
        (rect_t){tx[hl] - PILL_PAD, 5, pw, MENUBAR_H - 10}, 7,
        M.open >= 0 ? AURORA_MENUBAR_PILL
                    : with_alpha(AURORA_MENUBAR_PILL, (AURORA_MENUBAR_PILL >> 24) * 2 / 3));
  }

  /* Emblema de Aurora. */
  brand_draw_emblem(dst, stride, clip, ORB_X + ORB_D / 2, MENUBAR_H / 2, ORB_D + 2);

  /* Títulos. */
  for (int m = 1; m < NMENUS; m++) {
    gfx_draw_string(dst, stride, clip, tx[m],
                    gfx_text_center_y(menu_font(m), 0, MENUBAR_H), menu_title(m),
                    m == 1 || m == M.open ? AURORA_TEXT_PRIMARY : AURORA_TEXT_SECONDARY,
                    menu_font(m));
  }

  /* Zona de estado a la derecha (red, batería, centro de control, hora). */
  status_layout();
  status_render(dst, stride, clip);

  if (S.pop != POP_NONE) {
    int f = fade_save(dst, stride, clip, pop_rect());
    pop_render(dst, stride, clip);
    if (f)
      fade_apply(dst, stride);
  }

  /* ---- Menú desplegable (cristal) ---- */
  if (M.open < 0)
    return;
  int m = M.open;
  rect_t mr = menu_rect(m);
  int faded = fade_save(dst, stride, clip, mr);
  gfx_glass_panel(dst, stride, clip, mr, 12, AURORA_MENU_TINT,
                  AURORA_GLASS_BLUR,
                  AURORA_GLASS_SAT,
                  ((size_t)mr.w * mr.h <= M.scratch_px) ? M.scratch : NULL,
                  M.scratch_px);

  int cy = mr.y + MENU_PAD, row = 0;
  for (int i = 0; i < k_menus[m].n; i++, row++) {
    const item_t *it = &k_menus[m].items[i];
    if (!it->label) {
      gfx_blend_rect(dst, stride, clip,
                     (rect_t){mr.x + 14, cy + SEP_H / 2, mr.w - 28, 1},
                     sep_color());
      cy += SEP_H;
      continue;
    }
    int enabled = item_enabled(it);
    rect_t ir = {mr.x + 6, cy, mr.w - 12, ITEM_H};
    if (row == M.hover && enabled)
      gfx_fill_rounded_rect(dst, stride, clip, ir, 6, AURORA_MENU_HILITE);
    gfx_draw_string(dst, stride, clip, mr.x + 18,
                    gfx_text_center_y(FONT_ID_MENUBAR, cy, ITEM_H),
                    it->label,
                    !enabled ? AURORA_TEXT_DISABLED
                             : AURORA_TEXT_PRIMARY,
                    FONT_ID_MENUBAR);
    if (it->keys) { /* atajo alineado a la derecha, en tono secundario */
      int kw = gfx_text_width(it->keys, FONT_ID_MENUBAR);
      gfx_draw_string(dst, stride, clip, mr.x + mr.w - 18 - kw,
                      gfx_text_center_y(FONT_ID_MENUBAR, cy, ITEM_H), it->keys,
                      !enabled ? AURORA_TEXT_DISABLED
                               : AURORA_TEXT_TERTIARY,
                      FONT_ID_MENUBAR);
    }
    cy += ITEM_H;
  }

  if (k_menus[m].dynamic && M.dyn_n > 0) {
    gfx_blend_rect(dst, stride, clip,
                   (rect_t){mr.x + 14, cy + SEP_H / 2, mr.w - 28, 1},
                   sep_color());
    cy += SEP_H;
    row++;
    for (int i = 0; i < M.dyn_n; i++, row++) {
      rect_t ir = {mr.x + 6, cy, mr.w - 12, ITEM_H};
      if (row == M.hover)
        gfx_fill_rounded_rect(dst, stride, clip, ir, 6, AURORA_MENU_HILITE);
      if (M.dyn_focus[i]) { /* marca de verificación de la ventana activa */
        float kx = mr.x + 15.0f, ky = cy + ITEM_H / 2.0f;
        uint32_t kc = ic_color();
        gfx_draw_capsule(dst, stride, clip, kx, ky, kx + 3.0f, ky + 3.0f, 0.9f, kc);
        gfx_draw_capsule(dst, stride, clip, kx + 3.0f, ky + 3.0f, kx + 9.0f,
                         ky - 4.0f, 0.9f, kc);
      }
      gfx_draw_string(dst, stride, clip, mr.x + 32,
                      gfx_text_center_y(FONT_ID_MENUBAR, cy, ITEM_H),
                      M.dyn_title[i],
                      AURORA_TEXT_PRIMARY,
                      FONT_ID_MENUBAR);
      cy += ITEM_H;
    }
  }
  if (faded)
    fade_apply(dst, stride);
}
