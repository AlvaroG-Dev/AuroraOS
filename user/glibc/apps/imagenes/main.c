// user/glibc/apps/imagenes/main.c
//
// Imágenes de Aurora OS: visor de PNG, JPEG (baseline), BMP y PPM/PGM.
//   - `imagenes FICHERO` abre una imagen (Archivos la abre con doble clic);
//     sin argumento, la primera de /system/wallpapers. `imagenes --fondo
//     FICHERO` la pone de fondo sin abrir ventana.
//   - Se ajusta a la ventana; rueda o + / - para acercar y alejar (hacia el
//     puntero), 1 = tamaño real, 0 = ajustar; arrastrar para moverse.
//   - Girar (r y l), abrir otra imagen (o), clic derecho para el menú.
//   - Flechas izquierda/derecha: imagen anterior/siguiente de la carpeta.
//   - "Usar como fondo": la escala a la pantalla, la guarda como BMP en /data
//     (o en $HOME) y la pone de fondo de escritorio (ASYS_WALLPAPER_SET).
// La ventana se puede redimensionar y maximizar. Colores sólidos; el coral de
// su icono como color propio; sigue el modo claro/oscuro.

#pragma GCC diagnostic ignored "-Wformat-truncation"

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/font_system.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../lib/image_dec.h"
#include "../../../lib/text_aa.h"
#include "../../../syscall.h"
#include <stdlib.h>
#include <time.h>

#undef puts
#undef printf
#include <stdio.h>

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_icons.h"
#include "../../../lib/aurora_dialogs.h"

extern void _exit(int status) __attribute__((noreturn));
char *strstr(const char *haystack, const char *needle);

#define TITLEBAR_H 38 // = AURORA_TITLEBAR_HEIGHT (kernel/gfx/theme.h)
#define BAR_H 60
#define MAX_FILES 1024
#define PATH_MAX_I 512

#define ACCENT 0xFFFF4D5Eu // coral de su icono
static const aui_pal_t *P;

static aui_canvas_t cv = {0, 960, 660}; // área de cliente
#define g_px cv.px
#define g_cw cv.w
#define g_ch cv.h
static const font_aa_t *g_font;
static int g_win = -1;
static int g_dirty = 1;
static uint32_t g_theme_seen;
static char g_msg[160];
static uint64_t g_msg_until;

// Imagen actual.
static uint32_t *g_img;
static int g_iw, g_ih;
static char g_path[PATH_MAX_I];
static char g_err[160];
static double g_zoom = 1;
static int g_fit = 1;
static double g_cx, g_cy; // punto de la imagen en el centro de la vista

// Imágenes de la carpeta.
static char (*g_files)[256];
static int g_nfiles, g_idx = -1;
static char g_dir[PATH_MAX_I];

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void flash(const char *m) {
  snprintf(g_msg, sizeof(g_msg), "%s", m);
  g_msg_until = now_ms() + 4000;
  g_dirty = 1;
}

static int view_h(void) { return g_ch - BAR_H; }

// ---- Ficheros ----
static uint8_t *read_all(const char *path, size_t *out_n) {
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                        (uint64_t)O_RDONLY, 0, 0);
  if (fd < 0)
    return NULL;
  size_t cap = 1 << 20, n = 0;
  uint8_t *b = (uint8_t *)malloc(cap);
  while (b) {
    if (n == cap) {
      if (cap >= (256u << 20)) { // 256 MiB: no es una imagen razonable
        free(b);
        b = NULL;
        break;
      }
      uint8_t *nb = (uint8_t *)realloc(b, cap * 2);
      if (!nb) {
        free(b);
        b = NULL;
        break;
      }
      b = nb;
      cap *= 2;
    }
    long r = syscall(SYS_READ, (uint64_t)fd, (uint64_t)(b + n), (uint64_t)(cap - n), 0, 0);
    if (r <= 0)
      break;
    n += (size_t)r;
  }
  syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  *out_n = n;
  return b;
}

struct linux_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

static int name_cmp(const void *a, const void *b) {
  const char *x = (const char *)a, *y = (const char *)b;
  for (;; x++, y++) {
    int cx = (unsigned char)*x, cy = (unsigned char)*y;
    if (cx >= 'A' && cx <= 'Z') cx += 32;
    if (cy >= 'A' && cy <= 'Z') cy += 32;
    if (cx != cy || !cx)
      return cx - cy;
  }
}

static void scan_dir(const char *path) {
  snprintf(g_dir, sizeof(g_dir), "%s", path);
  char *sl = strrchr(g_dir, '/');
  const char *base = path;
  if (sl) {
    base = path + (sl - g_dir) + 1;
    if (sl == g_dir)
      sl[1] = 0;
    else
      *sl = 0;
  } else {
    snprintf(g_dir, sizeof(g_dir), ".");
  }
  if (!g_files)
    g_files = malloc(sizeof(*g_files) * MAX_FILES);
  g_nfiles = 0;
  g_idx = -1;
  if (!g_files)
    return;
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)g_dir,
                        (uint64_t)(O_RDONLY | 0x10000), 0, 0);
  if (fd < 0)
    return;
  static char buf[16384];
  for (;;) {
    long n = syscall(SYS_GETDENTS64, (uint64_t)fd, (uint64_t)buf, sizeof(buf), 0, 0);
    if (n <= 0)
      break;
    for (long off = 0; off < n;) {
      struct linux_dirent64 *d = (struct linux_dirent64 *)(buf + off);
      off += d->d_reclen;
      if (d->d_name[0] == '.' || g_nfiles >= MAX_FILES || !img_is_image_name(d->d_name) ||
          strlen(d->d_name) >= 256)
        continue;
      snprintf(g_files[g_nfiles++], 256, "%s", d->d_name);
    }
  }
  syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  qsort(g_files, (size_t)g_nfiles, sizeof(*g_files), name_cmp);
  for (int i = 0; i < g_nfiles; i++)
    if (!strcmp(g_files[i], base))
      g_idx = i;
}

static void set_title(void) {
  const char *b = strrchr(g_path, '/');
  b = b ? b + 1 : g_path;
  char t[96];
  if (g_path[0])
    snprintf(t, sizeof(t), "%s - Imágenes", b);
  else
    snprintf(t, sizeof(t), "Imágenes");
  if (g_win >= 0)
    sys_win_set_title(g_win, t);
}

static void fit_view(void) {
  g_fit = 1;
  g_cx = g_iw / 2.0;
  g_cy = g_ih / 2.0;
  if (!g_img)
    return;
  double zx = (double)g_cw / g_iw, zy = (double)view_h() / g_ih;
  g_zoom = zx < zy ? zx : zy;
  if (g_zoom > 1)
    g_zoom = 1; // no ampliar las pequeñas al ajustar
  if (g_zoom <= 0)
    g_zoom = 0.01;
}

static void load_image(const char *path) {
  free(g_img);
  g_img = NULL;
  g_iw = g_ih = 0;
  g_err[0] = 0;
  snprintf(g_path, sizeof(g_path), "%s", path);
  size_t n = 0;
  uint8_t *d = read_all(path, &n);
  if (!d) {
    snprintf(g_err, sizeof(g_err), "No se puede leer el fichero");
  } else {
    g_img = img_decode(d, n, &g_iw, &g_ih);
    free(d);
    if (!g_img)
      snprintf(g_err, sizeof(g_err), "No se puede abrir: %s", img_error);
  }
  fit_view();
  set_title();
  g_dirty = 1;
}

static void step_image(int d) {
  if (g_nfiles <= 0)
    return;
  int i = g_idx < 0 ? 0 : (g_idx + d + g_nfiles) % g_nfiles;
  g_idx = i;
  char p[PATH_MAX_I + 260];
  snprintf(p, sizeof(p), "%s%s%s", g_dir, strcmp(g_dir, "/") ? "/" : "", g_files[i]);
  load_image(p);
}

// ---- Fondo de escritorio ----
static int write_bmp(const char *path, const uint32_t *px, int w, int h) {
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                        (uint64_t)(O_WRONLY | O_CREAT | O_TRUNC), 0644, 0);
  if (fd < 0)
    return -1;
  int stride = (w * 3 + 3) & ~3;
  uint32_t size = 54u + (uint32_t)stride * h;
  uint8_t hd[54];
  memset(hd, 0, sizeof(hd));
  hd[0] = 'B';
  hd[1] = 'M';
  memcpy(hd + 2, &size, 4);
  uint32_t v = 54;
  memcpy(hd + 10, &v, 4);
  v = 40;
  memcpy(hd + 14, &v, 4);
  memcpy(hd + 18, &w, 4);
  memcpy(hd + 22, &h, 4);
  hd[26] = 1;
  hd[28] = 24;
  v = (uint32_t)stride * h;
  memcpy(hd + 34, &v, 4);
  int ok = syscall(SYS_WRITE, (uint64_t)fd, (uint64_t)hd, 54, 0, 0) == 54;
  uint8_t *row = (uint8_t *)malloc((size_t)stride * 64);
  for (int y0 = h - 1; ok && row && y0 >= 0; y0 -= 64) {
    int nrows = 0;
    for (int y = y0; y > y0 - 64 && y >= 0; y--, nrows++) {
      uint8_t *r = row + (size_t)nrows * stride;
      memset(r, 0, stride);
      for (int x = 0; x < w; x++) {
        uint32_t c = px[(size_t)y * w + x];
        r[x * 3] = c & 0xFF;
        r[x * 3 + 1] = (c >> 8) & 0xFF;
        r[x * 3 + 2] = (c >> 16) & 0xFF;
      }
    }
    size_t len = (size_t)nrows * stride;
    ok = syscall(SYS_WRITE, (uint64_t)fd, (uint64_t)row, (uint64_t)len, 0, 0) == (long)len;
  }
  free(row);
  syscall(74 /* fsync */, (uint64_t)fd, 0, 0, 0, 0);
  syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  return ok && row ? 0 : -1;
}

static int g_gui; // 1 con ventana abierta: los errores salen en diálogo estándar

static void report(const char *heading, const char *body) {
  if (g_gui)
    aui_error(heading, body);
  else
    flash(body);
}

static void set_as_wallpaper(void) {
  if (!g_img) {
    report("No hay ninguna imagen abierta", "Abre una imagen desde Archivos y vuelve a intentarlo.");
    return;
  }
  uint32_t ss = sys_screen_size();
  int sw = (int)(ss >> 16), sh = (int)(ss & 0xFFFF);
  if (sw <= 0 || sh <= 0) {
    sw = 1920;
    sh = 1080;
  }
  uint32_t *o = (uint32_t *)malloc((size_t)sw * sh * 4);
  if (!o) {
    report("No se pudo preparar el fondo", "Sin memoria suficiente para ajustar la imagen a la pantalla.");
    return;
  }
  // Llenar la pantalla recortando lo que sobre (centrado), muestreo 2x2.
  double z = (double)sw / g_iw > (double)sh / g_ih ? (double)sw / g_iw : (double)sh / g_ih;
  double ox = (g_iw - sw / z) / 2, oy = (g_ih - sh / z) / 2;
  for (int y = 0; y < sh; y++)
    for (int x = 0; x < sw; x++) {
      uint32_t r = 0, g = 0, b = 0;
      for (int k = 0; k < 4; k++) {
        int sx = (int)(ox + (x + 0.25 + 0.5 * (k & 1)) / z);
        int sy = (int)(oy + (y + 0.25 + 0.5 * (k >> 1)) / z);
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
        if (sx >= g_iw) sx = g_iw - 1;
        if (sy >= g_ih) sy = g_ih - 1;
        uint32_t c = g_img[(size_t)sy * g_iw + sx];
        uint32_t a = c >> 24; // transparencia sobre negro
        r += ((c >> 16) & 0xFF) * a / 255;
        g += ((c >> 8) & 0xFF) * a / 255;
        b += (c & 0xFF) * a / 255;
      }
      o[(size_t)y * sw + x] = 0xFF000000u | ((r / 4) << 16) | ((g / 4) << 8) | (b / 4);
    }
  char dst[PATH_MAX_I];
  snprintf(dst, sizeof(dst), "/data/aurora-fondo.bmp");
  int rc = write_bmp(dst, o, sw, sh);
  if (rc != 0) {
    const char *home = getenv("HOME");
    snprintf(dst, sizeof(dst), "%s/.aurora-fondo.bmp", home && home[0] ? home : "/tmp");
    rc = write_bmp(dst, o, sw, sh);
  }
  if (rc != 0) { // sin /data ni $HOME escribibles: solo esta sesión
    snprintf(dst, sizeof(dst), "/tmp/aurora-fondo.bmp");
    rc = write_bmp(dst, o, sw, sh);
  }
  free(o);
  if (rc != 0) {
    report("No se pudo guardar el fondo", "No hay ningún sitio escribible (/data, tu carpeta personal ni /tmp) donde guardar la imagen.");
    return;
  }
  if (sys_wallpaper_set(dst) != 0)
    report("No se pudo poner el fondo", "El sistema no aceptó la imagen como fondo de escritorio.");
  else
    flash("Puesta como fondo de escritorio");
}

static void rotate(int dir) {
  if (!g_img)
    return;
  uint32_t *o = malloc((size_t)g_iw * (size_t)g_ih * 4);
  if (!o)
    return;
  for (int y = 0; y < g_ih; y++)
    for (int x = 0; x < g_iw; x++) {
      int nx = dir > 0 ? g_ih - 1 - y : y, ny = dir > 0 ? x : g_iw - 1 - x;
      o[(size_t)ny * (size_t)g_ih + (size_t)nx] = g_img[(size_t)y * (size_t)g_iw + (size_t)x];
    }
  free(g_img);
  g_img = o;
  int t = g_iw;
  g_iw = g_ih;
  g_ih = t;
  fit_view();
  g_dirty = 1;
}

static void open_dialog(void) {
  char out[PATH_MAX_I];
  const char *home = getenv("HOME");
  aui_dlg_accent = ACCENT;
  if (aui_file_dialog(0, "Abrir una imagen", g_dir[0] && g_path[0] ? g_dir : home ? home : "/", "", out, sizeof(out))) {
    load_image(out);
    scan_dir(out);
  }
  g_dirty = 1;
}

// ---- Dibujo ----
static void fill(int x, int y, int w, int h, uint32_t c) { aui_fill(&cv, x, y, w, h, c); }

static inline uint32_t over(uint32_t c, uint32_t bg) {
  uint32_t a = c >> 24;
  if (a == 255)
    return c;
  if (a == 0)
    return bg;
  uint32_t r = (((c >> 16) & 0xFF) * a + ((bg >> 16) & 0xFF) * (255 - a)) / 255;
  uint32_t g = (((c >> 8) & 0xFF) * a + ((bg >> 8) & 0xFF) * (255 - a)) / 255;
  uint32_t b = ((c & 0xFF) * a + (bg & 0xFF) * (255 - a)) / 255;
  return 0xFF000000u | (r << 16) | (g << 8) | b;
}

// Reduce con promedio de todos los píxeles que caen en cada punto y amplía con
// interpolación, así no se ven escalones. A partir de 8x se enseñan los píxeles
// a propósito: a ese aumento es lo que se quiere mirar.
static void draw_image(void) {
  int vh = view_h();
  double z = g_zoom;
  double left = g_cw / 2.0 - g_cx * z, top = vh / 2.0 - g_cy * z;
  int x0 = (int)(left > 0 ? left : 0), y0 = (int)(top > 0 ? top : 0);
  int x1 = (int)(left + g_iw * z + 0.5), y1 = (int)(top + g_ih * z + 0.5);
  if (x1 > g_cw) x1 = g_cw;
  if (y1 > vh) y1 = vh;
  // La foto no lleva cristal: sus colores se ven tal cual.
  int sy0 = y0 > 2 ? y0 : 2;
  sys_win_set_solid(g_win, x0, sy0, x1 > x0 ? x1 - x0 : 0, y1 > sy0 ? y1 - sy0 : 0);
  uint32_t ck[2] = {P->panel, P->field};
  float inv = (float)(1.0 / z);
  for (int y = y0; y < y1; y++) {
    uint32_t *row = &g_px[y * g_cw];
    float fy = (float)((y - top) / z);
    for (int x = x0; x < x1; x++) {
      uint32_t chk = ck[((x >> 3) ^ (y >> 3)) & 1];
      float fx = (float)((x - left) / z);
      if (z >= 8 || z == 1) {
        int sx = (int)(fx + inv / 2), sy = (int)(fy + inv / 2);
        if (sx >= 0 && sy >= 0 && sx < g_iw && sy < g_ih)
          row[x] = over(g_img[(size_t)sy * (size_t)g_iw + (size_t)sx], chk);
        continue;
      }
      uint32_t c;
      if (z > 1) { // bilineal
        float ux = fx + inv / 2 - 0.5f, uy = fy + inv / 2 - 0.5f;
        ux = ux < 0 ? 0 : ux;
        uy = uy < 0 ? 0 : uy;
        int sx = (int)ux, sy = (int)uy;
        sx = sx > g_iw - 1 ? g_iw - 1 : sx;
        sy = sy > g_ih - 1 ? g_ih - 1 : sy;
        uint32_t wx = (uint32_t)((ux - (float)sx) * 256), wy = (uint32_t)((uy - (float)sy) * 256);
        wx = wx > 256 ? 256 : wx;
        wy = wy > 256 ? 256 : wy;
        int bx = sx + 1 < g_iw ? sx + 1 : sx, by = sy + 1 < g_ih ? sy + 1 : sy;
        uint32_t p[4] = {over(g_img[(size_t)sy * (size_t)g_iw + (size_t)sx], chk),
                         over(g_img[(size_t)sy * (size_t)g_iw + (size_t)bx], chk),
                         over(g_img[(size_t)by * (size_t)g_iw + (size_t)sx], chk),
                         over(g_img[(size_t)by * (size_t)g_iw + (size_t)bx], chk)};
        c = 0;
        for (int s = 0; s < 24; s += 8) {
          uint32_t a = ((p[0] >> s) & 255) * (256 - wx) + ((p[1] >> s) & 255) * wx;
          uint32_t b = ((p[2] >> s) & 255) * (256 - wx) + ((p[3] >> s) & 255) * wx;
          c |= ((a * (256 - wy) + b * wy) >> 16) << s;
        }
      } else { // promedio de área (con tope de 6x6 muestras)
        int sx0 = (int)fx, sy0 = (int)fy, sx1 = (int)(fx + inv), sy1 = (int)(fy + inv);
        sx0 = sx0 < 0 ? 0 : sx0;
        sy0 = sy0 < 0 ? 0 : sy0;
        sx1 = sx1 >= g_iw ? g_iw - 1 : sx1;
        sy1 = sy1 >= g_ih ? g_ih - 1 : sy1;
        int st = (int)(inv / 6) + 1;
        uint32_t r = 0, g = 0, b = 0, w = 0;
        for (int j = sy0; j <= sy1; j += st) {
          float ya = fy > (float)j ? fy : (float)j, yb = fy + inv < (float)(j + 1) ? fy + inv : (float)(j + 1);
          uint32_t wy = st > 1 ? 16 : (uint32_t)((yb - ya) * 16 + 0.5f);
          for (int i = sx0; i <= sx1; i += st) {
            float xa = fx > (float)i ? fx : (float)i, xb = fx + inv < (float)(i + 1) ? fx + inv : (float)(i + 1);
            uint32_t k = wy * (st > 1 ? 16 : (uint32_t)((xb - xa) * 16 + 0.5f));
            uint32_t p = over(g_img[(size_t)j * (size_t)g_iw + (size_t)i], chk);
            r += ((p >> 16) & 255) * k;
            g += ((p >> 8) & 255) * k;
            b += (p & 255) * k;
            w += k;
          }
        }
        c = w ? ((r / w) << 16) | ((g / w) << 8) | (b / w) : chk;
      }
      row[x] = 0xFF000000u | (c & 0xFFFFFF);
    }
  }
}

// Barra inferior: pasar imagen, zoom, girar, abrir y fondo.
enum { B_PREV, B_NEXT, B_ZOUT, B_PCT, B_ZIN, B_FIT, B_ROTL, B_ROTR, B_OPEN, B_WALL, B_COUNT };
static int g_btn_x[B_COUNT], g_btn_w[B_COUNT], g_txt_x, g_txt_w;
static int g_btn_down = -1, g_btn_hover = -1;
static aui_menu_t g_menu;

static void layout_buttons(void) {
  int wide = g_cw >= 860;
  static const int w0[B_COUNT] = {36, 36, 36, 62, 36, 36, 36, 36, 0, 0};
  int x = 12;
  for (int i = 0; i < B_OPEN; i++) {
    if (i == B_ZOUT || i == B_ROTL)
      x += 14;
    int hide = (g_cw < 440 && (i == B_ROTL || i == B_ROTR || i == B_FIT));
    g_btn_x[i] = x;
    g_btn_w[i] = hide ? 0 : w0[i];
    x += hide ? 0 : w0[i] + 2;
  }
  g_btn_w[B_WALL] = wide ? aui_cmd_w("sim-preferences-desktop-wallpaper", "Usar como fondo") : 36;
  g_btn_w[B_OPEN] = wide ? aui_cmd_w("sim-document-open", "Abrir") : 36;
  g_btn_x[B_WALL] = g_cw - 12 - g_btn_w[B_WALL];
  g_btn_x[B_OPEN] = g_btn_x[B_WALL] - 8 - g_btn_w[B_OPEN];
  g_txt_x = x + 14;
  g_txt_w = g_btn_x[B_OPEN] - 16 - g_txt_x;
}

static void redraw(void) {
  int vh = view_h();
  fill(0, 0, g_cw, vh, P->bg);
  if (g_img) {
    draw_image();
    // La barra de título toma su color de aquí: con el de la foto no se leía.
    fill(0, 0, g_cw, 2, P->bg);
  } else {
    sys_win_set_solid(g_win, 0, 0, 0, 0);
    aui_empty(&cv, 0, 0, g_cw, vh, "sim-image-x-generic", g_err[0] ? "No se puede mostrar" : "Ninguna imagen abierta",
              g_err[0] ? g_err : "Pulsa Abrir y elige una foto o un dibujo.");
  }
  int by = vh, bty = by + (BAR_H - 36) / 2;
  fill(0, by, g_cw, BAR_H, P->panel);
  fill(0, by, g_cw, 1, P->line);
  layout_buttons();
  static const char *const ic[B_OPEN] = {"sim-go-previous", "sim-go-next", "sim-list-remove", NULL, "sim-list-add",
                                         "sim-zoom-fit-best", "sim-object-rotate-left", "sim-object-rotate-right"};
  for (int i = 0; i < B_OPEN; i++) {
    if (!g_btn_w[i])
      continue;
    int off = !g_img || ((i == B_PREV || i == B_NEXT) && g_nfiles < 2);
    if (!off && (i == g_btn_hover || i == g_btn_down))
      aui_fill_round(&cv, g_btn_x[i], bty, g_btn_w[i], 36, 9, i == g_btn_down ? P->press : P->hover);
    uint32_t fg = off ? aui_mix(P->panel, P->dim, 110) : i == B_FIT && g_fit ? ACCENT : P->text;
    if (ic[i]) {
      aic_draw(&cv, ic[i], g_btn_x[i] + 10, bty + 10, 16, fg);
    } else {
      char t[16];
      snprintf(t, sizeof(t), "%d %%", (int)(g_zoom * 100 + 0.5));
      aui_text_centered(&cv, g_btn_x[i], bty, g_btn_w[i], 36, g_img ? t : "", fg, g_font);
    }
  }
  int wide = g_cw >= 860;
  aui_cmd(&cv, g_btn_x[B_OPEN], bty, g_btn_w[B_OPEN], 36, "sim-document-open", wide ? "Abrir" : "", AUI_BTN_NORMAL,
          g_btn_hover == B_OPEN, ACCENT);
  aui_cmd(&cv, g_btn_x[B_WALL], bty, g_btn_w[B_WALL], 36, "sim-preferences-desktop-wallpaper",
          wide ? "Usar como fondo" : "", g_img ? AUI_BTN_PRIMARY : AUI_BTN_OFF, g_btn_hover == B_WALL, ACCENT);
  char info[200];
  const font_aa_t *fs = font_system_ui_small();
  if (g_msg[0] && now_ms() < g_msg_until) {
    aui_text_box(&cv, g_txt_x, by, g_txt_w, BAR_H, g_msg, ACCENT, g_font, 0);
  } else if (g_img && g_txt_w > 60) {
    g_msg[0] = 0;
    const char *b = strrchr(g_path, '/');
    aui_text_box(&cv, g_txt_x, by + 10, g_txt_w, 20, b ? b + 1 : g_path, P->text, g_font, 0);
    int n = snprintf(info, sizeof(info), "%d × %d", g_iw, g_ih);
    if (g_nfiles > 1 && g_idx >= 0)
      snprintf(info + n, sizeof(info) - (size_t)n, "   ·   %d de %d", g_idx + 1, g_nfiles);
    aui_text_box(&cv, g_txt_x, by + 31, g_txt_w, 18, info, P->dim, fs, 0);
  } else {
    g_msg[0] = 0;
  }
  aui_menu_draw(&cv, &g_menu);
  sys_win_blit(g_win, 0, 0, g_cw, g_ch, 0, 0, g_cw, g_px);
  g_dirty = 0;
}

// ---- Zoom y desplazamiento ----
static void clamp_center(void) {
  double hw = g_cw / 2.0 / g_zoom, hh = view_h() / 2.0 / g_zoom;
  if (g_iw * g_zoom <= g_cw)
    g_cx = g_iw / 2.0;
  else {
    if (g_cx < hw) g_cx = hw;
    if (g_cx > g_iw - hw) g_cx = g_iw - hw;
  }
  if (g_ih * g_zoom <= view_h())
    g_cy = g_ih / 2.0;
  else {
    if (g_cy < hh) g_cy = hh;
    if (g_cy > g_ih - hh) g_cy = g_ih - hh;
  }
}

// Cambia el zoom manteniendo fijo el punto de la vista (vx, vy).
static void zoom_at(double nz, int vx, int vy) {
  if (!g_img)
    return;
  if (nz < 0.02)
    nz = 0.02;
  if (nz > 32)
    nz = 32;
  double ix = g_cx + (vx - g_cw / 2.0) / g_zoom, iy = g_cy + (vy - view_h() / 2.0) / g_zoom;
  g_zoom = nz;
  g_cx = ix - (vx - g_cw / 2.0) / nz;
  g_cy = iy - (vy - view_h() / 2.0) / nz;
  g_fit = 0;
  clamp_center();
  g_dirty = 1;
}

static void zoom_step(int dir, int vx, int vy) {
  static const double steps[] = {0.05, 0.1, 0.25, 0.33, 0.5, 0.67, 0.75, 1, 1.5,
                                 2,    3,   4,    6,    8,   12,   16,   24, 32};
  int n = (int)(sizeof(steps) / sizeof(steps[0]));
  double nz = g_zoom;
  if (dir > 0) {
    for (int i = 0; i < n; i++)
      if (steps[i] > g_zoom * 1.01) {
        nz = steps[i];
        break;
      }
  } else {
    for (int i = n - 1; i >= 0; i--)
      if (steps[i] < g_zoom * 0.99) {
        nz = steps[i];
        break;
      }
  }
  zoom_at(nz, vx, vy);
}

static void press_button(int b) {
  switch (b) {
  case B_WALL: set_as_wallpaper(); break;
  case B_FIT: fit_view(); break;
  case B_PCT: zoom_at(1, g_cw / 2, view_h() / 2); break;
  case B_ZIN: zoom_step(1, g_cw / 2, view_h() / 2); break;
  case B_ZOUT: zoom_step(-1, g_cw / 2, view_h() / 2); break;
  case B_ROTL: rotate(-1); break;
  case B_ROTR: rotate(1); break;
  case B_OPEN: open_dialog(); break;
  case B_NEXT: step_image(1); break;
  case B_PREV: step_image(-1); break;
  }
  g_dirty = 1;
}

static void context_menu(int x, int y) {
  g_menu.n = 0;
  aui_menu_add(&g_menu, "sim-document-open", "Abrir otra imagen", B_OPEN, 0);
  aui_menu_add(&g_menu, "sim-preferences-desktop-wallpaper", "Usar como fondo", B_WALL, !g_img);
  aui_menu_add(&g_menu, NULL, "", 0, 0);
  aui_menu_add(&g_menu, "sim-zoom-fit-best", "Ajustar a la ventana", B_FIT, !g_img);
  aui_menu_add(&g_menu, "sim-view-fullscreen", "Tamaño real", B_PCT, !g_img);
  aui_menu_add(&g_menu, "sim-object-rotate-left", "Girar a la izquierda", B_ROTL, !g_img);
  aui_menu_add(&g_menu, "sim-object-rotate-right", "Girar a la derecha", B_ROTR, !g_img);
  aui_menu_open(&g_menu, &cv, x, y);
  g_dirty = 1;
}

static int button_at(int x, int y) {
  if (y < view_h())
    return -1;
  for (int i = 0; i < B_COUNT; i++)
    if (x >= g_btn_x[i] && x < g_btn_x[i] + g_btn_w[i])
      return i;
  return -1;
}

static char g_esc[8];
static int g_esc_n;

static void on_byte(unsigned char c) {
  if (g_esc_n > 0) {
    g_esc[g_esc_n++] = (char)c;
    if (g_esc_n >= 3 && ((c >= 'A' && c <= 'Z') || c == '~')) {
      g_esc[g_esc_n] = 0;
      if (!strcmp(g_esc + 1, "[D") || !strcmp(g_esc + 1, "[5~"))
        step_image(-1);
      else if (!strcmp(g_esc + 1, "[C") || !strcmp(g_esc + 1, "[6~"))
        step_image(1);
      else if (!strcmp(g_esc + 1, "[H"))
        step_image(-g_idx);
      else if (!strcmp(g_esc + 1, "[F") && g_nfiles > 0)
        step_image(g_nfiles - 1 - g_idx);
      else if (!strcmp(g_esc + 1, "[A")) {
        g_cy -= 60 / g_zoom;
        clamp_center();
      } else if (!strcmp(g_esc + 1, "[B")) {
        g_cy += 60 / g_zoom;
        clamp_center();
      }
      g_esc_n = 0;
      g_dirty = 1;
    } else if (g_esc_n >= (int)sizeof(g_esc) - 1 || (g_esc_n == 2 && c != '[' && c != 'O')) {
      g_esc_n = 0;
    }
    return;
  }
  switch (c) {
  case 0x1B: g_esc[0] = 0x1B; g_esc_n = 1; break;
  case '+': case '=': zoom_step(1, g_cw / 2, view_h() / 2); break;
  case '-': case '_': zoom_step(-1, g_cw / 2, view_h() / 2); break;
  case '1': zoom_at(1, g_cw / 2, view_h() / 2); break;
  case '0': case 'f': case 'F': fit_view(); g_dirty = 1; break;
  case 'r': case 'R': rotate(1); break;
  case 'l': case 'L': rotate(-1); break;
  case 'o': case 'O': case 0x0F: open_dialog(); break;
  case ' ': step_image(1); break;
  case 0x7F: case 0x08: step_image(-1); break;
  default: break;
  }
}

static int resize_buffer(int w, int h) {
  if (w < 200 || h < BAR_H + 60 || !aui_canvas_resize(&cv, w, h))
    return -1;
  if (g_fit)
    fit_view();
  else
    clamp_center();
  g_dirty = 1;
  return 0;
}

int main(int argc, char **argv) {
  g_font = font_system_ui();
  if (!g_font)
    return 1;
  // imagenes --fondo FICHERO: ponerlo de fondo de escritorio sin ventana.
  if (argc > 2 && !strcmp(argv[1], "--fondo")) {
    load_image(argv[2]);
    if (!g_img) {
      fprintf(stderr, "imagenes: %s\n", g_err);
      return 1;
    }
    set_as_wallpaper();
    printf("%s\n", g_msg);
    return strstr(g_msg, "Puesta") ? 0 : 1;
  }
  const char *start = argc > 1 ? argv[1] : NULL;
  if (start) {
    load_image(start);
    scan_dir(start);
  } else {
    scan_dir("/system/wallpapers/x");
    if (g_nfiles > 0)
      step_image(1);
  }
  // Tamaño inicial: el de la imagen, entre 520x380 y el 80 % de la pantalla.
  uint32_t ss = sys_screen_size();
  int sw = (int)(ss >> 16), sh = (int)(ss & 0xFFFF);
  if (sw <= 0 || sh <= 0) {
    sw = 1280;
    sh = 800;
  }
  int w = g_img ? g_iw : 960, h = g_img ? g_ih + BAR_H : 660;
  if (w > sw * 8 / 10) w = sw * 8 / 10;
  if (h > sh * 8 / 10 - TITLEBAR_H) h = sh * 8 / 10 - TITLEBAR_H;
  if (w < 900) w = 900;
  if (h < 560) h = 560;
  if (!aui_canvas_resize(&cv, w, h))
    return 1;
  fit_view();

  g_win = sys_win_create((sw - w) / 2, (sh - h - TITLEBAR_H) / 2, w, h + TITLEBAR_H, "Imágenes");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-imagenes.bmp");
  g_gui = 1;
  if (start && g_err[0]) {
    char h[96];
    const char *b = strrchr(start, '/');
    snprintf(h, sizeof(h), "No se pudo abrir %s", b ? b + 1 : start);
    aui_error(h, g_err);
  }
  set_title();
  g_theme_seen = sys_theme_get();
  P = (g_theme_seen & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;

  int dragging = 0, drag_x = 0, drag_y = 0;
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) {
        sys_win_destroy(g_win);
        _exit(0);
      } else if (ev.type == WINSRV_EV_RESIZE) {
        resize_buffer(ev.x, ev.y);
      } else if (ev.type == WINSRV_EV_TTY_INPUT) {
        on_byte((unsigned char)ev.x);
      } else if (ev.type == WINSRV_EV_KEY) {
        // + y - del teclado numérico (no llegan como texto).
        if (ev.x == 0x4E)
          zoom_step(1, g_cw / 2, view_h() / 2);
        else if (ev.x == 0x4A)
          zoom_step(-1, g_cw / 2, view_h() / 2);
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF);
        int released = (ev.data >> 8) & 1;
        int motion = (int)((ev.data >> 9) & 1);
        if (g_menu.open) {
          int k = aui_menu_hit(&g_menu, ev.x, ev.y);
          if (motion) {
            g_dirty |= k != g_menu.hover;
            g_menu.hover = k;
          } else if (!released) {
            g_menu.open = 0;
            g_dirty = 1;
            if (k >= 0)
              press_button(g_menu.item[k].id);
          }
          continue;
        }
        if (motion && !dragging) {
          int b = button_at(ev.x, ev.y);
          g_dirty |= b != g_btn_hover;
          g_btn_hover = b;
          continue;
        }
        if (btn == 2 && !released) {
          context_menu(ev.x, ev.y);
          continue;
        }
        if (btn == 64 || btn == 65) {
          if (ev.y < view_h())
            zoom_step(btn == 64 ? 1 : -1, ev.x, ev.y);
        } else if (btn == 0 && motion) {
          if (dragging && g_img) {
            g_cx -= (ev.x - drag_x) / g_zoom;
            g_cy -= (ev.y - drag_y) / g_zoom;
            drag_x = ev.x;
            drag_y = ev.y;
            g_fit = 0;
            clamp_center();
            g_dirty = 1;
          }
        } else if (btn == 0 && !released) {
          int b = button_at(ev.x, ev.y);
          if (b >= 0) {
            g_btn_down = b;
          } else if (ev.y < view_h()) {
            dragging = 1;
            drag_x = ev.x;
            drag_y = ev.y;
          }
          g_dirty = 1;
        } else if (btn == 0 && released) {
          int b = button_at(ev.x, ev.y);
          if (b >= 0 && b == g_btn_down)
            press_button(b);
          g_btn_down = -1;
          dragging = 0;
          g_dirty = 1;
        }
      } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
        g_btn_down = -1;
        dragging = 0;
        g_dirty = 1;
      }
    }
    uint32_t th = sys_theme_get();
    if (th != g_theme_seen) {
      g_theme_seen = th;
      P = (th & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
      g_dirty = 1;
    }
    if (g_msg[0] && now_ms() >= g_msg_until)
      g_dirty = 1;
    if (g_dirty)
      redraw();
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 30);
  }
  return 0;
}
