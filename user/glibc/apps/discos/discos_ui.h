// user/glibc/apps/discos/discos_ui.h — modulo del gestor de discos (Discos).
// Lo incluyen la app independiente (discos/main.c) y el instalador (aurora-installer), que lo
// muestra dentro de su propia ventana. Dibuja en un lienzo (aui_canvas_t) y recibe clics y
// teclas ya traducidos; no abre ventanas propias (los avisos son hojas dentro del lienzo).
#pragma once
extern int fork(void);
extern int execv(const char *path, char *const argv[]);
extern int c_waitpid(int pid, int *status, int options) __asm__("waitpid");
extern int openat(int dirfd, const char *path, int flags, ...);
extern int dup2(int a, int b);
extern void _exit(int status) __attribute__((noreturn));

#define dm_SIDE_W 200
#define dm_MAX_DISKS 8
#define dm_MAX_PARTS 40
#define dm_MAX_SEGS 48
#define dm_ROW_H 30
#define dm_SECT_MIB 2048LL

static const font_aa_t *dm_g_f, *dm_g_fb;
static int dm_g_dirty = 1;
static aui_canvas_t dm_g_cv;
static int dm_g_embedded, dm_g_close; // dentro del instalador: boton "Volver" y cierre
static const aui_pal_t *dm_P;

// ---- datos ----
typedef struct { char name[16]; long long bytes; char table[8]; } dm_disk_t;
typedef struct {
  int disk, num;
  long long start, sectors;
  char fs[12], label[40], mount[56], type[40], dev[24];
  long long used_kb;
} dm_part_t;
typedef struct { int kind; int ref; long long start, sectors; } dm_seg_t; // kind 0 particion, 1 hueco
static dm_disk_t dm_g_disks[dm_MAX_DISKS];
static int dm_g_nd, dm_g_sd;           // discos y seleccionado
static dm_part_t dm_g_parts[dm_MAX_PARTS];
static int dm_g_np;
typedef struct { int disk; long long start, sectors; } dm_free_t;
static dm_free_t dm_g_free[dm_MAX_PARTS];
static int dm_g_nf;
static dm_seg_t dm_g_seg[dm_MAX_SEGS];
static int dm_g_ns, dm_g_sel = -1;

// ---- ejecucion de operaciones ----
typedef struct { char a[6][96]; int n; char desc[120]; } dm_cmd_t;
static dm_cmd_t dm_g_q[3];
static int dm_g_qn, dm_g_qi, dm_g_pid = -1, dm_g_running, dm_g_failed, dm_g_done_msg;
static int dm_g_pct;
static char dm_g_msg[160];

// ---- formulario ----
#define dm_MAXF 4
typedef struct {
  int open, nf, focus, nchoice, choice, has_choice;
  char title[64], ok[24], hint[3][120];
  char flabel[dm_MAXF][48];
  char fbuf[dm_MAXF][48];
  char ctitle[24];
  const char *choices[6];
  int kind;
} dm_form_t;
static dm_form_t dm_g_form;
// Hoja de aviso/confirmacion dentro del propio lienzo (sin ventanas aparte).
typedef struct { int open, nbtn, action; char title[64], line[3][120], btn[3][24]; } dm_modal_t;
static dm_modal_t dm_g_modal;

enum { dm_F_NEW = 1, dm_F_FORMAT, dm_F_RESIZE, dm_F_TABLE, dm_F_LABEL };
enum { dm_M_INFO, dm_M_RUN, dm_M_CHECK };
static long long dm_g_form_lo, dm_g_form_hi, dm_g_form_free_start, dm_g_form_free_sectors, dm_g_form_min_kb; // limites de la operacion

static uint64_t dm_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}
static int dm_slen_(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void dm_scpy(char *d, const char *s, int cap) { int i = 0; for (; s[i] && i < cap - 1; i++) d[i] = s[i]; d[i] = 0; }
static int dm_seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static long long dm_atoll_(const char *s) { long long v = 0; int neg = 0; if (*s == '-') { neg = 1; s++; } while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return neg ? -v : v; }
static void dm_lltoa_(long long v, char *o) {
  char t[24]; int n = 0, neg = v < 0; if (neg) v = -v;
  if (!v) t[n++] = '0';
  while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
  int k = 0; if (neg) o[k++] = '-';
  for (int i = n - 1; i >= 0; i--) o[k++] = t[i];
  o[k] = 0;
}
static void dm_sadd(char *d, const char *s, int cap) { int n = dm_slen_(d); dm_scpy(d + n, s, cap - n); }
static void dm_fmt_kb(long long kb, char *o, int cap) {   // 1536 -> "1,5 MiB"
  const char *u[] = {"KiB", "MiB", "GiB", "TiB"};
  long long v = kb * 10; int i = 0;
  while (v >= 10240 && i < 3) { v /= 1024; i++; }
  char t[24], d[4];
  dm_lltoa_(v / 10, t);
  if (i > 0 && v % 10) { d[0] = ','; d[1] = (char)('0' + v % 10); d[2] = 0; dm_sadd(t, d, sizeof(t)); }
  o[0] = 0; dm_sadd(o, t, cap); dm_sadd(o, " ", cap); dm_sadd(o, u[i], cap);
}
static void dm_fmt_sect(long long sec, char *o, int cap) { dm_fmt_kb(sec / 2, o, cap); }

static int dm_read_file_(const char *path, char *buf, int cap) {
  int fd = open(path, 0);
  if (fd < 0) return -1;
  long n = read(fd, buf, (unsigned long)cap - 1);
  close(fd);
  if (n < 0) return -1;
  buf[n] = 0;
  return (int)n;
}
// Ejecuta aurora-disk con argumentos y espera; la salida va a `out`.
static int dm_run_capture(char *const argv[], const char *out) {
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
static int dm_tokens(char *line, char **tk, int max) {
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
static const char *dm_dash(const char *s) { return dm_seq(s, "-") ? "" : s; }
static void dm_build_segs(void) {
  dm_g_ns = 0;
  for (int i = 0; i < dm_g_np && dm_g_ns < dm_MAX_SEGS; i++)
    if (dm_g_parts[i].disk == dm_g_sd && !dm_seq(dm_g_parts[i].fs, "extended")) dm_g_seg[dm_g_ns++] = (dm_seg_t){0, i, dm_g_parts[i].start, dm_g_parts[i].sectors};
  for (int i = 0; i < dm_g_nf && dm_g_ns < dm_MAX_SEGS; i++)
    if (dm_g_free[i].disk == dm_g_sd) dm_g_seg[dm_g_ns++] = (dm_seg_t){1, i, dm_g_free[i].start, dm_g_free[i].sectors};
  for (int i = 1; i < dm_g_ns; i++) {   // por posicion
    dm_seg_t k = dm_g_seg[i]; int j = i - 1;
    while (j >= 0 && dm_g_seg[j].start > k.start) { dm_g_seg[j + 1] = dm_g_seg[j]; j--; }
    dm_g_seg[j + 1] = k;
  }
  if (dm_g_sel >= dm_g_ns) dm_g_sel = -1;
}
static void dm_load_disks(void) {
  static char buf[16384];
  char *argv[] = {"/usr/sbin/aurora-disk", "list", NULL};
  dm_run_capture(argv, "/run/aurora-disklist.txt");
  int n = dm_read_file_("/run/aurora-disklist.txt", buf, sizeof(buf));
  char keep[16]; dm_scpy(keep, dm_g_nd > 0 ? dm_g_disks[dm_g_sd].name : "", sizeof(keep));
  dm_g_nd = dm_g_np = dm_g_nf = 0;
  if (n <= 0) { dm_g_ns = 0; return; }
  for (char *p = buf; *p;) {
    char *e = p; while (*e && *e != '\n') e++;
    char sv = *e; *e = 0;
    char *tk[16]; int k = dm_tokens(p, tk, 16);
    if (k >= 4 && tk[0][0] == 'D' && dm_g_nd < dm_MAX_DISKS) {
      dm_disk_t *d = &dm_g_disks[dm_g_nd++];
      dm_scpy(d->name, tk[1], sizeof(d->name)); d->bytes = dm_atoll_(tk[2]); dm_scpy(d->table, tk[3], sizeof(d->table));
    } else if (k >= 11 && tk[0][0] == 'P' && dm_g_np < dm_MAX_PARTS && dm_g_nd > 0) {
      dm_part_t *q = &dm_g_parts[dm_g_np++];
      q->disk = dm_g_nd - 1; q->num = (int)dm_atoll_(tk[2]); q->start = dm_atoll_(tk[3]); q->sectors = dm_atoll_(tk[4]);
      dm_scpy(q->fs, dm_dash(tk[5]), sizeof(q->fs)); dm_scpy(q->label, dm_dash(tk[6]), sizeof(q->label));
      q->used_kb = dm_atoll_(tk[8]); dm_scpy(q->mount, dm_dash(tk[9]), sizeof(q->mount)); dm_scpy(q->type, dm_dash(tk[10]), sizeof(q->type));
      dm_scpy(q->dev, "/dev/", sizeof(q->dev)); dm_sadd(q->dev, dm_g_disks[q->disk].name, sizeof(q->dev));
      { char nn[12]; dm_lltoa_(q->num, nn);
        const char *dn = dm_g_disks[q->disk].name;
        if ((dn[0] == 'n' && dn[1] == 'v') || (dn[0] == 'm' && dn[1] == 'm')) dm_sadd(q->dev, "p", sizeof(q->dev));
        dm_sadd(q->dev, nn, sizeof(q->dev)); }
    } else if (k >= 4 && tk[0][0] == 'F' && dm_g_nf < dm_MAX_PARTS && dm_g_nd > 0) {
      dm_g_free[dm_g_nf++] = (dm_free_t){dm_g_nd - 1, dm_atoll_(tk[2]), dm_atoll_(tk[3])};
    }
    *e = sv; p = sv ? e + 1 : e;
  }
  dm_g_sd = 0;
  for (int i = 0; i < dm_g_nd; i++) if (dm_seq(dm_g_disks[i].name, keep)) dm_g_sd = i;
  dm_g_sel = -1;
  dm_build_segs();
}

// ---- lanzar operaciones ----
static void dm_q_clear(void) { dm_g_qn = dm_g_qi = 0; }
static dm_cmd_t *dm_q_add(const char *desc) {
  dm_cmd_t *c = &dm_g_q[dm_g_qn++];
  c->n = 0; dm_scpy(c->desc, desc, sizeof(c->desc));
  dm_scpy(c->a[c->n++], "/usr/sbin/aurora-disk", 96);
  return c;
}
static void dm_c_arg(dm_cmd_t *c, const char *s) { if (c->n < 6) dm_scpy(c->a[c->n++], s, 96); }
static void dm_c_argn(dm_cmd_t *c, long long v) { char t[24]; dm_lltoa_(v, t); dm_c_arg(c, t); }
static void dm_q_start_current(void) {
  dm_cmd_t *c = &dm_g_q[dm_g_qi];
  char *argv[8]; for (int i = 0; i < c->n; i++) argv[i] = c->a[i]; argv[c->n] = NULL;
  unlink("/run/aurora-disk.progress");
  dm_g_pct = 1; dm_scpy(dm_g_msg, c->desc, sizeof(dm_g_msg));
  int pid = fork();
  if (pid == 0) {
    int fd = openat(-100, "/run/aurora-disk.out", 01 | 0100 | 01000, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    execv(argv[0], argv);
    _exit(127);
  }
  dm_g_pid = pid; dm_g_running = 1; dm_g_failed = 0; dm_g_done_msg = 0;
}
static void dm_q_run(void) { dm_g_qi = 0; dm_q_start_current(); dm_g_dirty = 1; }
static void dm_poll_op(void) {
  char b[256];
  if (dm_read_file_("/run/aurora-disk.progress", b, sizeof(b)) > 0) {
    int neg = b[0] == '-', i = neg ? 1 : 0, v = 0;
    while (b[i] >= '0' && b[i] <= '9') v = v * 10 + (b[i++] - '0');
    while (b[i] == ' ') i++;
    int l = dm_slen_(b + i); while (l > 0 && (b[i + l - 1] == '\n' || b[i + l - 1] == '\r')) b[i + --l] = 0;
    if (neg) { dm_g_failed = 1; dm_scpy(dm_g_msg, b + i, sizeof(dm_g_msg)); }
    else { dm_g_pct = v; dm_scpy(dm_g_msg, b + i, sizeof(dm_g_msg)); }
  }
  if (dm_g_pid > 0) {
    int st = 0;
    if (c_waitpid(dm_g_pid, &st, 1) == dm_g_pid) {
      dm_g_pid = -1;
      if (st != 0 || dm_g_failed) {
        dm_g_failed = 1;
        if (!dm_g_msg[0] || !dm_g_failed) dm_scpy(dm_g_msg, "La operacion ha fallado", sizeof(dm_g_msg));
        dm_g_running = 0; dm_g_done_msg = 1; dm_load_disks();
      } else if (dm_g_qi + 1 < dm_g_qn) { dm_g_qi++; dm_q_start_current(); }
      else { dm_g_running = 0; dm_g_done_msg = 1; dm_g_pct = 100; dm_load_disks(); }
    }
  }
  dm_g_dirty = 1;
}

// ---- formularios ----
static void dm_form_open(int kind, const char *title, const char *ok) {
  memset(&dm_g_form, 0, sizeof(dm_g_form));
  dm_g_form.open = 1; dm_g_form.kind = kind; dm_scpy(dm_g_form.title, title, sizeof(dm_g_form.title)); dm_scpy(dm_g_form.ok, ok, sizeof(dm_g_form.ok));
}
static void dm_form_field(const char *label, const char *init) {
  int i = dm_g_form.nf++; dm_scpy(dm_g_form.flabel[i], label, sizeof(dm_g_form.flabel[i])); dm_scpy(dm_g_form.fbuf[i], init, sizeof(dm_g_form.fbuf[i]));
}
static void dm_form_choices(const char *title, const char **list, int n, int def) {
  dm_g_form.has_choice = 1; dm_g_form.nchoice = n; dm_g_form.choice = def; dm_scpy(dm_g_form.ctitle, title, sizeof(dm_g_form.ctitle));
  for (int i = 0; i < n && i < 6; i++) dm_g_form.choices[i] = list[i];
}
static const char *dm_k_fs[] = {"ext4", "ext3", "ext2", "fat32", "Sin formatear"};
static const char *dm_k_fs_cmd[] = {"ext4", "ext3", "ext2", "fat32", "none"};
static const char *dm_k_tab[] = {"GPT (recomendada)", "DOS (MBR)"};
static const char *dm_k_tab_cmd[] = {"gpt", "dos"};

static const dm_part_t *dm_sel_part(void) { return (dm_g_sel >= 0 && dm_g_seg[dm_g_sel].kind == 0) ? &dm_g_parts[dm_g_seg[dm_g_sel].ref] : NULL; }
static const dm_free_t *dm_sel_free(void) { return (dm_g_sel >= 0 && dm_g_seg[dm_g_sel].kind == 1) ? &dm_g_free[dm_g_seg[dm_g_sel].ref] : NULL; }
static void dm_part_name(const dm_part_t *q, char *o, int cap) { o[0] = 0; dm_sadd(o, q->dev, cap); }

static void dm_modal_open(const char *title, const char *l0, const char *l1, int action, const char *b0, const char *b1, const char *b2) {
  memset(&dm_g_modal, 0, sizeof(dm_g_modal));
  dm_g_modal.open = 1; dm_g_modal.action = action;
  dm_scpy(dm_g_modal.title, title, sizeof(dm_g_modal.title)); dm_scpy(dm_g_modal.line[0], l0, 120); dm_scpy(dm_g_modal.line[1], l1 ? l1 : "", 120);
  const char *bs[3] = {b0, b1, b2};
  for (int i = 0; i < 3; i++) if (bs[i]) dm_scpy(dm_g_modal.btn[dm_g_modal.nbtn++], bs[i], 24);
}
static void dm_msg_box(const char *h, const char *b) { dm_modal_open(h, b, "", dm_M_INFO, "Aceptar", 0, 0); }
static void dm_confirm_run(const char *title, const char *l0, const char *l1, const char *ok) { dm_modal_open(title, l0, l1, dm_M_RUN, "Cancelar", ok, 0); }

static void dm_do_new(void) {
  const dm_free_t *f = dm_sel_free();
  if (!f) return;
  if (dm_seq(dm_g_disks[dm_g_sd].table, "none")) { dm_msg_box("Sin tabla de particiones", "Este disco no tiene tabla. Usa «Tabla nueva» primero."); return; }
  dm_form_open(dm_F_NEW, "Nueva partición", "Crear");
  dm_g_form_free_start = f->start; dm_g_form_free_sectors = f->sectors;
  dm_form_field("Espacio libre antes (MiB)", "0");
  char t[24]; dm_lltoa_(f->sectors / dm_SECT_MIB, t);
  dm_form_field("Tamaño (MiB)", t);
  dm_form_field("Etiqueta", "");
  dm_form_choices("Sistema de archivos", dm_k_fs, 5, 0);
  char h[120] = "Hueco libre: "; char s[24]; dm_lltoa_(f->sectors / dm_SECT_MIB, s); dm_sadd(h, s, sizeof(h)); dm_sadd(h, " MiB", sizeof(h));
  dm_scpy(dm_g_form.hint[0], h, sizeof(dm_g_form.hint[0]));
  dm_g_form.focus = 1;
}
static void dm_do_delete(void) {
  const dm_part_t *q = dm_sel_part();
  if (!q) return;
  if (q->mount[0]) { dm_msg_box("Partición montada", "Desmóntala antes de borrarla."); return; }
  char b[200] = "Se borrará "; dm_sadd(b, q->dev, sizeof(b)); dm_sadd(b, " con todos sus datos.", sizeof(b));
  dm_q_clear(); dm_cmd_t *c = dm_q_add("Borrando la partición");
  dm_c_arg(c, "delete"); dm_c_arg(c, q->dev);
  dm_confirm_run("¿Borrar la partición?", b, "No se puede deshacer.", "Borrar");
}
static void dm_do_format(void) {
  const dm_part_t *q = dm_sel_part();
  if (!q) return;
  if (q->mount[0]) { dm_msg_box("Partición montada", "Desmóntala antes de formatearla."); return; }
  dm_form_open(dm_F_FORMAT, "Formatear partición", "Formatear");
  dm_form_field("Etiqueta", q->label);
  dm_form_choices("Sistema de archivos", dm_k_fs, 4, 0);
  dm_scpy(dm_g_form.hint[0], "Se perderán todos los datos de la partición.", sizeof(dm_g_form.hint[0]));
}
static void dm_do_resize(void) {
  const dm_part_t *q = dm_sel_part();
  if (!q) return;
  if (q->mount[0]) { dm_msg_box("Partición montada", "Desmóntala antes de redimensionarla o moverla."); return; }
  int ext = dm_seq(q->fs, "ext2") || dm_seq(q->fs, "ext3") || dm_seq(q->fs, "ext4");
  // Limites: del final de la particion anterior al inicio de la siguiente.
  long long lo = 2048, hi = dm_g_disks[dm_g_sd].bytes / 512 / 2048 * 2048 - 2048;
  for (int i = 0; i < dm_g_np; i++) {
    if (dm_g_parts[i].disk != dm_g_sd || &dm_g_parts[i] == q) continue;
    long long e = dm_g_parts[i].start + dm_g_parts[i].sectors;
    if (e <= q->start && e > lo) lo = (e + 2047) / 2048 * 2048;
    if (dm_g_parts[i].start >= q->start + q->sectors && dm_g_parts[i].start < hi) hi = dm_g_parts[i].start;
  }
  dm_g_form_lo = lo; dm_g_form_hi = hi; dm_g_form_min_kb = 1024;
  if (ext) {
    char *argv[] = {"/usr/sbin/aurora-disk", "minsize", (char *)q->dev, NULL};
    char b[128];
    dm_run_capture(argv, "/run/aurora-min.txt");
    if (dm_read_file_("/run/aurora-min.txt", b, sizeof(b)) > 0 && b[0] == 'm') dm_g_form_min_kb = dm_atoll_(b + 7);
    else { dm_msg_box("No se puede redimensionar", "El sistema de archivos tiene errores o está en uso. Repáralo con «Comprobar»."); return; }
  }
  dm_form_open(dm_F_RESIZE, "Redimensionar o mover", "Aplicar");
  char t[24];
  dm_lltoa_(q->start / dm_SECT_MIB, t); dm_form_field("Inicio (MiB)", t);
  dm_lltoa_(q->sectors / dm_SECT_MIB, t); dm_form_field("Tamaño (MiB)", t);
  char h[120] = "Inicio entre "; dm_lltoa_(lo / dm_SECT_MIB, t); dm_sadd(h, t, sizeof(h)); dm_sadd(h, " y ", sizeof(h));
  dm_lltoa_((hi - q->sectors) / dm_SECT_MIB, t); dm_sadd(h, t, sizeof(h)); dm_sadd(h, " MiB", sizeof(h));
  dm_scpy(dm_g_form.hint[0], h, sizeof(dm_g_form.hint[0]));
  dm_scpy(h, "Tamaño entre ", sizeof(h)); dm_lltoa_((dm_g_form_min_kb + 1023) / 1024, t); dm_sadd(h, t, sizeof(h)); dm_sadd(h, " y ", sizeof(h));
  dm_lltoa_((hi - q->start) / dm_SECT_MIB, t); dm_sadd(h, t, sizeof(h)); dm_sadd(h, " MiB (si no se mueve)", sizeof(h));
  dm_scpy(dm_g_form.hint[1], h, sizeof(dm_g_form.hint[1]));
  dm_scpy(dm_g_form.hint[2], (q->fs[0] && !ext) ? "Este sistema de archivos solo se puede mover, no cambiar de tamaño." : "Mover copia los datos: no apagues el equipo.", sizeof(dm_g_form.hint[2]));
  dm_g_form.focus = 1;
}
static void dm_do_check(void) {
  const dm_part_t *q = dm_sel_part();
  if (!q) return;
  if (q->mount[0]) { dm_msg_box("Partición montada", "Desmóntala antes de comprobarla."); return; }
  dm_modal_open("Comprobar el sistema de archivos", "«Comprobar» solo mira; «Reparar» corrige los errores", "que encuentre.", dm_M_CHECK, "Cancelar", "Comprobar", "Reparar");
}
static void dm_do_label(void) {
  const dm_part_t *q = dm_sel_part();
  if (!q) return;
  dm_form_open(dm_F_LABEL, "Etiqueta de la partición", "Cambiar");
  dm_form_field("Nueva etiqueta (solo ext2/3/4)", q->label);
  dm_g_form.focus = 0;
}
static void dm_do_mount(void) {
  const dm_part_t *q = dm_sel_part();
  if (!q) return;
  dm_q_clear();
  if (q->mount[0]) { dm_cmd_t *c = dm_q_add("Desmontando"); dm_c_arg(c, "umount"); dm_c_arg(c, q->dev); }
  else { dm_cmd_t *c = dm_q_add("Montando"); dm_c_arg(c, "mount"); dm_c_arg(c, q->dev); }
  dm_q_run();
}
static void dm_do_table(void) {
  dm_form_open(dm_F_TABLE, "Tabla de particiones nueva", "Crear tabla");
  dm_form_choices("Tipo de tabla", dm_k_tab, 2, 0);
  dm_scpy(dm_g_form.hint[0], "BORRA todas las particiones del disco.", sizeof(dm_g_form.hint[0]));
}

static void dm_form_accept(void) {
  dm_form_t *f = &dm_g_form;
  if (f->kind == dm_F_NEW) {
    long long before = dm_atoll_(f->fbuf[0]), size = dm_atoll_(f->fbuf[1]);
    long long freem = dm_g_form_free_sectors / dm_SECT_MIB;
    if (before < 0 || size < 1 || before + size > freem) { dm_scpy(f->hint[2], "Los tamaños no caben en el hueco libre.", sizeof(f->hint[2])); return; }
    long long s = dm_g_form_free_start + before * dm_SECT_MIB, e = s + size * dm_SECT_MIB - 1;
    f->open = 0;
    dm_q_clear(); dm_cmd_t *c = dm_q_add("Creando la partición");
    dm_c_arg(c, "create"); dm_c_arg(c, dm_g_disks[dm_g_sd].name); dm_c_argn(c, s); dm_c_argn(c, e);
    dm_c_arg(c, dm_k_fs_cmd[f->choice]); if (f->fbuf[2][0]) dm_c_arg(c, f->fbuf[2]);
    dm_q_run();
  } else if (f->kind == dm_F_FORMAT) {
    const dm_part_t *q = dm_sel_part(); if (!q) { f->open = 0; return; }
    char b[160] = "Se borrarán todos los datos de "; dm_sadd(b, q->dev, sizeof(b)); dm_sadd(b, ".", sizeof(b));
    f->open = 0;
    dm_q_clear(); dm_cmd_t *c = dm_q_add("Formateando la partición");
    dm_c_arg(c, "format"); dm_c_arg(c, q->dev); dm_c_arg(c, dm_k_fs_cmd[f->choice]); if (f->fbuf[0][0]) dm_c_arg(c, f->fbuf[0]);
    dm_confirm_run("¿Formatear la partición?", b, "No se puede deshacer.", "Formatear");
  } else if (f->kind == dm_F_RESIZE) {
    const dm_part_t *q = dm_sel_part(); if (!q) { f->open = 0; return; }
    long long ns = dm_atoll_(f->fbuf[0]) * dm_SECT_MIB, nz = dm_atoll_(f->fbuf[1]) * dm_SECT_MIB;
    int ext = dm_seq(q->fs, "ext2") || dm_seq(q->fs, "ext3") || dm_seq(q->fs, "ext4");
    if (ns < dm_g_form_lo || ns + nz > dm_g_form_hi || nz < dm_g_form_min_kb * 2) { dm_scpy(f->hint[2], "Valores fuera de los límites indicados.", sizeof(f->hint[2])); return; }
    int moves = ns != q->start, resizes = nz != q->sectors;
    if (!moves && !resizes) { f->open = 0; return; }
    if (resizes && q->fs[0] && !ext) { dm_scpy(f->hint[2], "Este sistema de archivos no se puede redimensionar.", sizeof(f->hint[2])); return; }
    if (moves && ns + q->sectors > dm_g_form_hi) { dm_scpy(f->hint[2], "Al mover no cabe con el tamaño actual: reduce primero.", sizeof(f->hint[2])); return; }
    char b[200] = "Se va a "; dm_sadd(b, moves ? "mover " : "redimensionar ", sizeof(b)); dm_sadd(b, q->dev, sizeof(b)); dm_sadd(b, ".", sizeof(b));
    f->open = 0;
    dm_q_clear();
    char dev[24]; dm_scpy(dev, q->dev, sizeof(dev));
    int shrink = nz < q->sectors;
    if (resizes && shrink) { dm_cmd_t *c = dm_q_add("Reduciendo la partición"); dm_c_arg(c, "resize"); dm_c_arg(c, dev); dm_c_argn(c, nz); }
    if (moves) { dm_cmd_t *c = dm_q_add("Moviendo la partición"); dm_c_arg(c, "move"); dm_c_arg(c, dev); dm_c_argn(c, ns); }
    if (resizes && !shrink) { dm_cmd_t *c = dm_q_add("Ampliando la partición"); dm_c_arg(c, "resize"); dm_c_arg(c, dev); dm_c_argn(c, nz); }
    dm_confirm_run("¿Aplicar el cambio?", b, "Haz copia de lo importante: un corte de luz puede dejar los datos inservibles.", "Aplicar");
  } else if (f->kind == dm_F_LABEL) {
    const dm_part_t *q = dm_sel_part(); if (!q) { f->open = 0; return; }
    f->open = 0;
    dm_q_clear(); dm_cmd_t *c = dm_q_add("Cambiando la etiqueta");
    dm_c_arg(c, "label"); dm_c_arg(c, q->dev); dm_c_arg(c, f->fbuf[0]); dm_q_run();
  } else if (f->kind == dm_F_TABLE) {
    char b[200] = "Se borrarán TODAS las particiones y datos de "; dm_sadd(b, dm_g_disks[dm_g_sd].name, sizeof(b)); dm_sadd(b, ".", sizeof(b));
    f->open = 0;
    dm_q_clear(); dm_cmd_t *c = dm_q_add("Creando la tabla de particiones");
    dm_c_arg(c, "mktable"); dm_c_arg(c, dm_g_disks[dm_g_sd].name); dm_c_arg(c, dm_k_tab_cmd[f->choice]);
    dm_confirm_run("¿Crear una tabla nueva?", b, "No se puede deshacer.", "Borrar disco");
  }
}

// ---- dibujo ----
static uint32_t dm_fs_color(const char *fs) {
  if (dm_seq(fs, "linux-swap")) return 0xFFFF6A3D;
  if (dm_seq(fs, "ext4") || dm_seq(fs, "ext3") || dm_seq(fs, "ext2")) return 0xFF4C8DFF;
  if (dm_seq(fs, "vfat") || dm_seq(fs, "fat32") || dm_seq(fs, "fat16")) return 0xFFFFB84D;
  if (dm_seq(fs, "ntfs") || dm_seq(fs, "exfat")) return 0xFF9B7BFF;
  if (dm_seq(fs, "swap")) return 0xFFFF6A3D;
  return 0xFF8A8F98;
}
static const char *dm_type_name(const char *t) {
  static const struct { const char *id, *name; } k[] = {
    {"21686148-6449-6E6F-744E-656564454649", "BIOS boot"}, {"C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "EFI (ESP)"},
    {"0657FD6D-A4AB-43C4-84E5-0933C84B4F4F", "swap"}, {"E3C9E316-0B5C-4DB8-817D-F92DF00215AE", "Reservada MS"},
    {"EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", "Datos básicos"}, {"0FC63DAF-8483-4772-8E79-3D69D8477DE4", "Linux"},
    {"83", "Linux"}, {"82", "swap"}, {"c", "FAT32"}, {"b", "FAT32"}, {"7", "NTFS/exFAT"}, {"ef", "EFI (ESP)"}, {"ee", "GPT protectora"}};
  for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) if (dm_seq(t, k[i].id)) return k[i].name;
  return t[0] ? "sin formato" : "-";
}
static void dm_txt(int x, int y, const char *s, uint32_t c, int bold) { aui_text(&dm_g_cv, x, y, s, c, bold ? dm_g_fb : dm_g_f); }
static int dm_tw(const char *s, int bold) { return ui_text_width(bold ? dm_g_fb : dm_g_f, s); }
static void dm_ctxt(int x, int y, int w, int h, const char *s, uint32_t c, int bold) { aui_text_centered(&dm_g_cv, x, y, w, h, s, c, bold ? dm_g_fb : dm_g_f); }
static void dm_clip_txt(int x, int y, int w, const char *s, uint32_t c, int bold) {
  char t[96]; dm_scpy(t, s, sizeof(t));
  while (t[0] && dm_tw(t, bold) > w) t[dm_slen_(t) - 1] = 0;
  dm_txt(x, y, t, c, bold);
}
typedef struct { int x, y, w, h; } dm_rc_t;
static int dm_hit(dm_rc_t r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }
static dm_rc_t dm_g_tb[9]; static int dm_g_tb_on[9]; static const char *dm_k_tb[] = {"Nueva", "Borrar", "Formatear", "Redim./Mover", "Comprobar", "Etiqueta", "Montar", "Tabla nueva", "Actualizar"};
static dm_rc_t dm_g_side[dm_MAX_DISKS], dm_g_bar_seg[dm_MAX_SEGS], dm_g_row[dm_MAX_SEGS];
static dm_rc_t dm_g_f_ok, dm_g_f_cancel, dm_g_f_field[dm_MAXF], dm_g_f_choice[6], dm_g_op_ok, dm_g_m_btn[3], dm_g_back;

static void dm_button(dm_rc_t r, const char *s, int enabled, int primary) {
  uint32_t bg = primary ? 0xFF3EE89B : dm_P->field, fg = primary ? 0xFF04261A : (enabled ? dm_P->text : dm_P->dim);
  aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 9, bg);
  dm_ctxt(r.x, r.y, r.w, r.h, s, fg, 1);
}
// Oscurece lo que hay debajo de una hoja (el contenido sigue visible).
static void dm_dim(void) {
  uint32_t n = (uint32_t)dm_g_cv.w * (uint32_t)dm_g_cv.h;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t c = dm_g_cv.px[i];
    dm_g_cv.px[i] = 0xFF000000u | ((((c >> 16) & 0xFF) * 40 / 100) << 16) | ((((c >> 8) & 0xFF) * 40 / 100) << 8) | ((c & 0xFF) * 40 / 100);
  }
}
static void dm_draw_form(void) {
  dm_form_t *f = &dm_g_form;
  dm_dim();
  int fw = 520, nrows = f->nf + (f->has_choice ? 1 : 0);
  int fh = 120 + nrows * 66 + 3 * 22 + 40;
  int x = (dm_g_cv.w - fw) / 2, y = (dm_g_cv.h - fh) / 2;
  aui_fill_round(&dm_g_cv, x - 1, y - 1, fw + 2, fh + 2, 17, dm_P->line);
  aui_fill_round(&dm_g_cv, x, y, fw, fh, 16, dm_P->panel);
  dm_txt(x + 28, y + 24, f->title, dm_P->text, 1);
  int cy = y + 68;
  for (int i = 0; i < f->nf; i++) {
    dm_txt(x + 28, cy, f->flabel[i], dm_P->dim, 0);
    dm_rc_t r = {x + 28, cy + 22, fw - 56, 34}; dm_g_f_field[i] = r;
    aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 8, f->focus == i ? 0xFF3EE89B : dm_P->line);
    aui_fill_round(&dm_g_cv, r.x + 1, r.y + 1, r.w - 2, r.h - 2, 7, dm_P->field);
    dm_txt(r.x + 12, r.y + 8, f->fbuf[i], dm_P->text, 0);
    if (f->focus == i && ((dm_now_ms() / 500) & 1)) aui_fill(&dm_g_cv, r.x + 12 + dm_tw(f->fbuf[i], 0), r.y + 7, 2, 20, dm_P->text);
    cy += 66;
  }
  if (f->has_choice) {
    dm_txt(x + 28, cy, f->ctitle, dm_P->dim, 0);
    int bx = x + 28;
    for (int i = 0; i < f->nchoice; i++) {
      int w = dm_tw(f->choices[i], 1) + 28;
      dm_rc_t r = {bx, cy + 22, w, 34}; dm_g_f_choice[i] = r;
      aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 9, i == f->choice ? 0xFF3EE89B : dm_P->field);
      dm_ctxt(r.x, r.y, r.w, r.h, f->choices[i], i == f->choice ? 0xFF04261A : dm_P->text, 1);
      bx += w + 8;
    }
    cy += 66;
  }
  for (int i = 0; i < 3; i++) if (f->hint[i][0]) dm_txt(x + 28, cy + i * 22, f->hint[i], i == 2 ? 0xFFFF6A3D : dm_P->dim, 0);
  dm_g_f_cancel = (dm_rc_t){x + fw - 28 - 220 - 12 - 120, y + fh - 62, 120, 40};
  dm_g_f_ok = (dm_rc_t){x + fw - 28 - 220, y + fh - 62, 220, 40};
  dm_button(dm_g_f_cancel, "Cancelar", 1, 0);
  dm_button(dm_g_f_ok, f->ok, 1, 1);
}
static void dm_draw_running(void) {
  dm_dim();
  int fw = 560, fh = dm_g_done_msg && dm_g_failed ? 260 : 220;
  int x = (dm_g_cv.w - fw) / 2, y = (dm_g_cv.h - fh) / 2;
  aui_fill_round(&dm_g_cv, x - 1, y - 1, fw + 2, fh + 2, 17, dm_P->line);
  aui_fill_round(&dm_g_cv, x, y, fw, fh, 16, dm_P->panel);
  if (dm_g_running) {
    dm_txt(x + 32, y + 28, dm_g_q[dm_g_qi].desc, dm_P->text, 1);
    dm_txt(x + 32, y + 62, dm_g_msg, dm_P->dim, 0);
    aui_fill_round(&dm_g_cv, x + 32, y + 110, fw - 64, 10, 5, dm_P->line);
    int w = (fw - 64) * dm_g_pct / 100; if (w > 10) aui_fill_round(&dm_g_cv, x + 32, y + 110, w, 10, 5, 0xFF3EE89B);
    char pc[16]; dm_lltoa_(dm_g_pct, pc); dm_sadd(pc, " %", sizeof(pc));
    dm_txt(x + 32, y + 136, pc, dm_P->text, 0);
    dm_txt(x + 32, y + 168, "No apagues ni desconectes el equipo.", dm_P->dim, 0);
  } else {
    dm_txt(x + 32, y + 28, dm_g_failed ? "La operación ha fallado" : "Listo", dm_g_failed ? 0xFFFF6A3D : dm_P->text, 1);
    dm_clip_txt(x + 32, y + 66, fw - 64, dm_g_msg, dm_P->text, 0);
    if (dm_g_failed) {
      static char lb[2048]; int n = dm_read_file_("/run/aurora-disk.log", lb, sizeof(lb));
      if (n > 0) {
        char *ln[3]; int cnt = 0;
        for (int i = 0; i < n;) { char *e = lb + i; while (lb[i] && lb[i] != '\n') i++; if (lb[i]) lb[i++] = 0; if (!*e) continue; if (cnt == 3) { ln[0] = ln[1]; ln[1] = ln[2]; cnt = 2; } ln[cnt++] = e; }
        for (int k = 0; k < cnt; k++) dm_clip_txt(x + 32, y + 104 + k * 22, fw - 64, ln[k], dm_P->dim, 0);
      }
    }
    dm_g_op_ok = (dm_rc_t){x + fw - 32 - 140, y + fh - 62, 140, 40};
    dm_button(dm_g_op_ok, "Aceptar", 1, 1);
  }
}
static void dm_draw_modal(void) {
  dm_modal_t *m = &dm_g_modal;
  dm_dim();
  int fw = 560, fh = 190;
  int x = (dm_g_cv.w - fw) / 2, y = (dm_g_cv.h - fh) / 2;
  aui_fill_round(&dm_g_cv, x - 1, y - 1, fw + 2, fh + 2, 17, dm_P->line);
  aui_fill_round(&dm_g_cv, x, y, fw, fh, 16, dm_P->panel);
  dm_txt(x + 28, y + 24, m->title, dm_P->text, 1);
  dm_txt(x + 28, y + 64, m->line[0], dm_P->text, 0);
  if (m->line[1][0]) dm_txt(x + 28, y + 88, m->line[1], dm_P->dim, 0);
  int bx = x + fw - 28;
  for (int i = m->nbtn - 1; i >= 0; i--) {
    int w = dm_tw(m->btn[i], 1) + 36; if (w < 110) w = 110;
    bx -= w; dm_g_m_btn[i] = (dm_rc_t){bx, y + fh - 60, w, 40};
    dm_button(dm_g_m_btn[i], m->btn[i], 1, i == m->nbtn - 1);
    bx -= 10;
  }
}
static void dm_draw(void) {
  int W = dm_g_cv.w, H = dm_g_cv.h;
  aui_fill(&dm_g_cv, 0, 0, W, H, dm_P->bg);
  // Barra lateral: discos
  aui_fill(&dm_g_cv, 0, 0, dm_SIDE_W, H, dm_P->panel);
  aui_fill(&dm_g_cv, dm_SIDE_W - 1, 0, 1, H, dm_P->line);
  dm_txt(18, 18, "Discos", dm_P->dim, 1);
  for (int i = 0; i < dm_g_nd; i++) {
    dm_rc_t r = {8, 50 + i * 66, dm_SIDE_W - 16, 58}; dm_g_side[i] = r;
    if (i == dm_g_sd) aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 12, dm_P->field);
    char sz[32]; dm_fmt_kb(dm_g_disks[i].bytes / 1024, sz, sizeof(sz));
    dm_txt(r.x + 12, r.y + 8, dm_g_disks[i].name, dm_P->text, 1);
    char l2[64]; dm_scpy(l2, sz, sizeof(l2)); dm_sadd(l2, "  -  ", sizeof(l2));
    dm_sadd(l2, dm_seq(dm_g_disks[i].table, "none") ? "sin tabla" : dm_g_disks[i].table, sizeof(l2));
    dm_txt(r.x + 12, r.y + 31, l2, dm_P->dim, 0);
  }
  if (!dm_g_nd) dm_txt(18, 56, "Sin discos", dm_P->dim, 0);
  if (dm_g_embedded) {
    dm_g_back = (dm_rc_t){10, H - 54, dm_SIDE_W - 20, 42};
    dm_button(dm_g_back, "Volver al instalador", !dm_g_running, 0);
  }
  int cx = dm_SIDE_W + 20, cw = W - dm_SIDE_W - 40;
  // Barra de herramientas (en varias filas si no cabe)
  const dm_part_t *q = dm_sel_part(); const dm_free_t *fr = dm_sel_free();
  int bx = cx, by = 14;
  for (int i = 0; i < 9; i++) {
    const char *lb = dm_k_tb[i];
    if (i == 6) lb = (q && q->mount[0]) ? "Desmontar" : "Montar";
    int on = 0;
    switch (i) {
    case 0: on = fr != NULL; break;
    case 1: case 2: case 3: case 4: case 5: case 6: on = q != NULL; break;
    default: on = dm_g_nd > 0; break;
    }
    if (i == 8) on = 1;
    dm_g_tb_on[i] = on;
    int w = dm_tw(lb, 1) + 22;
    if (bx + w > cx + cw) { bx = cx; by += 40; }
    dm_g_tb[i] = (dm_rc_t){bx, by, w, 34};
    dm_button(dm_g_tb[i], lb, on, 0);
    if (!on) { aui_fill_round(&dm_g_cv, bx, by, w, 34, 9, aui_mix(dm_P->bg, dm_P->field, 150)); dm_ctxt(bx, by, w, 34, lb, dm_P->dim, 1); }
    bx += w + 6;
  }
  int top = by + 48;
  if (dm_g_nd) {
    dm_disk_t *d = &dm_g_disks[dm_g_sd];
    dm_rc_t br = {cx, top, cw, 54};
    aui_fill_round(&dm_g_cv, br.x, br.y, br.w, br.h, 12, dm_P->panel);
    long long total = d->bytes / 512; if (total < 1) total = 1;
    for (int i = 0; i < dm_g_ns; i++) {
      int x0 = br.x + 4 + (int)((long long)(cw - 8) * dm_g_seg[i].start / total);
      int x1 = br.x + 4 + (int)((long long)(cw - 8) * (dm_g_seg[i].start + dm_g_seg[i].sectors) / total);
      if (x1 - x0 < 4) x1 = x0 + 4;
      dm_rc_t r = {x0 + 1, br.y + 5, x1 - x0 - 2, br.h - 10}; dm_g_bar_seg[i] = r;
      uint32_t col = dm_g_seg[i].kind == 0 ? dm_fs_color(dm_g_parts[dm_g_seg[i].ref].fs) : dm_P->line;
      if (i == dm_g_sel) aui_fill_round(&dm_g_cv, r.x - 2, r.y - 2, r.w + 4, r.h + 4, 8, dm_P->text);
      aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 6, dm_g_seg[i].kind == 0 ? aui_mix(dm_P->panel, col, 200) : dm_P->field);
      if (r.w > 56) {
        char lb[48]; if (dm_g_seg[i].kind == 0) dm_scpy(lb, dm_g_parts[dm_g_seg[i].ref].dev + 5, sizeof(lb)); else dm_scpy(lb, "libre", sizeof(lb));
        dm_clip_txt(r.x + 8, r.y + 6, r.w - 12, lb, dm_g_seg[i].kind == 0 ? 0xFF10131A : dm_P->dim, 1);
        char sz[32]; dm_fmt_sect(dm_g_seg[i].sectors, sz, sizeof(sz));
        dm_clip_txt(r.x + 8, r.y + 26, r.w - 12, sz, dm_g_seg[i].kind == 0 ? 0xFF10131A : dm_P->dim, 0);
      }
    }
    // Tabla (columnas proporcionales al ancho)
    int ty = top + 68;
    const char *hd[] = {"Partición", "Sistema", "Etiqueta", "Tamaño", "Usado", "Libre", "Montaje"};
    int hx[7]; { static const int f[7] = {0, 150, 270, 400, 500, 600, 700}; for (int i = 0; i < 7; i++) hx[i] = cw * f[i] / 800; }
    aui_fill(&dm_g_cv, cx, ty + dm_ROW_H, cw, 1, dm_P->line);
    for (int i = 0; i < 7; i++) dm_txt(cx + hx[i] + 8, ty + 6, hd[i], dm_P->dim, 1);
    int ry = ty + dm_ROW_H + 2;
    for (int i = 0; i < dm_g_ns && ry + dm_ROW_H < H - 52; i++, ry += dm_ROW_H) {
      dm_rc_t r = {cx, ry, cw, dm_ROW_H}; dm_g_row[i] = r;
      if (i == dm_g_sel) aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 8, dm_P->field);
      char t[48];
      if (dm_g_seg[i].kind == 0) {
        const dm_part_t *p = &dm_g_parts[dm_g_seg[i].ref];
        aui_fill_round(&dm_g_cv, cx + 8, ry + 9, 12, 12, 3, dm_fs_color(p->fs));
        dm_txt(cx + 28, ry + 5, p->dev + 5, dm_P->text, 0);
        dm_clip_txt(cx + hx[1] + 8, ry + 5, hx[2] - hx[1] - 10, p->fs[0] ? p->fs : dm_type_name(p->type), dm_P->text, 0);
        dm_clip_txt(cx + hx[2] + 8, ry + 5, hx[3] - hx[2] - 10, p->label[0] ? p->label : "-", dm_P->dim, 0);
        dm_fmt_sect(p->sectors, t, sizeof(t)); dm_txt(cx + hx[3] + 8, ry + 5, t, dm_P->text, 0);
        if (p->used_kb >= 0) {
          dm_fmt_kb(p->used_kb, t, sizeof(t)); dm_txt(cx + hx[4] + 8, ry + 5, t, dm_P->text, 0);
          dm_fmt_kb(p->sectors / 2 - p->used_kb, t, sizeof(t)); dm_txt(cx + hx[5] + 8, ry + 5, t, dm_P->text, 0);
        } else { dm_txt(cx + hx[4] + 8, ry + 5, "-", dm_P->dim, 0); dm_txt(cx + hx[5] + 8, ry + 5, "-", dm_P->dim, 0); }
        dm_clip_txt(cx + hx[6] + 8, ry + 5, cw - hx[6] - 12, p->mount[0] ? p->mount : "-", dm_P->dim, 0);
      } else {
        const dm_free_t *f2 = &dm_g_free[dm_g_seg[i].ref];
        aui_fill_round(&dm_g_cv, cx + 8, ry + 9, 12, 12, 3, dm_P->line);
        dm_txt(cx + 28, ry + 5, "Espacio libre", dm_P->dim, 0);
        dm_fmt_sect(f2->sectors, t, sizeof(t)); dm_txt(cx + hx[3] + 8, ry + 5, t, dm_P->dim, 0);
      }
    }
    if (!dm_g_ns) dm_txt(cx + 10, ry + 8, dm_seq(d->table, "none") ? "Disco sin tabla de particiones. Usa «Tabla nueva»." : "El disco está vacío.", dm_P->dim, 0);
    char info[160] = "";
    if (q) { dm_scpy(info, q->dev, sizeof(info)); dm_sadd(info, q->mount[0] ? "  -  montada en " : "  -  sin montar", sizeof(info)); dm_sadd(info, q->mount, sizeof(info)); }
    else if (fr) dm_scpy(info, "Espacio libre: pulsa «Nueva» para crear una partición.", sizeof(info));
    else dm_scpy(info, "Elige una partición o un hueco libre. Las montadas no se pueden modificar.", sizeof(info));
    dm_clip_txt(cx, H - 36, cw, info, dm_P->dim, 0);
  }
  if (dm_g_form.open) dm_draw_form();
  if (dm_g_modal.open) dm_draw_modal();
  if (dm_g_running || dm_g_done_msg) dm_draw_running();
  dm_g_dirty = 0;
}

// ---- entrada ----
static void dm_toolbar_run(int i) {
  switch (i) {
  case 0: dm_do_new(); break; case 1: dm_do_delete(); break; case 2: dm_do_format(); break; case 3: dm_do_resize(); break;
  case 4: dm_do_check(); break; case 5: dm_do_label(); break; case 6: dm_do_mount(); break; case 7: dm_do_table(); break;
  case 8: dm_load_disks(); break;
  }
  dm_g_dirty = 1;
}
static void dm_modal_click(int b) {
  dm_modal_t m = dm_g_modal; dm_g_modal.open = 0; dm_g_dirty = 1;
  if (m.action == dm_M_RUN) { if (b == 1) dm_q_run(); else dm_q_clear(); }
  else if (m.action == dm_M_CHECK && b >= 1) {
    const dm_part_t *q = dm_sel_part(); if (!q) return;
    dm_q_clear(); dm_cmd_t *c = dm_q_add(b == 2 ? "Reparando el sistema de archivos" : "Comprobando el sistema de archivos");
    dm_c_arg(c, "check"); dm_c_arg(c, q->dev); if (b == 2) dm_c_arg(c, "--repair"); dm_q_run();
  }
}
static void dm_on_click(int x, int y) {
  if (dm_g_running) return;
  if (dm_g_done_msg) { if (dm_hit(dm_g_op_ok, x, y)) dm_g_done_msg = 0; dm_g_dirty = 1; return; }
  if (dm_g_modal.open) { for (int i = 0; i < dm_g_modal.nbtn; i++) if (dm_hit(dm_g_m_btn[i], x, y)) { dm_modal_click(i); return; } return; }
  if (dm_g_form.open) {
    dm_form_t *f = &dm_g_form;
    if (dm_hit(dm_g_f_cancel, x, y)) f->open = 0;
    else if (dm_hit(dm_g_f_ok, x, y)) dm_form_accept();
    for (int i = 0; i < f->nf; i++) if (dm_hit(dm_g_f_field[i], x, y)) f->focus = i;
    if (f->has_choice) for (int i = 0; i < f->nchoice; i++) if (dm_hit(dm_g_f_choice[i], x, y)) f->choice = i;
    dm_g_dirty = 1; return;
  }
  if (dm_g_embedded && dm_hit(dm_g_back, x, y)) { dm_g_close = 1; return; }
  for (int i = 0; i < 9; i++) if (dm_g_tb_on[i] && dm_hit(dm_g_tb[i], x, y)) { dm_toolbar_run(i); return; }
  for (int i = 0; i < dm_g_nd; i++) if (dm_hit(dm_g_side[i], x, y)) { dm_g_sd = i; dm_g_sel = -1; dm_build_segs(); dm_g_dirty = 1; return; }
  for (int i = 0; i < dm_g_ns; i++) if (dm_hit(dm_g_bar_seg[i], x, y) || dm_hit(dm_g_row[i], x, y)) { dm_g_sel = i; dm_g_dirty = 1; return; }
}
static void dm_on_char(int c) {
  if (dm_g_running) return;
  if (dm_g_done_msg) { if (c == 10 || c == 13 || c == 27) dm_g_done_msg = 0; dm_g_dirty = 1; return; }
  if (dm_g_modal.open) {
    if (c == 27) dm_modal_click(0);
    else if (c == 10 || c == 13) dm_modal_click(dm_g_modal.nbtn - 1);
    return;
  }
  if (!dm_g_form.open) { if (c == 27 && dm_g_embedded) dm_g_close = 1; return; }
  dm_form_t *f = &dm_g_form;
  if (c == 27) f->open = 0;
  else if (c == 10 || c == 13) dm_form_accept();
  else if (c == 9 && f->nf) f->focus = (f->focus + 1) % f->nf;
  else if (f->nf) {
    char *b = f->fbuf[f->focus]; int n = dm_slen_(b);
    if (c == 8 || c == 127) { if (n) b[n - 1] = 0; }
    else if (c >= 32 && c < 127 && n < 40) {
      int numeric = f->kind == dm_F_RESIZE || (f->kind == dm_F_NEW && f->focus < 2);
      if (!numeric || (c >= '0' && c <= '9')) { b[n] = (char)c; b[n + 1] = 0; }
    }
  }
  dm_g_dirty = 1;
}
// Para quien aloja el modulo: sondeo periodico y estado.
static void dm_tick(void) { if (dm_g_running) dm_poll_op(); if (dm_g_form.open) dm_g_dirty = 1; }
static int dm_busy(void) { return dm_g_running || dm_g_done_msg; }
static void dm_open(aui_canvas_t cv, int embedded) {
  dm_g_f = font_system_ui(); dm_g_fb = font_system_ui_bold();
  dm_g_cv = cv; dm_g_embedded = embedded; dm_g_close = 0; dm_P = aui_pal();
  dm_g_form.open = 0; dm_g_modal.open = 0; dm_g_running = 0; dm_g_done_msg = 0; dm_g_sel = -1;
  dm_load_disks(); dm_g_dirty = 1;
}
