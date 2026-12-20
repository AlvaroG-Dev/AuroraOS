/* bootloader/common/aurora_bootmenu.h
 *
 * Menu de arranque GRAFICO compartido por el cargador UEFI y el BIOS (stage2).
 * Se usa cuando aurora.conf lista otros sistemas (Windows, otra distro...).
 *
 *  - Freestanding, solo enteros de 32 bits: sin float, sin libgcc, sin libc.
 *  - Dibuja en un buffer en RAM (xRGB, 32 bpp) y vuelca solo las filas que
 *    cambian al framebuffer (la plataforma aporta present()).
 *  - UI solida sin degradados (el verde aurora solo en la identidad); cada
 *    sistema lleva su color. Fondo = el mismo del splash, asi la transicion
 *    menu -> splash -> escritorio es continua.
 *  - Texto: Inter 14 (regular/negrita) escalado con bilineal, acentos del
 *    espanol compuestos en tiempo de ejecucion (UTF-8).
 *  - Teclas: flechas / Inicio / Fin / AvPag / RePag, 1-9, Intro, Esc.
 *    Cuenta atras con barra de progreso; cualquier tecla la detiene.
 */
#ifndef AURORA_BOOTMENU_H
#define AURORA_BOOTMENU_H
#include "aurora_boot_font.h"
#include "aurora_splash_core.h"
#include <stdint.h>

#define ABM_MAX 10
#define ABM_NAME_MAX 48
#define ABM_DETAIL_MAX 112

enum { ABM_KIND_AURORA = 0, ABM_KIND_WINDOWS, ABM_KIND_LINUX, ABM_KIND_OTHER };

/* Codigos de tecla que devuelve plat->key(): 0 = nada; ASCII tal cual. */
enum {
  ABM_K_UP = 0x100,
  ABM_K_DOWN,
  ABM_K_HOME,
  ABM_K_END,
  ABM_K_PGUP,
  ABM_K_PGDN,
  ABM_K_ENTER,
  ABM_K_ESC,
  ABM_K_OTHER
};

typedef struct {
  int count;      /* entradas (la 0 es AuroraOS) */
  int def;        /* entrada que arranca sola */
  int timeout;    /* segundos; 0 = sin cuenta atras */
  const char *mode; /* "UEFI" o "BIOS" */
  int kind[ABM_MAX];
  char name[ABM_MAX][ABM_NAME_MAX];
  char detail[ABM_MAX][ABM_DETAIL_MAX];
} abm_model_t;

typedef struct {
  uint32_t (*key)(void);          /* codigo ABM_K_* o ASCII; 0 = sin tecla */
  void (*sleep_ms)(uint32_t ms);
  void (*present)(int y0, int y1); /* vuelca filas [y0,y1) de buf a pantalla */
  uint32_t *buf;                  /* w*h pixeles xRGB */
  int w, h;
} abm_plat_t;

/* ------------------------------------------------------------------ paleta */
#define ABM_C_SURF 0x0E1A1Eu
#define ABM_C_SURF_SEL 0x15262Cu
#define ABM_C_BORDER 0x203238u
#define ABM_C_TEXT 0xE6F2EEu
#define ABM_C_DIM 0x8CA19Eu
#define ABM_C_FAINT 0x55696Au
#define ABM_C_DARK 0x07100Eu
#define ABM_C_ERR 0xFF6A3Du
#define ABM_C_AURORA 0x3EE89Bu
#define ABM_C_WINDOWS 0x4DA3FFu
#define ABM_C_LINUX 0xF2B84Bu
#define ABM_C_OTHER 0x9AA7B0u

/* ---------------------------------------------------------------- estado */
static asp_t g_abm_s;
static abm_plat_t g_abm_p;
static int g_abm_cy0, g_abm_cy1; /* filas de recorte */
static int g_abm_sc;             /* escala de la UI en 1/16 */

#define ABM_S(v) (((v) * g_abm_sc + 8) >> 4)

ASP_FN uint32_t abm_isqrt(uint32_t v) {
  uint32_t r = 0, b = 1u << 30;
  while (b > v)
    b >>= 2;
  while (b) {
    if (v >= r + b) {
      v -= r + b;
      r = (r >> 1) + b;
    } else {
      r >>= 1;
    }
    b >>= 2;
  }
  return r;
}

ASP_FN int abm_min(int a, int b) { return a < b ? a : b; }
ASP_FN int abm_max(int a, int b) { return a > b ? a : b; }

ASP_FN int abm_len(const char *s) {
  int n = 0;
  while (s[n])
    n++;
  return n;
}

ASP_FN void abm_cpy(char *d, const char *s, int max) {
  int i = 0;
  for (; s[i] && i + 1 < max; i++)
    d[i] = s[i];
  d[i] = 0;
}

ASP_FN char abm_lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

ASP_FN int abm_has(const char *hay, const char *needle) {
  int nl = abm_len(needle);
  for (int i = 0; hay[i]; i++) {
    int j = 0;
    while (j < nl && hay[i + j] && abm_lc(hay[i + j]) == needle[j])
      j++;
    if (j == nl)
      return 1;
  }
  return 0;
}

/* Tipo de sistema segun el nombre de la entrada. */
ASP_FN int abm_kind_of(const char *name) {
  if (abm_has(name, "windows") || abm_has(name, "microsoft"))
    return ABM_KIND_WINDOWS;
  static const char *const lin[] = {"linux", "grub",   "ubuntu", "debian",
                                    "fedora", "arch",  "kali",   "mint",
                                    "lilo",  "suse",   "manjaro", "systemd",
                                    "refind", "gentoo", "centos", "pop",
                                    "elementary", "zorin", "nixos", 0};
  for (int i = 0; lin[i]; i++)
    if (abm_has(name, lin[i]))
      return ABM_KIND_LINUX;
  return ABM_KIND_OTHER;
}

ASP_FN uint32_t abm_accent(int kind) {
  switch (kind) {
  case ABM_KIND_AURORA:
    return ABM_C_AURORA;
  case ABM_KIND_WINDOWS:
    return ABM_C_WINDOWS;
  case ABM_KIND_LINUX:
    return ABM_C_LINUX;
  default:
    return ABM_C_OTHER;
  }
}

/* ------------------------------------------------------------ pixeles */
ASP_FN void abm_px(int x, int y, uint32_t col, uint32_t a) {
  if (a == 0 || x < 0 || x >= g_abm_p.w || y < g_abm_cy0 || y >= g_abm_cy1)
    return;
  uint32_t *d = &g_abm_p.buf[y * g_abm_p.w + x];
  *d = (a >= 255) ? (col | 0xFF000000u) : asp_mix(col, *d, a);
}

/* Fondo (mismo que el splash) en las filas del recorte. */
ASP_FN void abm_background(void) {
  for (int y = g_abm_cy0; y < g_abm_cy1; y++) {
    asp_row_t r;
    asp_row_begin(&g_abm_s, y, &r);
    uint32_t *d = &g_abm_p.buf[y * g_abm_p.w];
    for (int x = 0; x < g_abm_p.w; x++)
      d[x] = asp_bg_px(&g_abm_s, &r, x, y);
  }
}

/* Rectangulo redondeado con borde antialias. alpha 0..255. */
ASP_FN void abm_rrect(int x, int y, int w, int h, int r, uint32_t col,
                      uint32_t alpha) {
  if (w <= 0 || h <= 0)
    return;
  if (r * 2 > w)
    r = w / 2;
  if (r * 2 > h)
    r = h / 2;
  int ya = abm_max(y, g_abm_cy0), yb = abm_min(y + h, g_abm_cy1);
  uint32_t r16 = (uint32_t)r * 16;
  for (int yy = ya; yy < yb; yy++) {
    uint32_t inset = 0; /* en 1/16 px */
    if (r > 0) {
      int cy16 = yy * 16 + 8;
      int top = (y + r) * 16, bot = (y + h - r) * 16;
      uint32_t dy = 0;
      if (cy16 < top)
        dy = (uint32_t)(top - cy16);
      else if (cy16 > bot)
        dy = (uint32_t)(cy16 - bot);
      if (dy > 0) {
        if (dy > r16)
          dy = r16;
        inset = r16 - abm_isqrt(r16 * r16 - dy * dy);
      }
    }
    int k = (int)(inset >> 4);
    uint32_t f = inset & 15;
    int x0 = x + k, x1 = x + w - k;
    if (f) { /* pixel de borde con cobertura parcial */
      uint32_t cov = 16 - f;
      abm_px(x0, yy, col, alpha * cov >> 4);
      abm_px(x1 - 1, yy, col, alpha * cov >> 4);
      x0++;
      x1--;
    }
    if (x0 < 0)
      x0 = 0;
    if (x1 > g_abm_p.w)
      x1 = g_abm_p.w;
    if (alpha >= 255) {
      uint32_t *d = &g_abm_p.buf[yy * g_abm_p.w];
      for (int xx = x0; xx < x1; xx++)
        d[xx] = col | 0xFF000000u;
    } else {
      for (int xx = x0; xx < x1; xx++)
        abm_px(xx, yy, col, alpha);
    }
  }
}

ASP_FN void abm_rect(int x, int y, int w, int h, uint32_t col, uint32_t alpha) {
  abm_rrect(x, y, w, h, 0, col, alpha);
}

/* Trazo grueso con extremos redondos (distancia a un segmento). t16 = grosor
 * en 1/16 px. Solo para iconos pequenos. */
ASP_FN void abm_stroke(int ax, int ay, int bx, int by, int t16, uint32_t col) {
  int pad = (t16 >> 5) + 2;
  int x0 = abm_min(ax, bx) - pad, x1 = abm_max(ax, bx) + pad;
  int y0 = abm_max(abm_min(ay, by) - pad, g_abm_cy0);
  int y1 = abm_min(abm_max(ay, by) + pad, g_abm_cy1 - 1);
  int dx = bx - ax, dy = by - ay;
  int l2 = dx * dx + dy * dy;
  int half = t16 / 2;
  for (int y = y0; y <= y1; y++) {
    for (int x = x0; x <= x1; x++) {
      int px = x * 16 + 8 - ax * 16, py = y * 16 + 8 - ay * 16;
      int t = l2 ? ((px * dx + py * dy) * 16) / l2 : 0; /* 1/256 del segmento */
      if (t < 0)
        t = 0;
      if (t > 256)
        t = 256;
      int qx = px - (dx * t) / 16, qy = py - (dy * t) / 16;
      uint32_t d = abm_isqrt((uint32_t)(qx * qx + qy * qy));
      int c = half + 8 - (int)d; /* cobertura lineal de 1 px */
      if (c <= 0)
        continue;
      if (c > 16)
        c = 16;
      abm_px(x, y, col, (uint32_t)c * 255 >> 4);
    }
  }
}

/* Disco antialias. */
ASP_FN void abm_disc(int cx, int cy, int r, uint32_t col, uint32_t alpha) {
  abm_rrect(cx - r, cy - r, r * 2, r * 2, r, col, alpha);
}

/* ------------------------------------------------------------- mascaras */
ASP_FN int abm_a4(const uint8_t *p, int w, int h, int x, int y) {
  if (x < 0 || y < 0 || x >= w || y >= h)
    return 0;
  int i = y * w + x;
  uint8_t b = p[i >> 1];
  return ((i & 1) ? (b & 15) : (b >> 4)) * 17;
}

/* Muestreo bilineal (sx,sy en 1/4096 de pixel de origen, centro del pixel). */
ASP_FN uint32_t abm_bilin(const uint8_t *p, int w, int h, int sx, int sy) {
  sx -= 2048;
  sy -= 2048;
  int ix = sx >> 12, iy = sy >> 12;
  int fx = (sx >> 4) & 255, fy = (sy >> 4) & 255;
  int a00 = abm_a4(p, w, h, ix, iy), a10 = abm_a4(p, w, h, ix + 1, iy);
  int a01 = abm_a4(p, w, h, ix, iy + 1), a11 = abm_a4(p, w, h, ix + 1, iy + 1);
  int top = a00 * (256 - fx) + a10 * fx, bot = a01 * (256 - fx) + a11 * fx;
  return (uint32_t)((top * (256 - fy) + bot * fy) >> 16);
}

/* Dibuja una mascara 4-bit (nibbles, 2 px por byte desde `p`) de sw x sh en
 * el rectangulo destino (dx,dy,dw,dh). Si col1 != col0, degradado horizontal. */
ASP_FN void abm_mask(const uint8_t *p, int sw, int sh, int dx, int dy, int dw,
                     int dh, uint32_t col0, uint32_t col1) {
  if (dw <= 0 || dh <= 0)
    return;
  int stx = (sw * 4096) / dw, sty = (sh * 4096) / dh;
  int ya = abm_max(dy, g_abm_cy0), yb = abm_min(dy + dh, g_abm_cy1);
  for (int y = ya; y < yb; y++) {
    int sy = (y - dy) * sty + sty / 2;
    for (int x = dx; x < dx + dw; x++) {
      int sx = (x - dx) * stx + stx / 2;
      uint32_t a = abm_bilin(p, sw, sh, sx, sy);
      if (!a)
        continue;
      uint32_t c = col0;
      if (col1 != col0)
        c = asp_mix(col1, col0, (uint32_t)((x - dx) * 255 / (dw > 1 ? dw - 1 : 1)));
      abm_px(x, y, c, a);
    }
  }
}

ASP_FN void abm_emblem(int x, int y, int h) {
  int w = h * ASP_EMB_W / ASP_EMB_H;
  abm_mask(k_asp_emb, ASP_EMB_W, ASP_EMB_H, x, y, w, h, ASP_EMB_C0, ASP_EMB_C1);
}

/* ---------------------------------------------------------------- texto */
/* Devuelve el punto de codigo y avanza el puntero. */
ASP_FN uint32_t abm_utf8(const char **ps) {
  const unsigned char *s = (const unsigned char *)*ps;
  uint32_t c = *s++;
  if (c >= 0xC2 && c < 0xE0 && (*s & 0xC0) == 0x80) {
    c = ((c & 0x1F) << 6) | (*s & 0x3F);
    s++;
  } else if (c >= 0x80) {
    c = '?';
    while ((*s & 0xC0) == 0x80)
      s++;
  }
  *ps = (const char *)s;
  return c;
}

/* Descompone un punto de codigo: base ASCII y marca (0 = ninguna, 1 = agudo,
 * 2 = tilde, 3 = dieresis). */
ASP_FN uint32_t abm_decomp(uint32_t cp, int *mark) {
  *mark = 0;
  switch (cp) {
  case 0xE1: *mark = 1; return 'a';
  case 0xE9: *mark = 1; return 'e';
  case 0xED: *mark = 1; return 'i';
  case 0xF3: *mark = 1; return 'o';
  case 0xFA: *mark = 1; return 'u';
  case 0xC1: *mark = 1; return 'A';
  case 0xC9: *mark = 1; return 'E';
  case 0xCD: *mark = 1; return 'I';
  case 0xD3: *mark = 1; return 'O';
  case 0xDA: *mark = 1; return 'U';
  case 0xF1: *mark = 2; return 'n';
  case 0xD1: *mark = 2; return 'N';
  case 0xFC: *mark = 3; return 'u';
  case 0xDC: *mark = 3; return 'U';
  case 0xB7: return 0xB7; /* punto medio: se dibuja aparte */
  case 0xBF: return '?';
  case 0xA1: return '!';
  }
  return cp;
}

ASP_FN const abf_glyph_t *abm_glyph(const abf_font_t *f, uint32_t c) {
  if (c < 32 || c > 126)
    c = '?';
  return &f->g[c - 32];
}

/* Ancho en 1/16 de pixel a escala 1 (se multiplica por sc16/16 al final). */
ASP_FN int abm_text_w16(const abf_font_t *f, const char *s, int sc16) {
  int acc = 0;
  while (*s) {
    int mark;
    uint32_t c = abm_decomp(abm_utf8(&s), &mark);
    if (c == 0xB7)
      acc += 9 * sc16; /* punto medio */
    else
      acc += abm_glyph(f, c)->adv * sc16;
  }
  return acc;
}

ASP_FN int abm_text_w(const abf_font_t *f, const char *s, int sc16) {
  return (abm_text_w16(f, s, sc16) + 8) >> 4;
}

/* Marca de acento centrada en cx sobre la altura ytop (esquina superior). */
ASP_FN void abm_mark(int mark, int cx, int ytop, int sc16, uint32_t col) {
  static const uint8_t acute[3 * 3] = {0, 0, 15, 0, 15, 4, 15, 4, 0};
  static const uint8_t tilde[5 * 3] = {0, 12, 15, 4, 0, 14, 0, 0, 12, 15, 0, 0, 0, 0, 0};
  static const uint8_t diaer[5 * 2] = {15, 15, 0, 15, 15, 15, 15, 0, 15, 15};
  const uint8_t *m = acute;
  int mw = 3, mh = 3;
  if (mark == 2) { m = tilde; mw = 5; mh = 3; }
  if (mark == 3) { m = diaer; mw = 5; mh = 2; }
  int dw = mw * sc16 / 16, dh = mh * sc16 / 16;
  if (dw < 1) dw = 1;
  if (dh < 1) dh = 1;
  int x0 = cx - dw / 2;
  int stx = (mw * 4096) / dw, sty = (mh * 4096) / dh;
  for (int y = 0; y < dh; y++) {
    int yy = ytop + y;
    if (yy < g_abm_cy0 || yy >= g_abm_cy1)
      continue;
    for (int x = 0; x < dw; x++) {
      int sx = x * stx + stx / 2 - 2048, sy = y * sty + sty / 2 - 2048;
      int ix = sx >> 12, iy = sy >> 12, fx = (sx >> 4) & 255, fy = (sy >> 4) & 255;
#define MV(X, Y) (((X) < 0 || (Y) < 0 || (X) >= mw || (Y) >= mh) ? 0 : m[(Y) * mw + (X)] * 17)
      int a00 = MV(ix, iy), a10 = MV(ix + 1, iy), a01 = MV(ix, iy + 1), a11 = MV(ix + 1, iy + 1);
#undef MV
      int top = a00 * (256 - fx) + a10 * fx, bot = a01 * (256 - fx) + a11 * fx;
      abm_px(x0 + x, yy, col, (uint32_t)((top * (256 - fy) + bot * fy) >> 16));
    }
  }
}

/* Dibuja texto con la esquina izquierda x y la linea base en `base`.
 * sc16 = escala (16 = 1:1). */
ASP_FN void abm_text(const abf_font_t *f, int x, int base, const char *s,
                     uint32_t col, int sc16) {
  int acc = 0;
  /* si toda la linea esta fuera del recorte, no se hace nada */
  if (base - f->ascent * sc16 / 16 - 4 >= g_abm_cy1 ||
      base + f->descent * sc16 / 16 + 2 <= g_abm_cy0)
    return;
  int step = (16 * 4096) / sc16; /* pixeles de origen por pixel destino, 1/4096 */
  while (*s) {
    int mark;
    uint32_t c = abm_decomp(abm_utf8(&s), &mark);
    if (c == 0xB7) {
      int d = 2 * sc16 / 16 + 1;
      int cx = x + ((acc + 4 * sc16) >> 4);
      abm_rect(cx, base - 5 * sc16 / 16 - d / 2, d, d, col, 255);
      acc += 9 * sc16;
      continue;
    }
    const abf_glyph_t *g = abm_glyph(f, c);
    if (g->w && g->h) {
      int gx = x + ((acc + g->bx * sc16 + 8) >> 4);
      int gy = base - ((g->by * sc16 + 8) >> 4);
      int dw = (g->w * sc16 + 8) >> 4, dh = (g->h * sc16 + 8) >> 4;
      if (dw < 1) dw = 1;
      if (dh < 1) dh = 1;
      const uint8_t *bits = f->bits + g->off;
      int ya = abm_max(gy, g_abm_cy0), yb = abm_min(gy + dh, g_abm_cy1);
      for (int yy = ya; yy < yb; yy++) {
        int sy = (yy - gy) * step + step / 2;
        for (int xx = 0; xx < dw; xx++) {
          uint32_t a;
          if (sc16 == 16)
            a = (uint32_t)abm_a4(bits, g->w, g->h, xx, yy - gy);
          else
            a = abm_bilin(bits, g->w, g->h, xx * step + step / 2, sy);
          if (a)
            abm_px(gx + xx, yy, col, a);
        }
      }
    }
    if (mark) {
      int top_h = g->by; /* altura de la letra base */
      int mh = mark == 1 ? 3 : (mark == 2 ? 3 : 2);
      int cx = x + ((acc + (g->adv * sc16) / 2) >> 4);
      int ytop = base - ((top_h + mh + 2) * sc16 + 8) / 16;
      abm_mark(mark, cx, ytop, sc16, col);
    }
    acc += g->adv * sc16;
  }
}

ASP_FN void abm_text_c(const abf_font_t *f, int cx, int base, const char *s,
                       uint32_t col, int sc16) {
  abm_text(f, cx - abm_text_w(f, s, sc16) / 2, base, s, col, sc16);
}

ASP_FN void abm_text_r(const abf_font_t *f, int right, int base, const char *s,
                       uint32_t col, int sc16) {
  abm_text(f, right - abm_text_w(f, s, sc16), base, s, col, sc16);
}

/* Recorta con "..." para que quepa en maxw pixeles. */
ASP_FN void abm_fit(const abf_font_t *f, const char *s, int sc16, int maxw,
                    char *out, int outsz) {
  abm_cpy(out, s, outsz);
  if (abm_text_w(f, out, sc16) <= maxw)
    return;
  int n = abm_len(out);
  while (n > 1) {
    n--;
    if (((unsigned char)out[n] & 0xC0) == 0x80)
      continue; /* no partir un caracter UTF-8 */
    out[n] = '.';
    out[n + 1] = '.';
    out[n + 2] = '.';
    out[n + 3] = 0;
    if (abm_text_w(f, out, sc16) <= maxw)
      return;
  }
}

ASP_FN void abm_itoa(int v, char *o) {
  char t[12];
  int n = 0;
  if (v <= 0)
    t[n++] = '0';
  while (v > 0 && n < 11) {
    t[n++] = (char)('0' + v % 10);
    v /= 10;
  }
  int k = 0;
  while (n)
    o[k++] = t[--n];
  o[k] = 0;
}

/* ------------------------------------------------------------- iconos */
/* Baldosa de sistema: color propio, glifo simple. s = lado en px. */
ASP_FN void abm_icon(int kind, int x, int y, int s, int selected) {
  int r = s * 28 / 100;
  uint32_t acc = abm_accent(kind);
  if (kind == ABM_KIND_AURORA) {
    abm_rrect(x, y, s, s, r, selected ? 0x0C2420u : 0x0A1B1Au, 255);
    int eh = s * 46 / 100;
    int ew = eh * ASP_EMB_W / ASP_EMB_H;
    abm_emblem(x + (s - ew) / 2, y + (s - eh) / 2 + 1, eh);
    return;
  }
  abm_rrect(x, y, s, s, r, acc, 255);
  int cx = x + s / 2, cy = y + s / 2;
  if (kind == ABM_KIND_WINDOWS) {
    int q = s * 20 / 100, g = abm_max(2, s / 16);
    int x0 = cx - q - g / 2, y0 = cy - q - g / 2;
    abm_rrect(x0, y0, q, q, 1, 0xFFFFFFu, 255);
    abm_rrect(x0 + q + g, y0, q, q, 1, 0xFFFFFFu, 255);
    abm_rrect(x0, y0 + q + g, q, q, 1, 0xFFFFFFu, 255);
    abm_rrect(x0 + q + g, y0 + q + g, q, q, 1, 0xFFFFFFu, 255);
  } else if (kind == ABM_KIND_LINUX) {
    /* ">_" de terminal */
    int t = abm_max(24, s * 16 / 10);
    abm_stroke(cx - s * 22 / 100, cy - s * 16 / 100, cx - s * 6 / 100, cy, t, ABM_C_DARK);
    abm_stroke(cx - s * 6 / 100, cy, cx - s * 22 / 100, cy + s * 16 / 100, t, ABM_C_DARK);
    abm_stroke(cx + s * 2 / 100, cy + s * 17 / 100, cx + s * 22 / 100, cy + s * 17 / 100, t, ABM_C_DARK);
  } else {
    /* disco */
    abm_disc(cx, cy, s * 27 / 100, ABM_C_DARK, 255);
    abm_disc(cx, cy, s * 22 / 100, acc, 255);
    abm_disc(cx, cy, s * 8 / 100 + 1, ABM_C_DARK, 255);
  }
}

/* Tecla de ayuda: rectangulo con borde y texto/glifo dentro. Devuelve ancho. */
ASP_FN int abm_keycap_w(const char *label, int sc16) {
  return abm_text_w(&k_abf_bold, label, sc16) + ABM_S(14);
}
ASP_FN int abm_keycap(int x, int y, const char *label, int sc16) {
  int w = abm_keycap_w(label, sc16), h = ABM_S(22);
  abm_rrect(x, y, w, h, ABM_S(6), ABM_C_BORDER, 255);
  abm_rrect(x + 1, y + 1, w - 2, h - 2, ABM_S(5), 0x142428u, 255);
  abm_text_c(&k_abf_bold, x + w / 2, y + h * 3 / 4 + 1, label, ABM_C_TEXT, sc16);
  return w;
}
ASP_FN int abm_keycap_arrow(int x, int y, int up) {
  int w = ABM_S(26), h = ABM_S(22);
  abm_rrect(x, y, w, h, ABM_S(6), ABM_C_BORDER, 255);
  abm_rrect(x + 1, y + 1, w - 2, h - 2, ABM_S(5), 0x142428u, 255);
  int cx = x + w / 2, cy = y + h / 2, a = ABM_S(4), t = abm_max(24, ABM_S(26));
  if (up) {
    abm_stroke(cx - a, cy + a / 2, cx, cy - a / 2 - 1, t, ABM_C_TEXT);
    abm_stroke(cx, cy - a / 2 - 1, cx + a, cy + a / 2, t, ABM_C_TEXT);
  } else {
    abm_stroke(cx - a, cy - a / 2, cx, cy + a / 2 + 1, t, ABM_C_TEXT);
    abm_stroke(cx, cy + a / 2 + 1, cx + a, cy - a / 2, t, ABM_C_TEXT);
  }
  return w;
}

/* ------------------------------------------------------------- escena */
typedef struct {
  int px, pw;       /* columna central */
  int hdr_y;        /* arriba de la cabecera */
  int sub_y;        /* base del subtitulo */
  int list_y, card_h, gap, vis;
  int cd_y;         /* texto de cuenta atras (base) */
  int bar_y, bar_h; /* barra */
  int keys_y;       /* arriba de las teclas */
} abm_lay_t;

static abm_lay_t g_abm_l;
static int g_abm_sel, g_abm_top;       /* seleccion y primera fila visible */
static int g_abm_ms, g_abm_total_ms;   /* cuenta atras */
static int g_abm_counting;
static const char *g_abm_notice;
static const abm_model_t *g_abm_m;

ASP_FN void abm_layout(const abm_model_t *m) {
  int w = g_abm_p.w, h = g_abm_p.h;
  int sc = h * 16 / 720;
  if (sc < 16) sc = 16;
  if (sc > 48) sc = 48;
  /* en pantallas muy estrechas, reduce */
  if (w < 640) sc = 14;
  g_abm_sc = sc;
  abm_lay_t *l = &g_abm_l;
  l->pw = abm_min(ABM_S(660), w - ABM_S(40));
  l->px = (w - l->pw) / 2;
  int margin = ABM_S(26);
  int head_h = ABM_S(46), sub_h = ABM_S(22), gap1 = ABM_S(20);
  int cd_h = ABM_S(34), keys_h = ABM_S(24), gap2 = ABM_S(16), gap3 = ABM_S(18);
  l->card_h = ABM_S(68);
  l->gap = ABM_S(10);
  int fixed = head_h + gap1 + sub_h + gap2 + cd_h + gap3 + keys_h;
  int avail = h - 2 * margin - fixed;
  int vis = avail / (l->card_h + l->gap);
  if (vis < 1) {
    /* poco alto: tarjetas compactas */
    l->card_h = ABM_S(52);
    l->gap = ABM_S(6);
    vis = abm_max(1, avail / (l->card_h + l->gap));
  }
  if (vis > m->count)
    vis = m->count;
  l->vis = vis;
  int list_h = vis * (l->card_h + l->gap) - l->gap;
  int total = fixed + list_h;
  int top = (h - total) / 2;
  if (top < margin) top = margin;
  l->hdr_y = top;
  l->sub_y = top + head_h + gap1 + sub_h * 3 / 4;
  l->list_y = top + head_h + gap1 + sub_h + gap2;
  int after = l->list_y + list_h + gap3;
  l->cd_y = after + ABM_S(16);
  l->bar_h = abm_max(3, ABM_S(4));
  l->bar_y = after + ABM_S(22);
  l->keys_y = after + cd_h + ABM_S(2);
}

ASP_FN void abm_draw_header(const abm_model_t *m) {
  abm_lay_t *l = &g_abm_l;
  int eh = ABM_S(40);
  abm_emblem(l->px, l->hdr_y + ABM_S(3), eh);
  int ex = l->px + eh * ASP_EMB_W / ASP_EMB_H + ABM_S(14);
  abm_text(&k_abf_bold, ex, l->hdr_y + ABM_S(26), "AuroraOS", ABM_C_TEXT, ABM_S(28));
  abm_text(&k_abf_reg, ex, l->hdr_y + ABM_S(44), "Gestor de arranque", ABM_C_DIM, ABM_S(15));
  /* etiqueta de modo (UEFI/BIOS) a la derecha */
  int tw = abm_text_w(&k_abf_bold, m->mode, ABM_S(13)) + ABM_S(18);
  int th = ABM_S(22);
  int tx = l->px + l->pw - tw, ty = l->hdr_y + ABM_S(8);
  abm_rrect(tx, ty, tw, th, th / 2, ABM_C_BORDER, 255);
  abm_rrect(tx + 1, ty + 1, tw - 2, th - 2, th / 2 - 1, ABM_C_DARK, 255);
  abm_text_c(&k_abf_bold, tx + tw / 2, ty + th * 3 / 4 + 1, m->mode, ABM_C_DIM, ABM_S(13));
}

ASP_FN void abm_draw_subtitle(void) {
  abm_lay_t *l = &g_abm_l;
  if (g_abm_notice && g_abm_notice[0]) {
    char b[ABM_DETAIL_MAX];
    abm_fit(&k_abf_bold, g_abm_notice, ABM_S(16), l->pw - ABM_S(40), b, sizeof(b));
    int h = ABM_S(24);
    abm_rrect(l->px, l->sub_y - ABM_S(17), l->pw, h, ABM_S(8), ABM_C_ERR, 255);
    abm_rrect(l->px + 1, l->sub_y - ABM_S(17) + 1, l->pw - 2, h - 2, ABM_S(7), 0x2A130Eu, 255);
    abm_disc(l->px + ABM_S(14), l->sub_y - ABM_S(5), ABM_S(4), ABM_C_ERR, 255);
    abm_text(&k_abf_bold, l->px + ABM_S(26), l->sub_y, b, ABM_C_TEXT, ABM_S(16));
  } else {
    abm_text(&k_abf_reg, l->px, l->sub_y, "Elige el sistema que quieres iniciar", ABM_C_DIM, ABM_S(18));
  }
}

ASP_FN void abm_draw_card(const abm_model_t *m, int idx, int y) {
  abm_lay_t *l = &g_abm_l;
  int sel = idx == g_abm_sel;
  int kind = m->kind[idx];
  uint32_t acc = abm_accent(kind);
  int x = l->px, w = l->pw, h = l->card_h, r = ABM_S(14);
  abm_rrect(x, y, w, h, r, sel ? acc : ABM_C_BORDER, 255);
  int b = sel ? abm_max(2, ABM_S(2)) : 1;
  abm_rrect(x + b, y + b, w - 2 * b, h - 2 * b, r - b, sel ? ABM_C_SURF_SEL : ABM_C_SURF, 255);
  int tile = h - 2 * ABM_S(12);
  int tx = x + ABM_S(14), ty = y + (h - tile) / 2;
  abm_icon(kind, tx, ty, tile, sel);
  int textx = tx + tile + ABM_S(16);
  /* numero / tecla de acceso */
  int bs = ABM_S(26);
  int bx = x + w - ABM_S(16) - bs, by = y + (h - bs) / 2;
  char num[4];
  int rightedge = bx - ABM_S(12);
  if (idx < 9) {
    abm_itoa(idx + 1, num);
    abm_rrect(bx, by, bs, bs, ABM_S(8), sel ? acc : ABM_C_BORDER, 255);
    abm_rrect(bx + 1, by + 1, bs - 2, bs - 2, ABM_S(7), sel ? acc : 0x142428u, 255);
    abm_text_c(&k_abf_bold, bx + bs / 2, by + bs * 3 / 4 + 1, num,
               sel ? ABM_C_DARK : ABM_C_DIM, ABM_S(15));
  } else {
    rightedge = x + w - ABM_S(16);
  }
  int cy = y + h / 2;
  int namesz = ABM_S(17);
  char nb[ABM_NAME_MAX + 4], db[ABM_DETAIL_MAX + 4];
  int maxw = rightedge - textx;
  int pill_w = 0;
  const char *pill = (idx == m->def && m->count > 1) ? "Predeterminado" : 0;
  if (pill)
    pill_w = abm_text_w(&k_abf_bold, pill, ABM_S(12)) + ABM_S(16) + ABM_S(10);
  abm_fit(&k_abf_bold, m->name[idx], namesz, maxw - pill_w, nb, sizeof(nb));
  abm_fit(&k_abf_reg, m->detail[idx], ABM_S(14), maxw, db, sizeof(db));
  int nbase = cy - ABM_S(3);
  abm_text(&k_abf_bold, textx, nbase, nb, ABM_C_TEXT, namesz);
  abm_text(&k_abf_reg, textx, cy + ABM_S(17), db, sel ? ABM_C_DIM : ABM_C_FAINT, ABM_S(14));
  if (pill) {
    int pw = pill_w - ABM_S(10);
    int px = textx + abm_text_w(&k_abf_bold, nb, namesz) + ABM_S(10);
    int ph = ABM_S(18), py = nbase - ABM_S(14);
    abm_rrect(px, py, pw, ph, ph / 2, acc, 90);
    abm_text_c(&k_abf_bold, px + pw / 2, py + ph * 3 / 4, pill, acc, ABM_S(12));
  }
}

ASP_FN void abm_draw_list(const abm_model_t *m) {
  abm_lay_t *l = &g_abm_l;
  for (int i = 0; i < l->vis; i++) {
    int idx = g_abm_top + i;
    if (idx >= m->count)
      break;
    int y = l->list_y + i * (l->card_h + l->gap);
    if (y + l->card_h <= g_abm_cy0 || y >= g_abm_cy1)
      continue;
    abm_draw_card(m, idx, y);
  }
  /* indicadores de desplazamiento */
  int t = abm_max(24, ABM_S(26)), a = ABM_S(5);
  int cx = l->px + l->pw / 2;
  if (g_abm_top > 0) {
    int y = l->list_y - ABM_S(5);
    abm_stroke(cx - a, y + a / 2, cx, y - a / 2, t, ABM_C_DIM);
    abm_stroke(cx, y - a / 2, cx + a, y + a / 2, t, ABM_C_DIM);
  }
  if (g_abm_top + l->vis < m->count) {
    int y = l->list_y + l->vis * (l->card_h + l->gap) - l->gap + ABM_S(4);
    abm_stroke(cx - a, y - a / 2, cx, y + a / 2, t, ABM_C_DIM);
    abm_stroke(cx, y + a / 2, cx + a, y - a / 2, t, ABM_C_DIM);
  }
}

ASP_FN void abm_draw_countdown(const abm_model_t *m) {
  abm_lay_t *l = &g_abm_l;
  char b[ABM_DETAIL_MAX], n[8], nm[ABM_NAME_MAX + 4];
  int sc = ABM_S(15);
  if (g_abm_counting) {
    int secs = (g_abm_total_ms - g_abm_ms + 999) / 1000;
    abm_itoa(secs, n);
    abm_fit(&k_abf_bold, m->name[m->def], ABM_S(15), l->pw / 3, nm, sizeof(nm));
    int o = 0;
    const char *p1 = "Iniciando ";
    for (int i = 0; p1[i]; i++) b[o++] = p1[i];
    for (int i = 0; nm[i] && o < 90; i++) b[o++] = nm[i];
    const char *p2 = " en ";
    for (int i = 0; p2[i]; i++) b[o++] = p2[i];
    for (int i = 0; n[i]; i++) b[o++] = n[i];
    b[o++] = ' '; b[o++] = 's'; b[o] = 0;
    abm_text(&k_abf_reg, l->px, l->cd_y, b, ABM_C_TEXT, sc);
    abm_text_r(&k_abf_reg, l->px + l->pw, l->cd_y, "Pulsa una tecla para detener", ABM_C_FAINT, ABM_S(13));
  } else if (m->timeout > 0) {
    abm_text(&k_abf_reg, l->px, l->cd_y, "Cuenta atr\xC3\xA1s detenida", ABM_C_DIM, sc);
  }
  /* barra */
  if (g_abm_counting || m->timeout > 0) {
    abm_rrect(l->px, l->bar_y, l->pw, l->bar_h, l->bar_h / 2, ABM_C_BORDER, 255);
    if (g_abm_counting && g_abm_total_ms > 0) {
      int fw = l->pw * g_abm_ms / g_abm_total_ms;
      if (fw > 0)
        abm_rrect(l->px, l->bar_y, abm_max(fw, l->bar_h), l->bar_h, l->bar_h / 2, abm_accent(m->kind[m->def]), 255);
    }
  }
}

ASP_FN void abm_draw_keys(const abm_model_t *m) {
  abm_lay_t *l = &g_abm_l;
  int gap = ABM_S(8), sc = ABM_S(14);
  int total = 0;
  int tw_pick = abm_text_w(&k_abf_reg, "Elegir", sc);
  int tw_go = abm_text_w(&k_abf_reg, "Iniciar", sc);
  int tw_num = abm_text_w(&k_abf_reg, "Acceso directo", sc);
  int show_num = m->count > 1;
  total = ABM_S(26) * 2 + gap + gap + tw_pick + ABM_S(22) +
          abm_keycap_w("Intro", sc) + gap + tw_go;
  if (show_num)
    total += ABM_S(22) + abm_keycap_w("1-9", sc) + gap + tw_num;
  int x = l->px + (l->pw - total) / 2;
  int y = l->keys_y, base = y + ABM_S(16);
  x += abm_keycap_arrow(x, y, 1) + gap / 2;
  x += abm_keycap_arrow(x, y, 0) + gap;
  abm_text(&k_abf_reg, x, base, "Elegir", ABM_C_DIM, sc);
  x += tw_pick + ABM_S(22);
  x += abm_keycap(x, y, "Intro", sc) + gap;
  abm_text(&k_abf_reg, x, base, "Iniciar", ABM_C_DIM, sc);
  x += tw_go + ABM_S(22);
  if (show_num) {
    x += abm_keycap(x, y, "1-9", sc) + gap;
    abm_text(&k_abf_reg, x, base, "Acceso directo", ABM_C_DIM, sc);
  }
}

ASP_FN void abm_scene(const abm_model_t *m) {
  abm_background();
  abm_draw_header(m);
  abm_draw_subtitle();
  abm_draw_list(m);
  abm_draw_countdown(m);
  abm_draw_keys(m);
}

/* Redibuja y vuelca las filas [y0,y1). */
ASP_FN void abm_redraw(const abm_model_t *m, int y0, int y1) {
  g_abm_cy0 = abm_max(0, y0);
  g_abm_cy1 = abm_min(g_abm_p.h, y1);
  if (g_abm_cy1 <= g_abm_cy0)
    return;
  abm_scene(m);
  g_abm_p.present(g_abm_cy0, g_abm_cy1);
}

ASP_FN void abm_scroll_to_sel(const abm_model_t *m) {
  int vis = g_abm_l.vis;
  if (g_abm_sel < g_abm_top)
    g_abm_top = g_abm_sel;
  if (g_abm_sel >= g_abm_top + vis)
    g_abm_top = g_abm_sel - vis + 1;
  if (g_abm_top < 0)
    g_abm_top = 0;
  if (g_abm_top + vis > m->count)
    g_abm_top = m->count - vis;
}

/* Ejecuta el menu. Devuelve el indice elegido. `notice` (puede ser NULL) es un
 * aviso de error que se muestra arriba (p. ej. "No se pudo iniciar Windows"). */
ASP_FN int abm_run(const abm_plat_t *plat, const abm_model_t *m,
                   const char *notice, int start_sel) {
  g_abm_p = *plat;
  g_abm_m = m;
  g_abm_notice = notice;
  asp_layout(&g_abm_s, (uint32_t)plat->w, (uint32_t)plat->h);
  abm_layout(m);
  g_abm_sel = (start_sel >= 0 && start_sel < m->count) ? start_sel : m->def;
  g_abm_top = 0;
  abm_scroll_to_sel(m);
  g_abm_total_ms = m->timeout * 1000;
  g_abm_ms = 0;
  g_abm_counting = (m->timeout > 0 && !notice);
  abm_redraw(m, 0, plat->h);

  const int dt = 25;
  for (;;) {
    uint32_t k = plat->key();
    if (k) {
      int was = g_abm_counting;
      g_abm_counting = 0;
      int old_sel = g_abm_sel, old_top = g_abm_top;
      if (k == ABM_K_UP && g_abm_sel > 0) g_abm_sel--;
      else if (k == ABM_K_DOWN && g_abm_sel < m->count - 1) g_abm_sel++;
      else if (k == ABM_K_HOME || k == ABM_K_PGUP) g_abm_sel = k == ABM_K_HOME ? 0 : abm_max(0, g_abm_sel - g_abm_l.vis);
      else if (k == ABM_K_END || k == ABM_K_PGDN) g_abm_sel = k == ABM_K_END ? m->count - 1 : abm_min(m->count - 1, g_abm_sel + g_abm_l.vis);
      else if (k == ABM_K_ENTER || k == '\r' || k == '\n' || k == ' ') return g_abm_sel;
      else if (k >= '1' && k <= '9' && (int)(k - '1') < m->count) return (int)(k - '1');
      abm_scroll_to_sel(m);
      if (g_abm_sel != old_sel || g_abm_top != old_top) {
        abm_redraw(m, g_abm_l.list_y - ABM_S(14),
                   g_abm_l.list_y + g_abm_l.vis * (g_abm_l.card_h + g_abm_l.gap) + ABM_S(10));
      }
      if (was) /* repinta la zona de cuenta atras (texto + barra) */
        abm_redraw(m, g_abm_l.cd_y - ABM_S(20), g_abm_l.bar_y + g_abm_l.bar_h + ABM_S(4));
    } else if (g_abm_counting) {
      plat->sleep_ms(dt);
      g_abm_ms += dt + 3; /* +3 ms: coste medio de leer el teclado */
      if (g_abm_ms >= g_abm_total_ms)
        return m->def;
      abm_redraw(m, g_abm_l.cd_y - ABM_S(20), g_abm_l.bar_y + g_abm_l.bar_h + ABM_S(4));
    } else {
      plat->sleep_ms(20);
    }
  }
}

#endif
