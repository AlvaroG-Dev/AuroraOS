// user/glibc/apps/bloqueo/main.c
//
// Pantalla de bloqueo e inicio de sesion de AuroraOS. La lanza init (como root)
// al arrancar, antes del escritorio, y se queda por encima de todo (ventana
// WIN_FLAGS_LOCK: sin Dock, sin barra de menus, con todo el teclado y el raton).
//
//   1. Bloqueo: fondo de pantalla, hora enorme y fecha. Intro, espacio, una
//      tecla o un clic pasan al inicio de sesion. Esta pantalla SIEMPRE sale.
//   2. Inicio de sesion: fondo desenfocado, avatar y nombre del usuario, campo de
//      contrasena. Si no hay ningun usuario configurado (solo root sin clave),
//      se entra directo al escritorio sin pedir nada.
//      Usuarios = los de /etc/passwd con uid >= 1000 (mas root si tiene clave).
//      La clave se comprueba con crypt() contra /etc/shadow. Si el elegido no es
//      el de la sesion en marcha, se pide a init el cambio de sesion
//      (/run/aurora-session-request, igual que aurora-switch) y se espera.
//
// Colores sobrios (blanco sobre fondo oscurecido), sin degradados; no usa el
// verde de identidad.
//
// Uso: bloqueo   (sin argumentos)

#pragma GCC diagnostic ignored "-Wformat-truncation"

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../lib/image_dec.h"
#include "../../../syscall.h"
#include <stdlib.h>
#include <time.h>

#undef puts
#undef printf
#include <stdio.h>
#include <math.h>
extern char *crypt(const char *, const char *);
extern int fchmod(int, unsigned);
extern int fsync(int);

#include "lock_fonts.h"

extern void _exit(int status) __attribute__((noreturn));
extern int usleep(unsigned);
extern int access(const char *, int);
#define F_OK 0
#ifndef WINSRV_EV_PTR
#define WINSRV_EV_PTR 10
#endif
extern int unlink(const char *);
extern int rename(const char *, const char *);

#define MAX_USERS 8
#define PASS_MAX 127

typedef struct {
  char name[32];
  char full[48];
  unsigned uid;
  char hash[256];
  int nopass;
  int setpw; // sistema instalado y cuenta sin clave: se pide crear una
} user_t;

enum { ST_LOCK = 0, ST_LOGIN = 1, ST_WAIT = 2 };

static int W, H;
static uint32_t *g_px;       // lo que se ve (frame)
static uint32_t *g_bg_lock;  // fondo nitido oscurecido
static uint32_t *g_bg_login; // fondo desenfocado oscurecido
static uint32_t *g_bg_lock_raw; // fondo nitido sin oscurecer (para el login)
static int g_win = -1;

static int g_state = ST_LOCK;
static int g_t;      // 0 = bloqueo ... 256 = inicio de sesion (animado)
static int g_dirty = 1;
static int g_mx = -1, g_my = -1;

static user_t g_users[MAX_USERS];
static int g_nusers;
static int g_sel;
static char g_pass[PASS_MAX + 1];
static int g_plen;
static char g_session_user[32];
static const char *g_err;
static uint64_t g_err_until, g_lockout_until;
static int g_shake_t = -1; // ms desde el error (sacudida del campo)
static uint64_t g_shake_start;
static char g_wait_name[32];
static uint64_t g_wait_start, g_wait_done;
static int g_caret;
static int g_esc; // 0 nada, 1 tras ESC, 2 tras ESC [
static uint64_t g_esc_at;

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

// ---------------------------------------------------------------------------
// Dibujo
// ---------------------------------------------------------------------------
static inline int mul255(int v, int a) { // v*a/255 redondeado
  int t = v * a + 128;
  return (t + (t >> 8)) >> 8;
}

static inline void blend_px(uint32_t *d, uint32_t rgb, int a) {
  if (a <= 0)
    return;
  if (a >= 255) {
    *d = 0xFF000000u | (rgb & 0xFFFFFF);
    return;
  }
  uint32_t o = *d;
  int ia = 255 - a;
  uint32_t r = mul255((rgb >> 16) & 255, a) + mul255((o >> 16) & 255, ia);
  uint32_t g = mul255((rgb >> 8) & 255, a) + mul255((o >> 8) & 255, ia);
  uint32_t b = mul255(rgb & 255, a) + mul255(o & 255, ia);
  *d = 0xFF000000u | (r << 16) | (g << 8) | b;
}

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void fill_rect_a(int x, int y, int w, int h, uint32_t rgb, int a) {
  int x0 = clampi(x, 0, W), x1 = clampi(x + w, 0, W);
  int y0 = clampi(y, 0, H), y1 = clampi(y + h, 0, H);
  for (int j = y0; j < y1; j++)
    for (int i = x0; i < x1; i++)
      blend_px(&g_px[j * W + i], rgb, a);
}

// Rectangulo redondeado con borde suave (cobertura por distancia al contorno).
static void round_rect(int x, int y, int w, int h, int r, uint32_t rgb, int a) {
  if (a <= 0)
    return;
  float hw = w / 2.0f, hh = h / 2.0f, cx = x + hw, cy = y + hh;
  float ix = hw - r, iy = hh - r;
  int x0 = clampi(x, 0, W), x1 = clampi(x + w, 0, W);
  int y0 = clampi(y, 0, H), y1 = clampi(y + h, 0, H);
  for (int j = y0; j < y1; j++) {
    float dy = fabsf(j + 0.5f - cy) - iy;
    for (int i = x0; i < x1; i++) {
      float dx = fabsf(i + 0.5f - cx) - ix;
      float cov;
      if (dx <= 0 && dy <= 0) {
        cov = 1.0f;
      } else {
        float ddx = dx > 0 ? dx : 0, ddy = dy > 0 ? dy : 0;
        float d = sqrtf(ddx * ddx + ddy * ddy) - r;
        cov = 0.5f - d;
        if (cov <= 0)
          continue;
        if (cov > 1)
          cov = 1;
      }
      blend_px(&g_px[j * W + i], rgb, (int)(cov * a + 0.5f));
    }
  }
}

static void circle(float cx, float cy, float r, uint32_t rgb, int a) {
  int x0 = clampi((int)(cx - r - 1), 0, W), x1 = clampi((int)(cx + r + 2), 0, W);
  int y0 = clampi((int)(cy - r - 1), 0, H), y1 = clampi((int)(cy + r + 2), 0, H);
  for (int j = y0; j < y1; j++)
    for (int i = x0; i < x1; i++) {
      float dx = i + 0.5f - cx, dy = j + 0.5f - cy;
      float cov = 0.5f - (sqrtf(dx * dx + dy * dy) - r);
      if (cov <= 0)
        continue;
      if (cov > 1)
        cov = 1;
      blend_px(&g_px[j * W + i], rgb, (int)(cov * a + 0.5f));
    }
}

static void ring(float cx, float cy, float r, float th, uint32_t rgb, int a) {
  int x0 = clampi((int)(cx - r - th), 0, W), x1 = clampi((int)(cx + r + th + 1), 0, W);
  int y0 = clampi((int)(cy - r - th), 0, H), y1 = clampi((int)(cy + r + th + 1), 0, H);
  for (int j = y0; j < y1; j++)
    for (int i = x0; i < x1; i++) {
      float dx = i + 0.5f - cx, dy = j + 0.5f - cy;
      float d = fabsf(sqrtf(dx * dx + dy * dy) - r) - th / 2;
      float cov = 0.5f - d;
      if (cov <= 0)
        continue;
      if (cov > 1)
        cov = 1;
      blend_px(&g_px[j * W + i], rgb, (int)(cov * a + 0.5f));
    }
}

static void line_aa(float ax, float ay, float bx, float by, float th, uint32_t rgb, int a) {
  float minx = fminf(ax, bx) - th, maxx = fmaxf(ax, bx) + th;
  float miny = fminf(ay, by) - th, maxy = fmaxf(ay, by) + th;
  int x0 = clampi((int)minx, 0, W), x1 = clampi((int)maxx + 1, 0, W);
  int y0 = clampi((int)miny, 0, H), y1 = clampi((int)maxy + 1, 0, H);
  float vx = bx - ax, vy = by - ay, l2 = vx * vx + vy * vy;
  for (int j = y0; j < y1; j++)
    for (int i = x0; i < x1; i++) {
      float px = i + 0.5f - ax, py = j + 0.5f - ay;
      float t = l2 > 0 ? (px * vx + py * vy) / l2 : 0;
      t = t < 0 ? 0 : t > 1 ? 1 : t;
      float dx = px - t * vx, dy = py - t * vy;
      float cov = 0.5f - (sqrtf(dx * dx + dy * dy) - th / 2);
      if (cov <= 0)
        continue;
      if (cov > 1)
        cov = 1;
      blend_px(&g_px[j * W + i], rgb, (int)(cov * a + 0.5f));
    }
}

// ---- texto (UTF-8, Latin-1) ----
static uint32_t utf8_next(const char **ps) {
  const unsigned char *s = (const unsigned char *)*ps;
  uint32_t c = *s++;
  int n = 0;
  if (c < 0x80) {
    *ps = (const char *)s;
    return c;
  } else if ((c & 0xE0) == 0xC0) {
    c &= 0x1F, n = 1;
  } else if ((c & 0xF0) == 0xE0) {
    c &= 0x0F, n = 2;
  } else if ((c & 0xF8) == 0xF0) {
    c &= 0x07, n = 3;
  } else {
    *ps = (const char *)s;
    return '?';
  }
  while (n--) {
    if ((*s & 0xC0) != 0x80)
      break;
    c = (c << 6) | (*s++ & 0x3F);
  }
  *ps = (const char *)s;
  return c;
}

static const lk_glyph_t *glyph_of(const lk_font_t *f, uint32_t cp) {
  if (cp >= 256 || (!f->g[cp].bm && !f->g[cp].adv))
    cp = '?';
  return &f->g[cp];
}

static int text_w(const lk_font_t *f, const char *s) {
  int w = 0;
  while (*s)
    w += glyph_of(f, utf8_next(&s))->adv;
  return w;
}

// y = linea base. Alfa global `a`.
static void text_draw(const lk_font_t *f, int x, int y, const char *s, uint32_t rgb, int a) {
  while (*s) {
    const lk_glyph_t *g = glyph_of(f, utf8_next(&s));
    if (g->bm) {
      int gx = x + g->bx, gy = y + g->by;
      for (int j = 0; j < g->h; j++) {
        int yy = gy + j;
        if (yy < 0 || yy >= H)
          continue;
        for (int i = 0; i < g->w; i++) {
          int xx = gx + i;
          if (xx < 0 || xx >= W)
            continue;
          int cov = g->bm[j * g->w + i];
          if (cov)
            blend_px(&g_px[yy * W + xx], rgb, mul255(cov, a));
        }
      }
    }
    x += g->adv;
  }
}

static void text_center(const lk_font_t *f, int cx, int y, const char *s, uint32_t rgb, int a) {
  text_draw(f, cx - text_w(f, s) / 2, y, s, rgb, a);
}

// ---------------------------------------------------------------------------
// Fondo
// ---------------------------------------------------------------------------
static uint8_t *read_file(const char *path, size_t *out_n) {
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n <= 0 || n > (64L << 20)) {
    fclose(f);
    return NULL;
  }
  uint8_t *b = (uint8_t *)malloc((size_t)n);
  if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
    fclose(f);
    free(b);
    return NULL;
  }
  fclose(f);
  *out_n = (size_t)n;
  return b;
}

static uint32_t *load_wallpaper(int *iw, int *ih) {
  char path[256];
  path[0] = 0;
  int n = sys_wallpaper_get(path, sizeof(path));
  const char *cands[3] = {path, NULL, "/system/wallpapers/aurora-viva.bmp"};
  cands[1] = (sys_theme_get() & 1) ? "/system/wallpapers/aurora-amanecer.bmp"
                                    : "/system/wallpapers/aurora-viva.bmp";
  for (int k = (n > 0 && path[0]) ? 0 : 1; k < 3; k++) {
    size_t sz;
    uint8_t *d = read_file(cands[k], &sz);
    if (!d)
      continue;
    uint32_t *px = img_decode(d, sz, iw, ih);
    free(d);
    if (px)
      return px;
  }
  return NULL;
}

// Escala "cover" (rellena la pantalla recortando) con muestreo bilineal, en
// punto fijo 16.16 (la version con float tardaba segundos a 1080p en el
// arranque). Mismo tamano: copia directa.
static void scale_cover(const uint32_t *src, int sw, int sh, uint32_t *dst, int dw, int dh) {
  if (sw == dw && sh == dh) {
    memcpy(dst, src, (size_t)dw * dh * 4);
    return;
  }
  /* escala = max(dw/sw, dh/sh); paso en origen = 1/escala, en 16.16 */
  int64_t stepx = ((int64_t)sw << 16) / dw, stepy = ((int64_t)sh << 16) / dh;
  int64_t step = stepx < stepy ? stepx : stepy;
  int64_t ox = (((int64_t)sw << 16) - step * dw) / 2;
  int64_t oy = (((int64_t)sh << 16) - step * dh) / 2;
  for (int y = 0; y < dh; y++) {
    int64_t fy = oy + step * y + step / 2 - 32768;
    int y0 = (int)(fy >> 16);
    uint32_t wy = (uint32_t)((fy >> 8) & 255);
    if (fy < 0) {
      y0 = -1;
      wy = 255 - (uint32_t)((-fy >> 8) & 255);
    }
    int ya = clampi(y0, 0, sh - 1), yb = clampi(y0 + 1, 0, sh - 1);
    const uint32_t *ra = src + (size_t)ya * sw, *rb = src + (size_t)yb * sw;
    uint32_t *drow = dst + (size_t)y * dw;
    for (int x = 0; x < dw; x++) {
      int64_t fx = ox + step * x + step / 2 - 32768;
      int x0 = (int)(fx >> 16);
      uint32_t wx = (uint32_t)((fx >> 8) & 255);
      if (fx < 0) {
        x0 = -1;
        wx = 255 - (uint32_t)((-fx >> 8) & 255);
      }
      int xa = clampi(x0, 0, sw - 1), xb = clampi(x0 + 1, 0, sw - 1);
      uint32_t p00 = ra[xa], p10 = ra[xb], p01 = rb[xa], p11 = rb[xb];
      uint32_t out = 0xFF000000u;
      for (int sh8 = 0; sh8 <= 16; sh8 += 8) {
        uint32_t a = ((p00 >> sh8) & 255) * (256 - wx) + ((p10 >> sh8) & 255) * wx;
        uint32_t b = ((p01 >> sh8) & 255) * (256 - wx) + ((p11 >> sh8) & 255) * wx;
        out |= (((a * (256 - wy) + b * wy) + 32768) >> 16) << sh8;
      }
      drow[x] = out;
    }
  }
}

static void box_blur_h(uint32_t *p, uint32_t *tmp, int w, int h, int r) {
  for (int y = 0; y < h; y++) {
    uint32_t *row = p + y * w;
    int sr = 0, sg = 0, sb = 0, n = 2 * r + 1;
    for (int k = -r; k <= r; k++) {
      uint32_t c = row[clampi(k, 0, w - 1)];
      sr += (c >> 16) & 255, sg += (c >> 8) & 255, sb += c & 255;
    }
    for (int x = 0; x < w; x++) {
      tmp[y * w + x] = 0xFF000000u | ((uint32_t)(sr / n) << 16) | ((uint32_t)(sg / n) << 8) |
                       (uint32_t)(sb / n);
      uint32_t a = row[clampi(x - r, 0, w - 1)], b = row[clampi(x + r + 1, 0, w - 1)];
      sr += ((b >> 16) & 255) - ((a >> 16) & 255);
      sg += ((b >> 8) & 255) - ((a >> 8) & 255);
      sb += (b & 255) - (a & 255);
    }
  }
  for (int i = 0; i < w * h; i++)
    p[i] = tmp[i];
}

static void box_blur_v(uint32_t *p, uint32_t *tmp, int w, int h, int r) {
  for (int x = 0; x < w; x++) {
    int sr = 0, sg = 0, sb = 0, n = 2 * r + 1;
    for (int k = -r; k <= r; k++) {
      uint32_t c = p[clampi(k, 0, h - 1) * w + x];
      sr += (c >> 16) & 255, sg += (c >> 8) & 255, sb += c & 255;
    }
    for (int y = 0; y < h; y++) {
      tmp[y * w + x] = 0xFF000000u | ((uint32_t)(sr / n) << 16) | ((uint32_t)(sg / n) << 8) |
                       (uint32_t)(sb / n);
      uint32_t a = p[clampi(y - r, 0, h - 1) * w + x], b = p[clampi(y + r + 1, 0, h - 1) * w + x];
      sr += ((b >> 16) & 255) - ((a >> 16) & 255);
      sg += ((b >> 8) & 255) - ((a >> 8) & 255);
      sb += (b & 255) - (a & 255);
    }
  }
  for (int i = 0; i < w * h; i++)
    p[i] = tmp[i];
}

// Baja un fondo claro hasta la luminancia media `target` para que el texto blanco
// se lea. Usa una curva de potencia (c, c^2, c^3... con pasos de 1/8) y no negro
// encima: el negro agrisa los tonos pastel y la curva los vuelve intensos. Un
// fondo que ya es oscuro queda intacto.
static void deepen(uint32_t *p, int n, int target) {
  uint8_t lut[256];
  for (int step = 0; step <= 40; step++) {
    for (int c = 0; c < 256; c++) {
      int lo = c;
      for (int k = step / 8; k > 0; k--)
        lo = (lo * c + 127) / 255;
      int hi = (lo * c + 127) / 255;
      lut[c] = (uint8_t)((lo * (8 - step % 8) + hi * (step % 8) + 4) / 8);
    }
    uint64_t sum = 0;
    int cnt = 0;
    for (int i = 0; i < n; i += 97, cnt++)
      sum += (lut[(p[i] >> 16) & 255] * 54 + lut[(p[i] >> 8) & 255] * 183 +
              lut[p[i] & 255] * 19) >> 8;
    if (!cnt || (int)(sum / cnt) <= target) {
      if (step == 0)
        return;
      break;
    }
  }
  for (int i = 0; i < n; i++)
    p[i] = 0xFF000000u | (uint32_t)lut[(p[i] >> 16) & 255] << 16 |
           (uint32_t)lut[(p[i] >> 8) & 255] << 8 | lut[p[i] & 255];
}
static void dim(uint32_t *p, int n, int pct_black) { // oscurece pct_black %
  int k = 256 - pct_black * 256 / 100;
  for (int i = 0; i < n; i++) {
    uint32_t c = p[i];
    uint32_t r = (((c >> 16) & 255) * k) >> 8, g = (((c >> 8) & 255) * k) >> 8,
             b = ((c & 255) * k) >> 8;
    p[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
  }
}

static int g_login_ready;

// Fondo del login (desenfocado). No hace falta para el primer fotograma: se
// prepara justo despues, o al vuelo si se pulsa una tecla antes.
static void build_login_bg(void) {
  if (g_login_ready)
    return;
  g_login_ready = 1;
  int sw = W / 8 > 8 ? W / 8 : 8, sh = H / 8 > 8 ? H / 8 : 8;
  uint32_t *small = (uint32_t *)malloc((size_t)sw * sh * 4);
  uint32_t *tmp = (uint32_t *)malloc((size_t)sw * sh * 4);
  if (small && tmp) {
    scale_cover(g_bg_lock_raw, W, H, small, sw, sh);
    for (int pass = 0; pass < 3; pass++) {
      box_blur_h(small, tmp, sw, sh, 3);
      box_blur_v(small, tmp, sw, sh, 3);
    }
    scale_cover(small, sw, sh, g_bg_login, W, H);
  } else {
    memcpy(g_bg_login, g_bg_lock_raw, (size_t)W * H * 4);
  }
  free(small);
  free(tmp);
  free(g_bg_lock_raw);
  g_bg_lock_raw = NULL;
  deepen(g_bg_login, W * H, 100);
  dim(g_bg_login, W * H, 30);
}

static int build_backgrounds(void) {
  g_bg_lock = (uint32_t *)malloc((size_t)W * H * 4);
  g_bg_login = (uint32_t *)malloc((size_t)W * H * 4);
  g_bg_lock_raw = (uint32_t *)malloc((size_t)W * H * 4);
  if (!g_bg_lock || !g_bg_login || !g_bg_lock_raw)
    return -1;
  int iw = 0, ih = 0;
  uint32_t *wp = load_wallpaper(&iw, &ih);
  if (wp) {
    scale_cover(wp, iw, ih, g_bg_lock, W, H);
    free(wp);
  } else {
    for (int i = 0; i < W * H; i++)
      g_bg_lock[i] = 0xFF1B2230;
  }
  memcpy(g_bg_lock_raw, g_bg_lock, (size_t)W * H * 4); /* sin oscurecer */
  deepen(g_bg_lock, W * H, 118);
  dim(g_bg_lock, W * H, 12);
  return 0;
}

// ---------------------------------------------------------------------------
// Usuarios
// ---------------------------------------------------------------------------
static int read_shadow_hash(const char *name, char *out, size_t cap, int *found) {
  *found = 0;
  out[0] = 0;
  FILE *f = fopen("/etc/shadow", "r");
  if (!f)
    return -1;
  char line[512];
  size_t nl = strlen(name);
  while (fgets(line, sizeof(line), f)) {
    if (strncmp(line, name, nl) == 0 && line[nl] == ':') {
      char *h = line + nl + 1;
      size_t l = strcspn(h, ":\r\n");
      if (l >= cap)
        l = cap - 1;
      memcpy(out, h, l);
      out[l] = 0;
      *found = 1;
      break;
    }
  }
  fclose(f);
  return 0;
}

static void current_session_user(void) {
  g_session_user[0] = 0;
  FILE *f = fopen("/run/aurora-session", "r");
  if (!f)
    return;
  if (fgets(g_session_user, sizeof(g_session_user), f)) {
    g_session_user[strcspn(g_session_user, "\r\n ")] = 0;
  }
  fclose(f);
}

static void load_users(void) {
  g_nusers = 0;
  g_sel = 0;
  current_session_user();
  FILE *f = fopen("/etc/passwd", "r");
  if (!f)
    return;
  char line[512];
  while (fgets(line, sizeof(line), f) && g_nusers < MAX_USERS) {
    char *fld[7];
    int n = 0;
    char *p = line;
    line[strcspn(line, "\r\n")] = 0;
    while (n < 7) {
      fld[n++] = p;
      char *c = strchr(p, ':');
      if (!c)
        break;
      *c = 0;
      p = c + 1;
    }
    if (n < 7)
      continue;
    unsigned uid = (unsigned)strtoul(fld[2], NULL, 10);
    const char *shell = fld[6];
    size_t sl = strlen(shell);
    if ((sl >= 7 && !strcmp(shell + sl - 7, "nologin")) ||
        (sl >= 5 && !strcmp(shell + sl - 5, "false")))
      continue;
    int is_root = uid == 0;
    if (!is_root && (uid < 1000 || uid >= 60000))
      continue;
    user_t *u = &g_users[g_nusers];
    memset(u, 0, sizeof(*u));
    snprintf(u->name, sizeof(u->name), "%s", fld[0]);
    u->uid = uid;
    int found;
    read_shadow_hash(u->name, u->hash, sizeof(u->hash), &found);
    if (!found)
      continue;
    if (u->hash[0] == '!' || u->hash[0] == '*')
      continue; // cuenta bloqueada
    u->nopass = u->hash[0] == 0;
    if (is_root && u->nopass)
      continue; // root sin clave: es el modo "sin usuarios"
    // Instalado (no live) y sin clave: no se deja entrar sin contrasena; se pide crear una.
    if (u->nopass && uid >= 1000 && access("/etc/sudo-nopasswd", F_OK) != 0) {
      u->setpw = 1;
      u->nopass = 0;
    }
    char gecos[96];
    snprintf(gecos, sizeof(gecos), "%s", fld[4]);
    gecos[strcspn(gecos, ",")] = 0;
    snprintf(u->full, sizeof(u->full), "%s", gecos[0] ? gecos : u->name);
    g_nusers++;
  }
  fclose(f);
  for (int i = 0; i < g_nusers; i++)
    if (g_session_user[0] && !strcmp(g_users[i].name, g_session_user)) {
      g_sel = i;
      break;
    }
}

static int g_set_stage;               // 0 = clave nueva, 1 = repetirla
static char g_set_first[PASS_MAX + 1];

// Guarda la clave nueva de `name` en /etc/shadow (sha512-crypt, reescritura atomica).
static int set_shadow_hash(const char *name, const char *plain, char *hash_out, size_t cap) {
  static const char al[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  unsigned char rnd[16];
  FILE *r = fopen("/dev/urandom", "r");
  if (!r || fread(rnd, 1, sizeof(rnd), r) != sizeof(rnd)) {
    if (r)
      fclose(r);
    return -1;
  }
  fclose(r);
  char salt[24] = "$6$";
  for (int i = 0; i < 16; i++)
    salt[3 + i] = al[rnd[i] & 63];
  salt[19] = '$';
  salt[20] = 0;
  char *h = crypt(plain, salt);
  if (!h || h[0] != '$')
    return -1;
  FILE *f = fopen("/etc/shadow", "r");
  if (!f)
    return -1;
  char *out = malloc(65536);
  if (!out) {
    fclose(f);
    return -1;
  }
  size_t n = 0, nl = strlen(name);
  char line[1024];
  int done = 0;
  while (fgets(line, sizeof(line), f)) {
    if (!done && strncmp(line, name, nl) == 0 && line[nl] == ':') {
      char *rest = strchr(line + nl + 1, ':'); // tras el campo de la clave
      n += (size_t)snprintf(out + n, 65536 - n, "%s:%s%s", name, h, rest ? rest : ":19000:0:99999:7:::\n");
      done = 1;
    } else {
      size_t l = strlen(line);
      if (n + l < 65535) {
        memcpy(out + n, line, l);
        n += l;
      }
    }
  }
  fclose(f);
  int rc = -1;
  if (done) {
    FILE *w = fopen("/etc/shadow.new", "w");
    if (w) {
      fchmod(fileno(w), 0600);
      if (fwrite(out, 1, n, w) == n && fflush(w) == 0 && fsync(fileno(w)) == 0) {
        fclose(w);
        if (rename("/etc/shadow.new", "/etc/shadow") == 0)
          rc = 0;
      } else {
        fclose(w);
      }
    }
  }
  free(out);
  if (rc == 0)
    snprintf(hash_out, cap, "%s", h);
  return rc;
}

static int check_password(const user_t *u, const char *pw) {
  if (u->nopass)
    return 1;
  char *r = crypt(pw, u->hash);
  return r && strcmp(r, u->hash) == 0;
}

static void audit(const char *msg, const char *who) {
  FILE *k = fopen("/dev/kmsg", "w");
  if (k) {
    fprintf(k, "[AUDIT] bloqueo: %s %s\n", msg, who);
    fclose(k);
  }
}

static int request_switch(const char *name) {
  int fd = (int)syscall(SYS_OPEN, (uint64_t)"/run/.aurora-session-request.tmp",
                        (uint64_t)(O_WRONLY | O_CREAT | O_TRUNC), 0600, 0, 0);
  if (fd < 0)
    return -1;
  char buf[64];
  int n = snprintf(buf, sizeof(buf), "%s\n", name);
  syscall(SYS_WRITE, (uint64_t)fd, (uint64_t)buf, (uint64_t)n, 0, 0);
  syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  return rename("/run/.aurora-session-request.tmp", "/run/aurora-session-request");
}

// ---------------------------------------------------------------------------
// Pantallas
// ---------------------------------------------------------------------------
static const char *k_dias[] = {"Domingo", "Lunes", "Martes", "Mi\xC3\xA9rcoles", "Jueves",
                               "Viernes", "S\xC3\xA1" "bado"};
static const char *k_meses[] = {"enero", "febrero", "marzo", "abril", "mayo", "junio", "julio",
                                "agosto", "septiembre", "octubre", "noviembre", "diciembre"};

static int g_last_min = -1;
static struct tm g_tm;

static void update_time(void) {
  time_t t = time(NULL);
  gmtime_r(&t, &g_tm);
}

static void draw_clock(int alpha, int dy) {
  char hm[8];
  snprintf(hm, sizeof(hm), "%02d:%02d", g_tm.tm_hour, g_tm.tm_min);
  const lk_font_t *f = &lk_clock;
  int dw = f->g['0'].adv; // cifras tabulares: no baila al cambiar
  int colw = f->g[':'].adv;
  int total = 4 * dw + colw;
  int x = W / 2 - total / 2;
  int base = H * 40 / 100 + dy;
  for (int i = 0; hm[i]; i++) {
    const lk_glyph_t *g = &f->g[(unsigned char)hm[i]];
    int adv = hm[i] == ':' ? colw : dw;
    if (g->bm) {
      int gx = x + (adv - g->w) / 2, gy = base + g->by;
      for (int j = 0; j < g->h; j++) {
        int yy = gy + j;
        if (yy < 0 || yy >= H)
          continue;
        for (int k = 0; k < g->w; k++) {
          int cov = g->bm[j * g->w + k];
          int xx = gx + k;
          if (cov && xx >= 0 && xx < W)
            blend_px(&g_px[yy * W + xx], 0xFFFFFF, mul255(cov, alpha));
        }
      }
    }
    x += adv;
  }
  char date[80];
  snprintf(date, sizeof(date), "%s, %d de %s", k_dias[g_tm.tm_wday % 7], g_tm.tm_mday,
           k_meses[g_tm.tm_mon % 12]);
  text_center(&lk_date, W / 2, base - f->g['0'].h - 34 + dy * 0, date, 0xFFFFFF,
              mul255(alpha, 230));
}

static void draw_chevron_hint(int alpha, int dy) {
  int cx = W / 2, y = H - 96 + dy;
  line_aa(cx - 8, y + 6, cx, y - 2, 2.4f, 0xFFFFFF, mul255(alpha, 200));
  line_aa(cx + 8, y + 6, cx, y - 2, 2.4f, 0xFFFFFF, mul255(alpha, 200));
  const char *msg = "Pulsa Intro o haz clic para continuar";
  text_center(&lk_ui, cx, y + 36, msg, 0xFFFFFF, mul255(alpha, 210));
}

static const uint32_t k_avatar_cols[] = {0x3D7BFF, 0x14B88A, 0x8A5CF6, 0xFF7A3D, 0x0EA5C6};

static uint32_t avatar_color(const char *name) {
  unsigned h = 5381;
  for (; *name; name++)
    h = h * 33 + (unsigned char)*name;
  return k_avatar_cols[h % (sizeof(k_avatar_cols) / sizeof(k_avatar_cols[0]))];
}

static void draw_avatar(float cx, float cy, float r, const user_t *u, int alpha) {
  circle(cx, cy, r, avatar_color(u->name), alpha);
  char ini[8] = {0};
  const char *s = u->full[0] ? u->full : u->name;
  uint32_t cp = utf8_next(&s);
  if (cp >= 'a' && cp <= 'z')
    cp -= 32;
  if (cp < 256) {
    ini[0] = (char)cp;
    if (cp >= 0x80) {
      ini[0] = (char)(0xC0 | (cp >> 6));
      ini[1] = (char)(0x80 | (cp & 0x3F));
    }
  }
  const lk_font_t *f = &lk_avatar;
  const lk_glyph_t *g = glyph_of(f, cp < 256 ? cp : '?');
  float k = r / 56.0f; // la fuente esta pensada para r = 56
  if (k > 0.99f) {
    text_draw(f, (int)(cx - text_w(f, ini) / 2), (int)(cy + g->h / 2 - (g->by + g->h) * 0), ini,
              0xFFFFFF, alpha);
  } else {
    // avatar pequeno: la inicial con la fuente de nombre
    const lk_font_t *f2 = &lk_name;
    text_draw(f2, (int)(cx - text_w(f2, ini) / 2), (int)(cy + 10), ini, 0xFFFFFF, alpha);
  }
}

static int field_x, field_y, field_w = 320, field_h = 48;
static int btn_cx, btn_cy; // boton de entrar (flecha)
static int g_hover_btn;
static int av_x[MAX_USERS], av_y;

static void layout(void) {
  field_x = W / 2 - field_w / 2;
  field_y = H * 52 / 100;
  btn_cx = field_x + field_w - field_h / 2;
  btn_cy = field_y + field_h / 2;
  av_y = H - 130;
}

static void draw_spinner(float cx, float cy, uint64_t t, int alpha) {
  int step = (int)((t / 90) % 12);
  for (int i = 0; i < 12; i++) {
    float ang = (float)i * 3.14159265f / 6.0f;
    int k = (step - i + 12) % 12;
    int a = alpha * (255 - k * 18) / 255;
    if (a < 30)
      a = 30;
    circle(cx + sinf(ang) * 18, cy - cosf(ang) * 18, 3.0f, 0xFFFFFF, a);
  }
}

static void draw_login(int alpha, uint64_t t) {
  if (alpha <= 0)
    return;
  const user_t *u = g_nusers ? &g_users[g_sel] : NULL;
  if (!u)
    return;
  int cx = W / 2;
  int ay = H * 31 / 100;
  draw_avatar((float)cx, (float)ay, 56, u, alpha);
  text_center(&lk_name, cx, ay + 56 + 54, u->full, 0xFFFFFF, alpha);

  if (g_state == ST_WAIT) {
    draw_spinner((float)cx, (float)(field_y + 24), t, alpha);
    text_center(&lk_ui, cx, field_y + 80, "Iniciando sesi\xC3\xB3n\xE2\x80\xA6" + 0, 0xFFFFFF,
                mul255(alpha, 220));
    return;
  }

  int off = 0;
  if (g_shake_t >= 0) {
    static const int k_sh[] = {0, -10, 10, -8, 8, -5, 5, -2, 2, 0};
    int i = g_shake_t / 40;
    off = i < 10 ? k_sh[i] : 0;
  }
  if (u->nopass) {
    int bw = 220;
    round_rect(cx - bw / 2, field_y, bw, field_h, field_h / 2, 0xFFFFFF, mul255(alpha, 60));
    text_center(&lk_ui, cx, field_y + 30, "Iniciar sesi\xC3\xB3n", 0xFFFFFF, alpha);
  } else {
    round_rect(field_x + off, field_y, field_w, field_h, field_h / 2, 0xFFFFFF,
               mul255(alpha, 54));
    round_rect(field_x + off, field_y, field_w, 1, 0, 0xFFFFFF, 0); // (reservado)
    if (g_plen == 0) {
      text_draw(&lk_ui, field_x + 22 + off, field_y + 30,
                u->setpw ? (g_set_stage ? "Repite la contrase\xC3\xB1" "a" : "Crea una contrase\xC3\xB1" "a")
                         : "Contrase\xC3\xB1" "a",
                0xFFFFFF, mul255(alpha, 150));
    } else {
      int nch = 0; /* caracteres, no bytes (ñ = 2 bytes UTF-8, 1 punto) */
      for (int i = 0; i < g_plen; i++)
        nch += ((unsigned char)g_pass[i] & 0xC0) != 0x80;
      int shown = nch > 18 ? 18 : nch;
      for (int i = 0; i < shown; i++)
        circle((float)(field_x + 30 + i * 15 + off), (float)btn_cy, 4.6f, 0xFFFFFF, alpha);
    }
    int nchc = 0;
    for (int i = 0; i < g_plen; i++)
      nchc += ((unsigned char)g_pass[i] & 0xC0) != 0x80;
    if (g_caret && nchc < 18) {
      int cxp = field_x + 22 + off + (nchc ? (nchc - 1) * 15 + 18 : 0);
      fill_rect_a(cxp, field_y + 13, 2, field_h - 26, 0xFFFFFF, mul255(alpha, 220));
    }
    // boton de entrar
    int hot = g_hover_btn || g_plen > 0;
    circle((float)(btn_cx + off), (float)btn_cy, 17.0f, 0xFFFFFF,
           mul255(alpha, hot ? 235 : 120));
    uint32_t ac = 0x20242C;
    line_aa((float)(btn_cx - 6 + off), (float)btn_cy, (float)(btn_cx + 6 + off), (float)btn_cy,
            2.4f, ac, alpha);
    line_aa((float)(btn_cx + 1 + off), (float)(btn_cy - 6), (float)(btn_cx + 7 + off),
            (float)btn_cy, 2.4f, ac, alpha);
    line_aa((float)(btn_cx + 1 + off), (float)(btn_cy + 6), (float)(btn_cx + 7 + off),
            (float)btn_cy, 2.4f, ac, alpha);
  }
  if (g_err && t < g_err_until)
    text_center(&lk_ui, cx, field_y + field_h + 38, g_err, 0xFFB4A8, alpha);

  // Otros usuarios
  if (g_nusers > 1) {
    int sp = 120, x0 = cx - (g_nusers * sp) / 2 + sp / 2;
    for (int i = 0; i < g_nusers; i++) {
      av_x[i] = x0 + i * sp;
      float r = 28;
      if (i == g_sel)
        ring((float)av_x[i], (float)av_y, r + 6, 2.2f, 0xFFFFFF, mul255(alpha, 230));
      draw_avatar((float)av_x[i], (float)av_y, r, &g_users[i], mul255(alpha, i == g_sel ? 255 : 200));
      text_center(&lk_small, av_x[i], av_y + r + 28, g_users[i].name, 0xFFFFFF,
                  mul255(alpha, i == g_sel ? 255 : 170));
    }
  }
  text_center(&lk_small, cx, H - 40, "Esc: volver a la pantalla de bloqueo", 0xFFFFFF,
              mul255(alpha, 120));
}

static void compose(uint64_t t) {
  // Fondo: mezcla entre el nitido y el desenfocado segun la transicion.
  if (g_t > 0)
    build_login_bg();
  if (g_t <= 0) {
    memcpy(g_px, g_bg_lock, (size_t)W * H * 4);
  } else if (g_t >= 256) {
    memcpy(g_px, g_bg_login, (size_t)W * H * 4);
  } else {
    int k = g_t, ik = 256 - g_t;
    for (int i = 0; i < W * H; i++) {
      uint32_t a = g_bg_lock[i], b = g_bg_login[i];
      uint32_t r = ((((a >> 16) & 255) * ik) + (((b >> 16) & 255) * k)) >> 8;
      uint32_t g = ((((a >> 8) & 255) * ik) + (((b >> 8) & 255) * k)) >> 8;
      uint32_t bl = (((a & 255) * ik) + ((b & 255) * k)) >> 8;
      g_px[i] = 0xFF000000u | (r << 16) | (g << 8) | bl;
    }
  }
  int la = 255 - (g_t > 255 ? 255 : g_t); // alfa del bloqueo
  if (la > 0) {
    draw_clock(la, -(g_t * 48 / 256));
    draw_chevron_hint(la, -(g_t * 20 / 256));
  }
  draw_login(g_t > 255 ? 255 : g_t, t);
}

static void present(void) {
  sys_win_blit(g_win, 0, 0, W, H, 0, 0, W, g_px);
}

// ---------------------------------------------------------------------------
// Logica
// ---------------------------------------------------------------------------
static void unlock(void) {
  sys_win_destroy(g_win);
  usleep(400000); // el kernel hace el fundido de salida
  _exit(0);
}

static void goto_login(void) {
  load_users();
  if (g_nusers == 0) { // sin usuarios configurados: directo al escritorio
    unlock();
    return;
  }
  g_plen = 0;
  g_pass[0] = 0;
  g_err = NULL;
  g_state = ST_LOGIN;
  g_dirty = 1;
}

static void goto_lock(void) {
  g_state = ST_LOCK;
  g_plen = 0;
  g_pass[0] = 0;
  g_err = NULL;
  g_dirty = 1;
}

static void fail(uint64_t t, const char *msg) {
  g_err = msg;
  g_err_until = t + 4000;
  g_shake_start = t;
  g_shake_t = 0;
  g_lockout_until = t + 900;
  g_plen = 0;
  g_pass[0] = 0;
  g_dirty = 1;
}

static void submit(void) {
  uint64_t t = now_ms();
  if (t < g_lockout_until || g_state != ST_LOGIN || !g_nusers)
    return;
  user_t *u = &g_users[g_sel];
  if (u->setpw) {
    if (g_plen < 4) {
      fail(t, "M\xC3\xADnimo 4 caracteres");
      return;
    }
    if (g_set_stage == 0) {
      memcpy(g_set_first, g_pass, sizeof(g_set_first));
      g_set_stage = 1;
      g_plen = 0;
      g_pass[0] = 0;
      g_err = NULL;
      g_dirty = 1;
      return;
    }
    int same = strcmp(g_set_first, g_pass) == 0;
    memset(g_set_first, 0, sizeof(g_set_first));
    g_set_stage = 0;
    if (!same) {
      fail(t, "No coinciden");
      return;
    }
    if (set_shadow_hash(u->name, g_pass, u->hash, sizeof(u->hash)) != 0) {
      fail(t, "No se pudo guardar la clave");
      return;
    }
    u->setpw = 0;
    audit("clave creada para", u->name);
  } else if (!check_password(u, g_pass)) {
    audit("clave incorrecta de", u->name);
    fail(t, "Contrase\xC3\xB1" "a incorrecta");
    return;
  }
  memset(g_pass, 0, sizeof(g_pass));
  g_plen = 0;
  audit("inicio de sesion de", u->name);
  if (g_session_user[0] && !strcmp(g_session_user, u->name)) {
    unlock();
    return;
  }
  if (request_switch(u->name) != 0) {
    fail(t, "No se pudo cambiar de sesi\xC3\xB3n");
    return;
  }
  snprintf(g_wait_name, sizeof(g_wait_name), "%s", u->name);
  g_wait_start = t;
  g_wait_done = 0;
  g_state = ST_WAIT;
  g_dirty = 1;
}

static void poll_wait(uint64_t t) {
  char cur[32] = {0};
  FILE *f = fopen("/run/aurora-session", "r");
  if (f) {
    if (fgets(cur, sizeof(cur), f))
      cur[strcspn(cur, "\r\n ")] = 0;
    fclose(f);
  }
  int pending = access("/run/aurora-session-request", F_OK) == 0;
  if (!g_wait_done && !pending && !strcmp(cur, g_wait_name))
    g_wait_done = t;
  if (g_wait_done && t - g_wait_done > 2500) // que salgan terminal y compositor
    unlock();
  if (t - g_wait_start > 25000) {
    g_state = ST_LOGIN;
    fail(t, "No se pudo iniciar la sesi\xC3\xB3n");
  }
}

static void select_user(int i) {
  if (i < 0 || i >= g_nusers || i == g_sel)
    return;
  g_sel = i;
  g_plen = 0;
  g_pass[0] = 0;
  g_err = NULL;
  g_dirty = 1;
}

static void on_char(int c) {
  uint64_t t = now_ms();
  if (g_state == ST_WAIT)
    return;
  // Secuencias de flecha: ESC [ C / D
  if (g_esc == 1) {
    if (c == '[' || c == 'O') {
      g_esc = 2;
      return;
    }
    g_esc = 0; // ESC suelta + otra tecla
    if (g_state == ST_LOGIN)
      goto_lock();
  } else if (g_esc == 2) {
    g_esc = 0;
    if (g_state == ST_LOGIN && g_nusers > 1) {
      if (c == 'C')
        select_user((g_sel + 1) % g_nusers);
      else if (c == 'D')
        select_user((g_sel + g_nusers - 1) % g_nusers);
    }
    return;
  }
  if (c == 0x1B) {
    g_esc = 1;
    g_esc_at = t;
    return;
  }
  if (g_state == ST_LOCK) {
    if (c == '\r' || c == '\n' || c == ' ') {
      goto_login();
    } else if ((c >= 0x20 && c < 0x7F) || (c >= 0x80 && c <= 0xFF)) { // la primera tecla ya es parte de la clave
      goto_login();
      if (g_state == ST_LOGIN && !g_users[g_sel].nopass && g_plen < PASS_MAX) {
        g_pass[g_plen++] = (char)c;
        g_pass[g_plen] = 0;
      }
    }
    return;
  }
  // ST_LOGIN
  if (c == '\r' || c == '\n') {
    submit();
  } else if (c == 0x7F || c == 0x08) {
    while (g_plen > 0 && ((unsigned char)g_pass[g_plen - 1] & 0xC0) == 0x80)
      g_pass[--g_plen] = 0;
    if (g_plen > 0)
      g_pass[--g_plen] = 0;
    g_dirty = 1;
  } else if (c == 0x15) { // Ctrl+U
    g_plen = 0;
    g_pass[0] = 0;
    g_dirty = 1;
  } else if (c == '\t') {
    if (g_nusers > 1)
      select_user((g_sel + 1) % g_nusers);
  } else if (((c >= 0x20 && c < 0x7F) || (c >= 0x80 && c <= 0xFF)) && g_plen < PASS_MAX &&
             !g_users[g_sel].nopass) {
    /* bytes UTF-8 (ñ, ¿, º...): la Terminal y sudo los pasan tal cual */
    g_pass[g_plen++] = (char)c;
    g_pass[g_plen] = 0;
    g_err = NULL;
    g_dirty = 1;
  }
}

static int near_btn(int x, int y) {
  int dx = x - btn_cx, dy = y - btn_cy;
  return dx * dx + dy * dy <= 20 * 20;
}

static void on_click(int x, int y) {
  if (g_state == ST_LOCK) {
    goto_login();
    return;
  }
  if (g_state != ST_LOGIN)
    return;
  const user_t *u = &g_users[g_sel];
  if (g_nusers > 1)
    for (int i = 0; i < g_nusers; i++) {
      int dx = x - av_x[i], dy = y - av_y;
      if (dx * dx + dy * dy <= 36 * 36) {
        select_user(i);
        return;
      }
    }
  if (u->nopass) {
    if (x >= W / 2 - 110 && x < W / 2 + 110 && y >= field_y && y < field_y + field_h)
      submit();
  } else if (near_btn(x, y)) {
    submit();
  }
}

/* Hitos del arranque en el log del kernel (aurora-arranque los muestra). */
static void boot_mark(const char *what) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  fprintf(stderr, "[bloqueo] %s (%ld.%03ld s)\n", what, (long)ts.tv_sec,
          ts.tv_nsec / 1000000);
}

int main(void) {
  boot_mark("inicio");
  uint32_t sz = sys_screen_size();
  W = (int)(sz >> 16);
  H = (int)(sz & 0xFFFF);
  if (W < 640 || H < 480) {
    W = 1024;
    H = 768;
  }
  if (W > 4096)
    W = 4096;
  if (H > 4096)
    H = 4096;
  g_px = (uint32_t *)malloc((size_t)W * H * 4);
  if (!g_px)
    return 1;
  // El fondo se prepara ANTES de pedir la ventana: mientras tanto el compositor
  // sigue mostrando el logo de arranque; si la ventana existiera sin contenido
  // se veria un hueco entre el logo y el reloj.
  layout();
  if (build_backgrounds() != 0)
    return 1;
  boot_mark("fondo listo");
  load_users(); // para saber ya si habra login (y la sesion actual)
  update_time();
  compose(now_ms()); // primer fotograma hecho antes de tener ventana
  struct {
    uint32_t flags;
    char title[64];
  } req;
  memset(&req, 0, sizeof(req));
  req.flags = 1u << 8; // WIN_FLAGS_LOCK
  snprintf(req.title, sizeof(req.title), "Pantalla de bloqueo");
  g_win = (int)syscall(ASYS_WIN_CREATE_EX, 0, 0, (uint64_t)W, (uint64_t)H, (uint64_t)&req);
  if (g_win < 0) {
    fprintf(stderr, "bloqueo: el kernel no da la ventana de bloqueo\n");
    return 1;
  }
  present();
  g_dirty = 0;
  boot_mark("ventana creada con el primer fotograma");
  {
    /* init espera a esto para lanzar lo pesado (precarga, Wayland...). */
    int fd = (int)syscall(SYS_OPEN, (uint64_t)"/run/aurora-lock-ready",
                          (uint64_t)(O_WRONLY | O_CREAT | O_TRUNC), 0644, 0, 0);
    if (fd >= 0)
      syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  }
  build_login_bg();

  uint64_t last_blink = 0, last_clock = 0, last_frame = 0;
  for (;;) {
    uint64_t t = now_ms();
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_TTY_INPUT) {
        on_char(ev.x);
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF);
        int released = (ev.data >> 8) & 1;
        int motion = (int)((ev.data >> 9) & 1);
        if (btn == 0 && !released && !motion)
          on_click(ev.x, ev.y);
      } else if (ev.type == WINSRV_EV_PTR) {
        int h = g_state == ST_LOGIN && !g_users[g_sel].nopass && near_btn(ev.x, ev.y);
        g_mx = ev.x;
        g_my = ev.y;
        if (h != g_hover_btn) {
          g_hover_btn = h;
          g_dirty = 1;
        }
      } else if (ev.type == WINSRV_EV_FOCUS) {
        g_dirty = 1;
      }
    }
    if (g_esc == 1 && t - g_esc_at > 60) { // ESC suelta
      g_esc = 0;
      if (g_state == ST_LOGIN)
        goto_lock();
    }
    // Reloj
    if (t - last_clock >= 500) {
      last_clock = t;
      update_time();
      if (g_tm.tm_min != g_last_min) {
        g_last_min = g_tm.tm_min;
        g_dirty = 1;
      }
    }
    // Transicion bloqueo <-> login
    int target = g_state == ST_LOCK ? 0 : 256;
    int animating = 0;
    if (g_t != target) {
      int dt = last_frame ? (int)(t - last_frame) : 16;
      if (dt < 1)
        dt = 1;
      int step = dt * 256 / 260;
      if (step < 4)
        step = 4;
      g_t = g_t < target ? (g_t + step > target ? target : g_t + step)
                          : (g_t - step < target ? target : g_t - step);
      g_dirty = 1;
      animating = 1;
    }
    if (g_state == ST_LOGIN && t - last_blink >= 530) {
      last_blink = t;
      g_caret ^= 1;
      g_dirty = 1;
    }
    if (g_shake_t >= 0) {
      g_shake_t = (int)(t - g_shake_start);
      if (g_shake_t > 400)
        g_shake_t = -1;
      g_dirty = 1;
      animating = 1;
    }
    if (g_state == ST_WAIT) {
      poll_wait(t);
      g_dirty = 1;
      animating = 1;
    }
    if (g_err && t >= g_err_until) {
      g_err = NULL;
      g_dirty = 1;
    }
    if (g_dirty) {
      g_dirty = 0;
      last_frame = t;
      compose(t);
      present();
    } else {
      last_frame = 0;
    }
    usleep(animating ? 16000 : 40000);
  }
  return 0;
}
