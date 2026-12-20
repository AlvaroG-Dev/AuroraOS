// user/glibc/apps/escritorio/main.c
//
// Iconos del escritorio: muestra lo que hay en ~/Escritorio (carpetas, ficheros y
// lanzadores .desktop) sobre el fondo, bajo las ventanas. Un clic selecciona y un
// doble clic abre. Dibuja en una capa ARGB que el compositor funde sobre el fondo
// (ASYS_DESKTOP_SET) y recibe los clics sobre el fondo vacio (ASYS_DESKTOP_POLL).

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/font_system.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../syscall.h"
#include <stdlib.h>

#undef puts
#undef printf
#include <stdio.h>
#include <time.h>

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/image_dec.h"

#define CELL_W 96
#define CELL_H 104
#define ICON 56
#define MARGIN 14
#define TOP 40
#define MAX_ENT 96

typedef struct {
  char name[96];  // texto de la etiqueta
  char path[400]; // ruta completa
  int is_dir, is_desktop;
  uint32_t *icon; // ICON x ICON ARGB
} ent_t;

static ent_t g_ent[MAX_ENT];
static int g_nent;
static int g_sel = -1;
static uint32_t *g_layer;
static int g_sw, g_sh;
static const font_aa_t *g_font;
static char g_dir[300];
static unsigned g_uid;
static char g_sig[4096]; // huella del contenido para detectar cambios

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

struct linux_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

static int stat_path(const char *path, stat_t *st) {
  return (int)syscall(SYS_FSTATAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path, (uint64_t)st, 0, 0);
}

static int path_exists(const char *p) {
  stat_t st;
  return stat_path(p, &st) == 0;
}

// ---------------------------------------------------------------------------
// Iconos
// ---------------------------------------------------------------------------
static uint32_t *load_scaled(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n <= 0 || n > (8 << 20)) {
    fclose(f);
    return NULL;
  }
  uint8_t *d = malloc((size_t)n);
  if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) {
    free(d);
    fclose(f);
    return NULL;
  }
  fclose(f);
  int w = 0, h = 0;
  uint32_t *px = img_decode(d, (size_t)n, &w, &h);
  free(d);
  if (!px)
    return NULL;
  uint32_t *o = (uint32_t *)calloc(ICON * ICON, 4);
  if (!o) {
    free(px);
    return NULL;
  }
  int dw = ICON, dh = ICON;
  if (w > h)
    dh = ICON * h / w;
  else if (h > w)
    dw = ICON * w / h;
  if (dw < 1) dw = 1;
  if (dh < 1) dh = 1;
  int ox = (ICON - dw) / 2, oy = (ICON - dh) / 2;
  for (int y = 0; y < dh; y++)
    for (int x = 0; x < dw; x++) {
      int x0 = x * w / dw, x1 = (x + 1) * w / dw, y0 = y * h / dh, y1 = (y + 1) * h / dh;
      if (x1 <= x0) x1 = x0 + 1;
      if (y1 <= y0) y1 = y0 + 1;
      uint64_t r = 0, g = 0, b = 0, al = 0, cnt = 0;
      for (int yy = y0; yy < y1 && yy < h; yy++)
        for (int xx = x0; xx < x1 && xx < w; xx++) {
          uint32_t c = px[(size_t)yy * w + xx], a = c >> 24;
          r += ((c >> 16) & 0xFF) * a;
          g += ((c >> 8) & 0xFF) * a;
          b += (c & 0xFF) * a;
          al += a;
          cnt++;
        }
      uint32_t A = cnt ? (uint32_t)(al / cnt) : 0;
      uint32_t R = al ? (uint32_t)(r / al) : 0, G = al ? (uint32_t)(g / al) : 0,
               B = al ? (uint32_t)(b / al) : 0;
      o[(oy + y) * ICON + ox + x] = (A << 24) | (R << 16) | (G << 8) | B;
    }
  free(px);
  return o;
}

// Icono de un tema por nombre (o ruta absoluta).
static uint32_t *theme_icon(const char *name) {
  char p[420];
  if (name[0] == '/')
    return path_exists(name) ? load_scaled(name) : NULL;
  snprintf(p, sizeof(p), "/tmp/aurora-icons/app-%s.bmp", name);
  uint32_t *r = path_exists(p) ? load_scaled(p) : NULL;
  if (r)
    return r;
  static const char *const themes[] = {"hicolor", "Adwaita", "Humanity"};
  static const char *const sizes[] = {"64x64", "48x48", "128x128", "256x256", "32x32"};
  for (unsigned t = 0; t < 3; t++)
    for (unsigned z = 0; z < 5; z++) {
      snprintf(p, sizeof(p), "/usr/share/icons/%s/%s/apps/%s.png", themes[t], sizes[z], name);
      if (path_exists(p) && (r = load_scaled(p)))
        return r;
    }
  snprintf(p, sizeof(p), "/usr/share/pixmaps/%s.png", name);
  return path_exists(p) ? load_scaled(p) : NULL;
}

// Lee Name= e Icon= de un .desktop.
static void read_desktop(const char *path, char *name, size_t nc, char *icon, size_t ic) {
  name[0] = icon[0] = 0;
  FILE *f = fopen(path, "r");
  if (!f)
    return;
  char ln[512];
  int in_entry = 0;
  while (fgets(ln, sizeof(ln), f)) {
    size_t n = strlen(ln);
    while (n && (ln[n - 1] == '\n' || ln[n - 1] == '\r'))
      ln[--n] = 0;
    if (ln[0] == '[') {
      in_entry = !strcmp(ln, "[Desktop Entry]");
      continue;
    }
    if (!in_entry)
      continue;
    if (!strncmp(ln, "Name[es]=", 9))
      snprintf(name, nc, "%s", ln + 9);
    else if (!strncmp(ln, "Name=", 5) && !name[0])
      snprintf(name, nc, "%s", ln + 5);
    else if (!strncmp(ln, "Icon=", 5))
      snprintf(icon, ic, "%s", ln + 5);
  }
  fclose(f);
}

static uint32_t *g_folder, *g_file, *g_generic;

static void load_defaults(void) {
  int light = (sys_theme_get() & 1) != 0;
  free(g_folder); free(g_file); free(g_generic);
  g_folder = load_scaled("/system/icons/folder-icon.bmp");
  g_file = load_scaled(light ? "/system/icons/file-light.bmp" : "/system/icons/file-dark.bmp");
  g_generic = load_scaled("/system/icons/app-generic.bmp");
}

// ---------------------------------------------------------------------------
// Contenido del escritorio
// ---------------------------------------------------------------------------
static int session_dir(char *out, size_t cap) {
  FILE *f = fopen("/run/aurora-session", "r");
  if (!f)
    return 0;
  char b[64] = "";
  if (!fgets(b, sizeof(b), f)) {
    fclose(f);
    return 0;
  }
  fclose(f);
  size_t l = 0;
  while (b[l] && b[l] != '\n' && b[l] != ' ')
    l++;
  b[l] = 0;
  if (!l)
    return 0;
  f = fopen("/etc/passwd", "r");
  if (!f)
    return 0;
  char ln[320];
  int ok = 0;
  while (fgets(ln, sizeof(ln), f)) {
    if (strncmp(ln, b, l) != 0 || ln[l] != ':')
      continue;
    char *fld = ln;
    {
      char *u = strchr(ln + l + 1, ':'); // tras la contrasena viene el uid
      if (u)
        g_uid = (unsigned)strtoul(u + 1, NULL, 10);
    }
    for (int i = 0; i < 5 && fld; i++) {
      fld = strchr(fld, ':');
      if (fld)
        fld++;
    }
    if (!fld)
      break;
    char *e = strchr(fld, ':');
    if (e)
      *e = 0;
    snprintf(out, cap, "%s/Escritorio", fld);
    ok = 1;
    break;
  }
  fclose(f);
  return ok;
}

static int cmp_ent(const void *a, const void *b) {
  const ent_t *x = a, *y = b;
  if (x->is_dir != y->is_dir)
    return y->is_dir - x->is_dir;
  return strcasecmp(x->name, y->name);
}

static int scan(void) {
  static char sig[4096];
  size_t so = 0;
  sig[0] = 0;
  static ent_t tmp[MAX_ENT];
  int n = 0;
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)g_dir,
                        (uint64_t)(O_RDONLY | 0x10000 /* O_DIRECTORY */), 0, 0);
  if (fd >= 0) {
    static char dbuf[16384];
    for (;;) {
      long got = syscall(SYS_GETDENTS64, (uint64_t)fd, (uint64_t)dbuf, sizeof(dbuf), 0, 0);
      if (got <= 0)
        break;
      for (long off = 0; off < got;) {
        struct linux_dirent64 *de = (struct linux_dirent64 *)(dbuf + off);
        off += de->d_reclen;
        if (de->d_name[0] == '.' || n >= MAX_ENT)
          continue;
        ent_t *e = &tmp[n];
        memset(e, 0, sizeof(*e));
        snprintf(e->path, sizeof(e->path), "%s/%s", g_dir, de->d_name);
        stat_t st;
        if (stat_path(e->path, &st) != 0)
          continue;
        e->is_dir = (st.st_mode & 0170000) == 0040000;
        size_t l = strlen(de->d_name);
        e->is_desktop = !e->is_dir && l > 8 && !strcmp(de->d_name + l - 8, ".desktop");
        snprintf(e->name, sizeof(e->name), "%s", de->d_name);
        if (e->is_desktop) {
          char nm[96], ic[256];
          read_desktop(e->path, nm, sizeof(nm), ic, sizeof(ic));
          if (nm[0])
            snprintf(e->name, sizeof(e->name), "%s", nm);
          else
            e->name[l - 8] = 0;
          e->icon = ic[0] ? theme_icon(ic) : NULL;
          if (!e->icon && g_generic) {
            e->icon = (uint32_t *)malloc(ICON * ICON * 4);
            if (e->icon)
              memcpy(e->icon, g_generic, ICON * ICON * 4);
          }
        }
        so += (size_t)snprintf(sig + so, sizeof(sig) - so, "%s|%ld;", e->path,
                               (long)st.st_mtime_sec);
        if (so >= sizeof(sig) - 200)
          so = sizeof(sig) - 200;
        n++;
      }
    }
    close(fd);
  }
  if (!strcmp(sig, g_sig)) {
    for (int i = 0; i < n; i++)
      free(tmp[i].icon);
    return 0;
  }
  snprintf(g_sig, sizeof(g_sig), "%s", sig);
  for (int i = 0; i < g_nent; i++)
    free(g_ent[i].icon);
  qsort(tmp, (size_t)n, sizeof(ent_t), cmp_ent);
  memcpy(g_ent, tmp, sizeof(ent_t) * (size_t)n);
  g_nent = n;
  g_sel = -1;
  return 1;
}

// ---------------------------------------------------------------------------
// Dibujo
// ---------------------------------------------------------------------------
static int rows_per_col(void) {
  int r = (g_sh - TOP - MARGIN) / CELL_H;
  return r < 1 ? 1 : r;
}

static void cell_pos(int i, int *x, int *y) {
  int rows = rows_per_col();
  int col = i / rows, row = i % rows;
  *x = g_sw - MARGIN - (col + 1) * CELL_W;
  *y = TOP + row * CELL_H;
}

static void put_px(int x, int y, uint32_t argb) { // alfa recto sobre la capa
  if (x < 0 || y < 0 || x >= g_sw || y >= g_sh)
    return;
  uint32_t sa = argb >> 24;
  if (!sa)
    return;
  uint32_t d = g_layer[(size_t)y * g_sw + x], da = d >> 24;
  if (sa == 255 || !da) {
    g_layer[(size_t)y * g_sw + x] = argb;
    return;
  }
  uint32_t oa = sa + da * (255 - sa) / 255;
  uint32_t r = (((argb >> 16) & 0xFF) * sa + ((d >> 16) & 0xFF) * da * (255 - sa) / 255) / (oa ? oa : 1);
  uint32_t g = (((argb >> 8) & 0xFF) * sa + ((d >> 8) & 0xFF) * da * (255 - sa) / 255) / (oa ? oa : 1);
  uint32_t b = ((argb & 0xFF) * sa + (d & 0xFF) * da * (255 - sa) / 255) / (oa ? oa : 1);
  g_layer[(size_t)y * g_sw + x] = (oa << 24) | (r << 16) | (g << 8) | b;
}

static void fill_round_alpha(int x, int y, int w, int h, int r, uint32_t argb) {
  for (int j = 0; j < h; j++)
    for (int i = 0; i < w; i++) {
      int dx = i < r ? r - i : (i >= w - r ? i - (w - r - 1) : 0);
      int dy = j < r ? r - j : (j >= h - r ? j - (h - r - 1) : 0);
      if (dx * dx + dy * dy > r * r)
        continue;
      put_px(x + i, y + j, argb);
    }
}

// Etiqueta: texto blanco con sombra, hasta 2 lineas centradas en el ancho `w`.
static void draw_label(int x, int y, int w, const char *name) {
  const char *starts[3];
  int lens[3];
  int nl = aui_wrap(g_font, name, w - 6, starts, lens, 3);
  if (nl <= 0)
    return;
  int lh = g_font->height + 1;
  int th = lh * (nl > 2 ? 2 : nl) + 4;
  static uint32_t mask[CELL_W * 48];
  aui_canvas_t cv = {mask, CELL_W, th};
  for (int i = 0; i < CELL_W * th; i++)
    mask[i] = 0xFF000000u;
  for (int l = 0; l < nl && l < 2; l++) {
    char line[128];
    int n = lens[l] < 120 ? lens[l] : 120;
    memcpy(line, starts[l], (size_t)n);
    line[n] = 0;
    if (l == 1 && nl > 2) { // mas de dos lineas: puntos suspensivos
      if (n > 3)
        n -= 3;
      line[n] = 0;
      strcat(line, "...");
    }
    int tw = ui_text_width(g_font, line);
    aui_text(&cv, (CELL_W - tw) / 2, 2 + l * lh, line, 0xFFFFFF, g_font);
  }
  for (int j = 0; j < th; j++)
    for (int i = 0; i < CELL_W; i++) {
      uint32_t a = mask[j * CELL_W + i] & 0xFF; // luminosidad = cobertura
      if (a) {
        put_px(x + (w - CELL_W) / 2 + i + 1, y + j + 1, ((a * 150 / 255) << 24));
      }
    }
  for (int j = 0; j < th; j++)
    for (int i = 0; i < CELL_W; i++) {
      uint32_t a = mask[j * CELL_W + i] & 0xFF;
      if (a)
        put_px(x + (w - CELL_W) / 2 + i, y + j, (a << 24) | 0xFFFFFF);
    }
}

static void render(void) {
  memset(g_layer, 0, (size_t)g_sw * g_sh * 4);
  for (int i = 0; i < g_nent; i++) {
    int x, y;
    cell_pos(i, &x, &y);
    if (i == g_sel)
      fill_round_alpha(x + 2, y, CELL_W - 4, CELL_H - 6, 10, 0x55FFFFFF);
    uint32_t *ic = g_ent[i].is_dir ? g_folder : (g_ent[i].is_desktop ? g_ent[i].icon : g_file);
    int ix = x + (CELL_W - ICON) / 2, iy = y + 6;
    if (ic)
      for (int j = 0; j < ICON; j++)
        for (int k = 0; k < ICON; k++)
          put_px(ix + k, iy + j, ic[j * ICON + k]);
    draw_label(x, iy + ICON + 4, CELL_W, g_ent[i].name);
  }
}

// Rectangulo que ocupa la rejilla (para enviar solo eso al compositor).
static void grid_rect(int *x, int *y, int *w, int *h) {
  int rows = rows_per_col();
  int cols = (g_nent + rows - 1) / rows;
  if (cols < 1)
    cols = 1;
  *x = g_sw - MARGIN - cols * CELL_W - 4;
  *y = TOP - 4;
  *w = cols * CELL_W + 8;
  *h = g_sh - TOP;
}

static int g_old_gx, g_old_gy, g_old_gw, g_old_gh;

static void present(void) {
  int gx, gy, gw, gh;
  grid_rect(&gx, &gy, &gw, &gh);
  // union con lo que habia antes (puede haber menos iconos que antes)
  int x0 = gx < g_old_gx ? gx : g_old_gx, y0 = gy < g_old_gy ? gy : g_old_gy;
  int x1 = gx + gw > g_old_gx + g_old_gw ? gx + gw : g_old_gx + g_old_gw;
  int y1 = gy + gh > g_old_gy + g_old_gh ? gy + gh : g_old_gy + g_old_gh;
  if (g_old_gw == 0) {
    x0 = gx; y0 = gy; x1 = gx + gw; y1 = gy + gh;
  }
  g_old_gx = gx; g_old_gy = gy; g_old_gw = gw; g_old_gh = gh;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > g_sw) x1 = g_sw;
  if (y1 > g_sh) y1 = g_sh;
  long rc = syscall(ASYS_DESKTOP_SET, (uint64_t)g_layer, ((uint64_t)g_sw << 16) | (uint64_t)g_sh,
          ((uint64_t)x0 << 16) | (uint64_t)y0, ((uint64_t)(x1 - x0) << 16) | (uint64_t)(y1 - y0),
          0);
  if (rc != 0)
    fprintf(stderr, "escritorio: ASYS_DESKTOP_SET rc=%ld\n", rc);
}

// ---------------------------------------------------------------------------
// Abrir
// ---------------------------------------------------------------------------
static void open_ent(const ent_t *e) {
  if (getenv("ESCRITORIO_DEBUG"))
    fprintf(stderr, "escritorio: abrir %s\n", e->path);
  if (e->is_desktop) {
    char *argv[] = {"/usr/bin/aplicaciones", "--abrir", (char *)e->path, NULL};
    spawn_args("/usr/bin/aplicaciones", argv, 3);
  } else if (e->is_dir) {
    char *argv[] = {"/usr/bin/archivos", (char *)e->path, NULL};
    spawn_args("/usr/bin/archivos", argv, 2);
  } else {
    char *argv[] = {"/usr/bin/aurora-run", "--", (char *)e->path, NULL};
    spawn_args("/usr/bin/aurora-run", argv, 3);
  }
}

static int hit(int px, int py) {
  for (int i = 0; i < g_nent; i++) {
    int x, y;
    cell_pos(i, &x, &y);
    if (px >= x && px < x + CELL_W && py >= y && py < y + CELL_H - 4)
      return i;
  }
  return -1;
}

int main(void) {
  g_font = font_system_ui();
  if (!g_font)
    return 1;
  // Espera a que haya sesion de usuario y pantalla.
  for (int i = 0; i < 600 && !session_dir(g_dir, sizeof(g_dir)); i++) {
    struct pollfd pw = {-1, 0, 0};
    poll(&pw, 1, 1000);
  }
  if (!g_dir[0])
    return 1;
  // La carpeta puede no existir (sesion en vivo): se crea con el dueño de la sesion.
  if (!path_exists(g_dir)) {
    mkdir(g_dir);
    if (g_uid)
      syscall(92, (uint64_t)g_dir, g_uid, g_uid, 0, 0);
  }
  uint32_t ss = sys_screen_size();
  g_sw = (int)(ss >> 16);
  g_sh = (int)(ss & 0xFFFF);
  if (g_sw <= 0 || g_sh <= 0)
    return 1;
  g_layer = (uint32_t *)calloc((size_t)g_sw * g_sh, 4);
  if (!g_layer)
    return 1;
  load_defaults();
  uint32_t theme_seen = sys_theme_get();
  uint64_t last_scan = 0;
  scan();
  fprintf(stderr, "escritorio: dir=%s entradas=%d pantalla=%dx%d\n", g_dir, g_nent, g_sw, g_sh);
  render();
  present();

  for (;;) {
    int dirty = 0;
    uint32_t ev;
    while ((ev = (uint32_t)syscall(ASYS_DESKTOP_POLL, 0, 0, 0, 0, 0)) != 0) {
      int kind = (int)(ev >> 28), px = (int)((ev >> 14) & 0x3FFF), py = (int)(ev & 0x3FFF);
      if (kind != 1 && kind != 2)
        continue;
      int i = hit(px, py);
      if (getenv("ESCRITORIO_DEBUG"))
        fprintf(stderr, "escritorio: clic%s %d,%d icono=%d\n", kind == 2 ? " doble" : "", px, py, i);
      if (kind == 2 && i >= 0)
        open_ent(&g_ent[i]);
      if (i != g_sel) {
        g_sel = i;
        dirty = 1;
      }
    }
    uint64_t t = now_ms();
    if (t - last_scan > 2000) {
      last_scan = t;
      if (sys_theme_get() != theme_seen) {
        theme_seen = sys_theme_get();
        load_defaults();
        dirty = 1;
      }
      if (scan())
        dirty = 1;
    }
    if (dirty) {
      render();
      present();
    }
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 80);
  }
}
