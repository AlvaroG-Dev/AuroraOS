// user/glibc/apps/archivos/main.c
//
// Archivos de Aurora OS: explorador al estilo del Explorador de Windows (barra
// de comandos, columnas con fecha y tipo, ordenar por columna) mezclado con el
// Finder de macOS (barra lateral con favoritos, ruta con migas, vista de
// iconos, búsqueda).
//   - Barra superior: atrás, adelante, subir, actualizar, ruta clicable y
//     buscador (Ctrl+F). Barra de comandos: nueva carpeta, renombrar,
//     eliminar y cambio de vista (lista / iconos).
//   - Doble clic o Intro abren: carpetas, texto en Notas, imágenes en
//     Imágenes, programas con el lanzador. Retroceso sube; F2 renombra;
//     Supr elimina; F5 actualiza; Ctrl+N crea una carpeta; Ctrl+C, Ctrl+X y
//     Ctrl+V copian y mueven. Clic derecho: menú con lo mismo.
//   - Miniaturas de las imágenes; la ventana se puede redimensionar.
// Colores neutros del tema de Aurora; el azul de su icono como acento.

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
#include "../../../lib/aurora_dialogs.h"
#include "../../../lib/aurora_icons.h"

extern void _exit(int status) __attribute__((noreturn));
char *strstr(const char *haystack, const char *needle);

static aui_canvas_t cv; // cambia con la ventana
#define WIN_W cv.w
#define WIN_H cv.h
#define TITLEBAR_H 38 // = AURORA_TITLEBAR_HEIGHT (kernel/gfx/theme.h)
#define SIDE_W (WIN_W >= 660 ? 212 : 0)
#define TOOL_H 56
#define CMD_H 44
#define HEAD_H 30
#define ROW_H 34
#define STATUS_H 32
#define MAX_ENTRIES 2048
#define PATH_MAX_A 512

typedef struct {
  uint32_t bg, side, line, text, dim, accent, accent_text, sel, sel_text, folder, file, hover, field;
} palette_t;

static const palette_t PAL_DARK = {0xFF171C2C, 0xFF1E2335, 0xFF2C344A, 0xFFFFFFFF,
                                   0xFFA9B1CC, 0xFF3D8BFF, 0xFFFFFFFF, 0xFF2457B8,
                                   0xFFFFFFFF, 0xFF3D8BFF, 0xFFA9B1CC, 0xFF23293D, 0xFF252B3F};
static const palette_t PAL_LIGHT = {0xFFF5F7FF, 0xFFFFFFFF, 0xFFDADFF0, 0xFF151B33,
                                    0xFF596382, 0xFF2F78F0, 0xFFFFFFFF, 0xFFC4DBFF,
                                    0xFF0F2A55, 0xFF3D8BFF, 0xFF98A2B3, 0xFFE8ECFA, 0xFFE8ECFA};
static const palette_t *P = &PAL_DARK;

#define g_px cv.px
static const font_aa_t *g_font;
static int g_win = -1;
static int g_dirty = 1;
static uint32_t g_theme_seen;

typedef struct {
  char name[128];
  int is_dir;
  int64_t size;
  int64_t mtime;
} entry_t;

static entry_t g_ent[MAX_ENTRIES];
static int g_n;
static int g_vis[MAX_ENTRIES]; // índices de g_ent que pasan el filtro
static int g_nv;
static int g_sel = -1;         // posición en g_vis
static int g_scroll;
static char g_cwd[PATH_MAX_A] = "/";
static char g_back[16][PATH_MAX_A], g_fwd[16][PATH_MAX_A];
static int g_nback, g_nfwd;
static char g_msg[128];
static uint64_t g_last_click_ms;
static int g_last_click_row = -1;
static char g_filter[64];
static int g_filter_len, g_search_focus;
static int g_grid; // 0 lista, 1 iconos
static int g_hover = -1; // 1xx botones, 2xx lugares, 3xx cabeceras, 4xx migas, 0.. filas

typedef struct {
  const char *label;
  char path[PATH_MAX_A];
  const char *icon; // icono simbólico del initrd (/system/icons/ui)
} place_t;
static place_t g_places[12];
static int g_nplaces, g_side_scroll;
#define NPLACES g_nplaces

static void place_add(const char *label, const char *path, const char *icon) {
  if (g_nplaces >= 12)
    return;
  place_t *p = &g_places[g_nplaces++];
  p->label = label;
  p->icon = icon;
  snprintf(p->path, sizeof(p->path), "%s", path);
}

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

#define CELL_W 124
#define CELL_H 134
static int grid_cols(void) {
  int c = (WIN_W - SIDE_W - 20) / CELL_W;
  return c < 1 ? 1 : c;
}
static int list_top(void) { return TOOL_H + CMD_H + (g_grid ? 0 : HEAD_H); }
static int list_h(void) { return WIN_H - list_top() - STATUS_H; }
static int visible_rows(void) { return list_h() < ROW_H ? 1 : list_h() / ROW_H; }
static int grid_rows(void) { return list_h() < CELL_H ? 1 : (list_h() - 6) / CELL_H; }

static void apply_filter(void);
// ---- Carpetas ----
struct linux_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

static int name_cmp(const char *a, const char *b) {
  for (;; a++, b++) {
    int ca = (unsigned char)*a, cb = (unsigned char)*b;
    if (ca >= 'A' && ca <= 'Z')
      ca += 32;
    if (cb >= 'A' && cb <= 'Z')
      cb += 32;
    if (ca != cb || !ca)
      return ca - cb;
  }
}

static int g_sort, g_sort_desc; // 0 nombre, 1 fecha, 2 tipo, 3 tamaño
static const char *type_of(const entry_t *e);

static int ent_cmp(const void *pa, const void *pb) {
  const entry_t *a = pa, *b = pb;
  if (a->is_dir != b->is_dir)
    return b->is_dir - a->is_dir;
  int r = 0;
  if (g_sort == 1)
    r = a->mtime < b->mtime ? -1 : a->mtime > b->mtime;
  else if (g_sort == 2)
    r = name_cmp(type_of(a), type_of(b));
  else if (g_sort == 3)
    r = a->size < b->size ? -1 : a->size > b->size;
  if (g_sort_desc)
    r = -r;
  return r ? r : name_cmp(a->name, b->name);
}

static void join(char *out, size_t cap, const char *dir, const char *name) {
  if (!strcmp(dir, "/"))
    snprintf(out, cap, "/%s", name);
  else
    snprintf(out, cap, "%s/%s", dir, name);
}

static int stat_path(const char *path, stat_t *st) {
  return (int)syscall(SYS_FSTATAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                      (uint64_t)st, 0, 0);
}

static int load_dir(const char *path) {
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                        (uint64_t)(O_RDONLY | 0x10000 /* O_DIRECTORY */), 0, 0);
  if (fd < 0) {
    snprintf(g_msg, sizeof(g_msg), "No se puede abrir %s", path);
    char m[400];
    snprintf(m, sizeof(m), "No se pudo abrir la carpeta «%s». Puede que no exista o que no tengas permiso.", path);
    aui_error("No se puede abrir la carpeta", m);
    g_dirty = 1;
    return -1;
  }
  static char buf[16384];
  g_n = 0;
  for (;;) {
    long n = syscall(SYS_GETDENTS64, (uint64_t)fd, (uint64_t)buf, sizeof(buf), 0, 0);
    if (n <= 0)
      break;
    for (long off = 0; off < n;) {
      struct linux_dirent64 *d = (struct linux_dirent64 *)(buf + off);
      off += d->d_reclen;
      if (d->d_name[0] == '.' || g_n >= MAX_ENTRIES)
        continue;
      entry_t *e = &g_ent[g_n];
      snprintf(e->name, sizeof(e->name), "%s", d->d_name);
      char full[PATH_MAX_A];
      join(full, sizeof(full), path, d->d_name);
      stat_t st;
      e->size = -1;
      e->mtime = 0;
      e->is_dir = d->d_type == 4;
      if (stat_path(full, &st) == 0) {
        e->is_dir = (st.st_mode & 0170000) == 0040000;
        e->size = st.st_size;
        e->mtime = st.st_mtime_sec;
      }
      g_n++;
    }
  }
  close(fd);
  snprintf(g_cwd, sizeof(g_cwd), "%s", path);
  g_filter[0] = 0;
  g_filter_len = 0;
  apply_filter();
  g_sel = g_nv > 0 ? 0 : -1;
  g_scroll = 0;
  g_msg[0] = 0;
  g_dirty = 1;
  return 0;
}

// push_back: 1 = navegación nueva (vacía "adelante"), 0 = atrás/adelante.
static void go(const char *path, int push_back) {
  char prev[PATH_MAX_A];
  snprintf(prev, sizeof(prev), "%s", g_cwd);
  if (load_dir(path) == 0 && push_back && strcmp(prev, g_cwd)) {
    if (g_nback == 16) {
      memmove(g_back[0], g_back[1], sizeof(g_back[0]) * 15);
      g_nback = 15;
    }
    snprintf(g_back[g_nback++], PATH_MAX_A, "%s", prev);
    g_nfwd = 0;
  }
}

static void go_up(void) {
  if (!strcmp(g_cwd, "/"))
    return;
  char up[PATH_MAX_A];
  snprintf(up, sizeof(up), "%s", g_cwd);
  char *s = strrchr(up, '/');
  if (s == up)
    up[1] = 0;
  else if (s)
    *s = 0;
  go(up, 1);
}

static void go_back(void) {
  if (g_nback <= 0)
    return;
  char cur[PATH_MAX_A];
  snprintf(cur, sizeof(cur), "%s", g_cwd);
  g_nback--;
  char dst[PATH_MAX_A];
  snprintf(dst, sizeof(dst), "%s", g_back[g_nback]);
  if (load_dir(dst) == 0 && g_nfwd < 16)
    snprintf(g_fwd[g_nfwd++], PATH_MAX_A, "%s", cur);
}

static void go_forward(void) {
  if (g_nfwd <= 0)
    return;
  char cur[PATH_MAX_A];
  snprintf(cur, sizeof(cur), "%s", g_cwd);
  g_nfwd--;
  char dst[PATH_MAX_A];
  snprintf(dst, sizeof(dst), "%s", g_fwd[g_nfwd]);
  if (load_dir(dst) == 0 && g_nback < 16)
    snprintf(g_back[g_nback++], PATH_MAX_A, "%s", cur);
}

static const char *ext_of(const char *name) {
  const char *d = strrchr(name, '.');
  return d && d != name ? d + 1 : "";
}

static int is_text_name(const char *name) {
  static const char *const k[] = {"txt", "md", "c", "h", "sh", "conf", "cfg", "log",
                                  "ini", "json", "py", "cpp", "hpp", "mk", "desktop",
                                  "service", "xml", "html", "css", "js", "csv", ""};
  const char *e = ext_of(name);
  for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++)
    if (!name_cmp(e, k[i]))
      return 1;
  return !strcmp(name, "Makefile") || !strcmp(name, "README");
}

static int is_windows_name(const char *name) {
  const char *x = ext_of(name);
  return !name_cmp(x, "exe") || !name_cmp(x, "msi") || !name_cmp(x, "lnk") ||
         !name_cmp(x, "bat") || !name_cmp(x, "cmd") || !name_cmp(x, "com");
}

// ¿Es un programa? ELF, PE (MZ), .exe/.msi/.lnk/.bat, o un .desktop de app.
// Los scripts #! solo si son ejecutables (si no, se abren en Notas).
static int is_runnable(const char *full) {
  const char *name = strrchr(full, '/');
  name = name ? name + 1 : full;
  if (is_windows_name(name) || !name_cmp(ext_of(name), "desktop") ||
      !name_cmp(ext_of(name), "deb") || !name_cmp(ext_of(name), "appimage"))
    return 1;
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)full, (uint64_t)O_RDONLY, 0, 0);
  if (fd < 0)
    return 0;
  unsigned char h[4] = {0};
  long n = syscall(SYS_READ, (uint64_t)fd, (uint64_t)h, 4, 0, 0);
  syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  if (n >= 4 && h[0] == 0x7f && h[1] == 'E' && h[2] == 'L' && h[3] == 'F')
    return 1;
  if (n >= 2 && h[0] == 'M' && h[1] == 'Z')
    return 1;
  if (n >= 2 && h[0] == '#' && h[1] == '!')
    return syscall(21 /* access */, (uint64_t)full, 1 /* X_OK */, 0, 0, 0) == 0;
  return 0;
}

#define X_ZIP ".zip.tar.gz.xz.bz2.zst.7z.rar.tgz.deb.rpm."
#define X_AUD ".mp3.ogg.wav.flac.opus.m4a.aac."
#define X_VID ".mp4.mkv.webm.avi.mov.m4v."
static int ext_in(const char *x, const char *list);
static const char *type_of(const entry_t *e) {
  if (e->is_dir)
    return "Carpeta";
  const char *x = ext_of(e->name);
  if (is_windows_name(e->name))
    return "App Windows";
  if (!name_cmp(x, "txt") || !name_cmp(x, "md"))
    return "Texto";
  if (!name_cmp(x, "deb"))
    return "Instalador";
  if (ext_in(x, X_ZIP))
    return "Comprimido";
  if (ext_in(x, X_AUD))
    return "Audio";
  if (ext_in(x, X_VID))
    return "Vídeo";
  if (!name_cmp(x, "pdf"))
    return "PDF";
  if (img_is_image_name(e->name))
    return "Imagen";
  if (!name_cmp(x, "c") || !name_cmp(x, "h") || !name_cmp(x, "py") || !name_cmp(x, "sh"))
    return "Código";
  if (!name_cmp(x, "kur") || !name_cmp(x, "aur"))
    return "Driver";
  if (!name_cmp(x, "so") || strstr(e->name, ".so."))
    return "Biblioteca";
  if (!x[0])
    return "Documento";
  return "Fichero";
}

static int g_children; // Notas abiertas desde aquí, por recoger

static void reap(void) {
  int st;
  while (g_children > 0 && waitpid(-1, &st, WNOHANG) > 0)
    g_children--;
}

static void open_failed(const char *what) {
  char h[160];
  snprintf(h, sizeof(h), "No se pudo abrir %s", what);
  aui_error(h, "El sistema no pudo iniciar el programa. Comprueba que hay memoria libre e inténtalo de nuevo.");
}

static void open_entry(int i) {
  if (i < 0 || i >= g_nv)
    return;
  int ei = g_vis[i];
  char full[PATH_MAX_A];
  join(full, sizeof(full), g_cwd, g_ent[ei].name);
  if (g_ent[ei].is_dir) {
    go(full, 1);
    return;
  }
  if (is_runnable(full)) {
    // Programas (Aurora, Linux, Windows .exe/.msi, .desktop): los abre el
    // lanzador de Aurora, que decide con que.
    char *argv[] = {"/usr/bin/aurora-run", "--", full, NULL};
    if (spawn_args("/usr/bin/aurora-run", argv, 3) < 0)
      open_failed(g_ent[ei].name);
    else if (++g_children)
      snprintf(g_msg, sizeof(g_msg), "Abriendo %s...", g_ent[ei].name);
  } else if (img_is_image_name(g_ent[ei].name)) {
    char *argv[] = {"/usr/bin/imagenes", full, NULL};
    if (spawn_args("/usr/bin/imagenes", argv, 2) < 0)
      open_failed("Imágenes");
    else if (++g_children)
      snprintf(g_msg, sizeof(g_msg), "Abriendo %s en Imágenes", g_ent[ei].name);
  } else if (is_text_name(g_ent[ei].name) && g_ent[ei].size < 256 * 1024) {
    char *argv[] = {"/usr/bin/notas", full, NULL};
    if (spawn_args("/usr/bin/notas", argv, 2) < 0)
      open_failed("Notas");
    else if (++g_children)
      snprintf(g_msg, sizeof(g_msg), "Abriendo %s en Notas", g_ent[ei].name);
  } else {
    // Lo demás, con el programa que tenga ese tipo (PDF, vídeo, audio...): xdg-open
    // lo busca y, si no hay ninguno, lo dice.
    char *argv[] = {"/usr/bin/xdg-open", full, NULL};
    if (spawn_args("/usr/bin/xdg-open", argv, 2) < 0) {
      char m[160];
      snprintf(m, sizeof(m), "Aurora no tiene ninguna app instalada que sepa abrir «%s».", g_ent[ei].name);
      aui_info("No hay app para este archivo", m);
    } else
      g_children++;
  }
  g_dirty = 1;
}

// ---- Filtro y orden ----
static int ci_contains(const char *hay, const char *needle) {
  if (!needle[0])
    return 1;
  for (; *hay; hay++) {
    const char *a = hay, *b = needle;
    while (*a && *b) {
      int ca = (unsigned char)*a, cb = (unsigned char)*b;
      if (ca >= 'A' && ca <= 'Z') ca += 32;
      if (cb >= 'A' && cb <= 'Z') cb += 32;
      if (ca != cb)
        break;
      a++;
      b++;
    }
    if (!*b)
      return 1;
  }
  return 0;
}

static void apply_filter(void) {
  qsort(g_ent, g_n, sizeof(entry_t), ent_cmp);
  g_nv = 0;
  for (int i = 0; i < g_n; i++)
    if (ci_contains(g_ent[i].name, g_filter))
      g_vis[g_nv++] = i;
  if (g_sel >= g_nv)
    g_sel = g_nv - 1;
  if (g_nv == 0)
    g_sel = -1;
  g_scroll = 0;
  g_dirty = 1;
}

// ---- Tipos, colores y fechas ----
enum { K_DIR, K_TEXT, K_IMG, K_CODE, K_APP, K_DRV, K_LIB, K_OTHER, K_ZIP, K_AUD, K_VID };
static int ext_in(const char *x, const char *list) { // list: ".zip.tar."
  char t[24];
  int n = snprintf(t, sizeof(t), ".%s.", x);
  for (int i = 0; i < n; i++)
    if (t[i] >= 'A' && t[i] <= 'Z')
      t[i] = (char)(t[i] + 32);
  return n > 2 && strstr(list, t) != NULL;
}
static int kind_of(const entry_t *e) {
  if (e->is_dir)
    return K_DIR;
  const char *x = ext_of(e->name);
  if (is_windows_name(e->name) || !name_cmp(x, "desktop"))
    return K_APP;
  if (img_is_image_name(e->name))
    return K_IMG;
  if (!name_cmp(x, "kur") || !name_cmp(x, "aur"))
    return K_DRV;
  if (!name_cmp(x, "so") || strstr(e->name, ".so."))
    return K_LIB;
  if (!name_cmp(x, "c") || !name_cmp(x, "h") || !name_cmp(x, "py") || !name_cmp(x, "sh") ||
      !name_cmp(x, "js") || !name_cmp(x, "cpp") || !name_cmp(x, "mk"))
    return K_CODE;
  if (ext_in(x, X_ZIP))
    return K_ZIP;
  if (ext_in(x, X_AUD))
    return K_AUD;
  if (ext_in(x, X_VID))
    return K_VID;
  if (!name_cmp(x, "txt") || !name_cmp(x, "md") || !x[0])
    return K_TEXT;
  return K_OTHER;
}

static void fmt_size(char *out, size_t cap, int64_t s) {
  if (s < 0)
    snprintf(out, cap, "-");
  else if (s < 1024)
    snprintf(out, cap, "%d B", (int)s);
  else if (s < 1024 * 1024)
    snprintf(out, cap, "%d KB", (int)((s + 1023) / 1024));
  else if (s < 1024LL * 1024 * 1024)
    snprintf(out, cap, "%.1f MB", s / (1024.0 * 1024));
  else
    snprintf(out, cap, "%.2f GB", s / (1024.0 * 1024 * 1024));
  for (; *out; out++) // coma decimal
    if (*out == '.')
      *out = ',';
}

static void fmt_date(char *out, size_t cap, int64_t t) {
  if (t <= 0) {
    snprintf(out, cap, "-");
    return;
  }
  static const char *const mes[] = {"ene", "feb", "mar", "abr", "may", "jun",
                                    "jul", "ago", "sep", "oct", "nov", "dic"};
  int64_t days = t / 86400, rem = t % 86400;
  int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
  int64_t doe = z - era * 146097;
  int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  int64_t mp = (5 * doy + 2) / 153;
  int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
  if (m <= 2)
    y++;
  snprintf(out, cap, "%d %s %d, %02d:%02d", d, mes[m - 1], (int)y, (int)(rem / 3600),
           (int)(rem % 3600 / 60));
}

// ---- Dibujo ----
static void fill(int x, int y, int w, int h, uint32_t c) { aui_fill(&cv, x, y, w, h, c); }
static void fill_round(int x, int y, int w, int h, int r, uint32_t c) {
  aui_fill_round(&cv, x, y, w, h, r, c);
}
// Icono de tipo: PNG del tema guardado en el initrd (nada se dibuja aquí).
static void icon_tile(int k, int x, int y, int size) {
  const char *n = "file";
  switch (k) {
  case K_DIR: n = "folder"; break;
  case K_IMG: n = "image"; break;
  case K_APP: n = "exec"; break;
  case K_DRV: n = "app"; break;
  case K_ZIP: n = "package"; break;
  case K_AUD: n = "audio"; break;
  case K_VID: n = "video"; break;
  default: break;
  }
  aic_draw(&cv, n, x, y, size, 0);
}

// ---- Miniaturas ----
// Se decodifica una por vuelta del bucle, solo de lo que está a la vista.
#define THUMB_N 160
typedef struct {
  char path[PATH_MAX_A];
  int64_t mtime;
  int w, h; // 0 = no se pudo
  uint32_t *px;
} thumb_t;
static thumb_t g_th[THUMB_N];
static int g_nth, g_th_next;
static char g_th_want[PATH_MAX_A];
static int64_t g_th_want_m;

static const thumb_t *thumb_get(const entry_t *e) {
  char full[PATH_MAX_A];
  join(full, sizeof(full), g_cwd, e->name);
  for (int i = 0; i < g_nth; i++)
    if (g_th[i].mtime == e->mtime && !strcmp(g_th[i].path, full))
      return g_th[i].w ? &g_th[i] : NULL;
  if (!g_th_want[0] && e->size > 0 && e->size < 24 * 1024 * 1024) {
    snprintf(g_th_want, sizeof(g_th_want), "%s", full);
    g_th_want_m = e->mtime;
  }
  return NULL;
}

static void thumb_work(void) {
  if (!g_th_want[0])
    return;
  thumb_t *t = &g_th[g_th_next];
  g_th_next = (g_th_next + 1) % THUMB_N;
  if (g_nth < THUMB_N)
    g_nth++;
  free(t->px);
  memset(t, 0, sizeof(*t));
  snprintf(t->path, sizeof(t->path), "%s", g_th_want);
  t->mtime = g_th_want_m;
  g_th_want[0] = 0;
  g_dirty = 1;
  int w = 0, h = 0;
  uint32_t *src = aic_read(t->path, &w, &h);
  if (!src || w < 1 || h < 1) {
    free(src);
    return;
  }
  const int M = 88, MH = 70; // el hueco de la vista de iconos
  float k = (float)M / (float)w < (float)MH / (float)h ? (float)M / (float)w : (float)MH / (float)h;
  if (k > 1)
    k = 1;
  int tw = (int)((float)w * k), th = (int)((float)h * k);
  tw = tw < 1 ? 1 : tw;
  th = th < 1 ? 1 : th;
  t->px = malloc((size_t)tw * (size_t)th * 4);
  for (int y = 0; t->px && y < th; y++)
    for (int x = 0; x < tw; x++) { // promedio de área
      int x0 = x * w / tw, x1 = (x + 1) * w / tw, y0 = y * h / th, y1 = (y + 1) * h / th;
      x1 = x1 <= x0 ? x0 + 1 : x1;
      y1 = y1 <= y0 ? y0 + 1 : y1;
      int sx = (x1 - x0 + 7) / 8, sy = (y1 - y0 + 7) / 8; // como mucho 8x8 muestras
      uint32_t rr = 0, gg = 0, bb = 0, aa = 0, n = 0;
      for (int j = y0; j < y1; j += sy)
        for (int i = x0; i < x1; i += sx, n++) {
          uint32_t p = src[(size_t)j * (size_t)w + (size_t)i], a = p >> 24;
          aa += a;
          rr += ((p >> 16) & 255) * a / 255;
          gg += ((p >> 8) & 255) * a / 255;
          bb += (p & 255) * a / 255;
        }
      uint32_t a = aa / n;
      t->px[y * tw + x] = a ? (a << 24) | ((rr * 255 / aa) << 16) | ((gg * 255 / aa) << 8) | (bb * 255 / aa) : 0;
    }
  free(src);
  if (t->px) {
    t->w = tw;
    t->h = th;
  }
}

// Miniatura centrada en (x, y, w, h), con las esquinas redondeadas.
static void thumb_draw(const thumb_t *t, int x, int y, int w, int h) {
  int tw = t->w, th = t->h;
  if (tw > w || th > h) {
    float k = (float)w / (float)tw < (float)h / (float)th ? (float)w / (float)tw : (float)h / (float)th;
    tw = (int)((float)tw * k);
    th = (int)((float)th * k);
    tw = tw < 1 ? 1 : tw;
    th = th < 1 ? 1 : th;
  }
  x += (w - tw) / 2;
  y += (h - th) / 2;
  int rad = tw > 40 && th > 24 ? 6 : 3;
  for (int j = 0; j < th; j++)
    for (int i = 0; i < tw; i++) {
      int x0 = i * t->w / tw, x1 = (i + 1) * t->w / tw, y0 = j * t->h / th, y1 = (j + 1) * t->h / th;
      x1 = x1 <= x0 ? x0 + 1 : x1;
      y1 = y1 <= y0 ? y0 + 1 : y1;
      uint32_t rr = 0, gg = 0, bb = 0, aa = 0, n = 0;
      for (int b = y0; b < y1; b++)
        for (int a = x0; a < x1; a++, n++) {
          uint32_t p = t->px[b * t->w + a];
          rr += (p >> 16) & 255;
          gg += (p >> 8) & 255;
          bb += p & 255;
          aa += p >> 24;
        }
      int ci = i < tw - 1 - i ? i : tw - 1 - i, cj = j < th - 1 - j ? j : th - 1 - j;
      uint32_t a = aa / n;
      if (ci < rad && cj < rad)
        a = a * aui_corner_cov(rad, ci, cj) / 255;
      aui_blend(&cv, x + i, y + j, ((rr / n) << 16) | ((gg / n) << 8) | (bb / n), a);
    }
}

static void draw_entry_icon(const entry_t *e, int x, int y, int w, int h, int size) {
  const thumb_t *t = kind_of(e) == K_IMG ? thumb_get(e) : NULL;
  if (t)
    thumb_draw(t, x, y, w, h);
  else
    icon_tile(kind_of(e), x + (w - size) / 2, y + (h - size) / 2, size);
}

static void btn_bg(int x, int y, int w, int h, int id, int enabled) {
  if (enabled && g_hover == id)
    fill_round(x, y, w, h, 9, P->hover);
}

static int g_crumb_x[32], g_crumb_w[32], g_ncrumb;
static char g_crumb_path[32][PATH_MAX_A];

static void draw_breadcrumbs(int x0, int x1, int y, int h) {
  fill_round(x0, y, x1 - x0, h, 10, P->field);
  // Segmentos de la ruta.
  char segs[32][64];
  int n = 0;
  snprintf(segs[n++], 64, "Equipo");
  const char *p = g_cwd;
  while (*p == '/')
    p++;
  while (*p && n < 31) {
    int l = 0;
    while (p[l] && p[l] != '/')
      l++;
    snprintf(segs[n++], 64, "%.*s", l < 63 ? l : 63, p);
    p += l;
    while (*p == '/')
      p++;
  }
  // Ancho total y recorte por la izquierda si no cabe.
  int widths[32], total = 0;
  for (int i = 0; i < n; i++) {
    widths[i] = ui_text_width(i == n - 1 ? font_system_ui_bold() : g_font, segs[i]) + 18;
    total += widths[i] + (i ? 12 : 0);
  }
  int first = 0, avail = x1 - x0 - 16;
  while (first < n - 1 && total > avail) {
    total -= widths[first] + (first ? 12 : 0);
    first++;
  }
  int x = x0 + 8;
  g_ncrumb = 0;
  char acc[PATH_MAX_A];
  acc[0] = 0;
  for (int i = 0; i < n; i++) {
    if (i >= 1)
      {
        strncat(acc, "/", sizeof(acc) - strlen(acc) - 1);
        strncat(acc, segs[i], sizeof(acc) - strlen(acc) - 1);
      }
    if (i < first)
      continue;
    if (i > first) {
      aic_draw(&cv, "sim-go-next", x, y + (h - 12) / 2, 12, P->dim);
      x += 12;
    }
    int last = i == n - 1;
    int id = 400 + g_ncrumb;
    if (g_hover == id && !last)
      fill_round(x, y + 5, widths[i], h - 10, 7, P->hover);
    if (x + widths[i] > x1) // un nombre larguísimo: se acaba en "…"
      widths[i] = x1 - x;
    aui_text_box(&cv, x + 8, y, widths[i] - 12, h, segs[i], P->text, last ? font_system_ui_bold() : g_font, 0);
    g_crumb_x[g_ncrumb] = x;
    g_crumb_w[g_ncrumb] = widths[i];
    snprintf(g_crumb_path[g_ncrumb], PATH_MAX_A, "%s", i == 0 ? "/" : acc);
    g_ncrumb++;
    x += widths[i];
  }
}


// ---- Espacio en disco del volumen actual (statfs) ----
struct statfs_s {
  int64_t type, bsize;
  uint64_t blocks, bfree, bavail, files, ffree;
  int32_t fsid[2];
  int64_t namelen, frsize, flags, spare[4];
};
#define MAX_DISKS 12
typedef struct {
  char dir[64], label[40];
  const char *icon;
  uint64_t total, used;
  char dev[24];  // unidad extraible (de /run/aurora-ui/drives)
  int unmounted; // conectada pero sin montar: se monta al pulsarla
} disk_t;
static disk_t g_disks[MAX_DISKS];
static int g_ndisks;
static uint64_t g_disks_ms;

static int virtual_fs(const char *t) {
  static const char *v[] = {"proc", "procfs", "sysfs", "devtmpfs", "devpts", "tmpfs", "ramfs", "cgroup",
                            "cgroup2", "debugfs", "devfs", "securityfs", "pstore", "mqueue", "fusectl", "bpf"};
  for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++)
    if (!strcmp(t, v[i]))
      return 1;
  return 0;
}

// Discos montados (de /proc/mounts), con su tamaño; se refresca cada 3 s.
static void disks_refresh(void) {
  uint64_t t = now_ms();
  if (g_disks_ms && t - g_disks_ms < 3000)
    return;
  g_disks_ms = t;
  g_ndisks = 0;
  FILE *f = fopen("/proc/mounts", "r");
  if (!f)
    return;
  char line[400];
  while (g_ndisks < MAX_DISKS && fgets(line, sizeof(line), f)) {
    char dev[128], dir[128], type[32];
    if (sscanf(line, "%127s %127s %31s", dev, dir, type) < 3)
      continue;
    if (dir[0] != '/') // montajes sin ruta real (p. ej. "bind:")
      continue;
    int root = !strcmp(dir, "/");
    // Solo discos reales (y CD/ISO, p. ej. el de arranque o un CD insertado);
    // fuera montajes especiales como bind.
    int optical = !strcmp(type, "iso9660") || !strcmp(type, "udf") || !strcmp(dir, "/cdrom");
    if (!root && (strchr(dir, ':') || (!optical && strncmp(dev, "/dev/", 5))))
      continue;
    if (!root && virtual_fs(type))
      continue;
    int dup = 0;
    for (int i = 0; i < g_ndisks; i++)
      dup |= !strcmp(g_disks[i].dir, dir);
    if (dup)
      continue;
    struct statfs_s sf;
    memset(&sf, 0, sizeof(sf));
    if (syscall(137, (uint64_t)dir, (uint64_t)&sf, 0, 0, 0) != 0 || !sf.blocks)
      continue;
    uint64_t bs = sf.frsize ? (uint64_t)sf.frsize : (uint64_t)sf.bsize;
    disk_t *d = &g_disks[g_ndisks++];
    snprintf(d->dir, sizeof(d->dir), "%s", dir);
    d->total = sf.blocks * bs;
    d->used = (sf.blocks - sf.bfree) * bs;
    if (d->used > d->total)
      d->used = d->total;
    const char *base = strrchr(dir, '/');
    base = base && base[1] ? base + 1 : dir;
    if (root) {
      snprintf(d->label, sizeof(d->label), "Sistema");
      d->icon = "sim-computer";
    } else if (!strcmp(dir, "/data")) {
      snprintf(d->label, sizeof(d->label), "Datos");
      d->icon = "sim-drive-harddisk";
    } else if (!strcmp(dir, "/cdrom") || !strcmp(type, "iso9660")) {
      snprintf(d->label, sizeof(d->label), "Disco de arranque");
      d->icon = "sim-media-optical";
    } else {
      snprintf(d->label, sizeof(d->label), "%.39s", base);
      d->icon = "sim-drive-harddisk";
    }
  }
  fclose(f);
  /* Unidades extraibles que publica el servicio escritorio */
  f = fopen("/run/aurora-ui/drives", "r");
  if (!f)
    return;
  while (fgets(line, sizeof(line), f)) {
    char *fl[5] = {0};
    int nf = 0;
    char *q = line;
    fl[nf++] = q;
    for (; *q && nf < 5; q++)
      if (*q == '|') {
        *q = 0;
        fl[nf++] = q + 1;
      }
    if (nf < 5)
      continue;
    char *nl = strchr(fl[4], '\n');
    if (nl)
      *nl = 0;
    disk_t *d = NULL;
    if (fl[4][0]) {
      for (int i = 0; i < g_ndisks; i++)
        if (!strcmp(g_disks[i].dir, fl[4]))
          d = &g_disks[i];
      if (!d)
        continue;
    } else {
      if (g_ndisks >= MAX_DISKS)
        continue;
      d = &g_disks[g_ndisks++];
      memset(d, 0, sizeof(*d));
      d->unmounted = 1;
      d->total = strtoull(fl[3], NULL, 10);
    }
    snprintf(d->dev, sizeof(d->dev), "%s", fl[0]);
    if (fl[1][0])
      snprintf(d->label, sizeof(d->label), "%.39s", fl[1]);
    else if (d->unmounted || !d->label[0])
      snprintf(d->label, sizeof(d->label), "Unidad USB");
    d->icon = "sim-drive-removable-media";
  }
  fclose(f);
}

/* Pide al servicio escritorio (root) montar o expulsar una unidad y espera la
 * respuesta (unos segundos como mucho). Devuelve la linea de resultado. */
static int drive_request(const char *what, const char *dev, char *res, size_t cap) {
  FILE *f = fopen("/run/aurora-ui/request.tmp", "w");
  if (!f) {
    snprintf(res, cap, "error: el servicio del escritorio no está disponible");
    return -1;
  }
  fprintf(f, "%s=%s\n", what, dev);
  fclose(f);
  unlink("/run/aurora-ui/result");
  rename("/run/aurora-ui/request.tmp", "/run/aurora-ui/request");
  for (int i = 0; i < 80; i++) {
    struct pollfd pw = {-1, 0, 0};
    poll(&pw, 1, 100);
    FILE *r = fopen("/run/aurora-ui/result", "r");
    if (r) {
      res[0] = 0;
      if (fgets(res, (int)cap, r)) {
        char *nl = strchr(res, '\n');
        if (nl)
          *nl = 0;
      }
      fclose(r);
      g_disks_ms = 0; // releer la lista
      return strncmp(res, "ok", 2) ? -1 : 0;
    }
  }
  snprintf(res, cap, "error: el servicio del escritorio no respondió");
  return -1;
}

static void fmt_bytes(char *out, size_t cap, uint64_t b) {
  const char *u[] = {"B", "KB", "MB", "GB", "TB"};
  int i = 0;
  double v = (double)b;
  while (v >= 1024 && i < 4) {
    v /= 1024;
    i++;
  }
  if (i == 0)
    snprintf(out, cap, "%llu B", (unsigned long long)b);
  else
    snprintf(out, cap, v < 10 ? "%.1f %s" : "%.0f %s", v, u[i]);
  for (; *out; out++)
    if (*out == '.')
      *out = ',';
}

#define DISK_H 62
// Disco al que pertenece la carpeta actual (el montaje de prefijo más largo).
static int disk_active(void) {
  int best = -1;
  size_t bl = 0;
  for (int i = 0; i < g_ndisks; i++) {
    if (g_disks[i].unmounted)
      continue;
    size_t l = strlen(g_disks[i].dir);
    if (!strncmp(g_cwd, g_disks[i].dir, l) &&
        (g_cwd[l] == '/' || g_cwd[l] == 0 || l == 1) && l >= bl) {
      best = i;
      bl = l;
    }
  }
  return best;
}

static const char *k_sort_label[4] = {"Nombre", "Fecha de modificación", "Tipo", "Tamaño"};

// Columnas: con poco ancho desaparecen primero el tipo y luego la fecha.
static int col_name_x(void) { return SIDE_W + 20; }
static int col_size_x(void) { return WIN_W - 124; }
static int col_type_x(void) { return WIN_W - SIDE_W >= 620 ? WIN_W - 262 : -1; }
static int col_date_x(void) {
  int w = WIN_W - SIDE_W;
  return w >= 620 ? WIN_W - 452 : w >= 480 ? WIN_W - 316 : -1;
}
static int col_name_end(void) { return col_date_x() > 0 ? col_date_x() : col_size_x(); }

static int sel_entry(void) { return g_sel >= 0 && g_sel < g_nv ? g_vis[g_sel] : -1; }

static aui_menu_t g_menu;
static char g_clip[PATH_MAX_A]; // copiado o cortado
static int g_clip_cut;
static int search_w(void) { return WIN_W - SIDE_W < 560 ? 130 : 230; }

// Barra de órdenes: icono y texto si cabe; si no, solo el icono.
enum { C_NEW, C_COPY, C_CUT, C_PASTE, C_REN, C_DEL, C_N };
static const char *const k_cmd_label[C_N] = {"Nueva carpeta", "Copiar", "Mover", "Pegar", "Cambiar nombre", "Eliminar"};
static const char *const k_cmd_icon[C_N] = {"sim-folder-new", "sim-edit-copy", "sim-edit-cut", "sim-edit-paste",
                                            "sim-document-edit", "sim-user-trash"};
static int cmd_ok(int i) { return i == C_NEW ? 1 : i == C_PASTE ? g_clip[0] != 0 : sel_entry() >= 0; }
static void cmd_rect(int i, int *x, int *w) {
  int full = 0;
  for (int k = 0; k < C_N; k++)
    full += 46 + ui_text_width(g_font, k_cmd_label[k]);
  int txt = full + 14 + 100 < WIN_W - SIDE_W;
  *x = SIDE_W + 14;
  for (int k = 0;; k++) {
    *w = txt ? 42 + ui_text_width(g_font, k_cmd_label[k]) : 36;
    if (k == i)
      return;
    *x += *w + 4;
  }
}

// Alto total de la barra lateral y desplazamiento (muchos discos).
static int side_h(void) { return 46 + g_nplaces * 36 + 46 + g_ndisks * DISK_H + 8; }

static void draw_side(void) {
  if (!SIDE_W)
    return;
  const font_aa_t *fs = font_system_ui_small(), *fb = font_system_ui_bold();
  int max = side_h() - WIN_H;
  g_side_scroll = g_side_scroll > max ? max : g_side_scroll;
  g_side_scroll = g_side_scroll < 0 ? 0 : g_side_scroll;
  fill(0, 0, SIDE_W, WIN_H, P->side);
  int y = 10 - g_side_scroll, bw = SIDE_W - 20;
  aui_text_box(&cv, 20, y, bw, 30, "Favoritos", P->dim, fb, 0);
  y += 36;
  for (int i = 0; i < NPLACES; i++, y += 36) {
    int on = !strcmp(g_places[i].path, g_cwd);
    if (on || g_hover == 200 + i)
      fill_round(10, y, bw, 34, 9, on ? P->sel : P->hover);
    aic_draw(&cv, g_places[i].icon, 21, y + 9, 16, on ? P->sel_text : P->dim);
    aui_text_box(&cv, 48, y, bw - 46, 34, g_places[i].label, on ? P->sel_text : P->text, g_font, 0);
  }
  y += 10;
  aui_text_box(&cv, 20, y, bw, 30, "Discos", P->dim, fb, 0);
  y += 36;
  int act = disk_active(); // solo si no hay ya un favorito marcado
  for (int i = 0; i < NPLACES; i++)
    act = !strcmp(g_places[i].path, g_cwd) ? -1 : act;
  for (int i = 0; i < g_ndisks; i++, y += DISK_H) {
    disk_t *d = &g_disks[i];
    int on = i == act, eject = d->dev[0] && !d->unmounted, optical = !strcmp(d->icon, "sim-media-optical");
    char a[32], b[32], l[80];
    if (on || g_hover == 500 + i || g_hover == 600 + i)
      fill_round(10, y, bw, DISK_H - 4, 9, on ? P->sel : P->hover);
    aic_draw(&cv, d->icon, 21, y + 8, 16, on ? P->sel_text : P->dim);
    aui_text_box(&cv, 48, y + 4, bw - 46 - (eject ? 28 : 0), 24, d->label, on ? P->sel_text : P->text, g_font, 0);
    if (eject)
      aic_draw(&cv, "sim-media-eject", SIDE_W - 40, y + 8, 16, g_hover == 600 + i ? P->accent : P->dim);
    fmt_bytes(b, sizeof(b), d->total);
    if (d->unmounted)
      snprintf(l, sizeof(l), "%s, pulsa para abrir", b);
    else if (optical) // solo lectura: "0 B libres" no dice nada
      snprintf(l, sizeof(l), "%s, solo lectura", b);
    else {
      fmt_bytes(a, sizeof(a), d->total - d->used);
      snprintf(l, sizeof(l), "%s libres de %s", a, b);
      float frac = d->total ? (float)((double)d->used / (double)d->total) : 0;
      aui_meter(&cv, 48, y + 30, bw - 54, 5, (int)(frac * 100 + 0.99f),
                on ? aui_mix(P->sel, P->sel_text, 60) : P->line,
                frac > 0.92f ? 0xFFE5533A : frac > 0.80f ? 0xFFFF8A3D : on ? P->sel_text : P->accent);
    }
    aui_text_box(&cv, 48, y + (d->unmounted || optical ? 28 : 38), bw - 46, 16, l, on ? P->sel_text : P->dim, fs, 0);
  }
  fill(SIDE_W - 1, 0, 1, WIN_H, P->line);
  aui_scrollbar(&cv, SIDE_W - 8, 4, WIN_H - 8, side_h(), WIN_H, g_side_scroll, aui_mix(P->line, P->dim, 90));
}

static void draw_top(void) {
  // Navegación, ruta y buscador.
  int ty = (TOOL_H - 34) / 2, bx = SIDE_W + 14, sw = search_w();
  const char *const ic[4] = {"sim-go-previous", "sim-go-next", "sim-go-up", "sim-view-refresh"};
  const int ok[4] = {g_nback > 0, g_nfwd > 0, strcmp(g_cwd, "/") != 0, 1};
  for (int i = 0; i < 4; i++) {
    btn_bg(bx + i * 38, ty, 34, 34, 100 + i, ok[i]);
    aic_draw(&cv, ic[i], bx + i * 38 + 9, ty + 9, 16, ok[i] ? P->text : aui_mix(P->bg, P->dim, 110));
  }
  int sx = WIN_W - 14 - sw;
  draw_breadcrumbs(bx + 4 * 38 + 6, sx - 12, ty, 34);
  if (g_search_focus)
    fill_round(sx - 1, ty - 1, sw + 2, 36, 11, P->accent);
  fill_round(sx, ty, sw, 34, 10, P->field);
  aic_draw(&cv, "sim-edit-find", sx + 10, ty + 9, 16, P->dim);
  aui_text_box(&cv, sx + 34, ty, sw - 62, 34, g_filter_len ? g_filter : "Buscar aquí", g_filter_len ? P->text : P->dim,
               g_font, 0);
  if (g_filter_len)
    aic_draw(&cv, "sim-window-close", sx + sw - 25, ty + 10, 14, g_hover == 131 ? P->text : P->dim);
  if (g_search_focus && ((now_ms() / 500) & 1) == 0) {
    int w = g_filter_len ? ui_text_width(g_font, g_filter) : 0;
    fill(sx + 35 + (w > sw - 62 ? sw - 62 : w), ty + 8, 1, 18, P->text);
  }
  fill(SIDE_W, TOOL_H - 1, WIN_W - SIDE_W, 1, P->line);
  // Órdenes.
  int cy = TOOL_H + (CMD_H - 32) / 2;
  for (int i = 0; i < C_N; i++) {
    int x, w, on = cmd_ok(i);
    cmd_rect(i, &x, &w);
    btn_bg(x, cy, w, 32, 110 + i, on);
    uint32_t c = on ? P->text : aui_mix(P->bg, P->dim, 130);
    aic_draw(&cv, k_cmd_icon[i], x + 10, cy + 8, 16, i == C_NEW ? P->accent : c);
    if (w > 36)
      aui_text_box(&cv, x + 32, cy, w - 34, 32, k_cmd_label[i], c, g_font, 0);
  }
  int vx = WIN_W - 14 - 76;
  fill_round(vx, cy, 76, 32, 9, P->field);
  fill_round(vx + (g_grid ? 38 : 0) + 3, cy + 3, 32, 26, 7, P->sel);
  aic_draw(&cv, "sim-view-list", vx + 11, cy + 8, 16, g_grid ? P->dim : P->sel_text);
  aic_draw(&cv, "sim-view-grid", vx + 49, cy + 8, 16, g_grid ? P->sel_text : P->dim);
  fill(SIDE_W, TOOL_H + CMD_H - 1, WIN_W - SIDE_W, 1, P->line);
}

static int is_cut(const entry_t *e) {
  if (!g_clip_cut || !g_clip[0])
    return 0;
  char full[PATH_MAX_A];
  join(full, sizeof(full), g_cwd, e->name);
  return !strcmp(full, g_clip);
}

static void redraw(void) {
  fill(0, 0, WIN_W, WIN_H, P->bg);
  disks_refresh();
  draw_side();
  draw_top();
  int top = list_top(), rows = visible_rows();
  g_th_want[0] = 0;
  if (!g_grid) {
    int hy = TOOL_H + CMD_H;
    int xs[4] = {col_name_x() + 34, col_date_x(), col_type_x(), col_size_x()};
    const int ws[4] = {120, 176, 130, 104};
    const font_aa_t *fs = font_system_ui_small();
    for (int i = 0; i < 4; i++) {
      if (xs[i] < 0)
        continue;
      if (g_hover == 300 + i)
        fill_round(xs[i] - 8, hy + 3, ws[i] + (i == 3 ? 10 : 0), HEAD_H - 6, 7, P->hover);
      int tw = ui_text_width(fs, k_sort_label[i]), tx = i == 3 ? xs[i] + ws[i] - 4 - tw : xs[i];
      aui_text_box(&cv, tx, hy, tw + 2, HEAD_H, k_sort_label[i], g_sort == i ? P->accent : P->dim, fs, 0);
      if (g_sort == i)
        aic_draw(&cv, g_sort_desc ? "sim-pan-down" : "sim-pan-up", i == 3 ? tx - 14 : tx + tw + 5, hy + HEAD_H / 2 - 5,
                 10, P->accent);
    }
    fill(SIDE_W, hy + HEAD_H - 1, WIN_W - SIDE_W, 1, P->line);
    for (int r = 0; r < rows && g_scroll + r < g_nv; r++) {
      int vi = g_scroll + r, y = top + r * ROW_H, sel = vi == g_sel;
      entry_t *e = &g_ent[g_vis[vi]];
      if (sel || g_hover == vi)
        fill_round(SIDE_W + 8, y + 1, WIN_W - SIDE_W - 24, ROW_H - 2, 8, sel ? P->sel : P->hover);
      uint32_t tc = sel ? P->sel_text : P->text, dc = sel ? P->sel_text : P->dim;
      if (is_cut(e))
        tc = dc = aui_mix(P->bg, P->dim, 150);
      draw_entry_icon(e, col_name_x(), y + 5, 26, 24, 24);
      aui_text_box(&cv, xs[0], y, col_name_end() - xs[0] - 16, ROW_H, e->name, tc, g_font, 0);
      char buf[48];
      if (xs[1] > 0) {
        fmt_date(buf, sizeof(buf), e->mtime);
        aui_text_box(&cv, xs[1], y, 172, ROW_H, buf, dc, g_font, 0);
      }
      if (xs[2] > 0)
        aui_text_box(&cv, xs[2], y, 128, ROW_H, type_of(e), dc, g_font, 0);
      if (!e->is_dir) {
        fmt_size(buf, sizeof(buf), e->size);
        aui_text_box(&cv, xs[3], y, 100, ROW_H, buf, dc, g_font, 1);
      }
    }
  } else {
    int cols = grid_cols(), first = g_scroll * cols;
    int cw = (WIN_W - SIDE_W - 20) / cols;
    for (int vi = first; vi < first + grid_rows() * cols && vi < g_nv; vi++) {
      entry_t *e = &g_ent[g_vis[vi]];
      int x = SIDE_W + 10 + (vi - first) % cols * cw + (cw - CELL_W) / 2, y = top + 6 + (vi - first) / cols * CELL_H;
      int sel = vi == g_sel;
      if (sel || g_hover == vi)
        fill_round(x + 3, y, CELL_W - 6, CELL_H - 4, 12, sel ? P->sel : P->hover);
      draw_entry_icon(e, x + (CELL_W - 88) / 2, y + 10, 88, 70, 64);
      // Nombre centrado, en dos líneas si hace falta.
      uint32_t nc = is_cut(e) ? P->dim : sel ? P->sel_text : P->text;
      const char *nm = e->name;
      int mw = CELL_W - 16;
      for (int ln = 0; ln < 2 && *nm; ln++) {
        char t[128];
        int k = snprintf(t, sizeof(t), "%s", nm);
        k = k > 127 ? 127 : k;
        if (ln == 0 && ui_text_width(g_font, t) > mw) {
          while (k > 1 && ui_text_width(g_font, t) > mw) {
            while (k > 1 && ((unsigned char)t[--k] & 0xC0) == 0x80) {
            }
            t[k] = 0;
          }
          for (int j = k; j > k / 2; j--) // mejor cortar en espacio, guion o punto
            if (t[j - 1] == ' ' || t[j - 1] == '-' || t[j - 1] == '_' || nm[j] == '.') {
              k = j;
              break;
            }
          t[k] = 0;
        }
        int tw = ui_text_width(g_font, t);
        aui_text_box(&cv, x + 8 + (tw < mw ? (mw - tw) / 2 : 0), y + 84 + ln * 19, mw, 20, t, nc, g_font, 0);
        nm += ln ? strlen(nm) : (size_t)k;
      }
    }
  }
  if (g_nv == 0)
    aui_empty(&cv, SIDE_W, top, WIN_W - SIDE_W, list_h(), g_filter_len ? "sim-edit-find" : "sim-folder",
              g_filter_len ? "Sin resultados" : "Carpeta vacía",
              g_filter_len ? "Nada de esta carpeta coincide con la búsqueda."
                           : "Crea una carpeta o pega aquí algo que hayas copiado.");
  // Barra de estado.
  fill(SIDE_W, WIN_H - STATUS_H, WIN_W - SIDE_W, 1, P->line);
  char st[260];
  if (g_msg[0]) {
    snprintf(st, sizeof(st), "%s", g_msg);
  } else if (sel_entry() >= 0) {
    entry_t *e = &g_ent[sel_entry()];
    char sz[32];
    fmt_size(sz, sizeof(sz), e->size);
    snprintf(st, sizeof(st), "%s   ·   %s%s%s", e->name, type_of(e), e->is_dir ? "" : "   ·   ", e->is_dir ? "" : sz);
  } else {
    snprintf(st, sizeof(st), "%s", g_cwd);
  }
  char cn[32];
  snprintf(cn, sizeof(cn), "%d elemento%s", g_nv, g_nv == 1 ? "" : "s");
  const font_aa_t *fs = font_system_ui_small();
  int cnw = ui_text_width(fs, cn);
  aui_text_box(&cv, WIN_W - 20 - cnw, WIN_H - STATUS_H, cnw + 2, STATUS_H, cn, P->dim, fs, 0);
  aui_text_box(&cv, SIDE_W + 20, WIN_H - STATUS_H, WIN_W - SIDE_W - 60 - cnw, STATUS_H, st, P->dim, fs, 0);
  int total = g_grid ? (g_nv + grid_cols() - 1) / grid_cols() : g_nv;
  aui_scrollbar(&cv, WIN_W - 10, top + 4, list_h() - 8, total, g_grid ? grid_rows() : rows, g_scroll,
                aui_mix(P->line, P->dim, 90));
  aui_menu_draw(&cv, &g_menu);
  sys_win_blit(g_win, 0, 0, WIN_W, WIN_H, 0, 0, WIN_W, g_px);
  g_dirty = 0;
}

// ---- Acciones ----
static void total_scroll_limit(int *total, int *shown) {
  *total = g_grid ? (g_nv + grid_cols() - 1) / grid_cols() : g_nv;
  *shown = g_grid ? grid_rows() : visible_rows();
}

static void clamp_scroll(void) {
  int total, shown;
  total_scroll_limit(&total, &shown);
  int max = total - shown;
  if (g_scroll > max)
    g_scroll = max;
  if (g_scroll < 0)
    g_scroll = 0;
}

static void ensure_sel_visible(void) {
  if (g_sel < 0)
    return;
  int pos = g_grid ? g_sel / grid_cols() : g_sel;
  int shown = g_grid ? grid_rows() : visible_rows();
  if (pos < g_scroll)
    g_scroll = pos;
  if (pos >= g_scroll + shown)
    g_scroll = pos - shown + 1;
  clamp_scroll();
}

static void scroll_by(int d) {
  g_scroll += d;
  clamp_scroll();
  g_dirty = 1;
}

static void reload(void) {
  char keep[PATH_MAX_A];
  snprintf(keep, sizeof(keep), "%s", g_cwd);
  load_dir(keep);
}

static void select_name(const char *name) {
  for (int i = 0; i < g_nv; i++)
    if (!strcmp(g_ent[g_vis[i]].name, name)) {
      g_sel = i;
      ensure_sel_visible();
      return;
    }
}

static int bad_name(const char *n) {
  return !n[0] || strchr(n, '/') || !strcmp(n, ".") || !strcmp(n, "..");
}

static void new_folder(void) {
  char name[128];
  aui_dlg_accent = P->accent;
  if (!aui_prompt("Nueva carpeta", "Nombre de la carpeta", "Carpeta nueva", "Crear", name, sizeof(name)))
    return;
  if (bad_name(name)) {
    aui_error("Nombre no válido", "El nombre no puede estar vacío ni contener «/».");
    return;
  }
  char full[PATH_MAX_A];
  join(full, sizeof(full), g_cwd, name);
  if (sys_mkdir(full) != 0) {
    aui_error("No se pudo crear la carpeta", "Puede que ya exista una con ese nombre o que no tengas permiso aquí.");
    return;
  }
  {
    // Archivos corre como root: lo nuevo es del dueño de la carpeta donde se crea
    // (si no, quedaba de root dentro de la casa del usuario).
    stat_t ps;
    if (stat_path(g_cwd, &ps) == 0 && ps.st_uid != 0)
      syscall(92 /* chown */, (uint64_t)full, (uint64_t)ps.st_uid, (uint64_t)ps.st_gid, 0, 0);
  }
  reload();
  select_name(name);
  snprintf(g_msg, sizeof(g_msg), "Carpeta «%.100s» creada", name);
}

static void rename_sel(void) {
  int ei = sel_entry();
  if (ei < 0)
    return;
  char name[128];
  snprintf(name, sizeof(name), "%s", g_ent[ei].name);
  char old[PATH_MAX_A];
  join(old, sizeof(old), g_cwd, name);
  aui_dlg_accent = P->accent;
  if (!aui_prompt("Cambiar nombre", "Nuevo nombre", g_ent[ei].name, "Renombrar", name, sizeof(name)))
    return;
  if (bad_name(name)) {
    aui_error("Nombre no válido", "El nombre no puede estar vacío ni contener «/».");
    return;
  }
  char nw[PATH_MAX_A];
  join(nw, sizeof(nw), g_cwd, name);
  if (!strcmp(old, nw))
    return;
  if (sys_rename(old, nw) != 0) {
    aui_error("No se pudo cambiar el nombre", "Puede que ya exista algo con ese nombre o que no tengas permiso.");
    return;
  }
  reload();
  select_name(name);
}

// Ejecuta una orden (cp, mv, rm) enseñando que sigue en marcha. 0 = bien.
static int run_cmd(const char *what, char **argv, int argc) {
  int pid = spawn_args(argv[0], argv, argc), st = 0;
  if (pid < 0)
    return -1;
  uint64_t t0 = now_ms();
  for (int n = 0;; n++) {
    int r = waitpid(pid, &st, WNOHANG);
    if (r == pid || r < 0)
      return r < 0 ? -1 : st;
    if (now_ms() - t0 > 250 && n % 10 == 0) {
      snprintf(g_msg, sizeof(g_msg), "%s, un momento%.*s", what, 1 + n / 10 % 3, "...");
      winsrv_event_t ev; // la ventana sigue viva; cerrar espera a que acabe
      while (sys_win_poll_event(g_win, &ev, 0) > 0)
        if (ev.type == WINSRV_EV_RESIZE)
          aui_canvas_resize(&cv, ev.x, ev.y);
      redraw();
    }
    struct pollfd pw = {-1, 0, 0};
    poll(&pw, 1, 20);
  }
}

static void clip_sel(int cut) {
  int ei = sel_entry();
  if (ei < 0)
    return;
  join(g_clip, sizeof(g_clip), g_cwd, g_ent[ei].name);
  g_clip_cut = cut;
  snprintf(g_msg, sizeof(g_msg), cut ? "Ve a otra carpeta y pulsa Pegar para mover «%.80s»"
                                     : "Copiado «%.80s». Pulsa Pegar donde lo quieras",
           g_ent[ei].name);
}

static void paste(void) {
  if (!g_clip[0])
    return;
  const char *base = strrchr(g_clip, '/');
  base = base ? base + 1 : g_clip;
  size_t cl = strlen(g_clip);
  if (!strncmp(g_cwd, g_clip, cl) && (g_cwd[cl] == '/' || !g_cwd[cl])) {
    aui_error("No se puede pegar aquí", "Una carpeta no se puede copiar ni mover dentro de sí misma.");
    return;
  }
  char dst[PATH_MAX_A], name[160];
  snprintf(name, sizeof(name), "%.120s", base);
  join(dst, sizeof(dst), g_cwd, name);
  stat_t st;
  if (g_clip_cut && !strcmp(dst, g_clip)) { // cortar y pegar en el mismo sitio
    g_clip[0] = 0;
    return;
  }
  // Si ya hay algo con ese nombre, se guarda como "nombre (copia).ext".
  const char *dot = strrchr(base, '.');
  int stem = dot && dot != base ? (int)(dot - base) : (int)strlen(base);
  for (int i = 1; stat_path(dst, &st) == 0 && i < 100; i++) {
    if (i == 1)
      snprintf(name, sizeof(name), "%.*s (copia)%s", stem > 100 ? 100 : stem, base, base + stem);
    else
      snprintf(name, sizeof(name), "%.*s (copia %d)%s", stem > 100 ? 100 : stem, base, i, base + stem);
    join(dst, sizeof(dst), g_cwd, name);
  }
  int bad;
  if (g_clip_cut) {
    char *av[] = {"/usr/bin/mv", "--", g_clip, dst, NULL};
    bad = sys_rename(g_clip, dst) != 0 && run_cmd("Moviendo", av, 4) != 0;
  } else {
    char *av[] = {"/usr/bin/cp", "-a", "--", g_clip, dst, NULL};
    bad = run_cmd("Copiando", av, 5) != 0;
  }
  int cut = g_clip_cut;
  reload();
  if (bad) {
    aui_error(cut ? "No se pudo mover" : "No se pudo copiar todo", "Comprueba que hay espacio libre y que tienes permiso en esta carpeta.");
    return;
  }
  if (cut)
    g_clip[0] = 0;
  select_name(name);
  snprintf(g_msg, sizeof(g_msg), cut ? "«%.80s» movido aquí" : "«%.80s» copiado aquí", name);
}

static void delete_sel(void) {
  int ei = sel_entry();
  if (ei < 0)
    return;
  char h[200], full[PATH_MAX_A];
  snprintf(h, sizeof(h), "¿Eliminar «%s»?", g_ent[ei].name);
  if (!aui_confirm_warning(h, g_ent[ei].is_dir ? "Se borra la carpeta con todo lo que hay dentro. Esta acción no se puede deshacer."
                                               : "Esta acción no se puede deshacer.",
                           "Eliminar"))
    return;
  join(full, sizeof(full), g_cwd, g_ent[ei].name);
  if (!strcmp(g_cwd, "/")) {
    aui_error("Es una carpeta del sistema", "AuroraOS la necesita para funcionar, así que desde aquí no se puede borrar.");
    return;
  }
  long r;
  if (g_ent[ei].is_dir) {
    char *av[] = {"/usr/bin/rm", "-rf", "--one-file-system", "--", full, NULL};
    r = run_cmd("Eliminando", av, 5);
  } else {
    r = sys_unlink(full);
  }
  if (r != 0) {
    reload();
    aui_error("No se pudo eliminar", "No tienes permiso o hay algo en uso.");
    return;
  }
  int keep = g_sel;
  reload();
  g_sel = keep < g_nv ? keep : g_nv - 1;
  snprintf(g_msg, sizeof(g_msg), "Elemento eliminado");
}

static void set_sort(int col) {
  if (g_sort == col)
    g_sort_desc = !g_sort_desc;
  else {
    g_sort = col;
    g_sort_desc = 0;
  }
  int ei = sel_entry();
  char keep[128] = "";
  if (ei >= 0)
    snprintf(keep, sizeof(keep), "%s", g_ent[ei].name);
  apply_filter();
  if (keep[0])
    select_name(keep);
}

static void menu_cmd(int cmd) {
  switch (cmd) {
  case MENU_CMD_NEW: new_folder(); break;
  case MENU_CMD_OPEN: open_entry(g_sel); break;
  case MENU_CMD_RENAME: rename_sel(); break;
  case MENU_CMD_DELETE: delete_sel(); break;
  case MENU_CMD_REFRESH: reload(); break;
  case MENU_CMD_COPY: clip_sel(0); break;
  case MENU_CMD_CUT: clip_sel(1); break;
  case MENU_CMD_PASTE: paste(); break;
  }
  g_dirty = 1;
}

// ---- Entrada ----
// Qué hay bajo el puntero: 100.. botones, 110.. comandos, 120 vista lista, 121
// vista iconos, 130 buscador, 130+ x borrar, 200.. lugares, 300.. cabeceras,
// 400.. migas, 0.. elementos.
static int hit_test(int x, int y) {
  if (x < SIDE_W) {
    int sy = 46 - g_side_scroll;
    if (y >= sy && y < sy + NPLACES * 36)
      return 200 + (y - sy) / 36;
    sy += NPLACES * 36 + 46;
    if (y < sy || (y - sy) / DISK_H >= g_ndisks)
      return -1;
    int i = (y - sy) / DISK_H;
    return (g_disks[i].dev[0] && !g_disks[i].unmounted && x >= SIDE_W - 46 && (y - sy) % DISK_H < 30 ? 600 : 500) + i;
  }
  int ty = (TOOL_H - 34) / 2, bx = SIDE_W + 14;
  if (y >= ty && y < ty + 34) {
    for (int i = 0; i < 4; i++)
      if (x >= bx + i * 38 && x < bx + i * 38 + 34)
        return 100 + i;
    int sx0 = WIN_W - 14 - search_w();
    if (x >= sx0 && x < WIN_W - 14) {
      if (g_filter_len && x >= WIN_W - 14 - 30)
        return 131;
      return 130;
    }
    for (int i = 0; i < g_ncrumb; i++)
      if (x >= g_crumb_x[i] && x < g_crumb_x[i] + g_crumb_w[i])
        return 400 + i;
    return -1;
  }
  int cy = TOOL_H + (CMD_H - 32) / 2;
  if (y >= cy && y < cy + 32) {
    for (int i = 0; i < C_N; i++) {
      int cx, w;
      cmd_rect(i, &cx, &w);
      if (x >= cx && x < cx + w)
        return 110 + i;
    }
    int vx = WIN_W - 14 - 76;
    if (x >= vx && x < vx + 76)
      return x < vx + 38 ? 120 : 121;
    return -1;
  }
  if (!g_grid && y >= TOOL_H + CMD_H && y < TOOL_H + CMD_H + HEAD_H) {
    int xs[4] = {col_name_x() + 34, col_date_x(), col_type_x(), col_size_x()};
    int hit = -1;
    for (int i = 0; i < 4; i++)
      if (xs[i] > 0 && x >= xs[i] - 8)
        hit = i;
    return hit >= 0 ? 300 + hit : -1;
  }
  if (y >= list_top() && y < WIN_H - STATUS_H) {
    if (!g_grid) {
      int vi = g_scroll + (y - list_top()) / ROW_H;
      return vi < g_nv ? vi : -1;
    }
    int c = (x - SIDE_W - 10) / ((WIN_W - SIDE_W - 20) / grid_cols()), r = (y - list_top() - 6) / CELL_H;
    if (c < 0 || c >= grid_cols() || r < 0 || r >= grid_rows())
      return -1;
    int vi = g_scroll * grid_cols() + r * grid_cols() + c;
    return vi < g_nv ? vi : -1;
  }
  return -1;
}

static void on_context(int x, int y) {
  int h = hit_test(x, y), in = h >= 0 && h < 100000 && x >= SIDE_W && y >= list_top() && y < WIN_H - STATUS_H;
  if (x < SIDE_W || y < list_top() || y >= WIN_H - STATUS_H)
    return;
  g_menu.n = 0;
  if (in) {
    g_sel = h;
    g_msg[0] = 0;
    aui_menu_add(&g_menu, "sim-document-open", "Abrir", 1, 0);
    aui_menu_add(&g_menu, NULL, "", 0, 0);
    aui_menu_add(&g_menu, "sim-edit-copy", "Copiar", 110 + C_COPY, 0);
    aui_menu_add(&g_menu, "sim-edit-cut", "Mover", 110 + C_CUT, 0);
    aui_menu_add(&g_menu, "sim-document-edit", "Cambiar nombre", 110 + C_REN, 0);
    aui_menu_add(&g_menu, "sim-user-trash", "Eliminar", 110 + C_DEL, 0);
  } else {
    aui_menu_add(&g_menu, "sim-folder-new", "Nueva carpeta", 110 + C_NEW, 0);
    aui_menu_add(&g_menu, "sim-edit-paste", "Pegar", 110 + C_PASTE, !g_clip[0]);
    aui_menu_add(&g_menu, NULL, "", 0, 0);
    aui_menu_add(&g_menu, "sim-view-refresh", "Actualizar", 103, 0);
  }
  aui_menu_open(&g_menu, &cv, x, y);
  g_dirty = 1;
}

static void run_id(int h) {
  switch (h) {
  case 1: open_entry(g_sel); break;
  case 103: reload(); break;
  case 110 + C_NEW: new_folder(); break;
  case 110 + C_COPY: clip_sel(0); break;
  case 110 + C_CUT: clip_sel(1); break;
  case 110 + C_PASTE: paste(); break;
  case 110 + C_REN: rename_sel(); break;
  case 110 + C_DEL: delete_sel(); break;
  }
  g_dirty = 1;
}

static void on_click(int x, int y) {
  if (g_menu.open) {
    int i = aui_menu_hit(&g_menu, x, y);
    g_menu.open = 0;
    g_dirty = 1;
    if (i >= 0)
      run_id(g_menu.item[i].id);
    return;
  }
  int h = hit_test(x, y);
  int was_search = g_search_focus;
  g_search_focus = h == 130;
  if (was_search != g_search_focus)
    g_dirty = 1;
  if (h < 0) {
    if (x >= SIDE_W && y >= list_top() && y < WIN_H - STATUS_H) { // clic en vacío
      g_sel = -1;
      g_msg[0] = 0;
      g_dirty = 1;
    }
    return;
  }
  if (h >= 600 && h < 600 + g_ndisks) {
    disk_t *d = &g_disks[h - 600];
    char res[160], dir[64], lab[40];
    snprintf(dir, sizeof(dir), "%s", d->dir);
    snprintf(lab, sizeof(lab), "%s", d->label);
    if (!strncmp(g_cwd, dir, strlen(dir)))
      go(getenv("HOME") ? getenv("HOME") : "/", 1); // salir de la unidad antes
    if (drive_request("umount", d->dev, res, sizeof(res)) == 0) {
      char m[120];
      snprintf(m, sizeof(m), "Ya puedes desconectar %s.", lab);
      sys_notify("Unidad expulsada", m, NULL, "Archivos");
    } else
      aui_error("No se pudo expulsar la unidad", res[0] == 'e' ? res + 7 : res);
    g_dirty = 1;
  } else if (h >= 500 && h < 500 + g_ndisks && g_disks[h - 500].unmounted) {
    char res[160];
    if (drive_request("mount", g_disks[h - 500].dev, res, sizeof(res)) == 0 && res[2] == ' ')
      go(res + 3, 1);
    else
      aui_error("No se pudo abrir la unidad", res[0] == 'e' ? res + 7 : res);
    g_dirty = 1;
  } else if (h >= 500 && h < 500 + g_ndisks) {
    go(g_disks[h - 500].dir, 1);
  } else if (h >= 200 && h < 200 + NPLACES) {
    if (g_places[h - 200].path[0])
      go(g_places[h - 200].path, 1);
  } else if (h == 100) go_back();
  else if (h == 101) go_forward();
  else if (h == 102) go_up();
  else if (h == 103) reload();
  else if (h >= 110 && h < 110 + C_N) run_id(h);
  else if (h == 120 || h == 121) {
    g_grid = h == 121;
    g_scroll = 0;
    ensure_sel_visible();
  } else if (h == 131) {
    g_filter[0] = 0;
    g_filter_len = 0;
    apply_filter();
  } else if (h >= 300 && h < 304) set_sort(h - 300);
  else if (h >= 400 && h < 400 + g_ncrumb) {
    if (strcmp(g_crumb_path[h - 400], g_cwd))
      go(g_crumb_path[h - 400], 1);
  } else if (h < g_nv) {
    uint64_t t = now_ms();
    if (h == g_last_click_row && t - g_last_click_ms < 450) {
      g_last_click_row = -1;
      open_entry(h);
      return;
    }
    g_last_click_row = h;
    g_last_click_ms = t;
    g_sel = h;
    g_msg[0] = 0;
  }
  g_dirty = 1;
}

static char g_esc[8];
static int g_esc_n;

static void move_sel(int d) {
  if (g_nv == 0)
    return;
  int n = g_sel + d;
  if (g_sel < 0)
    n = 0;
  if (n < 0)
    n = 0;
  if (n >= g_nv)
    n = g_nv - 1;
  g_sel = n;
  ensure_sel_visible();
  g_dirty = 1;
}

static void on_byte(unsigned char c) {
  if (g_esc_n > 0) {
    g_esc[g_esc_n++] = (char)c;
    if (g_esc_n >= 3 && ((c >= 'A' && c <= 'Z') || c == '~')) {
      g_esc[g_esc_n] = 0;
      const char *s = g_esc + 1;
      int cols = g_grid ? grid_cols() : 1;
      int page = g_grid ? grid_rows() * cols : visible_rows();
      if (!strcmp(s, "[A")) move_sel(-cols);
      else if (!strcmp(s, "[B")) move_sel(cols);
      else if (!strcmp(s, "[C")) { if (g_grid) move_sel(1); else go_forward(); }
      else if (!strcmp(s, "[D")) { if (g_grid) move_sel(-1); else go_back(); }
      else if (!strcmp(s, "[5~")) move_sel(-page);
      else if (!strcmp(s, "[6~")) move_sel(page);
      else if (!strcmp(s, "[H")) { g_sel = g_nv ? 0 : -1; ensure_sel_visible(); }
      else if (!strcmp(s, "[F")) { g_sel = g_nv - 1; ensure_sel_visible(); }
      else if (!strcmp(s, "[3~")) delete_sel();
      else if (!strcmp(s, "[12~") || !strcmp(s, "OQ")) rename_sel();
      else if (!strcmp(s, "[15~")) reload();
      g_esc_n = 0;
      g_dirty = 1;
    } else if (g_esc_n >= (int)sizeof(g_esc) - 1 || (g_esc_n == 2 && c != '[' && c != 'O')) {
      g_esc_n = 0;
    }
    return;
  }
  if (c == 0x1B) {
    if (g_search_focus || g_filter_len) {
      g_search_focus = 0;
      g_filter[0] = 0;
      g_filter_len = 0;
      apply_filter();
    }
    if (g_menu.open || g_clip_cut) {
      g_menu.open = 0;
      g_clip_cut = 0;
      g_dirty = 1;
    }
    g_esc[0] = 0x1B;
    g_esc_n = 1;
    return;
  }
  if (c == 0x06) { // Ctrl+F
    g_search_focus = 1;
    g_dirty = 1;
    return;
  }
  if (!g_search_focus && (c == 0x03 || c == 0x18 || c == 0x16)) { // Ctrl+C, X, V
    run_id(110 + (c == 0x03 ? C_COPY : c == 0x18 ? C_CUT : C_PASTE));
    return;
  }
  if (c == 0x0E) { // Ctrl+N
    new_folder();
    return;
  }
  if (g_search_focus) {
    if (c == 0x16) { // Ctrl+V
      char t[256];
      int k = aui_clip_line(t, (int)sizeof(t));
      for (int i = 0; i < k; i++)
        on_byte((unsigned char)t[i]);
    } else if (c == 0x03) {
      if (g_filter_len > 0)
        sys_clip_set(g_filter, g_filter_len);
    } else if (c == '\r' || c == '\n') {
      g_search_focus = 0;
    } else if (c == 0x7F || c == 0x08) {
      while (g_filter_len > 0 && ((unsigned char)g_filter[g_filter_len - 1] & 0xC0) == 0x80)
        g_filter_len--;
      if (g_filter_len > 0)
        g_filter_len--;
      g_filter[g_filter_len] = 0;
      apply_filter();
    } else if (c >= 0x20 && g_filter_len < (int)sizeof(g_filter) - 1) {
      g_filter[g_filter_len++] = (char)c;
      g_filter[g_filter_len] = 0;
      apply_filter();
    }
    g_dirty = 1;
    return;
  }
  if (c == '\r' || c == '\n') {
    open_entry(g_sel);
  } else if (c == 0x7F || c == 0x08) {
    go_up();
  } else if (c >= 0x20 && c < 0x7F && g_nv > 0) {
    // Saltar al primer elemento que empiece por esa letra (tras el actual).
    for (int k = 1; k <= g_nv; k++) {
      int i = (g_sel + k) % g_nv;
      int a = (unsigned char)g_ent[g_vis[i]].name[0], b = c;
      if (a >= 'A' && a <= 'Z')
        a += 32;
      if (b >= 'A' && b <= 'Z')
        b += 32;
      if (a == b) {
        g_sel = i;
        ensure_sel_visible();
        g_dirty = 1;
        break;
      }
    }
  }
}

int main(int argc, char **argv) {
  g_font = font_system_ui();
  if (!g_font)
    return 1;
  if (argc > 1 && !strcmp(argv[1], "--iconos")) { // pruebas: vista de iconos
    g_grid = 1;
    argv++;
    argc--;
  }
  if (!aui_canvas_resize(&cv, 1080, 660))
    return 1;
  const char *home = getenv("HOME");
  if (!home || !home[0])
    home = "/";
  place_add("Inicio", home, "sim-user-home");
  static const char *const sub[][3] = {
      {"Escritorio", "Escritorio", "sim-video-display"},   {"Escritorio", "Desktop", "sim-video-display"},
      {"Documentos", "Documentos", "sim-file"},            {"Documentos", "Documents", "sim-file"},
      {"Descargas", "Descargas", "sim-folder-download"},   {"Descargas", "Downloads", "sim-folder-download"},
      {"Imágenes", "Imágenes", "sim-image-x-generic"},     {"Imágenes", "Imagenes", "sim-image-x-generic"},
      {"Imágenes", "Pictures", "sim-image-x-generic"}};
  for (unsigned i = 0; i < sizeof(sub) / sizeof(sub[0]); i++) {
    char p[PATH_MAX_A];
    stat_t st;
    join(p, sizeof(p), home, sub[i][1]);
    if (stat_path(p, &st) == 0 && strcmp(g_places[g_nplaces - 1].label, sub[i][0]))
      place_add(sub[i][0], p, strcmp(sub[i][2], "sim-file") ? sub[i][2] : "sim-folder");
  }
  place_add("Datos", "/data", "sim-drive-harddisk");
  place_add("Programas", "/usr/bin", "sim-applications-system");
  if (load_dir(argc > 1 ? argv[1] : g_places[0].path) != 0)
    load_dir("/");

  g_win = sys_win_create(130, 70, WIN_W, WIN_H + TITLEBAR_H, "Archivos");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-archivos.bmp");
  sys_win_set_menu(g_win, MENU_CAP(MENU_CMD_NEW) | MENU_CAP(MENU_CMD_OPEN) |
                              MENU_CAP(MENU_CMD_RENAME) | MENU_CAP(MENU_CMD_DELETE) |
                              MENU_CAP(MENU_CMD_REFRESH) | MENU_CAP(MENU_CMD_COPY) |
                              MENU_CAP(MENU_CMD_CUT) | MENU_CAP(MENU_CMD_PASTE));
  g_theme_seen = sys_theme_get();
  P = (g_theme_seen & 1) ? &PAL_LIGHT : &PAL_DARK;
  aui_dlg_accent = P->accent;

  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) {
        sys_win_destroy(g_win);
        _exit(0);
      } else if (ev.type == WINSRV_EV_TTY_INPUT) {
        on_byte((unsigned char)ev.x);
      } else if (ev.type == WINSRV_EV_RESIZE) {
        if (aui_canvas_resize(&cv, ev.x, ev.y)) {
          g_menu.open = 0;
          clamp_scroll();
          ensure_sel_visible();
          redraw();
        }
      } else if (ev.type == WINSRV_EV_MENU) {
        menu_cmd(ev.x);
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF);
        int released = (ev.data >> 8) & 1;
        int motion = (int)((ev.data >> 9) & 1);
        if (g_menu.open && motion) {
          int k = aui_menu_hit(&g_menu, ev.x, ev.y);
          g_dirty |= k != g_menu.hover;
          g_menu.hover = k;
          continue;
        }
        if ((btn == 64 || btn == 65) && ev.x < SIDE_W) {
          g_side_scroll += btn == 64 ? -40 : 40;
          g_dirty = 1;
        } else if (btn == 64 || btn == 65) {
          g_menu.open = 0;
          scroll_by(btn == 64 ? (g_grid ? -1 : -3) : (g_grid ? 1 : 3));
        } else if (btn == 2 && !released && !motion) {
          on_context(ev.x, ev.y);
        } else if (btn == 0 && !released && !motion)
          on_click(ev.x, ev.y);
        if (motion || btn != 0) {
          int h = hit_test(ev.x, ev.y);
          if (h != g_hover) {
            g_hover = h;
            g_dirty = 1;
          }
        }
      } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
        g_dirty = 1;
      }
    }
    reap();
    uint32_t th = sys_theme_get();
    if (th != g_theme_seen) {
      g_theme_seen = th;
      P = (th & 1) ? &PAL_LIGHT : &PAL_DARK;
      aui_dlg_accent = P->accent;
      g_dirty = 1;
    }
    if (g_search_focus)
      g_dirty = 1; // parpadeo del cursor
    if (g_dirty)
      redraw();
    thumb_work();
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, g_dirty ? 0 : g_search_focus ? 120 : 30);
  }
  return 0;
}
