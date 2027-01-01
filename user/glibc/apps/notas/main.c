// user/glibc/apps/notas/main.c
//
// Notas de Aurora OS: un bloc de texto que se guarda solo.
//   - Una nota por fichero: el argumento, o Notas.txt en $HOME (si no se
//     puede escribir allí, en /data y como último recurso en /tmp).
//   - Escritura UTF-8 (tildes y ñ compuestas con user/lib/text_aa.h), ajuste
//     de línea por palabras, cursor con flechas, Inicio/Fin, Re/Av Pág,
//     Supr, Retroceso, Tab, clic para colocar el cursor y rueda para
//     desplazarse.
//   - Guardado automático 1,5 s después del último cambio y al cerrar;
//     Ctrl+S guarda en el momento. Escritura atómica (fichero.tmp + rename).
//   - A la izquierda, las notas de la misma carpeta (la más reciente primero):
//     un clic cambia de nota y guarda la anterior. Ctrl+F busca en el texto.
//   - Letra Inter para notas; monoespaciada para código y configuración.
// Colores sólidos; el amarillo de su icono como color propio; sigue el modo
// claro/oscuro (sys_theme_get).

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib
#define readdir aurora_readdir_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/font_system.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../lib/text_aa.h"
#include "../../../syscall.h"
#include <stdlib.h>
#include <time.h>

#undef puts
#undef printf
#undef readdir
#include <dirent.h>
#include <errno.h>
#include <stdio.h>

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_dialogs.h"
#include "../../../lib/aurora_icons.h"

extern void _exit(int status) __attribute__((noreturn));

static aui_canvas_t cv; // cambia con la ventana
#define WIN_W cv.w
#define WIN_H cv.h
#define SIDE_W (WIN_W >= 700 ? 232 : 0)
#define FOOT_H 32
#define TITLEBAR_H 38 // = AURORA_TITLEBAR_HEIGHT (kernel/gfx/theme.h)
#define BAR_H 56
#define MARGIN_X 26
#define MARGIN_Y 16
#define TX0 (SIDE_W + MARGIN_X)
#define TEXT_MAX (256 * 1024)
#define MAX_VLINES 16384
#define SAVE_DELAY_MS 1500

typedef struct {
  uint32_t bg, bar, line, text, dim, accent, caret, sel;
} palette_t;

static const palette_t PAL_DARK = {0xFF171C2C, 0xFF1E2335, 0xFF2C344A,
                                   0xFFFFFFFF, 0xFFA9B1CC, 0xFFFFC82E,
                                   0xFFFFC82E, 0xFF7D5D06};
static const palette_t PAL_LIGHT = {0xFFF5F7FF, 0xFFFFFFFF, 0xFFDADFF0,
                                    0xFF151B33, 0xFF596382, 0xFFC99400,
                                    0xFFB58500, 0xFFFFE070};
static const palette_t *P = &PAL_DARK;

#define g_px cv.px
static const font_aa_t *g_font; // editor: Inter o monoespaciada (code_file)
static const font_aa_t *g_ui;   // barra y avisos: Inter, como el resto de apps
static int g_win = -1;
static int g_dirty = 1;
static uint32_t g_theme_seen;
static int g_line_h;

// ---- Documento ----
static char g_text[TEXT_MAX + 1];
static int g_len;
static int g_cur;          // cursor (offset en bytes, siempre al inicio de un carácter)
static int g_anchor = -1;  // otro extremo de la selección, o -1 si no hay
static int g_dragging;
static int g_goal_x = -1; // posición (px) deseada al subir/bajar
static int g_scroll;        // primera línea visual mostrada
static char g_path[256];
static int g_modified;
static uint64_t g_changed_ms;
static char g_status[96];
static uint64_t g_status_ms;
static uint64_t g_blink_ms;
static int g_caret_on = 1;

// Líneas visuales (ajuste de línea): [start, end) en bytes; `hard` = acaba en
// '\n' o en el final del texto (el cursor puede quedarse en `end`).
static int g_vl_start[MAX_VLINES], g_vl_end[MAX_VLINES];
static uint8_t g_vl_hard[MAX_VLINES];
static int g_nvl;

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int text_rows(void) {
  int n = (WIN_H - BAR_H - FOOT_H - 2 * MARGIN_Y) / g_line_h;
  return n < 1 ? 1 : n;
}

// Avance de un carácter en 1/64 px (el tabulador cuenta como 4 espacios).
static int cp_adv(int *i) {
  const char *p = g_text + *i;
  uint32_t cp = ui_utf8_next(&p);
  *i = (int)(p - g_text);
  return cp == '\t' ? 4 * ui_adv64(g_font, ' ') : ui_adv64(g_font, cp);
}
// Anchura en px de [a, b).
static int span_w(int a, int b) {
  int t = 0;
  for (int i = a; i < b;)
    t += cp_adv(&i);
  return (t + 32) >> 6;
}

// Offset del hueco entre caracteres más cercano a `x` px a partir de `a`.
static int x_to_off(int a, int b, int x) {
  int i = a, t = 0;
  while (i < b) {
    int k = i, w = cp_adv(&k);
    if (t + w / 2 > x * 64)
      break;
    t += w;
    i = k;
  }
  return i > b ? b : i;
}

static void layout(void) {
  int maxw = (WIN_W - TX0 - MARGIN_X) * 64;
  if (maxw < 40 * 64)
    maxw = 40 * 64;
  g_nvl = 0;
  int i = 0;
  for (;;) {
    int ls = i; // inicio de la línea lógica
    int le = ls;
    while (le < g_len && g_text[le] != '\n')
      le++;
    // Partir [ls, le) en trozos de como mucho `maxw`, cortando
    // tras el último espacio si lo hay.
    int s = ls;
    do {
      int e = s, n = 0, last_space = -1;
      while (e < le) {
        int k = e, a = cp_adv(&k);
        if (g_text[e] == ' ')
          last_space = k; // un espacio al final puede salirse: no se ve
        else if (n + a > maxw && e > s)
          break;
        n += a;
        e = k;
      }
      int hard = e >= le;
      if (!hard && last_space > s)
        e = last_space;
      if (g_nvl < MAX_VLINES) {
        g_vl_start[g_nvl] = s;
        g_vl_end[g_nvl] = e > le ? le : e;
        g_vl_hard[g_nvl] = (uint8_t)hard;
        g_nvl++;
      }
      s = e;
    } while (s < le);
    if (le >= g_len)
      break;
    i = le + 1; // saltar el '\n'
  }
}

// Línea visual del cursor.
static int cur_vline(void) {
  for (int v = 0; v < g_nvl; v++) {
    if (g_cur < g_vl_start[v])
      continue;
    if (g_cur < g_vl_end[v] || (g_cur == g_vl_end[v] && g_vl_hard[v]))
      return v;
  }
  return g_nvl - 1;
}

static void ensure_visible(void) {
  int v = cur_vline(), rows = text_rows();
  if (v < g_scroll)
    g_scroll = v;
  if (v >= g_scroll + rows)
    g_scroll = v - rows + 1;
  if (g_scroll < 0)
    g_scroll = 0;
}

static void set_status(const char *s) {
  snprintf(g_status, sizeof(g_status), "%s", s);
  g_status_ms = now_ms();
  g_dirty = 1;
}

// ---- Fichero ----
// open() de lib/file.h no acepta modo: crear con openat directamente.
static int xcreate(const char *path, int mode) {
  return (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                      (uint64_t)(O_WRONLY | O_CREAT | O_TRUNC), (uint64_t)mode, 0);
}
static int try_dir(const char *dir) {
  if (!dir || !dir[0])
    return 0;
  char probe[256];
  snprintf(probe, sizeof(probe), "%s/.notas-probe", dir);
  int fd = xcreate(probe, 0600);
  if (fd < 0)
    return 0;
  close(fd);
  sys_unlink(probe);
  snprintf(g_path, sizeof(g_path), "%s/Notas.txt", dir);
  return 1;
}

static void choose_path(int argc, char **argv) {
  if (argc > 1 && argv[1][0]) {
    snprintf(g_path, sizeof(g_path), "%s", argv[1]);
    return;
  }
  if (!try_dir(getenv("HOME")) && !try_dir("/data") && !try_dir("/tmp"))
    snprintf(g_path, sizeof(g_path), "/tmp/Notas.txt");
}

// Código, guiones y configuración: letra monoespaciada.
static void pick_font(void) {
  static const char *const ext[] = {".c", ".h", ".sh", ".py", ".js", ".json", ".conf", ".cfg", ".ini", ".log",
                                    ".xml", ".css", ".cpp", ".rs", ".go", ".mk", ".yml", ".yaml", ".toml",
                                    ".desktop", ".s", ".html"};
  const char *b = strrchr(g_path, '/'), *e = strrchr(b ? b : g_path, '.');
  int code = !strncmp(g_path, "/etc/", 5) || (b && !strcmp(b, "/Makefile"));
  for (unsigned i = 0; e && i < sizeof(ext) / sizeof(ext[0]); i++)
    code |= !strcmp(e, ext[i]);
  g_font = code ? font_system_mono() : font_system_ui();
  g_line_h = g_font->height + (code ? 6 : 8);
}

static void load(void) {
  pick_font();
  int fd = open(g_path, O_RDONLY);
  g_len = 0;
  if (fd >= 0) {
    for (;;) {
      ssize_t n = read(fd, g_text + g_len, TEXT_MAX - g_len);
      if (n <= 0)
        break;
      g_len += (int)n;
    }
    close(fd);
  }
  g_text[g_len] = 0;
  g_cur = g_len;
  g_modified = 0;
}

static int g_save_err_shown; // un solo diálogo por racha de fallos (el autoguardado reintenta)

static void save_failed(const char *heading, const char *body) {
  g_changed_ms = now_ms(); // reintentar tras la espera normal, no en bucle
  if (g_save_err_shown)
    return;
  g_save_err_shown = 1;
  aui_error(heading, body);
}

static int save(void) {
  char tmp[272];
  snprintf(tmp, sizeof(tmp), "%s.tmp", g_path);
  int fd = xcreate(tmp, 0644);
  if (fd < 0) {
    set_status("No se puede guardar");
    save_failed("No se puede guardar la nota", "No se pudo crear el fichero. Comprueba que hay espacio libre y que la carpeta admite escritura.");
    return -1;
  }
  int off = 0;
  while (off < g_len) {
    ssize_t n = write(fd, g_text + off, g_len - off);
    if (n <= 0)
      break;
    off += (int)n;
  }
  syscall(74 /* fsync */, (uint64_t)fd, 0, 0, 0, 0);
  close(fd);
  if (off != g_len || sys_rename(tmp, g_path) != 0) {
    sys_unlink(tmp);
    set_status("Error al guardar");
    save_failed("No se pudo guardar la nota", "La escritura se interrumpió antes de terminar; tu texto sigue en la ventana. Inténtalo de nuevo.");
    return -1;
  }
  g_modified = 0;
  g_save_err_shown = 0;
  set_status("Guardado");
  return 0;
}

// ---- Edición ----
static void changed(void) {
  g_modified = 1;
  g_changed_ms = now_ms();
  g_goal_x = -1;
  layout();
  ensure_visible();
  g_caret_on = 1;
  g_blink_ms = now_ms();
  g_dirty = 1;
}

static void insert_bytes(const char *s, int n) {
  if (g_len + n > TEXT_MAX) {
    set_status("La nota es demasiado larga");
    return;
  }
  memmove(g_text + g_cur + n, g_text + g_cur, g_len - g_cur + 1);
  memcpy(g_text + g_cur, s, n);
  g_len += n;
  g_cur += n;
  changed();
}

static int prev_char(int off) {
  if (off <= 0)
    return 0;
  off--;
  while (off > 0 && ((unsigned char)g_text[off] & 0xC0) == 0x80)
    off--;
  return off;
}

static void delete_range(int a, int b) {
  if (a >= b)
    return;
  memmove(g_text + a, g_text + b, g_len - b + 1);
  g_len -= b - a;
  g_cur = a;
  changed();
}

// ---- Selección, portapapeles y deshacer ----
static int has_sel(void) { return g_anchor >= 0 && g_anchor != g_cur; }
static int sel_a(void) { return g_anchor < g_cur ? g_anchor : g_cur; }
static int sel_b(void) { return g_anchor < g_cur ? g_cur : g_anchor; }

#define UNDO_MAX 32
static char *g_undo[UNDO_MAX];
static int g_undo_len[UNDO_MAX], g_undo_cur[UNDO_MAX];
static int g_undo_n;
static uint64_t g_undo_ms;
static int g_undo_kind; // 1 escribir, 2 borrar: rachas del mismo tipo = un paso

// Guarda el estado antes de un cambio. Las rachas de tecleo (o de borrado)
// seguidas cuentan como un solo paso, como en cualquier editor.
static void undo_push(int kind) {
  uint64_t t = now_ms();
  if (kind && kind == g_undo_kind && t - g_undo_ms < 1200) {
    g_undo_ms = t;
    return;
  }
  g_undo_kind = kind;
  g_undo_ms = t;
  char *copy = malloc(g_len + 1);
  if (!copy)
    return;
  memcpy(copy, g_text, g_len);
  if (g_undo_n == UNDO_MAX) {
    free(g_undo[0]);
    memmove(g_undo, g_undo + 1, sizeof(g_undo[0]) * (UNDO_MAX - 1));
    memmove(g_undo_len, g_undo_len + 1, sizeof(int) * (UNDO_MAX - 1));
    memmove(g_undo_cur, g_undo_cur + 1, sizeof(int) * (UNDO_MAX - 1));
    g_undo_n--;
  }
  g_undo[g_undo_n] = copy;
  g_undo_len[g_undo_n] = g_len;
  g_undo_cur[g_undo_n] = g_cur;
  g_undo_n++;
}

static void undo(void) {
  if (g_undo_n == 0) {
    set_status("Nada que deshacer");
    return;
  }
  g_undo_n--;
  memcpy(g_text, g_undo[g_undo_n], g_undo_len[g_undo_n]);
  g_len = g_undo_len[g_undo_n];
  g_text[g_len] = 0;
  g_cur = g_undo_cur[g_undo_n] > g_len ? g_len : g_undo_cur[g_undo_n];
  free(g_undo[g_undo_n]);
  g_anchor = -1;
  g_undo_kind = 0;
  changed();
}

// Borra la selección (si la hay). Devuelve 1 si borró algo.
static int delete_sel(void) {
  if (!has_sel()) {
    g_anchor = -1;
    return 0;
  }
  int a = sel_a(), b = sel_b();
  g_anchor = -1;
  delete_range(a, b);
  return 1;
}

static void copy_sel(void) {
  if (has_sel())
    sys_clip_set(g_text + sel_a(), sel_b() - sel_a());
}

static void cut_sel(void) {
  if (!has_sel())
    return;
  copy_sel();
  undo_push(0);
  delete_sel();
}

static void paste(void) {
  int n = sys_clip_get(NULL, 0);
  if (n <= 0)
    return;
  char *buf = malloc(n);
  if (!buf)
    return;
  int m = sys_clip_get(buf, n);
  if (m < n)
    n = m < 0 ? 0 : m; // cambió entre las dos llamadas
  undo_push(0);
  delete_sel();
  // Sin '\r' (texto pegado desde Windows/Wine).
  int k = 0;
  for (int i = 0; i < n; i++)
    if (buf[i] != '\r')
      buf[k++] = buf[i];
  insert_bytes(buf, k);
  free(buf);
}

static void select_all(void) {
  g_anchor = 0;
  g_cur = g_len;
  g_dirty = 1;
}

// ---- Nuevo / Abrir / Guardar como ----
static void doc_dir(char *out, size_t cap) {
  snprintf(out, cap, "%s", g_path);
  char *sl = strrchr(out, '/');
  if (sl && sl != out)
    *sl = 0;
  else if (sl)
    out[1] = 0;
  else
    snprintf(out, cap, "/");
}

static void flush_current(void) {
  if (g_modified)
    save();
}

static void list_notes(void);
static void new_doc(void) {
  flush_current();
  char dir[256], p[320];
  doc_dir(dir, sizeof(dir));
  for (int i = 1; i < 1000; i++) {
    if (i == 1)
      snprintf(p, sizeof(p), "%s/Sin título.txt", dir);
    else
      snprintf(p, sizeof(p), "%s/Sin título %d.txt", dir, i);
    int fd = open(p, O_RDONLY);
    if (fd < 0)
      break;
    close(fd);
  }
  snprintf(g_path, sizeof(g_path), "%s", p);
  g_len = 0;
  g_text[0] = 0;
  g_cur = 0;
  g_anchor = -1;
  g_scroll = 0;
  g_modified = 0;
  for (; g_undo_n > 0;)
    free(g_undo[--g_undo_n]);
  pick_font();
  layout();
  g_dirty = 1;
  save(); // aparece ya en la lista
  list_notes();
  set_status("Nota nueva");
}

// ---- Lista de notas de la carpeta ----
#define NOTES_MAX 128
#define NOTE_H 58
static struct { char file[128], title[80]; long mtime; } g_notes[NOTES_MAX];
static int g_nnotes, g_nscroll;

static int cmp_note(const void *a, const void *b) {
  long x = *(const long *)((const char *)a + __builtin_offsetof(__typeof__(g_notes[0]), mtime));
  long y = *(const long *)((const char *)b + __builtin_offsetof(__typeof__(g_notes[0]), mtime));
  return x < y ? 1 : x > y ? -1 : 0;
}

static void list_notes(void) {
  char dir[256];
  doc_dir(dir, sizeof(dir));
  g_nnotes = 0;
  DIR *d = opendir(dir);
  struct dirent *e;
  while (d && (e = readdir(d)) && g_nnotes < NOTES_MAX) {
    size_t l = strlen(e->d_name);
    if (e->d_name[0] == '.' || l < 4 || l > 120 ||
        (strcmp(e->d_name + l - 4, ".txt") && strcmp(e->d_name + l - 3, ".md")))
      continue;
    char p[400], buf[240];
    snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
    long st[18] = {0}; // struct stat de x86-64: st_mtime en el byte 88
    if (syscall(4 /* stat */, (uint64_t)p, (uint64_t)st, 0, 0, 0) != 0)
      continue;
    int fd = open(p, O_RDONLY), n = 0;
    if (fd < 0)
      continue;
    n = (int)read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    char *t = buf;
    while (*t == '\n' || *t == '\r' || *t == ' ' || *t == '#' || *t == '\t')
      t++;
    t[strcspn(t, "\r\n")] = 0;
    for (char *c = t; *c; c++)
      if (*c == '\t')
        *c = ' ';
    snprintf(g_notes[g_nnotes].file, sizeof(g_notes[0].file), "%s", e->d_name);
    snprintf(g_notes[g_nnotes].title, sizeof(g_notes[0].title), "%.76s", *t ? t : "Nota vacía");
    // Sin partir la última letra UTF-8.
    char *z = g_notes[g_nnotes].title;
    size_t zl = strlen(z);
    while (zl && ((unsigned char)z[zl - 1] & 0xC0) == 0x80)
      zl--;
    if (zl && (unsigned char)z[zl - 1] >= 0xC0 && zl - 1 + (size_t)ui_utf8_len((unsigned char)z[zl - 1]) > strlen(z))
      z[zl - 1] = 0;
    g_notes[g_nnotes++].mtime = st[11];
  }
  if (d)
    closedir(d);
  qsort(g_notes, (size_t)g_nnotes, sizeof(g_notes[0]), cmp_note);
}

static void open_path(const char *p) {
  char tmp[512];
  snprintf(tmp, sizeof(tmp), "%s", p);
  flush_current();
  snprintf(g_path, sizeof(g_path), "%s", tmp);
  load();
  for (; g_undo_n > 0;)
    free(g_undo[--g_undo_n]);
  g_scroll = 0;
  g_anchor = -1;
  g_cur = 0;
  layout();
  list_notes();
  g_dirty = 1;
}

static void open_doc(void) {
  flush_current();
  char dir[256], out[512];
  doc_dir(dir, sizeof(dir));
  aui_dlg_accent = P->accent;
  if (!aui_file_dialog(0, "Abrir nota", dir, "", out, sizeof(out))) {
    g_dirty = 1;
    return;
  }
  open_path(out);
}

// Pregunta y borra la nota abierta; pasa a la siguiente de la lista.
static void delete_doc(void) {
  const char *b = strrchr(g_path, '/');
  char q[300];
  snprintf(q, sizeof(q), "¿Borrar “%s”?", b ? b + 1 : g_path);
  if (!aui_confirm_warning(q, "La nota se borra del disco y no se puede recuperar.", "Borrar")) {
    g_dirty = 1;
    return;
  }
  char dir[256];
  doc_dir(dir, sizeof(dir));
  sys_unlink(g_path);
  g_modified = 0;
  list_notes();
  if (g_nnotes) {
    char p[320];
    snprintf(p, sizeof(p), "%s/%s", dir, g_notes[0].file);
    open_path(p);
  } else {
    snprintf(g_path, sizeof(g_path), "%s/Notas.txt", dir);
    open_path(g_path);
  }
  set_status("Nota borrada");
}

static void save_as(void) {
  char dir[256], out[512];
  doc_dir(dir, sizeof(dir));
  const char *base = strrchr(g_path, '/');
  base = base ? base + 1 : g_path;
  aui_dlg_accent = P->accent;
  if (!aui_file_dialog(1, "Guardar como", dir, base, out, sizeof(out))) {
    g_dirty = 1;
    return;
  }
  snprintf(g_path, sizeof(g_path), "%s", out);
  g_save_err_shown = 0;
  pick_font();
  layout();
  save();
  list_notes();
  g_dirty = 1;
}

// ---- Buscar en la nota ----
static int g_find, g_find_n;
static char g_find_s[64];
static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int find_at(int i) {
  if (i + g_find_n > g_len)
    return 0;
  for (int k = 0; k < g_find_n; k++)
    if (lc((unsigned char)g_text[i + k]) != lc((unsigned char)g_find_s[k]))
      return 0;
  return g_find_n > 0;
}
static int find_count(void) {
  int n = 0;
  for (int i = 0; g_find_n && i < g_len; i++)
    n += find_at(i);
  return n;
}
// Selecciona la siguiente aparición desde `from` (da la vuelta al final).
static void find_next(int from) {
  for (int k = 0; g_find_n && k < g_len; k++) {
    int i = (from + k) % g_len;
    if (find_at(i)) {
      g_anchor = i;
      g_cur = i + g_find_n;
      ensure_visible();
      break;
    }
  }
  g_dirty = 1;
}
static void find_close(void) {
  g_find = 0;
  g_dirty = 1;
}

static void menu_cmd(int cmd) {
  switch (cmd) {
  case MENU_CMD_UNDO: undo(); break;
  case MENU_CMD_CUT: cut_sel(); break;
  case MENU_CMD_COPY: copy_sel(); break;
  case MENU_CMD_PASTE: paste(); break;
  case MENU_CMD_SELALL: select_all(); break;
  case MENU_CMD_SAVE: save(); break;
  case MENU_CMD_NEW: new_doc(); break;
  case MENU_CMD_OPEN: open_doc(); break;
  case MENU_CMD_SAVEAS: save_as(); break;
  }
}

static void move_to(int off, int keep_goal) {
  g_anchor = -1;
  g_cur = off < 0 ? 0 : off > g_len ? g_len : off;
  if (!keep_goal)
    g_goal_x = -1;
  ensure_visible();
  g_caret_on = 1;
  g_blink_ms = now_ms();
  g_dirty = 1;
}

static void move_vert(int dv) {
  int v = cur_vline();
  if (g_goal_x < 0)
    g_goal_x = span_w(g_vl_start[v], g_cur);
  int nv = v + dv;
  if (nv < 0) {
    move_to(0, 1);
    return;
  }
  if (nv >= g_nvl) {
    move_to(g_len, 1);
    return;
  }
  int off = x_to_off(g_vl_start[nv], g_vl_end[nv], g_goal_x);
  // En una línea partida, el final pertenece a la siguiente: quedarse antes.
  if (off == g_vl_end[nv] && !g_vl_hard[nv] && off > g_vl_start[nv])
    off = prev_char(off);
  move_to(off, 1);
}

// Entrada del teclado ya traducida (bytes; flechas como ESC [ x).
static char g_esc[8];
static int g_esc_n;
static char g_u8[4];
static int g_u8_n, g_u8_want;

static void on_escape_seq(const char *seq) {
  int v = cur_vline();
  if (!strcmp(seq, "[A"))
    move_vert(-1);
  else if (!strcmp(seq, "[B"))
    move_vert(1);
  else if (!strcmp(seq, "[C"))
    move_to(g_cur < g_len ? g_cur + ui_utf8_len((unsigned char)g_text[g_cur]) : g_len, 0);
  else if (!strcmp(seq, "[D"))
    move_to(prev_char(g_cur), 0);
  else if (!strcmp(seq, "[H") || !strcmp(seq, "[1~") || !strcmp(seq, "OH"))
    move_to(g_vl_start[v], 0);
  else if (!strcmp(seq, "[F") || !strcmp(seq, "[4~") || !strcmp(seq, "OF")) {
    int e = g_vl_end[v];
    if (!g_vl_hard[v] && e > g_vl_start[v])
      e = prev_char(e);
    move_to(e, 0);
  } else if (!strcmp(seq, "[5~"))
    move_vert(-text_rows());
  else if (!strcmp(seq, "[6~"))
    move_vert(text_rows());
  else if (!strcmp(seq, "[3~")) {
    undo_push(2);
    if (!delete_sel() && g_cur < g_len)
      delete_range(g_cur, g_cur + ui_utf8_len((unsigned char)g_text[g_cur]));
  }
}

static void on_byte(unsigned char c) {
  if (g_find && g_esc_n == 0 && c != 0x1B) {
    if (c == '\r' || c == '\n') {
      find_next(has_sel() ? sel_a() + 1 : g_cur);
    } else if (c == 0x7F || c == 0x08) {
      while (g_find_n > 0 && ((unsigned char)g_find_s[--g_find_n] & 0xC0) == 0x80)
        ;
      g_find_s[g_find_n] = 0;
    } else if (c == 0x06) {
      find_close();
    } else if (c >= 0x20 && g_find_n < (int)sizeof(g_find_s) - 1) {
      g_find_s[g_find_n++] = (char)c;
      g_find_s[g_find_n] = 0;
      if ((c & 0xC0) == 0x80 || c < 0x80)
        find_next(has_sel() ? sel_a() : 0);
    }
    g_dirty = 1;
    return;
  }
  if (g_esc_n > 0) {
    g_esc[g_esc_n++] = (char)c;
    // Fin de secuencia: una letra o '~' tras ESC [ / ESC O.
    if (g_esc_n >= 3 && ((c >= 'A' && c <= 'Z') || c == '~' || c >= 'a')) {
      g_esc[g_esc_n] = 0;
      on_escape_seq(g_esc + 1);
      g_esc_n = 0;
    } else if (g_esc_n == 2 && c != '[' && c != 'O') {
      g_esc_n = 0; // ESC suelto + tecla: se ignora el ESC
      on_byte(c);
    } else if (g_esc_n >= (int)sizeof(g_esc) - 1) {
      g_esc_n = 0;
    }
    return;
  }
  if (g_u8_want) {
    if ((c & 0xC0) != 0x80) {
      g_u8_want = 0; // secuencia rota: descartarla
    } else {
      g_u8[g_u8_n++] = (char)c;
      if (g_u8_n == g_u8_want) {
        insert_bytes(g_u8, g_u8_n);
        g_u8_want = 0;
      }
      return;
    }
  }
  if (c == 0x1B) {
    g_esc[0] = 0x1B;
    g_esc_n = 1;
  } else if (c == '\r' || c == '\n') {
    undo_push(0);
    delete_sel();
    insert_bytes("\n", 1);
  } else if (c == '\t') {
    undo_push(1);
    delete_sel();
    insert_bytes("    ", 4);
  } else if (c == 0x7F || c == 0x08) {
    undo_push(2);
    if (!delete_sel() && g_cur > 0)
      delete_range(prev_char(g_cur), g_cur);
  } else if (c == 0x13) { // Ctrl+S
    save();
  } else if (c == 0x06) { // Ctrl+F
    g_find = 1;
    g_dirty = 1;
  } else if (c == 0x0E) { // Ctrl+N
    new_doc();
  } else if (c == 0x0F) { // Ctrl+O
    open_doc();
  } else if (c == 0x1A) { // Ctrl+Z
    undo();
  } else if (c == 0x18) { // Ctrl+X
    cut_sel();
  } else if (c == 0x03) { // Ctrl+C
    copy_sel();
  } else if (c == 0x16) { // Ctrl+V
    paste();
  } else if (c == 0x01) { // Ctrl+A
    select_all();
  } else if (c >= 0x20 && c < 0x7F) {
    char s = (char)c;
    undo_push(1);
    delete_sel();
    insert_bytes(&s, 1);
  } else if (c >= 0xC0) {
    undo_push(1);
    delete_sel();
    g_u8[0] = (char)c;
    g_u8_n = 1;
    g_u8_want = ui_utf8_len(c);
    if (g_u8_want <= 1)
      g_u8_want = 0;
  }
}

static int off_at(int x, int y) {
  int v = g_scroll + (y - BAR_H - MARGIN_Y) / g_line_h;
  if (v >= g_nvl)
    v = g_nvl - 1;
  if (v < 0)
    v = 0;
  int off = x_to_off(g_vl_start[v], g_vl_end[v], x - TX0 < 0 ? 0 : x - TX0);
  if (off == g_vl_end[v] && !g_vl_hard[v] && off > g_vl_start[v])
    off = prev_char(off);
  return off;
}

static int tb_hit(int x, int y);
static int g_tb_down = -1, g_tb_hover = -1, g_note_hover = -1;
static int note_at(int x, int y) {
  int i = g_nscroll + (y - BAR_H - 8) / NOTE_H;
  return x < SIDE_W && y >= BAR_H + 8 && y < WIN_H && i < g_nnotes ? i : -1;
}
static void click_at(int x, int y) {
  if (y < BAR_H) {
    g_tb_down = tb_hit(x, y);
    g_dirty = 1;
    return;
  }
  if (x < SIDE_W) {
    int i = note_at(x, y);
    if (i >= 0) {
      char dir[256], p[400];
      doc_dir(dir, sizeof(dir));
      snprintf(p, sizeof(p), "%s/%s", dir, g_notes[i].file);
      open_path(p);
    }
    return;
  }
  if (y >= WIN_H - FOOT_H)
    return;
  move_to(off_at(x, y), 0);
  g_anchor = g_cur; // arrastrar desde aquí selecciona
  g_dragging = 1;
}

static void drag_to(int x, int y) {
  if (!g_dragging)
    return;
  int off = off_at(x, y);
  if (off != g_cur) {
    g_cur = off;
    ensure_visible();
    g_dirty = 1;
  }
}

// ---- Dibujo ----
static void fill(int x, int y, int w, int h, uint32_t c) { aui_fill(&cv, x, y, w, h, c); }

// ---- Barra de herramientas ----
enum { TB_NEW, TB_OPEN, TB_SAVE, TB_SAVEAS, TB_UNDO, TB_DEL, TB_FIND, TB_COUNT };
static const char *const k_tb_label[TB_COUNT] = {"Nueva", "Abrir", "Guardar", "Guardar como", "", "", ""};
static const char *const k_tb_tip[TB_COUNT] = {"Nota nueva (Ctrl+N)", "Abrir otro archivo (Ctrl+O)",
                                               "Guardar ahora (Ctrl+S)", "Guardar con otro nombre",
                                               "Deshacer (Ctrl+Z)", "Borrar esta nota", "Buscar (Ctrl+F)"};
static const char *const k_tb_icon[TB_COUNT] = {"sim-document-new", "sim-document-open", "sim-document-save",
                                                "sim-document-save-as", "sim-edit-undo", "sim-user-trash",
                                                "sim-edit-find"};
static int g_tb_x[TB_COUNT], g_tb_w[TB_COUNT];
#define TB_H 34
#define FIND_W 250

static void tb_layout(void) {
  // Con sitio, icono y texto; si no, solo iconos.
  int full = 0;
  for (int i = 0; i < TB_COUNT; i++)
    full += k_tb_label[i][0] ? 46 + ui_text_width(g_ui, k_tb_label[i]) : 42;
  int text = full + 40 < WIN_W - (g_find ? FIND_W : 0), x = 12;
  for (int i = 0; i < TB_COUNT; i++) {
    g_tb_w[i] = text && k_tb_label[i][0] ? 42 + ui_text_width(g_ui, k_tb_label[i]) : 38;
    g_tb_x[i] = x;
    x += g_tb_w[i] + 4;
  }
  g_tb_x[TB_FIND] = WIN_W - 12 - g_tb_w[TB_FIND];
  if (g_find)
    g_tb_x[TB_FIND] = WIN_W - 12 - FIND_W;
}

static int tb_hit(int x, int y) {
  if (y < (BAR_H - TB_H) / 2 || y >= (BAR_H + TB_H) / 2)
    return -1;
  if (g_find && x >= WIN_W - 44)
    return TB_FIND; // la equis del buscador
  for (int i = 0; i < TB_COUNT; i++)
    if (x >= g_tb_x[i] && x < g_tb_x[i] + g_tb_w[i] && !(g_find && i == TB_FIND))
      return i;
  return -1;
}

static void tb_run(int i) {
  if (i == TB_NEW) new_doc();
  else if (i == TB_OPEN) open_doc();
  else if (i == TB_SAVE) save();
  else if (i == TB_SAVEAS) save_as();
  else if (i == TB_UNDO) undo();
  else if (i == TB_DEL) delete_doc();
  else if (i == TB_FIND) {
    g_find = !g_find;
    g_dirty = 1;
  }
}

static void tb_draw(void) {
  tb_layout();
  int by = (BAR_H - TB_H) / 2;
  for (int i = 0; i < TB_COUNT; i++) {
    if (g_find && i == TB_FIND)
      continue;
    int on = i == g_tb_down, hv = i == g_tb_hover, off = i == TB_UNDO && !g_undo_n;
    if ((on || hv) && !off)
      aui_fill_round(&cv, g_tb_x[i], by, g_tb_w[i], TB_H, 9, on ? P->sel : P->line);
    aic_draw(&cv, k_tb_icon[i], g_tb_x[i] + 11, by + 9, 16,
             off ? aui_mix(P->bar, P->dim, 110) : i == TB_NEW ? P->accent : P->text);
    if (g_tb_w[i] > 38)
      aui_text_box(&cv, g_tb_x[i] + 34, by, g_tb_w[i] - 38, TB_H, k_tb_label[i], P->text, g_ui, 0);
  }
  if (g_find) {
    int x = WIN_W - 12 - FIND_W;
    aui_fill_round(&cv, x, by, FIND_W, TB_H, 9, P->accent);
    aui_fill_round(&cv, x + 1, by + 1, FIND_W - 2, TB_H - 2, 8, P->bg);
    aic_draw(&cv, "sim-edit-find", x + 10, by + 9, 16, P->dim);
    char n[24] = "";
    if (g_find_n) {
      int c = find_count();
      snprintf(n, sizeof(n), c ? "%d" : "Nada", c);
    }
    aui_text_box(&cv, x + FIND_W - 90, by, 54, TB_H, n, P->dim, font_system_ui_small(), 1);
    aui_text_box(&cv, x + 34, by, FIND_W - 130, TB_H, g_find_n ? g_find_s : "Buscar en la nota",
                 g_find_n ? P->text : P->dim, g_ui, 0);
    if (g_caret_on) {
      int w = g_find_n ? ui_text_width(g_ui, g_find_s) : 0;
      fill(x + 35 + (w > FIND_W - 130 ? FIND_W - 130 : w), by + 8, 1, TB_H - 16, P->text);
    }
    aic_draw(&cv, "sim-window-close", x + FIND_W - 26, by + 10, 14, P->dim);
  }
}

static void draw_side(void) {
  if (!SIDE_W)
    return;
  fill(0, BAR_H, SIDE_W, WIN_H - BAR_H, P->bar);
  fill(SIDE_W - 1, BAR_H, 1, WIN_H - BAR_H, P->line);
  const char *cur = strrchr(g_path, '/');
  cur = cur ? cur + 1 : g_path;
  int vis = (WIN_H - BAR_H - 12) / NOTE_H;
  if (g_nscroll > g_nnotes - vis)
    g_nscroll = g_nnotes - vis;
  if (g_nscroll < 0)
    g_nscroll = 0;
  for (int i = 0; i < vis && g_nscroll + i < g_nnotes; i++) {
    int k = g_nscroll + i, y = BAR_H + 8 + i * NOTE_H, on = !strcmp(g_notes[k].file, cur);
    if (on || g_note_hover == k)
      aui_fill_round(&cv, 8, y, SIDE_W - 18, NOTE_H - 4, 10, on ? P->sel : aui_mix(P->bar, P->line, 130));
    char f[128];
    snprintf(f, sizeof(f), "%s", g_notes[k].file);
    char *dot = strrchr(f, '.');
    if (dot)
      *dot = 0;
    aui_text_box(&cv, 20, y + 6, SIDE_W - 42, 22, g_notes[k].title, P->text, on ? font_system_ui_bold() : g_ui, 0);
    aui_text_box(&cv, 20, y + 29, SIDE_W - 42, 16, f, P->dim, font_system_ui_small(), 0);
  }
  if (!g_nnotes)
    aui_text_box(&cv, 20, BAR_H + 14, SIDE_W - 40, 24, "Aquí verás tus notas", P->dim, g_ui, 0);
  aui_scrollbar(&cv, SIDE_W - 9, BAR_H + 8, WIN_H - BAR_H - 16, g_nnotes, vis, g_nscroll, P->line);
}

// Texto de [a, b) saltando los tabuladores.
static void draw_run(int x, int y, int a, int b) {
  int s = a;
  for (int i = a; i <= b; i++)
    if (i == b || g_text[i] == '\t') {
      if (i > s)
        ui_draw_text_n(g_px, WIN_W, WIN_W, WIN_H, x + span_w(a, s), y, g_text + s, i - s, P->text & 0xFFFFFF, g_font);
      s = i + 1;
    }
}

static void mark(int v, int y, int a, int b, uint32_t col) {
  int s0 = a > g_vl_start[v] ? a : g_vl_start[v], s1 = b < g_vl_end[v] ? b : g_vl_end[v];
  if (s1 > s0) {
    int x0 = TX0 + span_w(g_vl_start[v], s0), x1 = TX0 + span_w(g_vl_start[v], s1);
    fill(x0, y, x1 - x0, g_line_h, col);
  }
}

static void draw_foot(void) {
  int y = WIN_H - FOOT_H, x = TX0, w = WIN_W - x - MARGIN_X;
  const font_aa_t *f = font_system_ui_small();
  fill(SIDE_W, y, WIN_W - SIDE_W, 1, P->line);
  int words = 0, chars = 0, in = 0;
  for (int i = 0; i < g_len; i++) {
    int sp = g_text[i] == ' ' || g_text[i] == '\n' || g_text[i] == '\t';
    words += !sp && !in;
    in = !sp;
    chars += ((unsigned char)g_text[i] & 0xC0) != 0x80;
  }
  char info[80];
  snprintf(info, sizeof(info), "%d palabra%s   ·   %d letra%s", words, words == 1 ? "" : "s", chars,
           chars == 1 ? "" : "s");
  int iw = ui_text_width(f, info);
  aui_text_box(&cv, WIN_W - MARGIN_X - iw, y, iw + 2, FOOT_H, info, P->dim, f, 0);
  if (g_tb_hover >= 0) { // explica el botón que hay bajo el puntero
    aui_text_box(&cv, x, y, w - iw - 16, FOOT_H, k_tb_tip[g_tb_hover], P->text, f, 0);
    return;
  }
  const char *base = strrchr(g_path, '/');
  base = base ? base + 1 : g_path;
  const char *st = g_status[0] && now_ms() - g_status_ms < 2500 ? g_status
                   : g_modified ? "Escribiendo, se guarda solo" : "Guardada";
  int sw = ui_text_width(f, st), bw = ui_text_width(f, base), room = w - iw - 16;
  if (bw > room - sw - 16)
    bw = room - sw - 16;
  if (bw > 30) {
    aui_text_box(&cv, x, y, bw + 1, FOOT_H, base, P->text, f, 0);
    x += bw + 14;
    room -= bw + 14;
  }
  aui_text_box(&cv, x, y, room, FOOT_H, st, g_modified ? P->accent : P->dim, f, 0);
}

static void redraw(void) {
  fill(0, 0, WIN_W, WIN_H, P->bg);
  fill(0, 0, WIN_W, BAR_H, P->bar);
  fill(0, BAR_H - 1, WIN_W, 1, P->line);
  tb_draw();
  draw_side();
  int rows = text_rows();
  int curv = cur_vline();
  for (int r = 0; r < rows && g_scroll + r < g_nvl; r++) {
    int v = g_scroll + r;
    int y = BAR_H + MARGIN_Y + r * g_line_h;
    if (g_find && g_find_n)
      for (int i = g_vl_start[v] > g_find_n ? g_vl_start[v] - g_find_n : 0; i < g_vl_end[v]; i++)
        if (find_at(i))
          mark(v, y, i, i + g_find_n, aui_mix(P->bg, P->sel, 170));
    if (has_sel()) {
      int a = sel_a(), b = sel_b();
      mark(v, y, a, b, g_find ? aui_mix(P->sel, P->accent, 90) : P->sel);
      // Un salto de línea seleccionado se ve como un hueco al final.
      if (g_vl_hard[v] && b > g_vl_end[v] && a <= g_vl_end[v])
        fill(TX0 + span_w(g_vl_start[v], g_vl_end[v]), y, 5, g_line_h, P->sel);
    }
    draw_run(TX0, y + (g_line_h - g_font->height) / 2, g_vl_start[v], g_vl_end[v]);
    if (v == curv && g_caret_on && !has_sel() && !g_find)
      fill(TX0 + span_w(g_vl_start[v], g_cur) - 1, y + 2, 2, g_line_h - 4, P->caret);
  }
  if (g_len == 0)
    aui_text(&cv, TX0 + 6, BAR_H + MARGIN_Y + 4, "Escribe aquí. La nota se guarda sola.", P->dim, g_ui);
  aui_scrollbar(&cv, WIN_W - 10, BAR_H + 6, WIN_H - BAR_H - FOOT_H - 12, g_nvl, rows, g_scroll,
                aui_mix(P->line, P->dim, 90));
  draw_foot();
  sys_win_blit(g_win, 0, 0, WIN_W, WIN_H, 0, 0, WIN_W, g_px);
  g_dirty = 0;
}

int main(int argc, char **argv) {
  g_ui = font_system_ui();
  if (!g_ui || !aui_canvas_resize(&cv, 860, 560))
    return 1;
  int auto_open = argc > 1 && !strcmp(argv[1], "--abrir"); // pruebas: abre el diálogo al empezar
  if (auto_open)
    argc = 1;
  choose_path(argc, argv);
  load();
  layout();
  ensure_visible();
  list_notes();

  g_win = sys_win_create(180, 100, WIN_W, WIN_H + TITLEBAR_H, "Notas");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-notas.bmp");
  sys_win_set_cursor(g_win, 7);
  sys_win_set_menu(g_win, MENU_CAP(MENU_CMD_UNDO) | MENU_CAP(MENU_CMD_CUT) |
                              MENU_CAP(MENU_CMD_COPY) | MENU_CAP(MENU_CMD_PASTE) |
                              MENU_CAP(MENU_CMD_SELALL) | MENU_CAP(MENU_CMD_SAVE) | MENU_CAP(MENU_CMD_NEW) |
                              MENU_CAP(MENU_CMD_OPEN) | MENU_CAP(MENU_CMD_SAVEAS));
  g_theme_seen = sys_theme_get();
  P = (g_theme_seen & 1) ? &PAL_LIGHT : &PAL_DARK;
  g_blink_ms = now_ms();
  if (auto_open)
    open_doc();

  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) {
        if (g_modified)
          save();
        sys_win_destroy(g_win);
        _exit(0);
      } else if (ev.type == WINSRV_EV_TTY_INPUT) {
        on_byte((unsigned char)ev.x);
      } else if (ev.type == WINSRV_EV_RESIZE) {
        if (aui_canvas_resize(&cv, ev.x, ev.y)) {
          layout();
          ensure_visible();
          redraw();
        }
      } else if (ev.type == WINSRV_EV_MENU) {
        menu_cmd(ev.x);
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF);
        int released = (ev.data >> 8) & 1;
        int motion = (int)((ev.data >> 9) & 1);
        if ((btn == 64 || btn == 65) && ev.x < SIDE_W) {
          g_nscroll += btn == 64 ? -1 : 1;
          g_dirty = 1;
        } else if (btn == 64 || btn == 65) {
          int max = g_nvl - text_rows();
          g_scroll += btn == 64 ? -3 : 3;
          if (g_scroll > max)
            g_scroll = max;
          if (g_scroll < 0)
            g_scroll = 0;
          g_dirty = 1;
        } else if (btn == 0 && !released && !motion) {
          click_at(ev.x, ev.y);
        } else if (btn == 0 && motion) {
          drag_to(ev.x, ev.y);
        } else if (btn == 0 && released) {
          drag_to(ev.x, ev.y);
          g_dragging = 0;
          if (g_tb_down >= 0) {
            int h = tb_hit(ev.x, ev.y), d = g_tb_down;
            g_tb_down = -1;
            g_dirty = 1;
            if (h == d)
              tb_run(d);
          }
        }
        if (motion || btn != 0) {
          int h = tb_hit(ev.x, ev.y);
          int nh = note_at(ev.x, ev.y);
          if (h != g_tb_hover || nh != g_note_hover) {
            g_tb_hover = h;
            g_note_hover = nh;
            g_dirty = 1;
          }
        }
      } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
        g_dirty = 1;
      }
    }
    uint64_t t = now_ms();
    uint32_t th = sys_theme_get();
    if (th != g_theme_seen) {
      g_theme_seen = th;
      P = (th & 1) ? &PAL_LIGHT : &PAL_DARK;
      g_dirty = 1;
    }
    if (g_modified && t - g_changed_ms >= SAVE_DELAY_MS && save() == 0)
      list_notes();
    if (g_esc_n == 1 && g_esc[0] == 0x1B) { // Esc suelto: cierra el buscador
      g_esc_n = 0;
      find_close();
    }
    if (t - g_blink_ms >= 530) {
      g_blink_ms = t;
      g_caret_on = !g_caret_on;
      g_dirty = 1;
    }
    if (g_status[0] && t - g_status_ms >= 2500 && t - g_status_ms < 2600)
      g_dirty = 1;
    if (g_dirty)
      redraw();
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 30);
  }
  return 0;
}
