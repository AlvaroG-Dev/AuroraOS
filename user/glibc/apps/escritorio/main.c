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
#include "../../../lib/aurora_uiprefs.h"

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
// Este servicio es root; lo que se abre con los iconos va con el usuario.
static void spawn_in_session(const char *path, char **argv, int argc) {
  char *a[8] = {"/usr/bin/aurora-run", "--sesion", (char *)path};
  int n = 3;
  for (int k = 1; k < argc && n < 7; k++)
    a[n++] = argv[k];
  a[n] = NULL;
  spawn_args(a[0], a, n);
}

static void open_ent(const ent_t *e) {
  if (getenv("ESCRITORIO_DEBUG"))
    fprintf(stderr, "escritorio: abrir %s\n", e->path);
  if (e->is_desktop) {
    char *argv[] = {"/usr/bin/aplicaciones", "--abrir", (char *)e->path, NULL};
    spawn_in_session("/usr/bin/aplicaciones", argv, 3);
  } else if (e->is_dir) {
    char *argv[] = {"/usr/bin/archivos", (char *)e->path, NULL};
    spawn_in_session("/usr/bin/archivos", argv, 2);
  } else {
    char *argv[] = {"/usr/bin/aurora-run", "--", (char *)e->path, NULL};
    spawn_in_session("/usr/bin/aurora-run", argv, 3);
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

/* ---- Peticiones de Configuracion (que corre como el usuario de la sesion) ----
 * Configuracion deja en /run/aurora-ui/request lo que quiere cambiar (las
 * mismas claves de aurora-ui.conf, y settime=EPOCH o sync=1 para la hora). Este
 * servicio es root: comprueba que el fichero sea de root o de alguien del grupo
 * wheel (como sudo), lo aplica y responde en /run/aurora-ui/result. */
#define UIR_DIR "/run/aurora-ui"
static uip_conf_t g_uip;
static uint64_t g_uip_next;
static int uid_in_wheel(uint32_t uid) {
  if (uid == 0)
    return 1;
  char name[64] = "", ln[512];
  FILE *f = fopen("/etc/passwd", "r");
  if (!f)
    return 0;
  while (fgets(ln, sizeof(ln), f)) {
    char *c1 = strchr(ln, ':'), *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
    if (c2 && (uint32_t)strtoul(c2 + 1, NULL, 10) == uid) {
      size_t n = (size_t)(c1 - ln);
      if (n < sizeof(name)) {
        memcpy(name, ln, n);
        name[n] = 0;
      }
      break;
    }
  }
  fclose(f);
  if (!name[0])
    return 0;
  int ok = 0;
  f = fopen("/etc/group", "r");
  if (!f)
    return 0;
  while (!ok && fgets(ln, sizeof(ln), f)) {
    if (strncmp(ln, "wheel:", 6) && strncmp(ln, "sudo:", 5))
      continue;
    char *m = strrchr(ln, ':');
    if (!m)
      continue;
    m++;
    char *nl = strchr(m, '\n');
    if (nl)
      *nl = 0;
    for (char *t = strtok(m, ","); t && !ok; t = strtok(NULL, ","))
      ok = !strcmp(t, name);
  }
  fclose(f);
  return ok;
}

static void uir_result(const char *msg) {
  FILE *f = fopen(UIR_DIR "/result", "w");
  if (f) {
    fprintf(f, "%s\n", msg);
    fclose(f);
  }
}

static void time_sync_spawn(void) {
  char *argv[] = {"configuracion", "--hora-internet", NULL};
  spawn_args("/usr/bin/configuracion", argv, 2);
}

/* ---- Unidades extraibles (pendrives, discos USB, tarjetas) ----
 * Cada 2 s se mira /proc/partitions. Las particiones de discos que no son del
 * sistema (ni /, ni /data, ni el medio de arranque) se publican en
 * /run/aurora-ui/drives para Archivos ("dev|etiqueta|tipo|bytes|montaje").
 * Al conectar una se avisa con una notificacion; se monta al pulsarla en
 * Archivos (peticion mount=DEV) en /media/<etiqueta>, con el usuario de la
 * sesion como dueño (FAT). umount=DEV la expulsa. */
#define MAX_DRV 16
typedef struct {
  char dev[24], label[40], type[16], mnt[96];
  unsigned long long bytes;
  int seen;
} drive_t;
static drive_t g_drv[MAX_DRV];
static int g_ndrv, g_drv_init;

static void disk_of(const char *part, char *out, size_t cap) {
  snprintf(out, cap, "%s", part);
  size_t n = strlen(out);
  if (!strncmp(out, "nvme", 4) || !strncmp(out, "mmcblk", 6)) {
    char *p = strrchr(out, 'p');
    if (p && p > out + 4 && p[1] >= '0' && p[1] <= '9')
      *p = 0;
    return;
  }
  while (n > 0 && out[n - 1] >= '0' && out[n - 1] <= '9')
    out[--n] = 0;
}

static int mounted_at(const char *dev, char *mnt, size_t cap) {
  FILE *f = fopen("/proc/mounts", "r");
  if (!f)
    return 0;
  char ln[400], d[160], m[160];
  int ok = 0;
  while (!ok && fgets(ln, sizeof(ln), f)) {
    if (sscanf(ln, "%159s %159s", d, m) != 2)
      continue;
    const char *b = strrchr(d, '/');
    b = b ? b + 1 : d;
    if (!strcmp(b, dev) || (!strncmp(b, dev, strlen(dev)) && !strcmp(b + strlen(dev), "cow"))) {
      snprintf(mnt, cap, "%s", m);
      ok = 1;
    }
  }
  fclose(f);
  return ok;
}

static void blkid_val(const char *dev, const char *tag, char *out, size_t cap) {
  char cmd[128];
  out[0] = 0;
  snprintf(cmd, sizeof(cmd), "/usr/sbin/blkid -s %s -o value /dev/%s 2>/dev/null", tag, dev);
  FILE *p = popen(cmd, "r");
  if (!p)
    return;
  if (fgets(out, (int)cap, p)) {
    char *nl = strchr(out, '\n');
    if (nl)
      *nl = 0;
  }
  pclose(p);
}

static void drives_publish(void) {
  FILE *f = fopen(UIR_DIR "/drives.tmp", "w");
  if (!f)
    return;
  for (int i = 0; i < g_ndrv; i++)
    fprintf(f, "%s|%s|%s|%llu|%s\n", g_drv[i].dev, g_drv[i].label, g_drv[i].type, g_drv[i].bytes,
            g_drv[i].mnt);
  fclose(f);
  rename(UIR_DIR "/drives.tmp", UIR_DIR "/drives");
}

static void fmt_size(char *o, size_t cap, unsigned long long b) {
  if (b >= 1000000000ULL)
    snprintf(o, cap, "%llu GB", (b + 500000000ULL) / 1000000000ULL);
  else
    snprintf(o, cap, "%llu MB", (b + 500000ULL) / 1000000ULL);
}

/* blkid sin ser root no puede leer los discos y no saca nada (y lsblk no ve el
 * tipo ni la etiqueta). Como en Linux, root deja la cache /run/blkid/blkid.tab y
 * el blkid de un usuario la usa: se rehace cuando cambia /proc/partitions. */
static void blkid_cache_refresh(void) {
  static unsigned long long last_sig = 1;
  FILE *f = fopen("/proc/partitions", "r");
  if (!f)
    return;
  unsigned long long sig = 1469598103934665603ULL;
  int c;
  while ((c = fgetc(f)) != EOF)
    sig = (sig ^ (unsigned)c) * 1099511628211ULL;
  fclose(f);
  if (sig == last_sig)
    return;
  last_sig = sig;
  /* popen (fork+exec de /bin/sh): spawn_args no arranca un bash dinamico. Se manda
   * al fondo para no esperar a blkid; pclose solo espera al sh exterior. */
  FILE *p = popen("/usr/sbin/aurora-blkid-cache >/dev/null 2>&1 &", "r");
  if (p)
    pclose(p);
}

static void drives_scan(void) {
  static uint64_t next;
  uint64_t t = now_ms();
  if (t < next)
    return;
  next = t + 2000;
  blkid_cache_refresh();
  FILE *f = fopen("/proc/partitions", "r");
  if (!f)
    return;
  /* discos del sistema: los de las particiones montadas en / , /data, /cdrom... */
  char sys[8][24];
  int nsys = 0;
  char ln[200];
  struct {
    char name[24];
    unsigned long long kb;
  } parts[48];
  int np = 0;
  while (fgets(ln, sizeof(ln), f) && np < 48) {
    unsigned ma, mi;
    unsigned long long kb;
    char name[32];
    if (sscanf(ln, " %u %u %llu %31s", &ma, &mi, &kb, name) != 4)
      continue;
    snprintf(parts[np].name, sizeof(parts[np].name), "%s", name);
    parts[np].kb = kb;
    np++;
  }
  fclose(f);
  for (int i = 0; i < np; i++) {
    char m[96];
    const char *n = parts[i].name;
    if (!strncmp(n, "sr", 2) || !strncmp(n, "ram", 3) || !strncmp(n, "loop", 4) || strstr(n, "cow") ||
        !strncmp(n, "zram", 4)) {
      continue;
    }
    if (mounted_at(n, m, sizeof(m)) &&
        (!strcmp(m, "/") || !strncmp(m, "/data", 5) || !strcmp(m, "/cdrom") || !strncmp(m, "/boot", 5) ||
         !strncmp(m, "/run/aurora", 11) || !strncmp(m, "/sysroot", 8)) &&
        nsys < 8)
      disk_of(n, sys[nsys++], sizeof(sys[0]));
  }
  /* el disco de arranque aunque no tenga nada montado (p. ej. instalado) */
  char bd[64];
  FILE *b = fopen("/proc/bootdev", "r");
  if (b) {
    while (fgets(bd, sizeof(bd), b) && nsys < 8) {
      char k[16], v[40];
      if (sscanf(bd, "%15[^=]=%39s", k, v) == 2 && (!strcmp(k, "disk") || !strcmp(k, "part")))
        disk_of(v, sys[nsys++], sizeof(sys[0]));
    }
    fclose(b);
  }
  for (int i = 0; i < g_ndrv; i++)
    g_drv[i].seen = 0;
  int changed = 0;
  for (int i = 0; i < np; i++) {
    const char *n = parts[i].name;
    if (!strncmp(n, "sr", 2) || !strncmp(n, "ram", 3) || !strncmp(n, "loop", 4) || strstr(n, "cow") ||
        !strncmp(n, "zram", 4) || parts[i].kb < 1024)
      continue;
    char dk[24];
    disk_of(n, dk, sizeof(dk));
    int is_sys = 0;
    for (int k = 0; k < nsys; k++)
      is_sys |= !strcmp(sys[k], dk);
    if (is_sys)
      continue;
    /* un disco entero solo si no tiene particiones */
    if (!strcmp(dk, n)) {
      int has_parts = 0;
      for (int j = 0; j < np; j++)
        if (j != i) {
          char d2[24];
          disk_of(parts[j].name, d2, sizeof(d2));
          has_parts |= !strcmp(d2, n) && strcmp(parts[j].name, n);
        }
      if (has_parts)
        continue;
    }
    int idx = -1;
    for (int k = 0; k < g_ndrv; k++)
      if (!strcmp(g_drv[k].dev, n))
        idx = k;
    if (idx < 0 && g_ndrv < MAX_DRV) {
      idx = g_ndrv++;
      drive_t *d = &g_drv[idx];
      memset(d, 0, sizeof(*d));
      snprintf(d->dev, sizeof(d->dev), "%s", n);
      d->bytes = parts[i].kb * 1024ULL;
      blkid_val(n, "TYPE", d->type, sizeof(d->type));
      blkid_val(n, "LABEL", d->label, sizeof(d->label));
      changed = 1;
      if (g_drv_init) {
        char sz[24], body[128];
        fmt_size(sz, sizeof(sz), d->bytes);
        int ok = !strcmp(d->type, "vfat") || !strncmp(d->type, "ext", 3) || !strcmp(d->type, "iso9660");
        snprintf(body, sizeof(body), ok ? "%s (%s): pulsa en ella en Archivos para abrirla"
                                         : "%s (%s): formato %s, aún no compatible",
                 d->label[0] ? d->label : "Unidad USB", sz, d->type[0] ? d->type : "desconocido");
        sys_notify("Unidad conectada", body, NULL, "Archivos");
      }
    }
    if (idx >= 0) {
      drive_t *d = &g_drv[idx];
      d->seen = 1;
      char m[96] = "";
      mounted_at(n, m, sizeof(m));
      if (strcmp(m, d->mnt)) {
        snprintf(d->mnt, sizeof(d->mnt), "%s", m);
        changed = 1;
      }
    }
  }
  for (int i = 0; i < g_ndrv; i++)
    if (!g_drv[i].seen) {
      if (g_drv[i].mnt[0]) /* la sacaron sin expulsar: soltar el montaje */
        syscall(166 /* umount2 */, (uint64_t)g_drv[i].mnt, 2, 0, 0, 0);
      g_drv[i] = g_drv[--g_ndrv];
      i--;
      changed = 1;
    }
  if (changed || !g_drv_init)
    drives_publish();
  g_drv_init = 1;
}

static int drive_mount(const char *dev, char *msg, size_t cap) {
  drive_t *d = NULL;
  for (int i = 0; i < g_ndrv; i++)
    if (!strcmp(g_drv[i].dev, dev))
      d = &g_drv[i];
  if (!d) {
    snprintf(msg, cap, "error: la unidad %s ya no está", dev);
    return -1;
  }
  if (d->mnt[0]) {
    snprintf(msg, cap, "ok %s", d->mnt);
    return 0;
  }
  const char *ty = d->type;
  if (strcmp(ty, "vfat") && strncmp(ty, "ext", 3) && strcmp(ty, "iso9660")) {
    snprintf(msg, cap, "error: el formato %s de la unidad aún no es compatible", ty[0] ? ty : "desconocido");
    return -1;
  }
  char name[40];
  size_t k = 0;
  for (const char *q = d->label[0] ? d->label : d->dev; *q && k < sizeof(name) - 1; q++)
    name[k++] = (*q == '/' || *q == ' ') ? '_' : *q;
  name[k] = 0;
  char mp[96];
  mkdir("/media");
  syscall(90 /* chmod */, (uint64_t)"/media", 0755, 0, 0, 0); // el usuario tiene que poder entrar
  snprintf(mp, sizeof(mp), "/media/%s", name);
  mkdir(mp);
  syscall(90 /* chmod */, (uint64_t)mp, 0755, 0, 0, 0);
  char src[48], data[48] = "";
  snprintf(src, sizeof(src), "/dev/%s", d->dev);
  if (!strcmp(ty, "vfat"))
    snprintf(data, sizeof(data), "uid=%u,gid=%u", g_uid, g_uid);
  long r = syscall(165 /* mount */, (uint64_t)src, (uint64_t)mp, (uint64_t)ty, 0,
                   data[0] ? (uint64_t)data : 0);
  if (r != 0) {
    snprintf(msg, cap, "error: no se pudo montar %s (%ld)", d->dev, r);
    return -1;
  }
  if (g_uid && strncmp(ty, "ext", 3))
    syscall(92, (uint64_t)mp, g_uid, g_uid, 0, 0);
  snprintf(d->mnt, sizeof(d->mnt), "%s", mp);
  drives_publish();
  snprintf(msg, cap, "ok %s", mp);
  return 0;
}

static int drive_umount(const char *dev, char *msg, size_t cap) {
  for (int i = 0; i < g_ndrv; i++)
    if (!strcmp(g_drv[i].dev, dev) && g_drv[i].mnt[0]) {
      syscall(162 /* sync */, 0, 0, 0, 0, 0);
      long r = syscall(166 /* umount2 */, (uint64_t)g_drv[i].mnt, 0, 0, 0, 0);
      if (r != 0) {
        snprintf(msg, cap, "error: no se pudo expulsar (¿hay algo abierto en la unidad?)");
        return -1;
      }
      g_drv[i].mnt[0] = 0;
      drives_publish();
      snprintf(msg, cap, "ok");
      return 0;
    }
  snprintf(msg, cap, "ok");
  return 0;
}

static void uiprefs_tick(int force);
static void uir_poll(void) {
  static uint64_t next;
  uint64_t t = now_ms();
  if (t < next)
    return;
  next = t + 400;
  syscall(61, (uint64_t)-1, 0, 1 /* WNOHANG */, 0, 0); /* hijos (--hora-internet) */
  stat_t st;
  if (stat_path(UIR_DIR "/request", &st) != 0)
    return;
  uint32_t uid = st.st_uid;
  FILE *f = fopen(UIR_DIR "/request", "r");
  char buf[1024];
  size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0;
  if (f)
    fclose(f);
  buf[n] = 0;
  unlink(UIR_DIR "/request");
  /* Montar/expulsar una unidad extraible: vale para el usuario de la sesion
   * (como en cualquier escritorio), no hace falta ser administrador. */
  if (!strncmp(buf, "mount=", 6) || !strncmp(buf, "umount=", 7)) {
    int um = buf[0] == 'u';
    char dev[32], msg[160];
    snprintf(dev, sizeof(dev), "%s", buf + (um ? 7 : 6));
    char *nl = strchr(dev, '\n');
    if (nl)
      *nl = 0;
    if (uid != 0 && uid != g_uid && !uid_in_wheel(uid))
      snprintf(msg, sizeof(msg), "error: solo el usuario de la sesión puede montar unidades");
    else if (um)
      drive_umount(dev, msg, sizeof(msg));
    else
      drive_mount(dev, msg, sizeof(msg));
    uir_result(msg);
    return;
  }
  if (!uid_in_wheel(uid)) {
    uir_result("error: solo un administrador (grupo wheel) puede cambiar esto");
    return;
  }
  uip_conf_t c;
  uip_load(&c);
  long long settime = 0;
  int sync = 0;
  for (char *ln = strtok(buf, "\n"); ln; ln = strtok(NULL, "\n")) {
    char *eq = strchr(ln, '=');
    if (!eq)
      continue;
    *eq = 0;
    const char *k = ln, *v = eq + 1;
    if (!strcmp(k, "tz")) {
      if (!v[0] || uip_zone_valid(v))
        snprintf(c.tz, sizeof(c.tz), "%s", v);
    } else if (!strcmp(k, "menubar"))
      c.menubar = (unsigned)strtoul(v, NULL, 0);
    else if (!strcmp(k, "preset"))
      c.preset = atoi(v);
    else if (!strcmp(k, "power_save"))
      c.power_save = atoi(v) ? 1 : 0;
    else if (!strcmp(k, "bat_limit"))
      c.bat_limit = atoi(v);
    else if (!strcmp(k, "auto_time"))
      c.auto_time = atoi(v) ? 1 : 0;
    else if (!strcmp(k, "settime"))
      settime = strtoll(v, NULL, 10);
    else if (!strcmp(k, "sync"))
      sync = atoi(v);
  }
  if (uip_save(&c) != 0) {
    uir_result("error: no se pudo guardar /data/aurora-ui.conf");
    return;
  }
  uip_apply_all(&c);
  if (c.tz[0])
    uip_install_localtime(c.tz);
  g_uip = c;
  if (settime > 1000000000LL) {
    struct {
      int64_t s, us;
    } tv = {settime, 0};
    long r = syscall(164 /* settimeofday */, (uint64_t)&tv, 0, 0, 0, 0);
    if (r != 0) {
      uir_result("error: el sistema no acepto la hora");
      return;
    }
    uip_apply_tz(&c);
  }
  if (sync)
    time_sync_spawn();
  uir_result("ok");
}

/* Preferencias del escritorio (/data/aurora-ui.conf): se aplican al arrancar
 * el servicio (antes de que haya sesion) y la zona horaria se recalcula cada
 * minuto, asi el reloj de la barra sigue el cambio de hora de verano. */
static void uiprefs_tick(int force) {
  uint64_t t = now_ms();
  if (!force && t < g_uip_next)
    return;
  g_uip_next = t + 60000;
  uip_conf_t c;
  uip_load(&c);
  if (force) {
    uip_apply_all(&c);
    if (c.tz[0])
      uip_install_localtime(c.tz);
    mkdir(UIR_DIR);
    syscall(90 /* chmod */, (uint64_t)UIR_DIR, 01777, 0, 0, 0);
  } else {
    uip_apply_tz(&c);
  }
  g_uip = c;
  /* Hora por internet: a los 20 s de arrancar (hay red), luego cada 10 min
   * hasta conseguirlo y despues cada 6 h. */
  static uint64_t sync_at;
  if (force)
    sync_at = t + 20000;
  else if (c.auto_time && sync_at && t >= sync_at) {
    stat_t st;
    int done = stat_path(UIR_DIR "/sync-ok", &st) == 0;
    sync_at = t + (done ? 6ULL * 3600 * 1000 : 600000);
    time_sync_spawn();
  }
}

int main(void) {
  uiprefs_tick(1);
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
    uiprefs_tick(0);
    uir_poll();
    drives_scan();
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
