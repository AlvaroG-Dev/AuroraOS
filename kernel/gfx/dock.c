// kernel/gfx/dock.c
#include "dock.h"
#include "brand.h"
#include "../bmp.h"
#include "../heap.h"
#include "../string.h"
#include "font_manager.h"
#include "compositor.h"
#include "gfx_filter.h"
#include "theme.h"
#include <stddef.h>

typedef struct {
  taskbar_item_t *item;
  rect_t r; /* rectángulo del icono (con la magnificación aplicada) */
} dock_slot_t;

#define DOCK_MAX_BOUNCE 4
#define BOUNCE_MS 420    /* duración de cada salto */
#define BOUNCE_COUNT 2   /* saltos por lanzamiento */
#define BOUNCE_HEIGHT 18 /* altura del primer salto, px */
#define MAG_RADIUS_ICONS 26 /* alcance de la lupa: 2,6 iconos por lado (x10) */

static struct {
  int sw, sh;
  int cur_x, cur_y;
  int mag;        /* 0..256: cuánto está activa la magnificación */
  int mag_target; /* 0 o 256 */
  int n;
  int base;       /* tamaño de reposo actual (se reduce si hay muchas apps) */
  int hover;      /* índice del slot bajo el cursor, o -1 */
  rect_t panel;
  rect_t tip; /* tooltip del icono bajo el cursor; w = 0 si no hay */
  int sep_x;  /* x del separador fijados | abiertas, o -1 */
  rect_t damage, prev_damage;
  uint64_t sig, prev_sig;
  int force;
  taskbar_item_t *pressed;
  int no_tip; /* panel de ventanas abierto: sin tooltip que lo tape */
  struct {
    taskbar_item_t *item;
    int t_ms; /* tiempo transcurrido del rebote */
  } bounce[DOCK_MAX_BOUNCE];
  dock_slot_t slots[DOCK_MAX_ITEMS];
  uint32_t *scratch;
  size_t scratch_px;
} D;

// ---------------------------------------------------------------------------
static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }
static inline int iabs(int a) { return a < 0 ? -a : a; }

void dock_init(int screen_w, int screen_h) {
  D.sw = screen_w;
  D.sh = screen_h;
  D.cur_x = D.cur_y = -1;
  D.hover = -1;
  D.sep_x = -1;
  D.force = 1;
  D.scratch_px = (size_t)screen_w * DOCK_HEIGHT;
  D.scratch = (uint32_t *)kmalloc(D.scratch_px * sizeof(uint32_t));
  if (!D.scratch)
    D.scratch_px = 0; /* sin desenfoque: solo tinte */
}

void dock_set_cursor(int x, int y) {
  D.cur_x = x;
  D.cur_y = y;
}

void dock_invalidate_layout(void) { D.force = 1; }

/* Cambio de modo claro/oscuro: los iconos con baldosa de tema se rehacen. */
void dock_theme_changed(void) {
  for (taskbar_item_t *it = taskbar_items_head(); it; it = it->next)
    it->dock_icon_state = 0;
  D.force = 1;
}

int dock_reserved_height(void) {
  return aurora_kiosk() ? 0 : DOCK_HEIGHT + DOCK_MARGIN_BOTTOM * 2;
}

rect_t dock_get_panel_rect(void) { return D.panel; }
rect_t dock_get_damage_rect(void) { return D.damage; }

#define TIP_BLUR 6
#define TIP_H 28
#define DOCK_GLASS_SAT AURORA_GLASS_SAT /* mismo material que la barra y los menus */
#define DOCK_SHADOW 20   /* alcance visible de la sombra del panel */
#define CELL_PAD 7       /* lo que el realce sobresale del icono por cada lado */
#define CELL_INSET 5     /* margen del realce dentro del panel */
#define CELL_RADIUS 11   /* concentrico con el panel (DOCK_RADIUS - CELL_INSET) */

int dock_glass_rects(glass_rect_t *out, int max) {
  int n = 0;
  if (D.n > 0 && n < max)
    out[n++] = (glass_rect_t){D.panel, AURORA_GLASS_BLUR};
  if (D.tip.w > 0 && n < max)
    out[n++] = (glass_rect_t){D.tip, TIP_BLUR};
  return n;
}

void dock_hide_tip(int hide) { D.no_tip = hide; }

/* Borde superior que puede alcanzar un icono ampliado. */
int dock_icons_top(void) {
  return D.sh - DOCK_MARGIN_BOTTOM - DOCK_HEIGHT + DOCK_PAD_TOP + DOCK_ICON_BASE -
         DOCK_ICON_MAX;
}

void dock_set_pressed(taskbar_item_t *item) {
  if (D.pressed != item) {
    D.pressed = item;
    D.force = 1;
  }
}

void dock_bounce(taskbar_item_t *item) {
  if (!item)
    return;
  int slot = 0;
  for (int i = 0; i < DOCK_MAX_BOUNCE; i++) {
    if (D.bounce[i].item == item || !D.bounce[i].item) {
      slot = i;
      break;
    }
    if (D.bounce[i].t_ms > D.bounce[slot].t_ms)
      slot = i; /* sin hueco: reemplaza el más avanzado */
  }
  D.bounce[slot].item = item;
  D.bounce[slot].t_ms = 0;
  D.force = 1;
}

void dock_forget(taskbar_item_t *item) {
  if (D.pressed == item)
    D.pressed = NULL;
  for (int i = 0; i < DOCK_MAX_BOUNCE; i++)
    if (D.bounce[i].item == item)
      D.bounce[i].item = NULL;
  for (int i = 0; i < D.n; i++)
    if (D.slots[i].item == item)
      D.force = 1;
}

static int is_bouncing(const taskbar_item_t *item) {
  for (int i = 0; i < DOCK_MAX_BOUNCE; i++)
    if (D.bounce[i].item == item)
      return 1;
  return 0;
}

/* Altura del rebote de `item` ahora (0 si no rebota). Cada salto es una
 * parábola; el segundo, más bajo, como en macOS. */
static int bounce_offset(const taskbar_item_t *item) {
  for (int i = 0; i < DOCK_MAX_BOUNCE; i++) {
    if (D.bounce[i].item != item)
      continue;
    int t = D.bounce[i].t_ms;
    int k = t / BOUNCE_MS;
    if (k >= BOUNCE_COUNT)
      return 0;
    int u = ((t % BOUNCE_MS) * 256) / BOUNCE_MS; /* 0..256 */
    int h = BOUNCE_HEIGHT * (k == 0 ? 256 : 150) / 256;
    return h * 4 * u * (256 - u) / (256 * 256);
  }
  return 0;
}

static int advance_bounces(int dt_ms) {
  int active = 0;
  for (int i = 0; i < DOCK_MAX_BOUNCE; i++) {
    if (!D.bounce[i].item)
      continue;
    D.bounce[i].t_ms += dt_ms;
    if (D.bounce[i].t_ms >= BOUNCE_MS * BOUNCE_COUNT)
      D.bounce[i].item = NULL;
    else
      active = 1;
  }
  return active;
}

int dock_item_rect(const taskbar_item_t *item, rect_t *out) {
  for (int i = 0; i < D.n; i++) {
    if (D.slots[i].item == item) {
      *out = D.slots[i].r;
      return 1;
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Magnificación: campana suave (smoothstep) sobre la distancia al centro "de
// reposo" del icono (no al centro ampliado), así no hay realimentación ni
// temblor. Más ancha y de cima más plana que la parábola anterior: los
// vecinos crecen un poco y el icono bajo el cursor no destaca tanto.
// ---------------------------------------------------------------------------
static int smooth256(int t) { /* t 0..256 -> smoothstep 0..256 */
  if (t <= 0)
    return 0;
  if (t >= 256)
    return 256;
  return (t * t * (3 * 256 - 2 * t)) >> 16;
}

static int bump256(int dist, int radius) {
  if (dist >= radius)
    return 0;
  return smooth256(256 - (dist * 256) / radius);
}

static uint64_t fnv(uint64_t h, uint32_t v) {
  h ^= v;
  return h * 1099511628211ULL;
}

int dock_update(int dt_ms) {
  /* Items de aplicación, en orden de creación. */
  taskbar_item_t *items[DOCK_MAX_ITEMS];
  int n = 0, npin = 0;
  for (int pass = 0; pass < 2; pass++) {
    /* Primero los lanzadores fijados, luego las ventanas sueltas. */
    for (taskbar_item_t *it = taskbar_items_head(); it && n < DOCK_MAX_ITEMS;
         it = it->next)
      if (it->type == TASKBAR_ITEM_APP_ICON && !!it->pinned == (pass == 0))
        items[n++] = it;
    if (pass == 0)
      npin = n;
  }
  int sep = (npin > 0 && n > npin) ? DOCK_SEP_GAP : 0;
  int launching = 0;
  for (int i = 0; i < n; i++) {
    taskbar_item_t *it = items[i];
    if (it->launching > 0) {
      it->launching -= dt_ms > 0 ? dt_ms : 1;
      if (it->launching < 0)
        it->launching = 0;
      else {
        launching = 1;
        if (!is_bouncing(it))
          dock_bounce(it); /* sigue saltando hasta que aparezca la ventana */
      }
    }
  }

  int avail = D.sw - 2 * DOCK_PAD_X - 48;
  int base = DOCK_ICON_BASE;
  if (n > 0 && n * base + (n - 1) * DOCK_GAP > avail)
    base = imax(24, (avail - (n - 1) * DOCK_GAP) / n);
  int maxs = base + (DOCK_ICON_MAX - DOCK_ICON_BASE) * base / DOCK_ICON_BASE;

  /* Geometría de reposo (sin magnificación). */
  int rest_w = n > 0 ? n * base + (n - 1) * DOCK_GAP + sep : 0;
  int rest_x0 = (D.sw - rest_w) / 2;
  int rest_panel_y = D.sh - DOCK_MARGIN_BOTTOM - DOCK_HEIGHT;

  /* Zona activa: panel de reposo con margen. Usa el panel de reposo (no el
   * ampliado) para que el borde de la zona no oscile al crecer el Dock. */
  int in_zone = n > 0 && D.cur_x >= rest_x0 - DOCK_PAD_X - 30 &&
                D.cur_x < rest_x0 + rest_w + DOCK_PAD_X + 30 &&
                D.cur_y >= rest_panel_y - 12 && D.cur_y < D.sh;
  D.mag_target = in_zone ? 256 : 0;

  int step = imax(6, dt_ms * 256 / 180); /* ~180 ms de 0 a 256 */
  if (D.mag < D.mag_target)
    D.mag = imin(D.mag + step, D.mag_target);
  else if (D.mag > D.mag_target)
    D.mag = imax(D.mag - step, D.mag_target);
  int mag = smooth256(D.mag); /* entrada y salida suaves de la lupa */
  int bouncing = advance_bounces(dt_ms);

  /* Tamaños. */
  int sizes[DOCK_MAX_ITEMS];
  int total = 0;
  int radius = (base + DOCK_GAP) * MAG_RADIUS_ICONS / 10;
  for (int i = 0; i < n; i++) {
    int cx0 = rest_x0 + i * (base + DOCK_GAP) + base / 2 + (i >= npin ? sep : 0);
    int b = bump256(iabs(D.cur_x - cx0), radius);
    sizes[i] = base + ((maxs - base) * b >> 8) * mag / 256;
    total += sizes[i];
  }
  if (n > 1)
    total += (n - 1) * DOCK_GAP + sep;

  /* Distribución centrada; los iconos crecen hacia arriba. */
  D.n = n;
  D.base = base;
  int x = (D.sw - total) / 2;
  D.panel = (rect_t){x - DOCK_PAD_X, rest_panel_y, total + 2 * DOCK_PAD_X,
                     DOCK_HEIGHT};
  if (n == 0)
    D.panel = (rect_t){0, 0, 0, 0};
  int icon_bottom = rest_panel_y + DOCK_PAD_TOP + DOCK_ICON_BASE;
  D.hover = -1;
  for (int i = 0; i < n; i++) {
    D.slots[i].item = items[i];
    D.slots[i].r = (rect_t){x, icon_bottom - sizes[i] - bounce_offset(items[i]),
                            sizes[i], sizes[i]};
    if (D.cur_x >= x - DOCK_GAP / 2 && D.cur_x < x + sizes[i] + DOCK_GAP / 2 &&
        D.cur_y >= D.slots[i].r.y && in_zone)
      D.hover = i;
    x += sizes[i] + DOCK_GAP;
    if (sep && i == npin - 1)
      x += sep;
  }
  D.sep_x = -1;
  if (sep)
    D.sep_x = D.slots[npin - 1].r.x + D.slots[npin - 1].r.w + (DOCK_GAP + sep) / 2;

  /* Tooltip sobre el icono bajo el cursor. */
  D.tip = (rect_t){0, 0, 0, 0};
  if (D.hover >= 0 && D.mag > 128 && !D.no_tip) {
    rect_t ir = D.slots[D.hover].r;
    int w = gfx_text_width(D.slots[D.hover].item->label, FONT_ID_MAIN_REGULAR) +
            22;
    int tx = imax(8, imin(ir.x + ir.w / 2 - w / 2, D.sw - w - 8));
    D.tip = (rect_t){tx, ir.y - 10 - TIP_H, w, TIP_H};
  }

  /* Rectángulo de daño: lo que el Dock ocupa de verdad ahora (panel, iconos
   * ampliados o rebotando y tooltip). Antes era una caja fija enorme alrededor
   * del Dock, y cada movimiento del ratón sobre él repintaba y desenfocaba
   * toda esa zona. */
  if (n == 0) {
    D.damage = (rect_t){0, 0, 0, 0};
  } else {
    rect_t u = rect_grow(D.panel, DOCK_SHADOW);
    for (int i = 0; i < n; i++)
      u = rect_bounding_box(u, rect_grow(D.slots[i].r, 2));
    if (D.tip.w > 0)
      u = rect_bounding_box(u, rect_grow(D.tip, 2));
    D.damage = rect_clip(u, (rect_t){0, 0, D.sw, D.sh});
  }

  /* Firma para detectar cambios. */
  uint64_t h = 1469598103934665603ULL;
  h = fnv(h, (uint32_t)n);
  h = fnv(h, (uint32_t)(D.hover + 1));
  h = fnv(h, (uint32_t)D.panel.x);
  h = fnv(h, (uint32_t)D.panel.w);
  for (int i = 0; i < n; i++) {
    h = fnv(h, (uint32_t)(uintptr_t)D.slots[i].item);
    h = fnv(h, (uint32_t)D.slots[i].r.x);
    h = fnv(h, (uint32_t)D.slots[i].r.y);
    h = fnv(h, (uint32_t)D.slots[i].r.w);
    h = fnv(h, (uint32_t)D.slots[i].item->is_active);
    h = fnv(h, (uint32_t)compositor_item_windows(D.slots[i].item));
    h = fnv(h, (uint32_t)(D.slots[i].item->launching > 0));
  }
  h = fnv(h, (uint32_t)(uintptr_t)D.pressed);
  h = fnv(h, (uint32_t)D.tip.w);
  D.sig = h;

  return D.mag != D.mag_target || bouncing || launching;
}

int dock_take_damage(rect_t *out) {
  if (!D.force && D.sig == D.prev_sig)
    return 0;
  D.force = 0;
  D.prev_sig = D.sig;
  rect_t r = D.damage;
  if (D.prev_damage.w > 0 && D.prev_damage.h > 0)
    r = (r.w > 0 && r.h > 0) ? rect_bounding_box(r, D.prev_damage)
                              : D.prev_damage;
  D.prev_damage = D.damage;
  if (r.w <= 0 || r.h <= 0)
    return 0;
  *out = r;
  return 1;
}

taskbar_item_t *dock_hit_test(int x, int y) {
  if (D.n == 0 || aurora_kiosk())
    return NULL;
  for (int i = 0; i < D.n; i++) {
    rect_t r = D.slots[i].r;
    int bottom = D.panel.y + D.panel.h;
    if (x >= r.x - DOCK_GAP / 2 && x < r.x + r.w + DOCK_GAP / 2 && y >= r.y &&
        y < bottom)
      return D.slots[i].item;
  }
  return NULL;
}

// ---------------------------------------------------------------------------
// Icono de la caché: BMP escalado, o baldosa con degradado + símbolo.
// ---------------------------------------------------------------------------
/* Baldosa por defecto (apps sin icono propio): cuadrado redondeado de color
 * liso con un degradado vertical muy suave (más claro arriba, más oscuro
 * abajo) y la inicial o el símbolo en blanco. */
static void make_fallback_tile(taskbar_item_t *it) {
  const int S = DOCK_ICON_SRC;
  rect_t clip = {0, 0, S, S};
  uint32_t base = it->icon_color ? (it->icon_color | 0xFF000000) : AURORA_ACCENT;
  if (base == 0xFF0078D4 || base == 0xFF60CDFF)
    base = AURORA_ACCENT; /* colores heredados de Windows -> acento de sistema */
  /* Símbolo reservado "@": icono de Aurora (emblema sobre baldosa oscura). */
  int is_brand = it->icon_symbol[0] == '@' && it->icon_symbol[1] == '\0';
  if (is_brand)
    base = 0xFF141F22;

  const int inset = S / 24, radius = S * 9 / 40;
  rect_t tile = {inset, inset, S - 2 * inset, S - 2 * inset};
  gfx_fill_rounded_rect(it->dock_icon, S, clip, tile, radius, base);
  /* Degradado vertical sobre los píxeles de la baldosa (respeta el borde AA). */
  for (int y = 0; y < S; y++) {
    int t = y * 256 / S; /* 0 arriba .. 256 abajo */
    uint32_t over = t < 128 ? (((uint32_t)(0x2C * (128 - t) / 128) << 24) | 0x00FFFFFF)
                            : ((uint32_t)(0x2C * (t - 128) / 128) << 24);
    for (int x = 0; x < S; x++) {
      uint32_t px = it->dock_icon[y * S + x];
      uint32_t a = px >> 24;
      if (!a)
        continue;
      uint32_t nb = blend_pixel_fast(over, px | 0xFF000000);
      it->dock_icon[y * S + x] = (nb & 0x00FFFFFF) | (a << 24);
    }
  }
  gfx_draw_rounded_border(it->dock_icon, S, clip, tile, radius, 0x24FFFFFF);

  if (is_brand) {
    brand_draw_emblem(it->dock_icon, S, clip, S / 2, S / 2, S * 46 / 100);
    return;
  }

  /* Símbolo: se dibuja a 24x24 y se amplía con bilineal para que quede liso. */
  static uint32_t tmp[24 * 24]; /* solo hilo del compositor */
  for (int i = 0; i < 24 * 24; i++)
    tmp[i] = 0;
  char sym[8];
  int k = 0;
  while (it->icon_symbol[k] && k < 7) {
    sym[k] = it->icon_symbol[k];
    k++;
  }
  sym[k] = '\0';
  if (!sym[0] && it->label[0]) {
    sym[0] = it->label[0];
    sym[1] = '\0';
  }
  rect_t tclip = {0, 0, 24, 24};
  int tw = gfx_text_width(sym, FONT_ID_MAIN_BOLD);
  gfx_draw_string(tmp, 24, tclip, (24 - tw) / 2,
                  gfx_text_center_y(FONT_ID_MAIN_BOLD, 0, 24), sym, 0xFFFFFFFF,
                  FONT_ID_MAIN_BOLD);
  int g = S * 2 / 3;
  gfx_blit_scaled(it->dock_icon, S, clip, (S - g) / 2, (S - g) / 2, g, g, tmp,
                  24, 24, GFX_FILTER_BILINEAR);
}

/* Convierte el icono (alfa recto) en el que se dibuja: con una sombra suave
 * debajo, ya incorporada, y con el alfa PREMULTIPLICADO. Se hace una sola vez
 * al crear el icono; así cada redibujado del Dock es un único blit sin
 * divisiones por icono. La sombra es la silueta desplazada 2 px hacia abajo y
 * difuminada. */
static void bake_shadow_and_premultiply(uint32_t *icon) {
  const int S = DOCK_ICON_SRC;
  static uint8_t sh[DOCK_ICON_SRC * DOCK_ICON_SRC];
  static uint8_t tmp[DOCK_ICON_SRC * DOCK_ICON_SRC];

  for (int y = 0; y < S; y++)
    for (int x = 0; x < S; x++)
      sh[y * S + x] = y >= 2 ? (uint8_t)((icon[(y - 2) * S + x] >> 24) * 0x46 / 255)
                             : 0;
  for (int pass = 0; pass < 2; pass++) { /* box 3x3 separable, dos veces */
    for (int y = 0; y < S; y++)
      for (int x = 0; x < S; x++) {
        int s = sh[y * S + x] + (x > 0 ? sh[y * S + x - 1] : 0) +
                (x < S - 1 ? sh[y * S + x + 1] : 0);
        tmp[y * S + x] = (uint8_t)(s / 3);
      }
    for (int y = 0; y < S; y++)
      for (int x = 0; x < S; x++) {
        int s = tmp[y * S + x] + (y > 0 ? tmp[(y - 1) * S + x] : 0) +
                (y < S - 1 ? tmp[(y + 1) * S + x] : 0);
        sh[y * S + x] = (uint8_t)(s / 3);
      }
  }

  for (int i = 0; i < S * S; i++) {
    uint32_t c = blend_pixel_fast(icon[i], (uint32_t)sh[i] << 24);
    uint32_t a = c >> 24;
    uint32_t r = (((c >> 16) & 0xFF) * a + 127) / 255;
    uint32_t g = (((c >> 8) & 0xFF) * a + 127) / 255;
    uint32_t b = ((c & 0xFF) * a + 127) / 255;
    icon[i] = (a << 24) | (r << 16) | (g << 8) | b;
  }
}

/* Un icono dibujado (con volumen y varios tonos, como los de Aurora o los de
 * casi todas las apps) va directamente sobre el cristal. Solo se monta sobre una
 * baldosa del tema un glifo plano de un unico tono neutro (p. ej. XTerm), que
 * segun el fondo no se leeria. */
static void apply_theme_backing(uint32_t *icon, int ours) {
  const int S = DOCK_ICON_SRC;
  static uint32_t glyph[DOCK_ICON_SRC * DOCK_ICON_SRC];
  long cover = 0;
  for (int i = 0; i < S * S; i++)
    cover += icon[i] >> 24;
  /* Cobertura media de alfa; una baldosa redondeada a sangre pasa del 80 %. */
  /* Un icono que ya es una baldosa (los de Aurora, con un juego por modo, y los
   * de terceros con fondo propio como xeyes) se deja tal cual. */
  if (ours)
    return; /* dibujos de Aurora: silueta propia, ni baldosa ni recorte */
  if (cover * 100 / ((long)S * S * 255) >= 70) {
    /* Ya es una baldosa: se recorta con la misma forma que las demás para
     * que todos los iconos del Dock tengan idénticas esquinas y tamaño. */
    static uint32_t mask[DOCK_ICON_SRC * DOCK_ICON_SRC];
    rect_t mclip = {0, 0, S, S};
    const int inset = S / 24, radius = S * 9 / 40;
    for (int i = 0; i < S * S; i++)
      mask[i] = 0;
    gfx_fill_rounded_rect(mask, S, mclip,
                          (rect_t){inset, inset, S - 2 * inset, S - 2 * inset},
                          radius, 0xFFFFFFFF);
    for (int i = 0; i < S * S; i++) {
      uint32_t a = (icon[i] >> 24) * (mask[i] >> 24) / 255;
      icon[i] = (icon[i] & 0x00FFFFFF) | (a << 24);
    }
    return;
  }
  /* Color y contraste propios: croma media y dispersion de la luminosidad. */
  long n = 0, chroma = 0, sy = 0, syy = 0;
  for (int i = 0; i < S * S; i++) {
    if ((icon[i] >> 24) < 128)
      continue;
    int r = (icon[i] >> 16) & 0xFF, gr = (icon[i] >> 8) & 0xFF, b = icon[i] & 0xFF;
    int mx = r > gr ? r : gr, mn = r < gr ? r : gr;
    if (b > mx) mx = b;
    if (b < mn) mn = b;
    long y = (r * 3 + gr * 6 + b) / 10;
    n++;
    chroma += mx - mn;
    sy += y;
    syy += y * y;
  }
  if (n && (chroma / n >= 40 || syy / n - (sy / n) * (sy / n) >= 50 * 50))
    return;
  for (int i = 0; i < S * S; i++) {
    glyph[i] = icon[i];
    icon[i] = 0;
  }
  /* Luminosidad media del glifo (ponderada por alfa): si se parece a la de la
   * baldosa del tema, se invierte la baldosa para que el glifo se lea. */
  long lum = 0, wsum = 0;
  for (int i = 0; i < S * S; i++) {
    long a = glyph[i] >> 24;
    long y = (((glyph[i] >> 16) & 0xFF) * 3 + ((glyph[i] >> 8) & 0xFF) * 6 +
              (glyph[i] & 0xFF)) / 10;
    lum += y * a;
    wsum += a;
  }
  lum = wsum ? lum / wsum : 128;
  uint32_t tc = g_theme->icon_tile;
  long tl = (((tc >> 16) & 0xFF) * 3 + ((tc >> 8) & 0xFF) * 6 + (tc & 0xFF)) / 10;
  int inverted = (lum > tl ? lum - tl : tl - lum) < 90;
  if (inverted)
    tc = theme_is_light() ? 0xFF1B2622 : 0xFFF2F6F4;
  int tile_light = ((((tc >> 16) & 0xFF) * 3 + ((tc >> 8) & 0xFF) * 6 +
                     (tc & 0xFF)) / 10) > 128;
  rect_t clip = {0, 0, S, S};
  const int inset = S / 24, radius = S * 9 / 40;
  rect_t tile = {inset, inset, S - 2 * inset, S - 2 * inset};
  gfx_fill_rounded_rect(icon, S, clip, tile, radius, tc);
  gfx_draw_rounded_border(icon, S, clip, tile, radius,
                          tile_light ? 0x20000000 : 0x24FFFFFF);
  int g = S * 70 / 100;
  gfx_blit_scaled(icon, S, clip, (S - g) / 2, (S - g) / 2, g, g, glyph, S, S,
                  GFX_FILTER_BILINEAR);
}

static int strstr_ours(const char *nm) {
  for (; *nm; nm++)
    if (strncmp(nm, "system/icons/", 13) == 0)
      return 1;
  return 0;
}

static int ensure_icon(taskbar_item_t *it) {
  if (it->dock_icon && it->dock_icon_state == 1)
    return 1;
  const int S = DOCK_ICON_SRC;
  if (!it->dock_icon)
    it->dock_icon = (uint32_t *)kmalloc((size_t)S * S * sizeof(uint32_t));
  if (!it->dock_icon)
    return 0;
  for (int i = 0; i < S * S; i++)
    it->dock_icon[i] = 0;

  int ok = 0;
  if (it->icon_bmp_node) {
    tar_node_t *node = it->icon_bmp_node;
    /* Modo claro: cada icono app-X.bmp tiene su version app-X-claro.bmp
     * (baldosa clara con glifo teal). */
    if (theme_is_light()) {
      const char *nm = node->name;
      const char *b = nm;
      while (*b && strncmp(b, "app-", 4) != 0)
        b++;
      if (!*b)
        b = NULL;
      size_t l = strlen(nm);
      if (b && l > 10 && !strcmp(nm + l - 4, ".bmp") && l - (size_t)(b - nm) < 80 &&
          strcmp(nm + l - 10, "-claro.bmp") != 0) {
        char alt[96] = "system/icons/";
        size_t k = strlen(alt), m = l - (size_t)(b - nm) - 4;
        memcpy(alt + k, b, m);
        strcpy(alt + k + m, "-claro.bmp");
        tar_node_t *n2 = tar_find_file(alt);
        if (n2)
          node = n2;
      }
    }
    int ours = strstr_ours(node->name);
    ok = (bmp_draw_icon_scaled(node, it->dock_icon, S, S) == 0);
    if (ok)
      apply_theme_backing(it->dock_icon, ours);
  }
  if (!ok) {
    for (int i = 0; i < S * S; i++)
      it->dock_icon[i] = 0;
    make_fallback_tile(it);
  }
  bake_shadow_and_premultiply(it->dock_icon);
  it->dock_icon_state = 1;
  return 1;
}

/* Negro premultiplicado con el alfa del icono por a/255 (oscurecido al
 * pulsar). Solo se usa para el icono pulsado, uno a la vez. Solo hilo del
 * compositor. */
static const uint32_t *silhouette(const taskbar_item_t *it, uint32_t a) {
  static uint32_t sil[DOCK_ICON_SRC * DOCK_ICON_SRC];
  for (int i = 0; i < DOCK_ICON_SRC * DOCK_ICON_SRC; i++)
    sil[i] = (((it->dock_icon[i] >> 24) * a / 255) << 24);
  return sil;
}

// ---------------------------------------------------------------------------
// Render
// ---------------------------------------------------------------------------
void dock_render(uint32_t *dst, int stride, rect_t clip) {
  if (D.n == 0 || !rect_intersects(clip, D.damage))
    return;

  rect_t p = D.panel;

  /* Sombra corta solo por fuera: lo de dentro lo desenfoca el cristal. */
  {
    const int R = DOCK_RADIUS, B = DOCK_SHADOW;
    const int str = g_theme->light ? 90 : 150;
    const rect_t z[4] = {{p.x - B, p.y - B, p.w + 2 * B, B},
                         {p.x - B, p.y + p.h, p.w + 2 * B, B},
                         {p.x - B, p.y, B, p.h},
                         {p.x + p.w, p.y, B, p.h}};
    for (int i = 0; i < 4; i++) {
      rect_t sc = rect_clip(clip, z[i]);
      if (sc.w > 0 && sc.h > 0)
        gfx_draw_shadow_aurora_ex(dst, stride, sc, p, R, str);
    }
    /* Lo que cada fila de las esquinas deja fuera de la curva. */
    for (int y = 0, in = R; y < R; y++) {
      int dy = 2 * (R - y) - 1; /* en medios pixeles */
      while (in > 0) {
        int dx = 2 * (R - in) + 1;
        if (dx * dx + dy * dy > 4 * R * R)
          break;
        in--;
      }
      const rect_t e[4] = {{p.x, p.y + y, in, 1},
                           {p.x + p.w - in, p.y + y, in, 1},
                           {p.x, p.y + p.h - 1 - y, in, 1},
                           {p.x + p.w - in, p.y + p.h - 1 - y, in, 1}};
      for (int i = 0; i < 4; i++) {
        rect_t sc = rect_clip(clip, e[i]);
        if (sc.w > 0 && sc.h > 0)
          gfx_draw_shadow_aurora_ex(dst, stride, sc, p, R, str);
      }
    }
  }

  /* Cristal: fondo desenfocado + tinte + filo fino. */
  gfx_glass_panel(dst, stride, clip, p, DOCK_RADIUS, AURORA_DOCK_TINT,
                  AURORA_GLASS_BLUR, DOCK_GLASS_SAT, D.scratch, D.scratch_px);

  /* Separador entre lanzadores fijados y ventanas sueltas. */
  if (D.sep_x >= 0) {
    gfx_blend_rect(dst, stride, clip, (rect_t){D.sep_x, p.y + 18, 1, p.h - 36},
                   g_theme->light ? 0x24101830 : 0x2CFFFFFF);
  }

  const int S = DOCK_ICON_SRC;
  for (int i = 0; i < D.n; i++) {
    taskbar_item_t *it = D.slots[i].item;
    rect_t r = D.slots[i].r;
    if (!ensure_icon(it))
      continue;

    /* Realce de la app activa y de la señalada: una celda dentro del panel. */
    if (it->is_active || (i == D.hover && D.mag > 0)) {
      uint32_t a = it->is_active ? (g_theme->light ? 0x90 : 0x22)
                                 : (g_theme->light ? 0x60 : 0x14);
      gfx_fill_rounded_rect(dst, stride, clip,
                            (rect_t){r.x - CELL_PAD, p.y + CELL_INSET,
                                     r.w + 2 * CELL_PAD, p.h - 2 * CELL_INSET},
                            CELL_RADIUS, (a << 24) | 0x00FFFFFF);
    }

    /* Un único blit: el icono ya lleva su sombra y el alfa premultiplicado. */
    gfx_blit_scaled_premul(dst, stride, clip, r.x, r.y, r.w, r.h,
                           it->dock_icon, S, S);

    /* Pulsado: se oscurece mientras el botón está abajo. */
    if (it == D.pressed)
      gfx_blit_scaled_premul(dst, stride, clip, r.x, r.y, r.w, r.h,
                             silhouette(it, 0x60), S, S);

    /* Indicador de app abierta: barrita bajo el icono, larga en la activa y
     * corta en las demás (tenue mientras un lanzador se está abriendo), partida
     * en una marca por ventana, hasta cuatro. Un lanzador sin ventanas no lleva. */
    if ((!it->pinned && !it->recent) || it->win_count > 0 || it->launching > 0) {
      const uint32_t ink = AURORA_TEXT_PRIMARY & 0x00FFFFFF;
      uint32_t col = (it->is_active ? 0xFF000000 : 0x90000000) | ink;
      if ((it->pinned || it->recent) && it->win_count == 0)
        col = 0x50000000 | ink;
      const int marks = imax(1, imin(4, compositor_item_windows(it)));
      const float half = (it->is_active ? 7.0f : 2.0f) / (float)marks;
      const float step = 2.0f * half + 6.0f, cy = (float)(p.y + p.h) - 9.5f;
      for (int k = 0; k < marks; k++) {
        float cx = (float)r.x + r.w / 2.0f + ((float)k - (marks - 1) / 2.0f) * step;
        gfx_draw_capsule(dst, stride, clip, cx - half, cy, cx + half, cy, 1.5f, col);
      }
    }
  }

  /* Tooltip sobre el icono bajo el cursor (geometría de dock_update). */
  if (D.tip.w > 0 && D.hover >= 0) {
    rect_t tr = D.tip;
    gfx_glass_panel(dst, stride, clip, tr, 8, AURORA_TOOLTIP_TINT,
                    TIP_BLUR, AURORA_GLASS_SAT, D.scratch, D.scratch_px);
    gfx_draw_string(dst, stride, clip, tr.x + 11,
                    gfx_text_center_y(FONT_ID_MAIN_REGULAR, tr.y, tr.h),
                    D.slots[D.hover].item->label, AURORA_TEXT_PRIMARY,
                    FONT_ID_MAIN_REGULAR);
  }
}
