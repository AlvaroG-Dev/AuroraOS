// user/lib/aurora_ui.h — biblioteca de interfaz común de las apps nativas.
//
// Solo cabecera (static inline), para las apps de user/glibc/apps que se
// compilan de un solo fichero. Ponla DESPUÉS de syscall.h, font_system.h y
// text_aa.h. Reúne lo que antes cada app llevaba copiado:
//
//   * Tipografía: Inter 14 (font_system_ui / font_system_ui_bold) para todo
//     el texto de interfaz. La mono queda para terminal y editor.
//   * Colores: paleta común (claro/oscuro) y los colores semánticos de los
//     avisos (error, advertencia, información, pregunta, correcto).
//   * Iconos: la familia de iconos de los diálogos, dibujados como vectores
//     antialiasados (baldosa redondeada de color + glifo blanco, mismo
//     lenguaje que los iconos de las apps). Valen a cualquier tamaño.
//   * Diálogos estándar modales: aui_error, aui_warning, aui_info,
//     aui_confirm, aui_ask. Cada uno abre una ventana fija, centrada, con el
//     icono de su tipo, un título en negrita, el detalle y los botones.
//
// Diseño: colores sólidos, sin degradados; el verde aurora solo es identidad.
#pragma once
#include "font_aa.h"
#include "font_system.h"
#include "text_aa.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define AUI_TITLEBAR_H 38 // = AURORA_TITLEBAR_HEIGHT (kernel/gfx/theme.h)

// ---------------------------------------------------------------------------
// Paleta común
// ---------------------------------------------------------------------------
typedef struct {
  uint32_t bg;      // fondo de ventana
  uint32_t panel;   // tarjetas / barras
  uint32_t line;    // filetes
  uint32_t text;    // texto principal
  uint32_t dim;     // texto secundario
  uint32_t field;   // campos y botones neutros
  uint32_t hover;   // botón neutro con el puntero encima
  uint32_t press;   // botón neutro pulsado
} aui_pal_t;

static const aui_pal_t AUI_PAL_DARK = {0xFF1E1E1E, 0xFF262628, 0xFF38383B,
                                       0xFFFFFFFF, 0xFFA3A3A8, 0xFF2E2E31,
                                       0xFF38383B, 0xFF444448};
static const aui_pal_t AUI_PAL_LIGHT = {0xFFF4F7F5, 0xFFFFFFFF, 0xFFDCE2DF,
                                        0xFF14211B, 0xFF5F6E66, 0xFFE6EBE8,
                                        0xFFDCE2DF, 0xFFC9D1CD};

static inline const aui_pal_t *aui_pal(void) {
  return (sys_theme_get() & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
}

// Colores semánticos (los mismos en claro y oscuro, glifo siempre blanco).
enum { AUI_ERROR = 0, AUI_WARNING, AUI_INFO, AUI_QUESTION, AUI_OK };
static inline uint32_t aui_kind_color(int kind) {
  switch (kind) {
  case AUI_ERROR:    return 0xFFE5533A; // = cerrar del semáforo, un punto más hondo
  case AUI_WARNING:  return 0xFFE59A12;
  case AUI_INFO:     return 0xFF3B8FEA; // = minimizar del semáforo
  case AUI_QUESTION: return 0xFF17A3A8; // turquesa de la identidad
  default:           return 0xFF2DA66B;
  }
}
static inline const char *aui_kind_title(int kind) {
  switch (kind) {
  case AUI_ERROR:    return "Error";
  case AUI_WARNING:  return "Advertencia";
  case AUI_INFO:     return "Información";
  case AUI_QUESTION: return "Pregunta";
  default:           return "Listo";
  }
}

// ---------------------------------------------------------------------------
// Lienzo y primitivas
// ---------------------------------------------------------------------------
typedef struct {
  uint32_t *px;
  int w, h;
} aui_canvas_t;

static inline void aui_blend(aui_canvas_t *c, int x, int y, uint32_t rgb,
                             uint32_t a) {
  if (x < 0 || y < 0 || x >= c->w || y >= c->h || !a)
    return;
  if (a >= 255) {
    c->px[y * c->w + x] = 0xFF000000u | (rgb & 0xFFFFFF);
    return;
  }
  uint32_t d = c->px[y * c->w + x];
  uint32_t r = (((rgb >> 16) & 0xFF) * a + ((d >> 16) & 0xFF) * (255 - a)) / 255;
  uint32_t g = (((rgb >> 8) & 0xFF) * a + ((d >> 8) & 0xFF) * (255 - a)) / 255;
  uint32_t b = ((rgb & 0xFF) * a + (d & 0xFF) * (255 - a)) / 255;
  c->px[y * c->w + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
}
#include "aurora_icons.h" // iconos del initrd (/system/icons/ui)

// ---- Portapapeles en campos de una línea ----
// Primera línea del portapapeles sin caracteres de control ni un carácter UTF-8
// cortado al final. Devuelve los bytes puestos en `out` (acabado en 0).
static inline int aui_clip_line(char *out, int cap) {
  int n = sys_clip_get(out, cap - 1), k = 0;
  if (n > cap - 1)
    n = cap - 1;
  for (int i = 0; i < n; i++) {
    unsigned char c = (unsigned char)out[i];
    if ((c == '\n' || c == '\r') && k)
      break;
    if (c >= 0x20 && c != 0x7F)
      out[k++] = (char)c;
  }
  int s = k;
  while (s > 0 && ((unsigned char)out[s - 1] & 0xC0) == 0x80)
    s--;
  if (s > 0 && (unsigned char)out[s - 1] >= 0xC0) {
    unsigned char l = (unsigned char)out[s - 1];
    int need = l >= 0xF0 ? 4 : l >= 0xE0 ? 3 : 2;
    if (k - (s - 1) < need)
      k = s - 1;
  }
  out[k] = 0;
  return k;
}
// Orden Copiar/Pegar/... de la barra de menús (o Ctrl+Mayús+C/V) como la tecla
// que ya entienden los campos; 0 si no es de edición.
static inline int aui_menu_key(int cmd) {
  return cmd == MENU_CMD_COPY ? 3 : cmd == MENU_CMD_PASTE ? 0x16 : cmd == MENU_CMD_CUT ? 0x18
         : cmd == MENU_CMD_SELALL ? 1 : 0;
}

// Mezcla opaca de dos colores: t = 0 devuelve `a`, 255 devuelve `b`.
static inline uint32_t aui_mix(uint32_t a, uint32_t b, int t) {
  uint32_t r = (((a >> 16) & 0xFF) * (255 - t) + ((b >> 16) & 0xFF) * t) / 255;
  uint32_t g = (((a >> 8) & 0xFF) * (255 - t) + ((b >> 8) & 0xFF) * t) / 255;
  uint32_t bl = ((a & 0xFF) * (255 - t) + (b & 0xFF) * t) / 255;
  return 0xFF000000u | (r << 16) | (g << 8) | bl;
}

static inline void aui_fill(aui_canvas_t *c, int x, int y, int w, int h,
                            uint32_t rgb) {
  int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
  int x1 = x + w > c->w ? c->w : x + w, y1 = y + h > c->h ? c->h : y + h;
  for (int j = y0; j < y1; j++)
    for (int i = x0; i < x1; i++)
      c->px[j * c->w + i] = 0xFF000000u | (rgb & 0xFFFFFF);
}

static inline float aui_sqrt(float v) { return __builtin_sqrtf(v); }
static inline float aui_clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

// Cobertura (0..255) del píxel (i, j) de una esquina de radio r, contando
// desde la esquina exterior hacia dentro.
static inline uint32_t aui_corner_cov(int r, int i, int j) {
  float dx = (float)(r - i) - 0.5f, dy = (float)(r - j) - 0.5f;
  return (uint32_t)(aui_clamp01((float)r + 0.5f - aui_sqrt(dx * dx + dy * dy)) * 255.0f);
}
// *d pasa hacia c según cov, los cuatro canales (ventanas con alfa incluidas).
static inline void aui_mix_px(uint32_t *d, uint32_t c, uint32_t cov) {
  uint32_t o = 0;
  for (int s = 0; s < 32; s += 8)
    o |= ((((c >> s) & 0xFF) * cov + ((*d >> s) & 0xFF) * (255 - cov)) / 255) << s;
  *d = o;
}
// Las cuatro esquinas suavizadas de un rectángulo, sobre un búfer ARGB suelto.
static inline void aui_corners(uint32_t *px, int pw, int ph, int x, int y, int w,
                               int h, int r, uint32_t c) {
  for (int j = 0; j < r; j++)
    for (int i = 0; i < r; i++) {
      uint32_t cov = aui_corner_cov(r, i, j);
      if (!cov)
        continue;
      int xs[2] = {x + i, x + w - 1 - i}, ys[2] = {y + j, y + h - 1 - j};
      for (int k = 0; k < 4; k++) {
        int px_ = xs[k & 1], py_ = ys[k >> 1];
        if (px_ >= 0 && py_ >= 0 && px_ < pw && py_ < ph)
          aui_mix_px(&px[py_ * pw + px_], c, cov);
      }
    }
}

// Rectángulo con esquinas redondeadas antialiasadas (radio r).
static inline void aui_fill_round(aui_canvas_t *c, int x, int y, int w, int h,
                                  int r, uint32_t rgb) {
  if (r * 2 > w) r = w / 2;
  if (r * 2 > h) r = h / 2;
  if (r <= 0) {
    aui_fill(c, x, y, w, h, rgb);
    return;
  }
  aui_fill(c, x + r, y, w - 2 * r, h, rgb);
  aui_fill(c, x, y + r, r, h - 2 * r, rgb);
  aui_fill(c, x + w - r, y + r, r, h - 2 * r, rgb);
  for (int j = 0; j < r; j++)
    for (int i = 0; i < r; i++) {
      float dx = (float)(r - i) - 0.5f, dy = (float)(r - j) - 0.5f;
      float cov = aui_clamp01((float)r + 0.5f - aui_sqrt(dx * dx + dy * dy));
      uint32_t a = (uint32_t)(cov * 255.0f);
      aui_blend(c, x + i, y + j, rgb, a);
      aui_blend(c, x + w - 1 - i, y + j, rgb, a);
      aui_blend(c, x + i, y + h - 1 - j, rgb, a);
      aui_blend(c, x + w - 1 - i, y + h - 1 - j, rgb, a);
    }
}

// Segmento con extremos redondos y grosor th (en píxeles), antialiasado.
static inline void aui_line(aui_canvas_t *c, float x0, float y0, float x1,
                            float y1, float th, uint32_t rgb) {
  float hw = th * 0.5f;
  int bx0 = (int)(x0 < x1 ? x0 : x1) - (int)hw - 2;
  int bx1 = (int)(x0 > x1 ? x0 : x1) + (int)hw + 3;
  int by0 = (int)(y0 < y1 ? y0 : y1) - (int)hw - 2;
  int by1 = (int)(y0 > y1 ? y0 : y1) + (int)hw + 3;
  float vx = x1 - x0, vy = y1 - y0, len2 = vx * vx + vy * vy;
  for (int j = by0; j < by1; j++)
    for (int i = bx0; i < bx1; i++) {
      float px = (float)i + 0.5f - x0, py = (float)j + 0.5f - y0;
      float t = len2 > 0 ? (px * vx + py * vy) / len2 : 0;
      t = aui_clamp01(t);
      float dx = px - t * vx, dy = py - t * vy;
      float cov = aui_clamp01(hw + 0.5f - aui_sqrt(dx * dx + dy * dy));
      if (cov > 0)
        aui_blend(c, i, j, rgb, (uint32_t)(cov * 255.0f));
    }
}

// Círculo relleno antialiasado.
static inline void aui_disc(aui_canvas_t *c, float cx, float cy, float r,
                            uint32_t rgb) {
  aui_line(c, cx, cy, cx, cy, r * 2.0f, rgb);
}

// ---------------------------------------------------------------------------
// Iconos de la familia de diálogos
// ---------------------------------------------------------------------------
// Baldosa de `size` px con su esquina superior izquierda en (x, y): fondo del
// color del tipo y glifo blanco (✕, !, i, ?, ✓).
static inline void aui_icon(aui_canvas_t *c, int x, int y, int size, int kind) {
  const uint32_t W = 0xFFFFFFFF;
  float s = (float)size;
  aui_fill_round(c, x, y, size, size, size * 30 / 100, aui_kind_color(kind));
  {
    // Glifo del tema guardado en el initrd; si falta, se dibuja el vectorial.
    static const char *const gl[] = {"sim-window-close", "sim-dialog-warning", "sim-help-about",
                                     "sim-dialog-question", "sim-object-select"};
    int g = kind == AUI_ERROR ? 0 : kind == AUI_WARNING ? 1 : kind == AUI_INFO ? 2 : kind == AUI_QUESTION ? 3 : 4;
    int gs = size * 56 / 100;
    if (aic_get(gl[g], gs)) {
      aic_draw(c, gl[g], x + (size - gs) / 2, y + (size - gs) / 2, gs, W);
      return;
    }
  }
  float ox = (float)x, oy = (float)y;
  float th = s * 0.105f; // grosor del trazo
  switch (kind) {
  case AUI_ERROR:
    aui_line(c, ox + s * .33f, oy + s * .33f, ox + s * .67f, oy + s * .67f, th, W);
    aui_line(c, ox + s * .67f, oy + s * .33f, ox + s * .33f, oy + s * .67f, th, W);
    break;
  case AUI_WARNING:
    aui_line(c, ox + s * .5f, oy + s * .27f, ox + s * .5f, oy + s * .56f, th * 1.05f, W);
    aui_disc(c, ox + s * .5f, oy + s * .72f, th * .62f, W);
    break;
  case AUI_INFO:
    aui_disc(c, ox + s * .5f, oy + s * .28f, th * .62f, W);
    aui_line(c, ox + s * .5f, oy + s * .44f, ox + s * .5f, oy + s * .73f, th * 1.05f, W);
    break;
  case AUI_QUESTION: {
    // Gancho del interrogante: arco de 270 grados + rabillo, y el punto.
    float cx = ox + s * .5f, cy = oy + s * .385f, rr = s * .145f;
    float px = cx - rr, py = cy;
    for (int k = 1; k <= 18; k++) {
      float a = 3.14159265f + (float)k * (3.14159265f * 1.42f / 18.0f);
      float nx = cx + rr * __builtin_cosf(a), ny = cy + rr * __builtin_sinf(a);
      aui_line(c, px, py, nx, ny, th, W);
      px = nx;
      py = ny;
    }
    aui_line(c, px, py, ox + s * .5f, oy + s * .595f, th, W);
    aui_disc(c, ox + s * .5f, oy + s * .75f, th * .62f, W);
    break;
  }
  default: // AUI_OK
    aui_line(c, ox + s * .30f, oy + s * .52f, ox + s * .45f, oy + s * .66f, th, W);
    aui_line(c, ox + s * .45f, oy + s * .66f, ox + s * .71f, oy + s * .35f, th, W);
    break;
  }
}

// Símbolos de botón (flechas, +, -) dibujados con trazo: más limpios que "<" o "^".
enum { AUI_SYM_LEFT, AUI_SYM_RIGHT, AUI_SYM_UP, AUI_SYM_PLUS, AUI_SYM_MINUS };
static inline void aui_symbol(aui_canvas_t *c, int kind, float cx, float cy,
                              float r, uint32_t rgb) {
  const float th = 1.8f;
  switch (kind) {
  case AUI_SYM_LEFT:
    aui_line(c, cx + r * .4f, cy - r, cx - r * .4f, cy, th, rgb);
    aui_line(c, cx - r * .4f, cy, cx + r * .4f, cy + r, th, rgb);
    break;
  case AUI_SYM_RIGHT:
    aui_line(c, cx - r * .4f, cy - r, cx + r * .4f, cy, th, rgb);
    aui_line(c, cx + r * .4f, cy, cx - r * .4f, cy + r, th, rgb);
    break;
  case AUI_SYM_UP:
    aui_line(c, cx - r, cy + r * .4f, cx, cy - r * .4f, th, rgb);
    aui_line(c, cx, cy - r * .4f, cx + r, cy + r * .4f, th, rgb);
    break;
  case AUI_SYM_PLUS:
    aui_line(c, cx, cy - r, cx, cy + r, th, rgb);
    /* fallthrough */
  case AUI_SYM_MINUS:
    aui_line(c, cx - r, cy, cx + r, cy, th, rgb);
    break;
  }
}

// ---------------------------------------------------------------------------
// Texto
// ---------------------------------------------------------------------------
static inline int aui_text(aui_canvas_t *c, int x, int y, const char *s,
                           uint32_t rgb, const font_aa_t *f) {
  return ui_draw_text(c->px, c->w, c->w, c->h, x, y, s, rgb & 0xFFFFFF, f);
}

// Texto en negrita: la tabla Inter Bold real (font_system_ui_bold).
static inline void aui_text_bold(aui_canvas_t *c, int x, int y, const char *s,
                                 uint32_t rgb, const font_aa_t *f) {
  aui_text(c, x, y, s, rgb, f);
}

// Tinta real de `s`: x del primer píxel (respecto al origen del texto) y
// anchura hasta el último. Sirve para centrar de verdad en horizontal.
static inline void aui_text_ink(const font_aa_t *f, const char *s, int *x0, int *w) {
  int t64 = 0, acc, first = 1, left = 0, right = 0;
  while (*s) {
    uint32_t cp = ui_utf8_next(&s);
    const glyph_aa_t *g = ui_resolve_glyph(f, cp, &acc);
    int total = (t64 + 32) >> 6;
    if (g->width) {
      if (first) {
        left = total + g->bearing_x;
        first = 0;
      }
      right = total + g->bearing_x + g->width;
    }
    t64 += ui_adv64(f, cp);
  }
  *x0 = left;
  *w = right - left;
}

// Desplazamiento (px) para que un texto colocado con la celda de la fuente
// centrada (y = centro - altura/2) quede centrado de verdad por la altura de
// las mayúsculas: restarlo a la y de ese texto.
static inline int aui_cap_shift(const font_aa_t *f) {
  const glyph_aa_t *H = &f->glyphs['H'];
  int cap_top = f->height - H->bearing_y;
  return (2 * cap_top + H->height - f->height + 1) / 2;
}

// Texto centrado en el rectángulo (x, y, w, h): horizontal por su tinta y
// vertical por la altura de las mayúsculas (no por la celda de la fuente).
static inline void aui_text_centered(aui_canvas_t *c, int x, int y, int w, int h,
                                     const char *s, uint32_t rgb, const font_aa_t *f) {
  const glyph_aa_t *H = &f->glyphs['H'];
  int cap_top = f->height - H->bearing_y, cap_h = H->height;
  int ix, iw;
  aui_text_ink(f, s, &ix, &iw);
  aui_text(c, x + (w - iw) / 2 - ix, y + (h - cap_h) / 2 - cap_top, s, rgb, f);
}

// Parte `s` en líneas de a lo sumo `maxw` px (por palabras; respeta '\n').
// Devuelve las líneas escritas en starts/lens (máx. `max`).
static inline int aui_wrap(const font_aa_t *f, const char *s, int maxw,
                           const char **starts, int *lens, int max) {
  int n = 0;
  const char *p = s;
  while (*p && n < max) {
    const char *line = p, *last_break = NULL;
    int w = 0;
    while (*p && *p != '\n') {
      const char *q = p;
      uint32_t cp = ui_utf8_next(&q);
      int adv = ui_adv64(f, cp);
      if (w + adv > maxw * 64 && p > line) {
        if (last_break)
          p = last_break;
        break;
      }
      w += adv;
      if (cp == ' ')
        last_break = q;
      p = q;
    }
    int len = (int)(p - line);
    // Quita el espacio sobrante al final de la línea.
    int vis = len;
    while (vis > 0 && line[vis - 1] == ' ')
      vis--;
    starts[n] = line;
    lens[n++] = vis;
    if (*p == '\n')
      p++;
    else
      while (*p == ' ')
        p++;
  }
  return n;
}

// Como aui_text, pero si `s` no cabe en `maxw` px lo acaba en "…". Devuelve la
// anchura dibujada. Para nombres, rutas y todo lo que venga de fuera.
static inline int aui_text_fit(aui_canvas_t *c, int x, int y, int maxw,
                               const char *s, uint32_t rgb, const font_aa_t *f) {
  int w = ui_text_width(f, s);
  if (w <= maxw || maxw <= 0) {
    if (maxw > 0)
      aui_text(c, x, y, s, rgb, f);
    return maxw > 0 ? w : 0;
  }
  int lim = (maxw - ui_text_width(f, "\xE2\x80\xA6")) * 64, t = 0;
  const char *p = s;
  while (*p) {
    const char *q = p;
    int a = ui_adv64(f, ui_utf8_next(&q));
    if (t + a > lim)
      break;
    t += a;
    p = q;
  }
  char tmp[512];
  int n = (int)(p - s) < 500 ? (int)(p - s) : 500;
  while (n > 0 && s[n - 1] == ' ')
    n--;
  memcpy(tmp, s, (size_t)n);
  memcpy(tmp + n, "\xE2\x80\xA6", 4);
  aui_text(c, x, y, tmp, rgb, f);
  return maxw;
}

// Texto a una línea dentro de (x, y, w, h): centrado en vertical por las
// mayúsculas y recortado con "…". `right` lo alinea a la derecha.
static inline void aui_text_box(aui_canvas_t *c, int x, int y, int w, int h,
                                const char *s, uint32_t rgb, const font_aa_t *f,
                                int right) {
  const glyph_aa_t *H = &f->glyphs['H'];
  int ty = y + (h - H->height) / 2 - (f->height - H->bearing_y);
  int tw = ui_text_width(f, s);
  aui_text_fit(c, right && tw < w ? x + w - tw : x, ty, w, s, rgb, f);
}

// ---------------------------------------------------------------------------
// Lienzo que cambia de tamaño con la ventana
// ---------------------------------------------------------------------------
// Con WINSRV_EV_RESIZE: aui_canvas_resize(&cv, ev.x, ev.y) y volver a dibujar.
// Devuelve 0 si no hay memoria (el lienzo se queda como estaba).
static inline int aui_canvas_resize(aui_canvas_t *c, int w, int h) {
  if (w < 1 || h < 1 || w > 4096 || h > 4096)
    return 0;
  uint32_t *n = (uint32_t *)malloc((size_t)w * (size_t)h * 4);
  if (!n)
    return 0;
  free(c->px);
  c->px = n;
  c->w = w;
  c->h = h;
  return 1;
}

// ---------------------------------------------------------------------------
// Botones, barras y gráficas
// ---------------------------------------------------------------------------
enum { AUI_BTN_NORMAL, AUI_BTN_PRIMARY, AUI_BTN_DANGER, AUI_BTN_OFF };

// Botón estándar: icono simbólico opcional + texto, centrados juntos.
static inline void aui_cmd(aui_canvas_t *c, int x, int y, int w, int h,
                              const char *icon, const char *label, int style,
                              int hover, uint32_t accent) {
  const aui_pal_t *P = aui_pal();
  const font_aa_t *f = font_system_ui();
  uint32_t bg = hover ? P->hover : P->field, fg = P->text;
  if (style == AUI_BTN_PRIMARY) {
    bg = hover ? aui_mix(accent, 0xFFFFFFFF, 28) : accent;
    fg = 0xFFFFFFFF;
  } else if (style == AUI_BTN_DANGER) {
    uint32_t red = aui_kind_color(AUI_ERROR);
    bg = hover ? red : aui_mix(P->field, red, 40);
    fg = hover ? 0xFFFFFFFF : red;
  } else if (style == AUI_BTN_OFF) {
    bg = P->field;
    fg = aui_mix(P->field, P->dim, 150);
  }
  aui_fill_round(c, x, y, w, h, 9, bg);
  int has = label && label[0], tw = has ? ui_text_width(f, label) : 0;
  int iw = icon ? 16 : 0, gap = icon && has ? 8 : 0;
  int room = w - 16 - iw - gap;
  if (tw > room)
    tw = room;
  int x0 = x + (w - iw - gap - tw) / 2;
  if (icon)
    aic_draw(c, icon, x0, y + (h - 16) / 2, 16, fg);
  if (has)
    aui_text_box(c, x0 + iw + gap, y, tw, h, label, fg, f, 0);
}
// Anchura cómoda para ese botón.
static inline int aui_cmd_w(const char *icon, const char *label) {
  int has = label && label[0];
  return (has ? ui_text_width(font_system_ui(), label) + 28 : 18) + (icon ? 16 + (has ? 8 : 0) : 0);
}

// Barra de progreso o de ocupación (pct 0..100).
static inline void aui_meter(aui_canvas_t *c, int x, int y, int w, int h, int pct,
                             uint32_t track, uint32_t col) {
  aui_fill_round(c, x, y, w, h, h / 2, track);
  if (pct > 100)
    pct = 100;
  int fw = w * pct / 100;
  if (pct > 0)
    aui_fill_round(c, x, y, fw < h ? h : fw, h, h / 2, col);
}

// Barra de desplazamiento fina en (x, y, h): `total` filas, `vis` a la vista,
// `pos` la primera. No dibuja nada si cabe todo.
static inline void aui_scrollbar(aui_canvas_t *c, int x, int y, int h, int total,
                                 int vis, int pos, uint32_t col) {
  if (total <= vis || total <= 0 || h < 30)
    return;
  int hh = h * vis / total;
  if (hh < 28)
    hh = 28;
  int max = total - vis;
  aui_fill_round(c, x, y + (h - hh) * (pos > max ? max : pos) / max, 6, hh, 3, col);
}

// ---------------------------------------------------------------------------
// Menú contextual (clic derecho) dentro de la propia ventana
// ---------------------------------------------------------------------------
// aui_menu_open(&m, &cv, x, y) con m.item[] y m.n rellenos; aui_menu_draw al
// final del repintado; aui_menu_hit devuelve la opción bajo el puntero o -1.
// Una opción con text "" es una línea de separación.
typedef struct {
  struct { const char *icon, *text; int id, off; } item[12];
  int n, x, y, w, h, open, hover;
} aui_menu_t;
#define AUI_MENU_ROW 32
static inline int aui__menu_row_h(const aui_menu_t *m, int i) {
  return m->item[i].text[0] ? AUI_MENU_ROW : 9;
}
static inline void aui_menu_add(aui_menu_t *m, const char *icon, const char *text, int id, int off) {
  if (m->n < 12) {
    m->item[m->n].icon = icon;
    m->item[m->n].text = text;
    m->item[m->n].id = id;
    m->item[m->n++].off = off;
  }
}
static inline void aui_menu_open(aui_menu_t *m, const aui_canvas_t *c, int x, int y) {
  m->w = 150;
  m->h = 12;
  for (int i = 0; i < m->n; i++) {
    int w = ui_text_width(font_system_ui(), m->item[i].text) + 66;
    m->w = w > m->w ? w : m->w;
    m->h += aui__menu_row_h(m, i);
  }
  m->x = x + m->w > c->w - 4 ? c->w - 4 - m->w : x;
  m->y = y + m->h > c->h - 4 ? c->h - 4 - m->h : y;
  if (m->x < 2) m->x = 2;
  if (m->y < 2) m->y = 2;
  m->hover = -1;
  m->open = 1;
}
static inline int aui_menu_hit(const aui_menu_t *m, int x, int y) {
  if (!m->open || x < m->x || x >= m->x + m->w)
    return -1;
  for (int i = 0, yy = m->y + 6; i < m->n; yy += aui__menu_row_h(m, i++))
    if (y >= yy && y < yy + aui__menu_row_h(m, i))
      return m->item[i].text[0] && !m->item[i].off ? i : -1;
  return -1;
}
static inline void aui_menu_draw(aui_canvas_t *c, const aui_menu_t *m) {
  if (!m->open)
    return;
  const aui_pal_t *P = aui_pal();
  aui_fill_round(c, m->x - 1, m->y - 1, m->w + 2, m->h + 2, 12, P->line);
  aui_fill_round(c, m->x, m->y, m->w, m->h, 11, P->panel);
  for (int i = 0, y = m->y + 6; i < m->n; y += aui__menu_row_h(m, i++)) {
    if (!m->item[i].text[0]) {
      aui_fill(c, m->x + 12, y + 4, m->w - 24, 1, P->line);
      continue;
    }
    uint32_t fg = m->item[i].off ? aui_mix(P->panel, P->dim, 130) : P->text;
    if (m->hover == i)
      aui_fill_round(c, m->x + 6, y, m->w - 12, AUI_MENU_ROW, 8, P->hover);
    if (m->item[i].icon)
      aic_draw(c, m->item[i].icon, m->x + 16, y + 8, 16, m->item[i].off ? fg : P->dim);
    aui_text_box(c, m->x + 42, y, m->w - 54, AUI_MENU_ROW, m->item[i].text, fg, font_system_ui(), 0);
  }
}

// Área bajo una curva de n muestras `v` (0..max) y su línea encima, suavizadas
// columna a columna. Si `line` es 0 solo rellena.
static inline void aui_area(aui_canvas_t *c, int x, int y, int w, int h,
                            const float *v, int n, float max, uint32_t col,
                            int fill_a, float th) {
  if (n < 2 || w < 2 || max <= 0)
    return;
  float prev = 0, ph = (float)h - th;
  for (int i = 0; i < w; i++) {
    float p = (float)i * (float)(n - 1) / (float)(w - 1);
    int k = (int)p;
    if (k > n - 2)
      k = n - 2;
    float t = p - (float)k;
    float val = v[k] + (v[k + 1] - v[k]) * t;
    float top = th * 0.5f + ph * (1.0f - aui_clamp01(val / max)); // desde y
    int j0 = (int)top;
    for (int j = j0; j < h; j++) {
      float cov = aui_clamp01((float)(j + 1) - top);
      aui_blend(c, x + i, y + j, col, (uint32_t)(cov * (float)fill_a));
    }
    if (th > 0 && i > 0) {
      // Trazo: distancia al segmento entre columnas vecinas.
      float lo = prev < top ? prev : top, hi = prev < top ? top : prev;
      float d = top - prev, k2 = 1.0f / aui_sqrt(1.0f + d * d), mid = (top + prev) * 0.5f;
      for (int j = (int)(lo - th) - 1; j <= (int)(hi + th) + 1; j++) {
        if (j < 0 || j >= h)
          continue;
        float cy = (float)j + 0.5f, off = cy - mid;
        if (off < 0)
          off = -off;
        float cov = aui_clamp01(th * 0.5f + 0.5f - off * k2);
        if (cy > lo && cy < hi && cov < 1.0f && d * d > 1.0f)
          cov = cov > 0.75f ? cov : 0.75f;
        if (cov > 0)
          aui_blend(c, x + i, y + j, col, (uint32_t)(cov * 255.0f));
      }
    }
    prev = top;
  }
}

// ---------------------------------------------------------------------------
// Títulos y pantallas vacías
// ---------------------------------------------------------------------------
// Título grande de página. `y` es la parte alta de las mayúsculas.
static inline void aui_title(aui_canvas_t *c, int x, int y, const char *s,
                             uint32_t rgb) {
  const font_aa_t *f = font_system_ui_title();
  const glyph_aa_t *H = &f->glyphs['H'];
  aui_text(c, x, y - (f->height - H->bearing_y), s, rgb, f);
}

// Pantalla vacía centrada en (x, y, w, h): icono simbólico en un disco, título
// y explicación (se parte en líneas). Devuelve la y libre bajo el texto, para
// poner ahí el botón de la acción principal.
static inline int aui_empty(aui_canvas_t *c, int x, int y, int w, int h,
                            const char *icon, const char *title,
                            const char *text) {
  const aui_pal_t *P = aui_pal();
  const font_aa_t *fr = font_system_ui(), *ft = font_system_ui_title();
  const char *ls[4];
  int ll[4], tw = w - 48 > 420 ? 420 : w - 48;
  int n = text ? aui_wrap(fr, text, tw, ls, ll, 4) : 0;
  int lh = fr->height + 5, total = 72 + 20 + 24 + 8 + n * lh;
  int top = y + (h - total) / 2;
  aui_fill_round(c, x + w / 2 - 36, top, 72, 72, 36, P->field);
  aic_draw(c, icon, x + w / 2 - 17, top + 19, 34, P->dim);
  int ty = top + 92;
  aui_text_centered(c, x, ty, w, 24, title, P->text, ft);
  ty += 32;
  for (int i = 0; i < n; i++, ty += lh) {
    char tmp[160];
    int len = ll[i] < 159 ? ll[i] : 159;
    memcpy(tmp, ls[i], (size_t)len);
    tmp[len] = 0;
    aui_text_centered(c, x, ty, w, lh, tmp, P->dim, fr);
  }
  return ty + 14;
}

// ---------------------------------------------------------------------------
// Diálogo modal estándar
// ---------------------------------------------------------------------------
#define AUI_DLG_W 440
#define AUI_DLG_PAD 24
#define AUI_DLG_ICON 52
#define AUI_DLG_MAXBTN 4
#define AUI_DLG_MAXLINES 12

// Ventana de otro proceso sobre la que salen los diálogos (la pone `selector`).
static int aui_dlg_parent __attribute__((unused)) = -1;
static inline int aui__create_fixed_window(int w, int h, const char *title) {
  struct {
    uint32_t flags;
    char title[64];
  } req;
  memset(&req, 0, sizeof(req));
  req.flags = 1u << 5; // WIN_FLAGS_FIXED_SIZE
  snprintf(req.title, sizeof(req.title), "%s", title);
  uint32_t scr = sys_screen_size();
  int sw = (int)(scr >> 16), sh = (int)(scr & 0xFFFF);
  if (sw <= 0 || sh <= 0) {
    sw = 1024;
    sh = 768;
  }
  int x = (sw - w) / 2, y = (sh - h) / 3;
  if (x < 0) x = 0;
  if (y < 28) y = 28;
  int win = (int)syscall(ASYS_WIN_CREATE_EX, (uint64_t)x, (uint64_t)y, (uint64_t)w,
                         (uint64_t)h, (uint64_t)&req);
  // Siempre delante de la ventana que lo abre (si la hay), que queda bloqueada.
  if (win >= 0)
    sys_win_set_parent(win, aui_dlg_parent >= 0 ? aui_dlg_parent : WIN_PARENT_AUTO, 1);
  return win;
}

// Muestra un diálogo de tipo `kind` con título `heading` (negrita), detalle
// `body` (puede ser NULL) y botones `buttons` separados por '|' (de izquierda
// a derecha; el último es el principal por omisión). `def` = botón con Intro
// (-1: el último). `cancel` = botón que cuenta Esc y cerrar la ventana (-1:
// ninguno, se devuelve -1). Devuelve el índice del botón elegido.
static inline int aui_dialog(int kind, const char *heading, const char *body,
                             const char *buttons, int def, int cancel) {
  const font_aa_t *fr = font_system_ui(), *fb = font_system_ui_bold();
  if (!fr || !fb)
    return cancel;

  char blab[AUI_DLG_MAXBTN][40];
  int nb = 0;
  for (const char *p = buttons ? buttons : "Aceptar"; nb < AUI_DLG_MAXBTN;) {
    const char *e = strchr(p, '|');
    int len = e ? (int)(e - p) : (int)strlen(p);
    if (len > 39) len = 39;
    memcpy(blab[nb], p, (size_t)len);
    blab[nb][len] = 0;
    nb++;
    if (!e)
      break;
    p = e + 1;
  }
  if (def < 0 || def >= nb)
    def = nb - 1;

  const int tx = AUI_DLG_PAD + AUI_DLG_ICON + 18;
  const int tw = AUI_DLG_W - tx - AUI_DLG_PAD;
  const char *hs[AUI_DLG_MAXLINES], *bs[AUI_DLG_MAXLINES];
  int hl[AUI_DLG_MAXLINES], bl[AUI_DLG_MAXLINES];
  int nh = aui_wrap(fr, heading ? heading : "", tw, hs, hl, 4);
  int nbody = body && body[0] ? aui_wrap(fr, body, tw, bs, bl, AUI_DLG_MAXLINES) : 0;
  const int lh = fr->height + 5;
  int text_h = nh * (fb->height + 4) + (nbody ? 8 + nbody * lh : 0);
  int top_h = text_h > AUI_DLG_ICON ? text_h : AUI_DLG_ICON;
  const int btn_h = 34, btn_gap = 10;
  int ch = AUI_DLG_PAD + top_h + 24 + btn_h + 20; // alto del contenido
  int H = ch + AUI_TITLEBAR_H;

  uint32_t *px = (uint32_t *)malloc((size_t)AUI_DLG_W * ch * 4);
  if (!px)
    return cancel;
  int win = aui__create_fixed_window(AUI_DLG_W, H, aui_kind_title(kind));
  if (win < 0) {
    free(px);
    return cancel;
  }
  aui_canvas_t cv = {px, AUI_DLG_W, ch};

  // Geometría de los botones, alineados a la derecha.
  int bx[AUI_DLG_MAXBTN], bw[AUI_DLG_MAXBTN];
  int by = ch - 20 - btn_h;
  int total = 0;
  for (int i = 0; i < nb; i++) {
    bw[i] = ui_text_width(fr, blab[i]) + 36;
    if (bw[i] < 92) bw[i] = 92;
    total += bw[i] + (i ? btn_gap : 0);
  }
  int x = AUI_DLG_W - AUI_DLG_PAD - total;
  for (int i = 0; i < nb; i++) {
    bx[i] = x;
    x += bw[i] + btn_gap;
  }

  int hover = -1, pressed = -1, focus = def, dirty = 1, result = cancel;
  uint32_t theme_seen = sys_theme_get();
  for (;;) {
    if (dirty) {
      const aui_pal_t *P = (theme_seen & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
      aui_fill(&cv, 0, 0, AUI_DLG_W, ch, P->bg);
      aui_icon(&cv, AUI_DLG_PAD, AUI_DLG_PAD, AUI_DLG_ICON, kind);
      int ty = AUI_DLG_PAD + (top_h - text_h) / 2;
      for (int i = 0; i < nh; i++) {
        char tmp[256];
        int l = hl[i] < 255 ? hl[i] : 255;
        memcpy(tmp, hs[i], (size_t)l);
        tmp[l] = 0;
        aui_text_bold(&cv, tx, ty, tmp, P->text, fb);
        ty += fb->height + 4;
      }
      if (nbody)
        ty += 8;
      for (int i = 0; i < nbody; i++) {
        char tmp[256];
        int l = bl[i] < 255 ? bl[i] : 255;
        memcpy(tmp, bs[i], (size_t)l);
        tmp[l] = 0;
        aui_text(&cv, tx, ty, tmp, P->dim, fr);
        ty += lh;
      }
      for (int i = 0; i < nb; i++) {
        int primary = i == def;
        uint32_t bg = primary ? aui_kind_color(kind)
                              : (pressed == i ? P->press : hover == i ? P->hover : P->field);
        if (primary && pressed == i)
          bg = (bg & 0xFFFFFF) - 0x181818;
        else if (primary && hover == i)
          bg = (bg & 0xFFFFFF) + 0x101010;
        if (focus == i && !primary) // anillo de foco para Tab
          aui_fill_round(&cv, bx[i] - 2, by - 2, bw[i] + 4, btn_h + 4, 11, aui_kind_color(kind));
        aui_fill_round(&cv, bx[i], by, bw[i], btn_h, 9, bg);
        aui_text_centered(&cv, bx[i], by, bw[i], btn_h, blab[i],
                          primary ? 0xFFFFFFFF : P->text, fr);
      }
      sys_win_blit(win, 0, 0, AUI_DLG_W, ch, 0, 0, AUI_DLG_W, px);
      dirty = 0;
    }

    // Sin bloquear: así el diálogo también sigue el cambio claro/oscuro aunque
    // nadie toque nada (el sondeo del tema va al final del bucle).
    winsrv_event_t ev;
    if (sys_win_poll_event(win, &ev, 0) <= 0) {
      uint32_t th0 = sys_theme_get();
      if (th0 != theme_seen) {
        theme_seen = th0;
        dirty = 1;
      }
      struct pollfd pfd = {-1, 0, 0};
      poll(&pfd, 1, 30);
      continue;
    }
    if (ev.type == WINSRV_EV_CLOSE) {
      result = cancel;
      break;
    } else if (ev.type == WINSRV_EV_MOUSE) {
      int btn = (int)(ev.data & 0xFF);
      int released = (ev.data >> 8) & 1;
      int motion = (int)((ev.data >> 9) & 1);
      int hit = -1;
      for (int i = 0; i < nb; i++)
        if (ev.x >= bx[i] && ev.x < bx[i] + bw[i] && ev.y >= by && ev.y < by + btn_h)
          hit = i;
      if (motion || btn != 0) {
        if (hit != hover) {
          hover = hit;
          dirty = 1;
        }
        continue;
      }
      if (!released) {
        pressed = hit;
        dirty = 1;
      } else {
        if (hit >= 0 && hit == pressed) {
          result = hit;
          break;
        }
        pressed = -1;
        dirty = 1;
      }
    } else if (ev.type == WINSRV_EV_TTY_INPUT) {
      if (ev.x == 0x1B) { // Esc
        result = cancel;
        break;
      } else if (ev.x == '\r' || ev.x == '\n' || ev.x == ' ') {
        result = ev.x == ' ' ? focus : def;
        break;
      } else if (ev.x == '\t') {
        focus = (focus + 1) % nb;
        def = focus; // el botón con foco pasa a ser el de Intro
        dirty = 1;
      } else {
        // Inicial del botón: "S" abre "Sí", etc.
        int ch0 = ev.x | 0x20;
        for (int i = 0; i < nb; i++)
          if (((unsigned char)blab[i][0] | 0x20) == ch0) {
            result = i;
            goto done;
          }
      }
    } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
      pressed = -1;
      dirty = 1;
    }
    uint32_t th = sys_theme_get();
    if (th != theme_seen) {
      theme_seen = th;
      dirty = 1;
    }
  }
done:
  sys_win_destroy(win);
  free(px);
  return result;
}

// Atajos. Todos bloquean hasta que el usuario responde.
static inline void aui_error(const char *heading, const char *body) {
  aui_dialog(AUI_ERROR, heading, body, "Aceptar", 0, 0);
}
static inline void aui_warning(const char *heading, const char *body) {
  aui_dialog(AUI_WARNING, heading, body, "Aceptar", 0, 0);
}
static inline void aui_info(const char *heading, const char *body) {
  aui_dialog(AUI_INFO, heading, body, "Aceptar", 0, 0);
}
static inline void aui_ok(const char *heading, const char *body) {
  aui_dialog(AUI_OK, heading, body, "Aceptar", 0, 0);
}
// Pregunta de sí/no con botones propios: devuelve 1 si el usuario acepta.
static inline int aui_confirm(const char *heading, const char *body,
                              const char *cancel_label, const char *ok_label) {
  char b[96];
  snprintf(b, sizeof(b), "%s|%s", cancel_label ? cancel_label : "Cancelar",
           ok_label ? ok_label : "Aceptar");
  return aui_dialog(AUI_QUESTION, heading, body, b, 1, 0) == 1;
}
// Advertencia con confirmación (acciones que no se pueden deshacer).
static inline int aui_confirm_warning(const char *heading, const char *body,
                                      const char *ok_label) {
  char b[96];
  snprintf(b, sizeof(b), "Cancelar|%s", ok_label ? ok_label : "Continuar");
  return aui_dialog(AUI_WARNING, heading, body, b, 1, 0) == 1;
}
// Pregunta con varias salidas (p. ej. "No guardar|Cancelar|Guardar").
static inline int aui_ask(const char *heading, const char *body,
                          const char *buttons, int def, int cancel) {
  return aui_dialog(AUI_QUESTION, heading, body, buttons, def, cancel);
}
