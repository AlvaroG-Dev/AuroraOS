// user/glibc/apps/discos/main.c
//
// Discos: gestor de discos y particiones de AuroraOS (a lo GParted). Ve los discos, sus
// particiones y los huecos libres, y permite crear tabla (GPT/DOS), crear, borrar,
// formatear (ext2/3/4, FAT32), redimensionar, mover, comprobar/reparar, etiquetar,
// montar y desmontar. La logica vive en /usr/sbin/aurora-disk (scripts/aurora-disk);
// esta app lo llama, lee su progreso y pide confirmacion antes de cada cambio.
// Las particiones montadas no se tocan. Colores solidos; sigue el tema claro/oscuro.

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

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

#include <errno.h>
#include <stdio.h>

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_dialogs.h"

extern int fork(void);
extern int execv(const char *path, char *const argv[]);
extern int c_waitpid(int pid, int *status, int options) __asm__("waitpid");
extern int openat(int dirfd, const char *path, int flags, ...);
extern int dup2(int a, int b);
extern void _exit(int status) __attribute__((noreturn));

#define WIN_W 1040
#define WIN_H 640
#define TITLEBAR_H 38
#define SIDE_W 214
#define MAX_DISKS 8
#define MAX_PARTS 40
#define MAX_SEGS 48
#define ROW_H 30
#define SECT_MIB 2048LL

static const font_aa_t *g_f, *g_fb;
static int g_win = -1, g_dirty = 1;
static uint32_t *g_px;
static aui_canvas_t g_cv;
static const aui_pal_t *P;
static uint32_t g_theme_seen;

// ---- datos ----
typedef struct { char name[16]; long long bytes; char table[8]; } disk_t;
typedef struct {
  int disk, num;
  long long start, sectors;
  char fs[12], label[40], mount[56], type[40], dev[24];
  long long used_kb;
} part_t;
typedef struct { int kind; int ref; long long start, sectors; } seg_t; // kind 0 particion, 1 hueco
static disk_t g_disks[MAX_DISKS];
static int g_nd, g_sd;           // discos y seleccionado
static part_t g_parts[MAX_PARTS];
static int g_np;
typedef struct { int disk; long long start, sectors; } free_t;
static free_t g_free[MAX_PARTS];
static int g_nf;
static seg_t g_seg[MAX_SEGS];
static int g_ns, g_sel = -1;

// ---- ejecucion de operaciones ----
typedef struct { char a[6][96]; int n; char desc[120]; } cmd_t;
static cmd_t g_q[3];
static int g_qn, g_qi, g_pid = -1, g_running, g_failed, g_done_msg;
static int g_pct;
static char g_msg[160];

// ---- formulario ----
#define MAXF 4
typedef struct {
  int open, nf, focus, nchoice, choice, has_choice;
  char title[64], ok[24], hint[3][120];
  char flabel[MAXF][48];
  char fbuf[MAXF][48];
  char ctitle[24];
  const char *choices[6];
  int kind;
} form_t;
static form_t g_form;
enum { F_NEW = 1, F_FORMAT, F_RESIZE, F_TABLE };
static long long g_form_lo, g_form_hi, g_form_free_start, g_form_free_sectors, g_form_min_kb; // limites de la operacion

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}
static int slen_(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void scpy(char *d, const char *s, int cap) { int i = 0; for (; s[i] && i < cap - 1; i++) d[i] = s[i]; d[i] = 0; }
static int seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static long long atoll_(const char *s) { long long v = 0; int neg = 0; if (*s == '-') { neg = 1; s++; } while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return neg ? -v : v; }
static void lltoa_(long long v, char *o) {
  char t[24]; int n = 0, neg = v < 0; if (neg) v = -v;
  if (!v) t[n++] = '0';
  while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
  int k = 0; if (neg) o[k++] = '-';
  for (int i = n - 1; i >= 0; i--) o[k++] = t[i];
  o[k] = 0;
}
static void sadd(char *d, const char *s, int cap) { int n = slen_(d); scpy(d + n, s, cap - n); }
static void fmt_kb(long long kb, char *o, int cap) {   // 1536 -> "1,5 MiB"
  const char *u[] = {"KiB", "MiB", "GiB", "TiB"};
  long long v = kb * 10; int i = 0;
  while (v >= 10240 && i < 3) { v /= 1024; i++; }
  char t[24], d[4];
  lltoa_(v / 10, t);
  if (i > 0 && v % 10) { d[0] = ','; d[1] = (char)('0' + v % 10); d[2] = 0; sadd(t, d, sizeof(t)); }
  o[0] = 0; sadd(o, t, cap); sadd(o, " ", cap); sadd(o, u[i], cap);
}
static void fmt_sect(long long sec, char *o, int cap) { fmt_kb(sec / 2, o, cap); }

static int read_file_(const char *path, char *buf, int cap) {
  int fd = open(path, 0);
  if (fd < 0) return -1;
  long n = read(fd, buf, (unsigned long)cap - 1);
  close(fd);
  if (n < 0) return -1;
  buf[n] = 0;
  return (int)n;
}
// Ejecuta aurora-disk con argumentos y espera; la salida va a `out`.
static int run_capture(char *const argv[], const char *out) {
  int pid = fork();
  if (pid == 0) {
    int fd = openat(-100, out, 01 | 0100 | 01000, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    execv(argv[0], argv);
    _exit(127);
  }
  int st = 0;
  if (pid > 0) c_waitpid(pid, &st, 0);
  return st;
}

// ---- carga de discos ----
static int tokens(char *line, char **tk, int max) {
  int n = 0;
  while (*line && n < max) {
    while (*line == ' ') line++;
    if (!*line) break;
    tk[n++] = line;
    while (*line && *line != ' ') line++;
    if (*line) *line++ = 0;
  }
  return n;
}
static const char *dash(const char *s) { return seq(s, "-") ? "" : s; }
static void build_segs(void) {
  g_ns = 0;
  for (int i = 0; i < g_np && g_ns < MAX_SEGS; i++)
    if (g_parts[i].disk == g_sd) g_seg[g_ns++] = (seg_t){0, i, g_parts[i].start, g_parts[i].sectors};
  for (int i = 0; i < g_nf && g_ns < MAX_SEGS; i++)
    if (g_free[i].disk == g_sd) g_seg[g_ns++] = (seg_t){1, i, g_free[i].start, g_free[i].sectors};
  for (int i = 1; i < g_ns; i++) {   // por posicion
    seg_t k = g_seg[i]; int j = i - 1;
    while (j >= 0 && g_seg[j].start > k.start) { g_seg[j + 1] = g_seg[j]; j--; }
    g_seg[j + 1] = k;
  }
  if (g_sel >= g_ns) g_sel = -1;
}
static void load_disks(void) {
  static char buf[16384];
  char *argv[] = {"/usr/sbin/aurora-disk", "list", NULL};
  run_capture(argv, "/run/aurora-disklist.txt");
  int n = read_file_("/run/aurora-disklist.txt", buf, sizeof(buf));
  char keep[16]; scpy(keep, g_nd > 0 ? g_disks[g_sd].name : "", sizeof(keep));
  g_nd = g_np = g_nf = 0;
  if (n <= 0) { g_ns = 0; return; }
  for (char *p = buf; *p;) {
    char *e = p; while (*e && *e != '\n') e++;
    char sv = *e; *e = 0;
    char *tk[16]; int k = tokens(p, tk, 16);
    if (k >= 4 && tk[0][0] == 'D' && g_nd < MAX_DISKS) {
      disk_t *d = &g_disks[g_nd++];
      scpy(d->name, tk[1], sizeof(d->name)); d->bytes = atoll_(tk[2]); scpy(d->table, tk[3], sizeof(d->table));
    } else if (k >= 11 && tk[0][0] == 'P' && g_np < MAX_PARTS && g_nd > 0) {
      part_t *q = &g_parts[g_np++];
      q->disk = g_nd - 1; q->num = (int)atoll_(tk[2]); q->start = atoll_(tk[3]); q->sectors = atoll_(tk[4]);
      scpy(q->fs, dash(tk[5]), sizeof(q->fs)); scpy(q->label, dash(tk[6]), sizeof(q->label));
      q->used_kb = atoll_(tk[8]); scpy(q->mount, dash(tk[9]), sizeof(q->mount)); scpy(q->type, dash(tk[10]), sizeof(q->type));
      scpy(q->dev, "/dev/", sizeof(q->dev)); sadd(q->dev, g_disks[q->disk].name, sizeof(q->dev));
      { char nn[12]; lltoa_(q->num, nn);
        const char *dn = g_disks[q->disk].name;
        if ((dn[0] == 'n' && dn[1] == 'v') || (dn[0] == 'm' && dn[1] == 'm')) sadd(q->dev, "p", sizeof(q->dev));
        sadd(q->dev, nn, sizeof(q->dev)); }
    } else if (k >= 4 && tk[0][0] == 'F' && g_nf < MAX_PARTS && g_nd > 0) {
      g_free[g_nf++] = (free_t){g_nd - 1, atoll_(tk[2]), atoll_(tk[3])};
    }
    *e = sv; p = sv ? e + 1 : e;
  }
  g_sd = 0;
  for (int i = 0; i < g_nd; i++) if (seq(g_disks[i].name, keep)) g_sd = i;
  g_sel = -1;
  build_segs();
}

// ---- lanzar operaciones ----
static void q_clear(void) { g_qn = g_qi = 0; }
static cmd_t *q_add(const char *desc) {
  cmd_t *c = &g_q[g_qn++];
  c->n = 0; scpy(c->desc, desc, sizeof(c->desc));
  scpy(c->a[c->n++], "/usr/sbin/aurora-disk", 96);
  return c;
}
static void c_arg(cmd_t *c, const char *s) { if (c->n < 6) scpy(c->a[c->n++], s, 96); }
static void c_argn(cmd_t *c, long long v) { char t[24]; lltoa_(v, t); c_arg(c, t); }
static void q_start_current(void) {
  cmd_t *c = &g_q[g_qi];
  char *argv[8]; for (int i = 0; i < c->n; i++) argv[i] = c->a[i]; argv[c->n] = NULL;
  unlink("/run/aurora-disk.progress");
  g_pct = 1; scpy(g_msg, c->desc, sizeof(g_msg));
  int pid = fork();
  if (pid == 0) {
    int fd = openat(-100, "/run/aurora-disk.out", 01 | 0100 | 01000, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    execv(argv[0], argv);
    _exit(127);
  }
  g_pid = pid; g_running = 1; g_failed = 0; g_done_msg = 0;
}
static void q_run(void) { g_qi = 0; q_start_current(); g_dirty = 1; }
static void poll_op(void) {
  char b[256];
  if (read_file_("/run/aurora-disk.progress", b, sizeof(b)) > 0) {
    int neg = b[0] == '-', i = neg ? 1 : 0, v = 0;
    while (b[i] >= '0' && b[i] <= '9') v = v * 10 + (b[i++] - '0');
    while (b[i] == ' ') i++;
    int l = slen_(b + i); while (l > 0 && (b[i + l - 1] == '\n' || b[i + l - 1] == '\r')) b[i + --l] = 0;
    if (neg) { g_failed = 1; scpy(g_msg, b + i, sizeof(g_msg)); }
    else { g_pct = v; scpy(g_msg, b + i, sizeof(g_msg)); }
  }
  if (g_pid > 0) {
    int st = 0;
    if (c_waitpid(g_pid, &st, 1) == g_pid) {
      g_pid = -1;
      if (st != 0 || g_failed) {
        g_failed = 1;
        if (!g_msg[0] || !g_failed) scpy(g_msg, "La operacion ha fallado", sizeof(g_msg));
        g_running = 0; g_done_msg = 1; load_disks();
      } else if (g_qi + 1 < g_qn) { g_qi++; q_start_current(); }
      else { g_running = 0; g_done_msg = 1; g_pct = 100; load_disks(); }
    }
  }
  g_dirty = 1;
}

// ---- formularios ----
static void form_open(int kind, const char *title, const char *ok) {
  memset(&g_form, 0, sizeof(g_form));
  g_form.open = 1; g_form.kind = kind; scpy(g_form.title, title, sizeof(g_form.title)); scpy(g_form.ok, ok, sizeof(g_form.ok));
}
static void form_field(const char *label, const char *init) {
  int i = g_form.nf++; scpy(g_form.flabel[i], label, sizeof(g_form.flabel[i])); scpy(g_form.fbuf[i], init, sizeof(g_form.fbuf[i]));
}
static void form_choices(const char *title, const char **list, int n, int def) {
  g_form.has_choice = 1; g_form.nchoice = n; g_form.choice = def; scpy(g_form.ctitle, title, sizeof(g_form.ctitle));
  for (int i = 0; i < n && i < 6; i++) g_form.choices[i] = list[i];
}
static const char *k_fs[] = {"ext4", "ext3", "ext2", "fat32", "Sin formatear"};
static const char *k_fs_cmd[] = {"ext4", "ext3", "ext2", "fat32", "none"};
static const char *k_tab[] = {"GPT (recomendada)", "DOS (MBR)"};
static const char *k_tab_cmd[] = {"gpt", "dos"};

static const part_t *sel_part(void) { return (g_sel >= 0 && g_seg[g_sel].kind == 0) ? &g_parts[g_seg[g_sel].ref] : NULL; }
static const free_t *sel_free(void) { return (g_sel >= 0 && g_seg[g_sel].kind == 1) ? &g_free[g_seg[g_sel].ref] : NULL; }
static void part_name(const part_t *q, char *o, int cap) { o[0] = 0; sadd(o, q->dev, cap); }

static void msg_box(const char *h, const char *b) { aui_warning(h, b); }

static void do_new(void) {
  const free_t *f = sel_free();
  if (!f) return;
  if (seq(g_disks[g_sd].table, "none")) { msg_box("Sin tabla de particiones", "Este disco no tiene tabla. Usa «Tabla nueva» primero."); return; }
  form_open(F_NEW, "Nueva partición", "Crear");
  g_form_free_start = f->start; g_form_free_sectors = f->sectors;
  form_field("Espacio libre antes (MiB)", "0");
  char t[24]; lltoa_(f->sectors / SECT_MIB, t);
  form_field("Tamaño (MiB)", t);
  form_field("Etiqueta", "");
  form_choices("Sistema de archivos", k_fs, 5, 0);
  char h[120] = "Hueco libre: "; char s[24]; lltoa_(f->sectors / SECT_MIB, s); sadd(h, s, sizeof(h)); sadd(h, " MiB", sizeof(h));
  scpy(g_form.hint[0], h, sizeof(g_form.hint[0]));
  g_form.focus = 1;
}
static void do_delete(void) {
  const part_t *q = sel_part();
  if (!q) return;
  if (q->mount[0]) { msg_box("Partición montada", "Desmóntala antes de borrarla."); return; }
  char b[200] = "Se borrarán la partición ";
  sadd(b, q->dev, sizeof(b)); sadd(b, " y todos sus datos. No se puede deshacer.", sizeof(b));
  if (!aui_confirm_warning("¿Borrar la partición?", b, "Borrar")) return;
  q_clear(); cmd_t *c = q_add("Borrando la partición");
  c_arg(c, "delete"); c_arg(c, q->dev); q_run();
}
static void do_format(void) {
  const part_t *q = sel_part();
  if (!q) return;
  if (q->mount[0]) { msg_box("Partición montada", "Desmóntala antes de formatearla."); return; }
  form_open(F_FORMAT, "Formatear partición", "Formatear");
  form_field("Etiqueta", q->label);
  form_choices("Sistema de archivos", k_fs, 4, 0);
  scpy(g_form.hint[0], "Se perderán todos los datos de la partición.", sizeof(g_form.hint[0]));
}
static void do_resize(void) {
  const part_t *q = sel_part();
  if (!q) return;
  if (q->mount[0]) { msg_box("Partición montada", "Desmóntala antes de redimensionarla o moverla."); return; }
  int ext = seq(q->fs, "ext2") || seq(q->fs, "ext3") || seq(q->fs, "ext4");
  if (q->fs[0] && !ext) { msg_box("No se puede redimensionar", "Solo se redimensionan ext2/3/4 (y particiones sin sistema). Para mover cualquier sistema de archivos sí vale."); }
  // Limites: del final de la particion anterior al inicio de la siguiente.
  long long lo = 2048, hi = g_disks[g_sd].bytes / 512 / 2048 * 2048 - 2048;
  for (int i = 0; i < g_np; i++) {
    if (g_parts[i].disk != g_sd || &g_parts[i] == q) continue;
    long long e = g_parts[i].start + g_parts[i].sectors;
    if (e <= q->start && e > lo) lo = (e + 2047) / 2048 * 2048;
    if (g_parts[i].start >= q->start + q->sectors && g_parts[i].start < hi) hi = g_parts[i].start;
  }
  g_form_lo = lo; g_form_hi = hi; g_form_min_kb = 1024;
  if (ext) {
    char *argv[] = {"/usr/sbin/aurora-disk", "minsize", (char *)q->dev, NULL};
    char b[128];
    run_capture(argv, "/run/aurora-min.txt");
    if (read_file_("/run/aurora-min.txt", b, sizeof(b)) > 0 && b[0] == 'm') g_form_min_kb = atoll_(b + 7);
    else { msg_box("No se puede redimensionar", "El sistema de archivos tiene errores o está en uso. Repáralo con «Comprobar»."); return; }
  }
  form_open(F_RESIZE, "Redimensionar o mover", "Aplicar");
  char t[24];
  lltoa_(q->start / SECT_MIB, t); form_field("Inicio (MiB)", t);
  lltoa_(q->sectors / SECT_MIB, t); form_field("Tamaño (MiB)", t);
  char h[120] = "Inicio entre "; lltoa_(lo / SECT_MIB, t); sadd(h, t, sizeof(h)); sadd(h, " y ", sizeof(h));
  lltoa_((hi - q->sectors) / SECT_MIB, t); sadd(h, t, sizeof(h)); sadd(h, " MiB", sizeof(h));
  scpy(g_form.hint[0], h, sizeof(g_form.hint[0]));
  scpy(h, "Tamaño entre ", sizeof(h)); lltoa_((g_form_min_kb + 1023) / 1024, t); sadd(h, t, sizeof(h)); sadd(h, " y ", sizeof(h));
  lltoa_((hi - q->start) / SECT_MIB, t); sadd(h, t, sizeof(h)); sadd(h, " MiB (si no se mueve)", sizeof(h));
  scpy(g_form.hint[1], h, sizeof(g_form.hint[1]));
  scpy(g_form.hint[2], "Mover copia los datos: no apagues el equipo.", sizeof(g_form.hint[2]));
  g_form.focus = 1;
}
static void do_check(void) {
  const part_t *q = sel_part();
  if (!q) return;
  if (q->mount[0]) { msg_box("Partición montada", "Desmóntala antes de comprobarla."); return; }
  int r = aui_ask("Comprobar el sistema de archivos", "«Comprobar» solo mira; «Reparar» corrige los errores que encuentre.", "Cancelar|Comprobar|Reparar", 1, 0);
  if (r < 1) return;
  q_clear(); cmd_t *c = q_add(r == 2 ? "Reparando el sistema de archivos" : "Comprobando el sistema de archivos");
  c_arg(c, "check"); c_arg(c, q->dev); if (r == 2) c_arg(c, "--repair"); q_run();
}
static void do_label(void) {
  const part_t *q = sel_part();
  if (!q) return;
  char out[40];
  if (!aui_prompt("Etiqueta de la partición", "Nueva etiqueta (ext2/3/4)", q->label, "Cambiar", out, sizeof(out))) return;
  q_clear(); cmd_t *c = q_add("Cambiando la etiqueta");
  c_arg(c, "label"); c_arg(c, q->dev); c_arg(c, out); q_run();
}
static void do_mount(void) {
  const part_t *q = sel_part();
  if (!q) return;
  q_clear();
  if (q->mount[0]) { cmd_t *c = q_add("Desmontando"); c_arg(c, "umount"); c_arg(c, q->dev); }
  else { cmd_t *c = q_add("Montando"); c_arg(c, "mount"); c_arg(c, q->dev); }
  q_run();
}
static void do_table(void) {
  form_open(F_TABLE, "Tabla de particiones nueva", "Crear tabla");
  form_choices("Tipo de tabla", k_tab, 2, 0);
  scpy(g_form.hint[0], "BORRA todas las particiones del disco.", sizeof(g_form.hint[0]));
}

static void form_accept(void) {
  form_t *f = &g_form;
  if (f->kind == F_NEW) {
    long long before = atoll_(f->fbuf[0]), size = atoll_(f->fbuf[1]);
    long long freem = g_form_free_sectors / SECT_MIB;
    if (before < 0 || size < 1 || before + size > freem) { scpy(f->hint[2], "Los tamaños no caben en el hueco libre.", sizeof(f->hint[2])); return; }
    long long s = g_form_free_start + before * SECT_MIB, e = s + size * SECT_MIB - 1;
    f->open = 0;
    q_clear(); cmd_t *c = q_add("Creando la partición");
    c_arg(c, "create"); c_arg(c, g_disks[g_sd].name); c_argn(c, s); c_argn(c, e);
    c_arg(c, k_fs_cmd[f->choice]); if (f->fbuf[2][0]) c_arg(c, f->fbuf[2]);
    q_run();
  } else if (f->kind == F_FORMAT) {
    const part_t *q = sel_part(); if (!q) { f->open = 0; return; }
    char b[160] = "Se borrarán todos los datos de "; sadd(b, q->dev, sizeof(b));
    if (!aui_confirm_warning("¿Formatear la partición?", b, "Formatear")) return;
    f->open = 0;
    q_clear(); cmd_t *c = q_add("Formateando la partición");
    c_arg(c, "format"); c_arg(c, q->dev); c_arg(c, k_fs_cmd[f->choice]); if (f->fbuf[0][0]) c_arg(c, f->fbuf[0]);
    q_run();
  } else if (f->kind == F_RESIZE) {
    const part_t *q = sel_part(); if (!q) { f->open = 0; return; }
    long long ns = atoll_(f->fbuf[0]) * SECT_MIB, nz = atoll_(f->fbuf[1]) * SECT_MIB;
    int ext = seq(q->fs, "ext2") || seq(q->fs, "ext3") || seq(q->fs, "ext4");
    if (ns < g_form_lo || ns + nz > g_form_hi || nz < g_form_min_kb * 2) { scpy(f->hint[2], "Valores fuera de los límites indicados.", sizeof(f->hint[2])); return; }
    int moves = ns != q->start, resizes = nz != q->sectors;
    if (!moves && !resizes) { f->open = 0; return; }
    if (resizes && q->fs[0] && !ext) { scpy(f->hint[2], "Este sistema de archivos no se puede redimensionar.", sizeof(f->hint[2])); return; }
    if (moves && ns + q->sectors > g_form_hi) { scpy(f->hint[2], "Al mover no cabe con el tamaño actual: reduce primero.", sizeof(f->hint[2])); return; }
    char b[200] = "Se va a "; sadd(b, moves ? "mover " : "redimensionar ", sizeof(b)); sadd(b, q->dev, sizeof(b));
    sadd(b, ". Haz copia de lo importante; un corte de luz puede dejar los datos inservibles.", sizeof(b));
    if (!aui_confirm_warning("¿Aplicar el cambio?", b, "Aplicar")) return;
    f->open = 0;
    q_clear();
    char dev[24]; scpy(dev, q->dev, sizeof(dev));
    int shrink = nz < q->sectors;
    if (resizes && shrink) { cmd_t *c = q_add("Reduciendo la partición"); c_arg(c, "resize"); c_arg(c, dev); c_argn(c, nz); }
    if (moves) { cmd_t *c = q_add("Moviendo la partición"); c_arg(c, "move"); c_arg(c, dev); c_argn(c, ns); }
    if (resizes && !shrink) { cmd_t *c = q_add("Ampliando la partición"); c_arg(c, "resize"); c_arg(c, dev); c_argn(c, nz); }
    q_run();
  } else if (f->kind == F_TABLE) {
    char b[200] = "Se borrarán TODAS las particiones y datos de "; sadd(b, g_disks[g_sd].name, sizeof(b)); sadd(b, ".", sizeof(b));
    if (!aui_confirm_warning("¿Crear una tabla nueva?", b, "Borrar disco")) return;
    f->open = 0;
    q_clear(); cmd_t *c = q_add("Creando la tabla de particiones");
    c_arg(c, "mktable"); c_arg(c, g_disks[g_sd].name); c_arg(c, k_tab_cmd[f->choice]); q_run();
  }
}

// ---- dibujo ----
static uint32_t fs_color(const char *fs) {
  if (seq(fs, "ext4") || seq(fs, "ext3") || seq(fs, "ext2")) return 0xFF4C8DFF;
  if (seq(fs, "vfat") || seq(fs, "fat32") || seq(fs, "fat16")) return 0xFFFFB84D;
  if (seq(fs, "ntfs") || seq(fs, "exfat")) return 0xFF9B7BFF;
  if (seq(fs, "swap")) return 0xFFFF6A3D;
  return 0xFF8A8F98;
}
static void txt(int x, int y, const char *s, uint32_t c, int bold) { aui_text(&g_cv, x, y, s, c, bold ? g_fb : g_f); }
static int tw(const char *s, int bold) { return ui_text_width(bold ? g_fb : g_f, s); }
static void ctxt(int x, int y, int w, int h, const char *s, uint32_t c, int bold) { aui_text_centered(&g_cv, x, y, w, h, s, c, bold ? g_fb : g_f); }
static void clip_txt(int x, int y, int w, const char *s, uint32_t c, int bold) {
  char t[96]; scpy(t, s, sizeof(t));
  while (t[0] && tw(t, bold) > w) t[slen_(t) - 1] = 0;
  txt(x, y, t, c, bold);
}
typedef struct { int x, y, w, h; } rc_t;
static int hit(rc_t r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }
static rc_t g_tb[9]; static int g_tb_on[9]; static const char *k_tb[] = {"Nueva", "Borrar", "Formatear", "Redimensionar", "Comprobar", "Etiqueta", "Montar", "Tabla nueva", "Actualizar"};
static rc_t g_side[MAX_DISKS], g_bar_seg[MAX_SEGS], g_row[MAX_SEGS];
static rc_t g_f_ok, g_f_cancel, g_f_field[MAXF], g_f_choice[6], g_op_ok;

static void button(rc_t r, const char *s, int enabled, int primary) {
  uint32_t bg = primary ? 0xFF3EE89B : P->field, fg = primary ? 0xFF04261A : (enabled ? P->text : P->dim);
  aui_fill_round(&g_cv, r.x, r.y, r.w, r.h, 9, bg);
  ctxt(r.x, r.y, r.w, r.h, s, fg, 1);
}
static void draw_form(void) {
  form_t *f = &g_form;
  aui_fill(&g_cv, 0, 0, g_cv.w, g_cv.h, aui_mix(P->bg, 0xFF000000, 120));
  int fw = 520, nrows = f->nf + (f->has_choice ? 1 : 0);
  int fh = 120 + nrows * 66 + 3 * 22 + 40;
  int x = (g_cv.w - fw) / 2, y = (g_cv.h - fh) / 2;
  aui_fill_round(&g_cv, x - 1, y - 1, fw + 2, fh + 2, 17, P->line);
  aui_fill_round(&g_cv, x, y, fw, fh, 16, P->panel);
  txt(x + 28, y + 24, f->title, P->text, 1);
  int cy = y + 68;
  for (int i = 0; i < f->nf; i++) {
    txt(x + 28, cy, f->flabel[i], P->dim, 0);
    rc_t r = {x + 28, cy + 22, fw - 56, 34}; g_f_field[i] = r;
    aui_fill_round(&g_cv, r.x, r.y, r.w, r.h, 8, f->focus == i ? 0xFF3EE89B : P->line);
    aui_fill_round(&g_cv, r.x + 1, r.y + 1, r.w - 2, r.h - 2, 7, P->field);
    txt(r.x + 12, r.y + 8, f->fbuf[i], P->text, 0);
    if (f->focus == i && ((now_ms() / 500) & 1)) aui_fill(&g_cv, r.x + 12 + tw(f->fbuf[i], 0), r.y + 7, 2, 20, P->text);
    cy += 66;
  }
  if (f->has_choice) {
    txt(x + 28, cy, f->ctitle, P->dim, 0);
    int bx = x + 28;
    for (int i = 0; i < f->nchoice; i++) {
      int w = tw(f->choices[i], 1) + 28;
      rc_t r = {bx, cy + 22, w, 34}; g_f_choice[i] = r;
      aui_fill_round(&g_cv, r.x, r.y, r.w, r.h, 9, i == f->choice ? 0xFF3EE89B : P->field);
      ctxt(r.x, r.y, r.w, r.h, f->choices[i], i == f->choice ? 0xFF04261A : P->text, 1);
      bx += w + 8;
    }
    cy += 66;
  }
  for (int i = 0; i < 3; i++) if (f->hint[i][0]) txt(x + 28, cy + i * 22, f->hint[i], i == 2 ? 0xFFFF6A3D : P->dim, 0);
  g_f_cancel = (rc_t){x + fw - 28 - 220 - 12 - 120, y + fh - 62, 120, 40};
  g_f_ok = (rc_t){x + fw - 28 - 220, y + fh - 62, 220, 40};
  button(g_f_cancel, "Cancelar", 1, 0);
  button(g_f_ok, f->ok, 1, 1);
}
static void draw_running(void) {
  aui_fill(&g_cv, 0, 0, g_cv.w, g_cv.h, aui_mix(P->bg, 0xFF000000, 120));
  int fw = 560, fh = g_done_msg && g_failed ? 260 : 220;
  int x = (g_cv.w - fw) / 2, y = (g_cv.h - fh) / 2;
  aui_fill_round(&g_cv, x - 1, y - 1, fw + 2, fh + 2, 17, P->line);
  aui_fill_round(&g_cv, x, y, fw, fh, 16, P->panel);
  if (g_running) {
    txt(x + 32, y + 28, g_q[g_qi].desc, P->text, 1);
    txt(x + 32, y + 62, g_msg, P->dim, 0);
    aui_fill_round(&g_cv, x + 32, y + 110, fw - 64, 10, 5, P->line);
    int w = (fw - 64) * g_pct / 100; if (w > 10) aui_fill_round(&g_cv, x + 32, y + 110, w, 10, 5, 0xFF3EE89B);
    char pc[16]; lltoa_(g_pct, pc); sadd(pc, " %", sizeof(pc));
    txt(x + 32, y + 136, pc, P->text, 0);
    txt(x + 32, y + 168, "No apagues ni desconectes el equipo.", P->dim, 0);
  } else {
    txt(x + 32, y + 28, g_failed ? "La operación ha fallado" : "Listo", g_failed ? 0xFFFF6A3D : P->text, 1);
    clip_txt(x + 32, y + 66, fw - 64, g_msg, P->text, 0);
    if (g_failed) {
      static char lb[2048]; int n = read_file_("/run/aurora-disk.log", lb, sizeof(lb));
      if (n > 0) {
        char *ln[3]; int cnt = 0;
        for (int i = 0; i < n;) { char *e = lb + i; while (lb[i] && lb[i] != '\n') i++; if (lb[i]) lb[i++] = 0; if (!*e) continue; if (cnt == 3) { ln[0] = ln[1]; ln[1] = ln[2]; cnt = 2; } ln[cnt++] = e; }
        for (int k = 0; k < cnt; k++) clip_txt(x + 32, y + 104 + k * 22, fw - 64, ln[k], P->dim, 0);
      }
    }
    g_op_ok = (rc_t){x + fw - 32 - 140, y + fh - 62, 140, 40};
    button(g_op_ok, "Aceptar", 1, 1);
  }
}
static void draw(void) {
  int W = g_cv.w, H = g_cv.h;
  aui_fill(&g_cv, 0, 0, W, H, P->bg);
  // Barra lateral: discos
  aui_fill(&g_cv, 0, 0, SIDE_W, H, P->panel);
  aui_fill(&g_cv, SIDE_W - 1, 0, 1, H, P->line);
  txt(20, 20, "Discos", P->dim, 1);
  for (int i = 0; i < g_nd; i++) {
    rc_t r = {10, 54 + i * 70, SIDE_W - 20, 62}; g_side[i] = r;
    if (i == g_sd) aui_fill_round(&g_cv, r.x, r.y, r.w, r.h, 12, P->field);
    char sz[32]; fmt_kb(g_disks[i].bytes / 1024, sz, sizeof(sz));
    txt(r.x + 14, r.y + 10, g_disks[i].name, P->text, 1);
    char l2[64]; scpy(l2, sz, sizeof(l2)); sadd(l2, "  -  ", sizeof(l2));
    sadd(l2, seq(g_disks[i].table, "none") ? "sin tabla" : g_disks[i].table, sizeof(l2));
    txt(r.x + 14, r.y + 34, l2, P->dim, 0);
  }
  if (!g_nd) txt(20, 60, "Sin discos", P->dim, 0);
  int cx = SIDE_W + 24, cw = W - SIDE_W - 48;
  // Barra de herramientas
  int bx = cx;
  const part_t *q = sel_part(); const free_t *fr = sel_free();
  for (int i = 0; i < 9; i++) {
    const char *lb = k_tb[i];
    if (i == 6) lb = (q && q->mount[0]) ? "Desmontar" : "Montar";
    if (i == 3) lb = "Redim. / Mover";
    int on = 0;
    switch (i) {
    case 0: on = fr != NULL; break;
    case 1: case 2: case 3: case 4: case 5: case 6: on = q != NULL; break;
    case 7: case 8: on = g_nd > 0; break;
    }
    if (i == 8) on = 1;
    g_tb_on[i] = on;
    int w = tw(lb, 1) + 24;
    g_tb[i] = (rc_t){bx, 18, w, 34};
    button(g_tb[i], lb, on, 0);
    if (!on) aui_fill_round(&g_cv, bx, 18, w, 34, 9, aui_mix(P->bg, P->field, 140)), ctxt(bx, 18, w, 34, lb, P->dim, 1);
    bx += w + 6;
  }
  if (g_nd) {
    disk_t *d = &g_disks[g_sd];
    // Barra del disco
    rc_t br = {cx, 74, cw, 58};
    aui_fill_round(&g_cv, br.x, br.y, br.w, br.h, 12, P->panel);
    long long total = d->bytes / 512; if (total < 1) total = 1;
    for (int i = 0; i < g_ns; i++) {
      int x0 = br.x + 4 + (int)((long long)(cw - 8) * g_seg[i].start / total);
      int x1 = br.x + 4 + (int)((long long)(cw - 8) * (g_seg[i].start + g_seg[i].sectors) / total);
      if (x1 - x0 < 4) x1 = x0 + 4;
      rc_t r = {x0 + 1, br.y + 5, x1 - x0 - 2, br.h - 10}; g_bar_seg[i] = r;
      uint32_t col = g_seg[i].kind == 0 ? fs_color(g_parts[g_seg[i].ref].fs) : P->line;
      if (i == g_sel) aui_fill_round(&g_cv, r.x - 2, r.y - 2, r.w + 4, r.h + 4, 8, P->text);
      aui_fill_round(&g_cv, r.x, r.y, r.w, r.h, 6, g_seg[i].kind == 0 ? aui_mix(P->panel, col, 200) : P->field);
      if (r.w > 60) {
        char lb[48]; if (g_seg[i].kind == 0) { scpy(lb, g_parts[g_seg[i].ref].dev + 5, sizeof(lb)); } else scpy(lb, "libre", sizeof(lb));
        clip_txt(r.x + 8, r.y + 8, r.w - 12, lb, g_seg[i].kind == 0 ? 0xFF10131A : P->dim, 1);
        char sz[32]; fmt_sect(g_seg[i].sectors, sz, sizeof(sz));
        clip_txt(r.x + 8, r.y + 28, r.w - 12, sz, g_seg[i].kind == 0 ? 0xFF10131A : P->dim, 0);
      }
    }
    // Tabla
    int ty = 150;
    const char *hd[] = {"Partición", "Sistema", "Etiqueta", "Tamaño", "Usado", "Libre", "Inicio", "Montaje"};
    int hx[] = {0, 150, 240, 380, 480, 580, 680, 800};
    aui_fill(&g_cv, cx, ty + ROW_H, cw, 1, P->line);
    for (int i = 0; i < 8; i++) txt(cx + hx[i] + 10, ty + 6, hd[i], P->dim, 1);
    int ry = ty + ROW_H + 2;
    for (int i = 0; i < g_ns && ry + ROW_H < H - 70; i++, ry += ROW_H) {
      rc_t r = {cx, ry, cw, ROW_H}; g_row[i] = r;
      if (i == g_sel) aui_fill_round(&g_cv, r.x, r.y, r.w, r.h, 8, P->field);
      char t[48];
      if (g_seg[i].kind == 0) {
        const part_t *p = &g_parts[g_seg[i].ref];
        aui_fill_round(&g_cv, cx + 8, ry + 9, 12, 12, 3, fs_color(p->fs));
        txt(cx + 28, ry + 5, p->dev + 5, P->text, 0);
        txt(cx + hx[1] + 10, ry + 5, p->fs[0] ? p->fs : "-", P->text, 0);
        clip_txt(cx + hx[2] + 10, ry + 5, 120, p->label[0] ? p->label : "-", P->dim, 0);
        fmt_sect(p->sectors, t, sizeof(t)); txt(cx + hx[3] + 10, ry + 5, t, P->text, 0);
        if (p->used_kb >= 0) {
          fmt_kb(p->used_kb, t, sizeof(t)); txt(cx + hx[4] + 10, ry + 5, t, P->text, 0);
          fmt_kb(p->sectors / 2 - p->used_kb, t, sizeof(t)); txt(cx + hx[5] + 10, ry + 5, t, P->text, 0);
        } else { txt(cx + hx[4] + 10, ry + 5, "-", P->dim, 0); txt(cx + hx[5] + 10, ry + 5, "-", P->dim, 0); }
        lltoa_(p->start, t); txt(cx + hx[6] + 10, ry + 5, t, P->dim, 0);
        clip_txt(cx + hx[7] + 10, ry + 5, cw - hx[7] - 20, p->mount[0] ? p->mount : "-", P->dim, 0);
      } else {
        const free_t *f2 = &g_free[g_seg[i].ref];
        aui_fill_round(&g_cv, cx + 8, ry + 9, 12, 12, 3, P->line);
        txt(cx + 28, ry + 5, "Espacio libre", P->dim, 0);
        fmt_sect(f2->sectors, t, sizeof(t)); txt(cx + hx[3] + 10, ry + 5, t, P->dim, 0);
        lltoa_(f2->start, t); txt(cx + hx[6] + 10, ry + 5, t, P->dim, 0);
      }
    }
    if (!g_ns) txt(cx + 10, ry + 8, seq(d->table, "none") ? "Disco sin tabla de particiones. Usa «Tabla nueva»." : "El disco está vacío.", P->dim, 0);
    // Pie: ayuda de la seleccion
    char info[160] = "";
    if (q) { scpy(info, q->dev, sizeof(info)); sadd(info, q->mount[0] ? "  -  montada en " : "  -  sin montar", sizeof(info)); sadd(info, q->mount, sizeof(info)); }
    else if (fr) scpy(info, "Espacio libre: pulsa «Nueva» para crear una partición.", sizeof(info));
    else scpy(info, "Elige una partición o un hueco libre. Las montadas no se pueden modificar.", sizeof(info));
    txt(cx, H - 36, info, P->dim, 0);
  }
  if (g_form.open) draw_form();
  if (g_running || g_done_msg) draw_running();
  sys_win_blit(g_win, 0, 0, W, H, 0, 0, W, g_px);
  g_dirty = 0;
}

// ---- entrada ----
static void toolbar_run(int i) {
  switch (i) {
  case 0: do_new(); break; case 1: do_delete(); break; case 2: do_format(); break; case 3: do_resize(); break;
  case 4: do_check(); break; case 5: do_label(); break; case 6: do_mount(); break; case 7: do_table(); break;
  case 8: load_disks(); break;
  }
  g_dirty = 1;
}
static void on_click(int x, int y) {
  if (g_running) return;
  if (g_done_msg) { if (hit(g_op_ok, x, y)) g_done_msg = 0; g_dirty = 1; return; }
  if (g_form.open) {
    form_t *f = &g_form;
    if (hit(g_f_cancel, x, y)) f->open = 0;
    else if (hit(g_f_ok, x, y)) form_accept();
    for (int i = 0; i < f->nf; i++) if (hit(g_f_field[i], x, y)) f->focus = i;
    if (f->has_choice) for (int i = 0; i < f->nchoice; i++) if (hit(g_f_choice[i], x, y)) f->choice = i;
    g_dirty = 1; return;
  }
  for (int i = 0; i < 9; i++) if (g_tb_on[i] && hit(g_tb[i], x, y)) { toolbar_run(i); return; }
  for (int i = 0; i < g_nd; i++) if (hit(g_side[i], x, y)) { g_sd = i; g_sel = -1; build_segs(); g_dirty = 1; return; }
  for (int i = 0; i < g_ns; i++) if (hit(g_bar_seg[i], x, y) || hit(g_row[i], x, y)) { g_sel = i; g_dirty = 1; return; }
}
static void on_char(int c) {
  if (g_running) return;
  if (g_done_msg) { if (c == 10 || c == 13 || c == 27) g_done_msg = 0; g_dirty = 1; return; }
  if (!g_form.open) return;
  form_t *f = &g_form;
  if (c == 27) f->open = 0;
  else if (c == 10 || c == 13) form_accept();
  else if (c == 9 && f->nf) f->focus = (f->focus + 1) % f->nf;
  else if (f->nf) {
    char *b = f->fbuf[f->focus]; int n = slen_(b);
    if (c == 8 || c == 127) { if (n) b[n - 1] = 0; }
    else if (c >= 32 && c < 127 && n < 40) {
      // los campos numericos solo admiten cifras
      int numeric = f->kind == F_RESIZE || (f->kind == F_NEW && f->focus < 2);
      if (!numeric || (c >= '0' && c <= '9')) { b[n] = (char)c; b[n + 1] = 0; }
    }
  }
  g_dirty = 1;
}

int main(void) {
  g_f = font_system_ui(); g_fb = font_system_ui_bold();
  if (!g_f || !g_fb) return 1;
  g_win = sys_win_create(110, 60, WIN_W, WIN_H + TITLEBAR_H, "Discos");
  if (g_win < 0) return 1;
  sys_win_set_icon(g_win, "/system/icons/app-generic.bmp");
  g_px = (uint32_t *)malloc((size_t)WIN_W * WIN_H * 4);
  if (!g_px) return 1;
  g_cv = (aui_canvas_t){g_px, WIN_W, WIN_H};
  g_theme_seen = sys_theme_get(); P = aui_pal();
  load_disks();
  uint64_t last = 0;
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) { if (g_running) continue; sys_win_destroy(g_win); _exit(0); }
      else if (ev.type == WINSRV_EV_TTY_INPUT) on_char(ev.x);
      else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF), released = (int)((ev.data >> 8) & 1), motion = (int)((ev.data >> 9) & 1);
        if (btn == 0 && !released && !motion) on_click(ev.x, ev.y);
      } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) g_dirty = 1;
    }
    uint64_t t = now_ms();
    uint32_t th = sys_theme_get();
    if (th != g_theme_seen) { g_theme_seen = th; P = aui_pal(); g_dirty = 1; }
    if (t - last >= 300) { last = t; if (g_running) poll_op(); if (g_form.open) g_dirty = 1; }
    if (g_dirty) draw();
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 30);
  }
  return 0;
}
