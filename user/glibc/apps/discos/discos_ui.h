// user/glibc/apps/discos/discos_ui.h — modulo del gestor de discos (Discos).
// Lo incluyen la app independiente (discos/main.c) y el instalador (aurora-installer), que lo
// muestra dentro de su propia ventana. Dibuja en un lienzo (aui_canvas_t) y recibe raton y
// teclas ya traducidos; no abre ventanas propias (los avisos son hojas dentro del lienzo).
// Nada bloquea la interfaz: leer discos, calcular tamaños minimos y aplicar cambios van en
// procesos en segundo plano que se sondean desde dm_tick().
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
#define dm_ACC 0xFF3EE89B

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
// Trabajos en segundo plano.
static int dm_g_lpid = -1, dm_g_loading, dm_g_mpid = -1;
static uint32_t *dm_g_bgc; static int dm_g_bgvalid;   // fondo oscurecido en cache bajo las hojas
static uint64_t dm_g_last_click_ms; static int dm_g_last_click_seg = -2;

// ---- ejecucion de operaciones ----
typedef struct { char a[6][96]; int n; char desc[120]; } dm_cmd_t;
static dm_cmd_t dm_g_q[3];
static int dm_g_qn, dm_g_qi, dm_g_pid = -1, dm_g_running, dm_g_failed, dm_g_done_msg;
static int dm_g_pct;
static char dm_g_msg[160];

typedef struct { int x, y, w, h; } dm_rc_t;

// ---- formulario sencillo (formatear, etiqueta, tabla): solo texto y opciones ----
#define dm_MAXF 2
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

enum { dm_F_FORMAT = 1, dm_F_TABLE, dm_F_LABEL };
enum { dm_M_INFO, dm_M_RUN, dm_M_CHECK };
enum { dm_E_NEW = 1, dm_E_RESIZE };

// ---- editor visual: nueva particion y redimensionar/mover ----
typedef struct {
  int open, kind, can_size, can_move, drag, minbusy, choice, focus;
  long long lo, hi, s, z, s0, z0, minz, gend, gdx;
  char dev[24], fs[12], label[40], note[2][120];
  uint32_t col;
} dm_ed_t;
static dm_ed_t dm_g_ed;
static dm_rc_t dm_g_ed_track, dm_g_ed_ok, dm_g_ed_cancel, dm_g_ed_lbl, dm_g_ed_chip[6], dm_g_ed_btn[8];
static int dm_g_ed_nbtn, dm_g_ed_act[8];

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
// Lanza un programa en segundo plano con la salida en `out`; devuelve el pid.
static int dm_spawn(char *const argv[], const char *out) {
  int pid = fork();
  if (pid == 0) {
    int fd = openat(-100, out, 01 | 0100 | 01000, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    execv(argv[0], argv);
    _exit(127);
  }
  return pid;
}
// 1 si ya termino (st = estado), 0 si sigue.
static int dm_reap(int *pid, int *st) {
  if (*pid <= 0) return 1;
  int r = c_waitpid(*pid, st, 1);
  if (r == *pid || r < 0) { *pid = -1; return 1; }
  return 0;
}

// ---- carga de discos (asincrona) ----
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
  dm_g_bgvalid = 0;
}
static void dm_parse_list(void) {
  static char buf[16384];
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
  // Si el tamaño del disco no llego, se deduce de lo que ocupa su contenido.
  for (int i = 0; i < dm_g_nd; i++) if (dm_g_disks[i].bytes <= 0) {
    long long mx = 0;
    for (int j = 0; j < dm_g_np; j++) if (dm_g_parts[j].disk == i && dm_g_parts[j].start + dm_g_parts[j].sectors > mx) mx = dm_g_parts[j].start + dm_g_parts[j].sectors;
    for (int j = 0; j < dm_g_nf; j++) if (dm_g_free[j].disk == i && dm_g_free[j].start + dm_g_free[j].sectors > mx) mx = dm_g_free[j].start + dm_g_free[j].sectors;
    dm_g_disks[i].bytes = mx * 512;
  }
  dm_g_sd = 0;
  for (int i = 0; i < dm_g_nd; i++) if (dm_seq(dm_g_disks[i].name, keep)) dm_g_sd = i;
  dm_g_sel = -1;
  dm_build_segs();
}
static void dm_load_disks(void) {
  if (dm_g_loading) return;
  char *argv[] = {"/usr/sbin/aurora-disk", "list", NULL};
  int pid = dm_spawn(argv, "/run/aurora-disklist.txt");
  if (pid > 0) { dm_g_lpid = pid; dm_g_loading = 1; }
  dm_g_dirty = 1;
}
static void dm_poll_list(void) {
  int st = 0;
  if (!dm_g_loading || !dm_reap(&dm_g_lpid, &st)) return;
  dm_g_loading = 0; dm_parse_list(); dm_g_dirty = 1;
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
  dm_g_pid = dm_spawn(argv, "/run/aurora-disk.out");
  dm_g_running = 1; dm_g_failed = 0; dm_g_done_msg = 0;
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
  int st = 0;
  if (dm_g_pid > 0 && dm_reap(&dm_g_pid, &st)) {
    if (st != 0 || dm_g_failed) {
      dm_g_failed = 1;
      if (!dm_g_msg[0]) dm_scpy(dm_g_msg, "La operacion ha fallado", sizeof(dm_g_msg));
      dm_g_running = 0; dm_g_done_msg = 1; dm_load_disks();
    } else if (dm_g_qi + 1 < dm_g_qn) { dm_g_qi++; dm_q_start_current(); }
    else { dm_g_running = 0; dm_g_done_msg = 1; dm_g_pct = 100; dm_load_disks(); }
  }
  dm_g_dirty = 1;
}

// ---- utilidades de seleccion ----
static const char *dm_k_fs[] = {"ext4", "ext3", "ext2", "fat32", "Sin formatear"};
static const char *dm_k_fs_cmd[] = {"ext4", "ext3", "ext2", "fat32", "none"};
static const char *dm_k_tab[] = {"GPT (recomendada)", "DOS (MBR)"};
static const char *dm_k_tab_cmd[] = {"gpt", "dos"};

static const dm_part_t *dm_sel_part(void) { return (dm_g_sel >= 0 && dm_g_seg[dm_g_sel].kind == 0) ? &dm_g_parts[dm_g_seg[dm_g_sel].ref] : NULL; }
static const dm_free_t *dm_sel_free(void) { return (dm_g_sel >= 0 && dm_g_seg[dm_g_sel].kind == 1) ? &dm_g_free[dm_g_seg[dm_g_sel].ref] : NULL; }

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
static void dm_modal_open(const char *title, const char *l0, const char *l1, int action, const char *b0, const char *b1, const char *b2) {
  memset(&dm_g_modal, 0, sizeof(dm_g_modal));
  dm_g_modal.open = 1; dm_g_modal.action = action;
  dm_scpy(dm_g_modal.title, title, sizeof(dm_g_modal.title)); dm_scpy(dm_g_modal.line[0], l0, 120); dm_scpy(dm_g_modal.line[1], l1 ? l1 : "", 120);
  const char *bs[3] = {b0, b1, b2};
  for (int i = 0; i < 3; i++) if (bs[i]) dm_scpy(dm_g_modal.btn[dm_g_modal.nbtn++], bs[i], 24);
}
static void dm_msg_box(const char *h, const char *b) { dm_modal_open(h, b, "", dm_M_INFO, "Aceptar", 0, 0); }
static void dm_confirm_run(const char *title, const char *l0, const char *l1, const char *ok) { dm_modal_open(title, l0, l1, dm_M_RUN, "Cancelar", ok, 0); }
static int dm_is_ext(const char *fs) { return dm_seq(fs, "ext2") || dm_seq(fs, "ext3") || dm_seq(fs, "ext4"); }

static uint32_t dm_fs_color(const char *fs) {
  if (dm_seq(fs, "linux-swap") || dm_seq(fs, "swap")) return 0xFFFF6A3D;
  if (dm_is_ext(fs)) return 0xFF4C8DFF;
  if (dm_seq(fs, "vfat") || dm_seq(fs, "fat32") || dm_seq(fs, "fat16")) return 0xFFFFB84D;
  if (dm_seq(fs, "ntfs") || dm_seq(fs, "exfat")) return 0xFF9B7BFF;
  return 0xFF8A8F98;
}

// ---- editor visual ----
static long long dm_ed_step(void) {   // paso de los botones y del arrastre, en sectores
  long long mib = (dm_g_ed.hi - dm_g_ed.lo) / dm_SECT_MIB;
  long long st = mib > 200000 ? 10240 : mib > 40000 ? 1024 : mib > 4096 ? 256 : mib > 512 ? 32 : 1;
  return st * dm_SECT_MIB;
}
static void dm_ed_fix(void) {
  dm_ed_t *e = &dm_g_ed;
  if (e->z > e->hi - e->lo) e->z = e->hi - e->lo;
  if (e->z < e->minz) e->z = e->minz;
  if (e->s + e->z > e->hi) e->s = e->hi - e->z;
  if (e->s < e->lo) e->s = e->lo;
}
static long long dm_ed_snap(long long v) {   // al paso mas cercano, y a los extremos del hueco
  dm_ed_t *e = &dm_g_ed; long long g = dm_ed_step();
  if (v <= e->lo + g / 2) return e->lo;
  if (v >= e->hi - g / 2) return e->hi;
  return e->lo + ((v - e->lo + g / 2) / g) * g;
}
static long long dm_ed_px2sec(int x) {
  dm_ed_t *e = &dm_g_ed; dm_rc_t t = dm_g_ed_track;
  if (t.w <= 0) return e->s;
  long long px = x - t.x; if (px < 0) px = 0; if (px > t.w) px = t.w;
  return e->lo + (e->hi - e->lo) * px / t.w;
}
static int dm_ed_sec2px(long long sec) {
  dm_ed_t *e = &dm_g_ed; dm_rc_t t = dm_g_ed_track;
  if (e->hi <= e->lo) return t.x;
  return t.x + (int)((sec - e->lo) * t.w / (e->hi - e->lo));
}
static void dm_ed_note(void) {
  dm_ed_t *e = &dm_g_ed;
  e->note[0][0] = e->note[1][0] = 0;
  if (e->kind == dm_E_NEW) { dm_scpy(e->note[0], "Arrastra la partición para moverla y sus bordes para cambiar el tamaño.", 120); return; }
  if (e->minbusy) dm_scpy(e->note[0], "Calculando el tamaño mínimo...", 120);
  else if (!e->can_size) dm_scpy(e->note[0], "Este sistema de archivos solo se puede mover, no cambiar de tamaño.", 120);
  else dm_scpy(e->note[0], "Arrastra la partición para moverla y sus bordes para cambiar el tamaño.", 120);
  if (e->can_move) dm_scpy(e->note[1], "Mover copia los datos: no apagues el equipo mientras tanto.", 120);
}
static void dm_do_new(void) {
  const dm_free_t *f = dm_sel_free();
  if (!f) return;
  if (dm_seq(dm_g_disks[dm_g_sd].table, "none")) { dm_msg_box("Sin tabla de particiones", "Este disco no tiene tabla. Usa «Tabla nueva» primero."); return; }
  dm_ed_t *e = &dm_g_ed; memset(e, 0, sizeof(*e));
  e->open = 1; e->kind = dm_E_NEW; e->can_size = e->can_move = 1;
  e->lo = f->start; e->hi = f->start + f->sectors; e->s = e->lo; e->z = e->hi - e->lo;
  e->minz = e->z < 16 * dm_SECT_MIB ? e->z : 16 * dm_SECT_MIB;
  dm_scpy(e->dev, dm_g_disks[dm_g_sd].name, sizeof(e->dev)); e->col = dm_fs_color(dm_k_fs_cmd[0]);
  dm_ed_note();
}
static void dm_poll_min(void) {
  int st = 0;
  if (!dm_g_ed.minbusy) return;
  if (!dm_reap(&dm_g_mpid, &st)) return;
  char b[128]; dm_ed_t *e = &dm_g_ed;
  if (e->open && e->kind == dm_E_RESIZE) {
    e->minbusy = 0;
    if (dm_read_file_("/run/aurora-min.txt", b, sizeof(b)) > 0 && b[0] == 'm') {
      long long mn = (dm_atoll_(b + 7) * 2 + dm_SECT_MIB * 64 - 1) / dm_SECT_MIB * dm_SECT_MIB;   // + margen de 64 MiB
      if (mn < dm_SECT_MIB) mn = dm_SECT_MIB;
      e->minz = mn < e->z0 ? mn : e->z0;
      dm_ed_note();
    } else {
      e->minz = e->z0; e->can_size = 0; dm_ed_note();
      dm_scpy(e->note[0], "No se puede reducir: comprueba antes el sistema de archivos.", 120);
    }
  }
  dm_g_dirty = 1;
}
static void dm_do_resize(void) {
  const dm_part_t *q = dm_sel_part();
  if (!q) return;
  if (q->mount[0]) { dm_msg_box("Partición montada", "Desmóntala antes de redimensionarla o moverla."); return; }
  if (dm_seq(dm_g_disks[dm_g_sd].table, "dos") && q->num > 4) { dm_msg_box("Partición lógica", "Las particiones lógicas no se pueden mover ni redimensionar."); return; }
  int ext = dm_is_ext(q->fs);
  // Limites: del final de la particion anterior al inicio de la siguiente.
  long long lo = 2048, hi = dm_g_disks[dm_g_sd].bytes / 512 / 2048 * 2048 - 2048;
  for (int i = 0; i < dm_g_np; i++) {
    if (dm_g_parts[i].disk != dm_g_sd || &dm_g_parts[i] == q) continue;
    long long en = dm_g_parts[i].start + dm_g_parts[i].sectors;
    if (en <= q->start && en > lo) lo = (en + 2047) / 2048 * 2048;
    if (dm_g_parts[i].start >= q->start + q->sectors && dm_g_parts[i].start < hi) hi = dm_g_parts[i].start;
  }
  dm_ed_t *e = &dm_g_ed; memset(e, 0, sizeof(*e));
  e->open = 1; e->kind = dm_E_RESIZE; e->can_move = 1; e->can_size = (ext || !q->fs[0]);
  e->lo = lo; e->hi = hi; e->s = e->s0 = q->start; e->z = e->z0 = q->sectors;
  e->minz = q->sectors;   // hasta saber el minimo real
  dm_scpy(e->dev, q->dev, sizeof(e->dev)); dm_scpy(e->fs, q->fs, sizeof(e->fs)); e->col = dm_fs_color(q->fs);
  if (ext) {   // minimo en segundo plano: la interfaz sigue viva
    char *argv[] = {"/usr/sbin/aurora-disk", "minsize", (char *)q->dev, NULL};
    dm_g_mpid = dm_spawn(argv, "/run/aurora-min.txt");
    if (dm_g_mpid > 0) e->minbusy = 1; else e->can_size = 0;
  } else if (!q->fs[0]) e->minz = dm_SECT_MIB;
  dm_ed_note();
}
static void dm_ed_accept(void) {
  dm_ed_t *e = &dm_g_ed;
  if (e->minbusy && e->kind == dm_E_RESIZE && e->z < e->z0) return;   // reducir exige conocer el minimo
  if (e->kind == dm_E_NEW) {
    long long s = e->s, en = e->s + e->z - 1;
    e->open = 0;
    dm_q_clear(); dm_cmd_t *c = dm_q_add("Creando la partición");
    dm_c_arg(c, "create"); dm_c_arg(c, e->dev); dm_c_argn(c, s); dm_c_argn(c, en);
    dm_c_arg(c, dm_k_fs_cmd[e->choice]); if (e->label[0]) dm_c_arg(c, e->label);
    dm_q_run();
    return;
  }
  long long ns = e->s, nz = e->z;
  int moves = ns != e->s0, resizes = nz != e->z0;
  if (!moves && !resizes) { e->open = 0; return; }
  char b[200] = "Se va a "; dm_sadd(b, moves ? (resizes ? "mover y redimensionar " : "mover ") : "redimensionar ", sizeof(b)); dm_sadd(b, e->dev, sizeof(b)); dm_sadd(b, ".", sizeof(b));
  e->open = 0;
  dm_q_clear();
  char dev[24]; dm_scpy(dev, e->dev, sizeof(dev));
  int shrink = nz < e->z0;
  if (resizes && shrink) { dm_cmd_t *c = dm_q_add("Reduciendo la partición"); dm_c_arg(c, "resize"); dm_c_arg(c, dev); dm_c_argn(c, nz); }
  if (moves) { dm_cmd_t *c = dm_q_add("Moviendo la partición"); dm_c_arg(c, "move"); dm_c_arg(c, dev); dm_c_argn(c, ns); }
  if (resizes && !shrink) { dm_cmd_t *c = dm_q_add("Ampliando la partición"); dm_c_arg(c, "resize"); dm_c_arg(c, dev); dm_c_argn(c, nz); }
  dm_confirm_run("¿Aplicar el cambio?", b, "Haz copia de lo importante: un corte de luz puede dejar los datos inservibles.", "Aplicar");
}

// ---- otras acciones ----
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
  if (f->kind == dm_F_FORMAT) {
    const dm_part_t *q = dm_sel_part(); if (!q) { f->open = 0; return; }
    char b[160] = "Se borrarán todos los datos de "; dm_sadd(b, q->dev, sizeof(b)); dm_sadd(b, ".", sizeof(b));
    f->open = 0;
    dm_q_clear(); dm_cmd_t *c = dm_q_add("Formateando la partición");
    dm_c_arg(c, "format"); dm_c_arg(c, q->dev); dm_c_arg(c, dm_k_fs_cmd[f->choice]); if (f->fbuf[0][0]) dm_c_arg(c, f->fbuf[0]);
    dm_confirm_run("¿Formatear la partición?", b, "No se puede deshacer.", "Formatear");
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
static const char *dm_type_name(const char *t) {
  static const struct { const char *id, *name; } k[] = {
    {"21686148-6449-6E6F-744E-656564454649", "BIOS boot"}, {"C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "EFI (ESP)"},
    {"0657FD6D-A4AB-43C4-84E5-0933C84B4F4F", "swap"}, {"E3C9E316-0B5C-4DB8-817D-F92DF00215AE", "Reservada MS"},
    {"EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", "Datos básicos"}, {"0FC63DAF-8483-4772-8E79-3D69D8477DE4", "ext4"},
    {"83", "ext4"}, {"82", "swap"}, {"c", "FAT32"}, {"b", "FAT32"}, {"7", "NTFS/exFAT"}, {"ef", "EFI (ESP)"}, {"ee", "GPT protectora"}};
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
static int dm_hit(dm_rc_t r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }
static dm_rc_t dm_g_tb[9]; static int dm_g_tb_on[9]; static const char *dm_k_tb[] = {"Nueva", "Borrar", "Formatear", "Redim./Mover", "Comprobar", "Etiqueta", "Montar", "Tabla nueva", "Actualizar"};
static dm_rc_t dm_g_side[dm_MAX_DISKS], dm_g_bar_seg[dm_MAX_SEGS], dm_g_row[dm_MAX_SEGS];
static dm_rc_t dm_g_f_ok, dm_g_f_cancel, dm_g_f_field[dm_MAXF], dm_g_f_choice[6], dm_g_op_ok, dm_g_m_btn[3], dm_g_back;

static void dm_button(dm_rc_t r, const char *s, int enabled, int primary) {
  uint32_t bg = primary ? dm_ACC : dm_P->field, fg = primary ? 0xFF04261A : (enabled ? dm_P->text : dm_P->dim);
  if (!enabled) { bg = dm_P->bg; fg = aui_mix(dm_P->bg, dm_P->dim, 150); } // apagado: sin baldosa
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
static void dm_sheet(int *x, int *y, int fw, int fh) {
  *x = (dm_g_cv.w - fw) / 2; *y = (dm_g_cv.h - fh) / 2; if (*y < 6) *y = 6;
  aui_fill_round(&dm_g_cv, *x - 1, *y - 1, fw + 2, fh + 2, 17, dm_P->line);
  aui_fill_round(&dm_g_cv, *x, *y, fw, fh, 16, dm_P->panel);
}
static void dm_field(dm_rc_t r, const char *txt, int focused) {
  aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 8, focused ? dm_ACC : dm_P->line);
  aui_fill_round(&dm_g_cv, r.x + 1, r.y + 1, r.w - 2, r.h - 2, 7, dm_P->field);
  dm_txt(r.x + 12, r.y + 8, txt, dm_P->text, 0);
  if (focused && ((dm_now_ms() / 500) & 1)) aui_fill(&dm_g_cv, r.x + 12 + dm_tw(txt, 0), r.y + 7, 2, 20, dm_P->text);
}
static void dm_chips(int x, int y, const char **list, int n, int sel, dm_rc_t *out) {
  int bx = x;
  for (int i = 0; i < n; i++) {
    int w = dm_tw(list[i], 1) + 28;
    out[i] = (dm_rc_t){bx, y, w, 34};
    aui_fill_round(&dm_g_cv, bx, y, w, 34, 9, i == sel ? dm_ACC : dm_P->field);
    dm_ctxt(bx, y, w, 34, list[i], i == sel ? 0xFF04261A : dm_P->text, 1);
    bx += w + 8;
  }
}
static void dm_draw_form(void) {
  dm_form_t *f = &dm_g_form;
  int fw = 520, nrows = f->nf + (f->has_choice ? 1 : 0);
  int fh = 120 + nrows * 66 + 3 * 22 + 40, x, y;
  dm_sheet(&x, &y, fw, fh);
  dm_txt(x + 28, y + 24, f->title, dm_P->text, 1);
  int cy = y + 68;
  for (int i = 0; i < f->nf; i++) {
    dm_txt(x + 28, cy, f->flabel[i], dm_P->dim, 0);
    dm_g_f_field[i] = (dm_rc_t){x + 28, cy + 22, fw - 56, 34};
    dm_field(dm_g_f_field[i], f->fbuf[i], f->focus == i);
    cy += 66;
  }
  if (f->has_choice) {
    dm_txt(x + 28, cy, f->ctitle, dm_P->dim, 0);
    dm_chips(x + 28, cy + 22, f->choices, f->nchoice, f->choice, dm_g_f_choice);
    cy += 66;
  }
  for (int i = 0; i < 3; i++) if (f->hint[i][0]) dm_txt(x + 28, cy + i * 22, f->hint[i], i == 2 ? 0xFFFF6A3D : dm_P->dim, 0);
  dm_g_f_cancel = (dm_rc_t){x + fw - 28 - 220 - 12 - 120, y + fh - 62, 120, 40};
  dm_g_f_ok = (dm_rc_t){x + fw - 28 - 220, y + fh - 62, 220, 40};
  dm_button(dm_g_f_cancel, "Cancelar", 1, 0);
  dm_button(dm_g_f_ok, f->ok, 1, 1);
}
static void dm_card(int x, int y, int w, int h, const char *title, long long sectors, uint32_t col) {
  aui_fill_round(&dm_g_cv, x, y, w, h, 12, dm_P->field);
  dm_txt(x + 14, y + 10, title, dm_P->dim, 0);
  char t[32]; dm_fmt_sect(sectors, t, sizeof(t));
  dm_txt(x + 14, y + 34, t, col, 1);
}
static void dm_draw_editor(void) {
  dm_ed_t *e = &dm_g_ed;
  int fw = dm_g_cv.w - 60; if (fw > 780) fw = 780;
  int fh = e->kind == dm_E_NEW ? 566 : 430, x, y;
  dm_sheet(&x, &y, fw, fh);
  dm_txt(x + 28, y + 22, e->kind == dm_E_NEW ? "Nueva partición" : "Redimensionar o mover", dm_P->text, 1);
  char t[64], u[32];
  if (e->kind == dm_E_NEW) { t[0] = 0; dm_sadd(t, "Disco ", sizeof(t)); dm_sadd(t, e->dev, sizeof(t)); }
  else { dm_scpy(t, e->dev, sizeof(t)); if (e->fs[0]) { dm_sadd(t, "  -  ", sizeof(t)); dm_sadd(t, e->fs, sizeof(t)); } }
  dm_txt(x + 28, y + 50, t, dm_P->dim, 0);

  // Pista: todo el hueco movible; el bloque es la particion y se arrastra.
  dm_g_ed_track = (dm_rc_t){x + 40, y + 92, fw - 80, 64};
  dm_rc_t tr = dm_g_ed_track;
  aui_fill_round(&dm_g_cv, tr.x - 12, tr.y - 10, tr.w + 24, tr.h + 20, 14, dm_P->field);
  for (int i = 0; i <= 10; i++) aui_fill(&dm_g_cv, tr.x + (tr.w - 1) * i / 10, tr.y + tr.h + 2, 1, i % 5 == 0 ? 7 : 4, dm_P->dim);
  if (e->kind == dm_E_RESIZE) {   // contorno del tamaño original
    int ox0 = dm_ed_sec2px(e->s0), ox1 = dm_ed_sec2px(e->s0 + e->z0);
    aui_fill_round(&dm_g_cv, ox0 - 2, tr.y - 2, ox1 - ox0 + 4, tr.h + 4, 10, dm_P->dim);
    aui_fill_round(&dm_g_cv, ox0, tr.y, ox1 - ox0, tr.h, 8, dm_P->field);
  }
  int bx0 = dm_ed_sec2px(e->s), bx1 = dm_ed_sec2px(e->s + e->z);
  if (bx1 - bx0 < 14) bx1 = bx0 + 14;
  uint32_t col = e->kind == dm_E_NEW ? dm_fs_color(dm_k_fs_cmd[e->choice]) : e->col;
  aui_fill_round(&dm_g_cv, bx0, tr.y, bx1 - bx0, tr.h, 8, col);
  uint32_t dk = 0xFF10131A;
  if (e->can_size) for (int k = 0; k < 2; k++) {   // asas de arrastre
    int hx = k ? bx1 - 12 : bx0 + 4;
    aui_fill_round(&dm_g_cv, hx, tr.y + 14, 8, tr.h - 28, 4, aui_mix(col, dk, 150));
    aui_fill(&dm_g_cv, hx + 3, tr.y + 26, 2, tr.h - 52, aui_mix(col, 0xFFFFFFFF, 140));
  }
  dm_fmt_sect(e->z, u, sizeof(u));
  if (bx1 - bx0 > 110) {
    dm_ctxt(bx0 + 16, tr.y + 6, bx1 - bx0 - 32, 28, u, dk, 1);
    const char *fl = e->kind == dm_E_NEW ? dm_k_fs[e->choice] : (e->fs[0] ? e->fs : "partición");
    dm_ctxt(bx0 + 16, tr.y + 32, bx1 - bx0 - 32, 26, fl, aui_mix(col, dk, 200), 0);
  }
  dm_txt(tr.x - 4, tr.y + tr.h + 14, "0", dm_P->dim, 0);
  dm_fmt_sect(e->hi - e->lo, u, sizeof(u)); { char r[40] = "Disponible: "; dm_sadd(r, u, sizeof(r)); dm_txt(tr.x + tr.w - dm_tw(r, 0) + 4, tr.y + tr.h + 14, r, dm_P->dim, 0); }

  // Tarjetas: antes / tamaño / despues
  int cy = y + 92 + 64 + 46, cw3 = (fw - 56 - 24) / 3;
  dm_card(x + 28, cy, cw3, 56, "Libre antes", e->s - e->lo, dm_P->text);
  dm_card(x + 28 + cw3 + 12, cy, cw3, 56, "Tamaño", e->z, dm_ACC);
  dm_card(x + 28 + 2 * (cw3 + 12), cy, cw3, 56, "Libre después", e->hi - e->s - e->z, dm_P->text);

  // Botones de ajuste fino y atajos
  static const char *lbN[] = {"Menos", "Más", "Mínimo", "Máximo", "Izquierda", "Derecha", "Todo el hueco", "Original"};
  int order[8], no = 0;
  order[no++] = 0; order[no++] = 1;
  if (e->can_size) { order[no++] = 2; order[no++] = 3; }
  if (e->can_move) { order[no++] = 4; order[no++] = 5; }
  if (e->kind == dm_E_NEW) order[no++] = 6; else order[no++] = 7;
  int by = cy + 70, bxx = x + 28; dm_g_ed_nbtn = 0;
  dm_txt(bxx, by - 2, "Ajuste fino", dm_P->dim, 0);
  by += 20;
  for (int i = 0; i < no; i++) {
    int a = order[i]; if ((a == 0 || a == 1) && !e->can_size) continue;
    int w = dm_tw(lbN[a], 1) + 26; if (w < 56) w = 56;
    dm_rc_t r = {bxx, by, w, 32};
    dm_g_ed_btn[dm_g_ed_nbtn] = r; dm_g_ed_act[dm_g_ed_nbtn++] = a;
    aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 9, dm_P->field);
    dm_ctxt(r.x, r.y, r.w, r.h, lbN[a], dm_P->text, 1);
    bxx += w + 6;
  }
  int ny = by + 44;
  if (e->kind == dm_E_NEW) {
    dm_txt(x + 28, ny, "Sistema de archivos", dm_P->dim, 0);
    dm_chips(x + 28, ny + 22, dm_k_fs, 5, e->choice, dm_g_ed_chip);
    ny += 62;
    dm_txt(x + 28, ny, "Etiqueta", dm_P->dim, 0);
    dm_g_ed_lbl = (dm_rc_t){x + 28, ny + 22, fw - 56, 34};
    dm_field(dm_g_ed_lbl, e->label, 1);
    ny += 64;
  }
  for (int i = 0; i < 2; i++) if (e->note[i][0]) dm_txt(x + 28, ny + i * 20, e->note[i], i ? 0xFFFFB84D : dm_P->dim, 0);
  dm_g_ed_cancel = (dm_rc_t){x + fw - 28 - 200 - 12 - 120, y + fh - 56, 120, 40};
  dm_g_ed_ok = (dm_rc_t){x + fw - 28 - 200, y + fh - 56, 200, 40};
  dm_button(dm_g_ed_cancel, "Cancelar", 1, 0);
  dm_button(dm_g_ed_ok, e->kind == dm_E_NEW ? "Crear" : "Aplicar", !(e->minbusy && e->z < e->z0), 1);
}
static void dm_draw_running(void) {
  int fw = 560, fh = dm_g_done_msg && dm_g_failed ? 260 : 220, x, y;
  dm_sheet(&x, &y, fw, fh);
  if (dm_g_running) {
    dm_txt(x + 32, y + 28, dm_g_q[dm_g_qi].desc, dm_P->text, 1);
    dm_txt(x + 32, y + 62, dm_g_msg, dm_P->dim, 0);
    aui_fill_round(&dm_g_cv, x + 32, y + 110, fw - 64, 10, 5, dm_P->line);
    int w = (fw - 64) * dm_g_pct / 100; if (w > 10) aui_fill_round(&dm_g_cv, x + 32, y + 110, w, 10, 5, dm_ACC);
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
  int fw = 560, fh = 190, x, y;
  dm_sheet(&x, &y, fw, fh);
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
// Vista principal (sin hojas).
static void dm_draw_main(void) {
  int W = dm_g_cv.w, H = dm_g_cv.h;
  aui_fill(&dm_g_cv, 0, 0, W, H, dm_P->bg);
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
  if (!dm_g_nd) dm_txt(18, 56, dm_g_loading ? "Buscando..." : "Sin discos", dm_P->dim, 0);
  if (dm_g_embedded) {
    dm_g_back = (dm_rc_t){10, H - 54, dm_SIDE_W - 20, 42};
    dm_button(dm_g_back, "Volver al instalador", !dm_g_running, 0);
  }
  int cx = dm_SIDE_W + 20, cw = W - dm_SIDE_W - 40;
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
    if (i == 8) on = !dm_g_loading;
    dm_g_tb_on[i] = on;
    int w = dm_tw(lb, 1) + 18;
    if (bx + w > cx + cw) { bx = cx; by += 40; }
    dm_g_tb[i] = (dm_rc_t){bx, by, w, 34};
    dm_button(dm_g_tb[i], lb, on, 0);
    bx += w + 4;
  }
  int top = by + 48;
  if (dm_g_loading && !dm_g_nd) {
    const char *dots[] = {"Leyendo discos", "Leyendo discos.", "Leyendo discos..", "Leyendo discos..."};
    dm_txt(cx + 10, top + 20, dots[(dm_now_ms() / 350) & 3], dm_P->dim, 1);
    return;
  }
  if (!dm_g_nd) {
    int ey = aui_empty(&dm_g_cv, dm_SIDE_W, top, W - dm_SIDE_W, H - top - 60, "sim-drive-harddisk",
                       "No se ha encontrado ningún disco",
                       "Conecta un disco o un pendrive USB y pulsa «Actualizar». Los discos aparecen en la columna de la izquierda.");
    (void)ey;
    return;
  }
  dm_disk_t *d = &dm_g_disks[dm_g_sd];
  // Barra del disco: proporcional, con lo usado marcado dentro de cada particion.
  dm_rc_t br = {cx, top, cw, 96};
  aui_fill_round(&dm_g_cv, br.x, br.y, br.w, br.h, 14, dm_P->panel);
  long long total = d->bytes / 512; if (total < 1) total = 1;
  int inner = cw - 12, gap = 2;
  int xs[dm_MAX_SEGS + 1];
  for (int i = 0; i < dm_g_ns; i++) {
    int x0 = br.x + 6 + (int)((long long)inner * dm_g_seg[i].start / total);
    int x1 = br.x + 6 + (int)((long long)inner * (dm_g_seg[i].start + dm_g_seg[i].sectors) / total);
    if (x1 - x0 < 8) x1 = x0 + 8;
    if (i && x0 < xs[i - 1]) x0 = xs[i - 1];
    if (x1 > br.x + br.w - 6) x1 = br.x + br.w - 6;
    if (x0 > x1 - 8) x0 = x1 - 8;
    xs[i] = x1;
    dm_rc_t r = {x0 + gap / 2, br.y + 8, x1 - x0 - gap, br.h - 16}; if (r.w < 4) r.w = 4;
    dm_g_bar_seg[i] = r;
    int isp = dm_g_seg[i].kind == 0;
    const dm_part_t *p = isp ? &dm_g_parts[dm_g_seg[i].ref] : NULL;
    uint32_t col = isp ? dm_fs_color(p->fs) : dm_P->line;
    if (i == dm_g_sel) aui_fill_round(&dm_g_cv, r.x - 3, r.y - 3, r.w + 6, r.h + 6, 11, dm_P->text);
    if (isp) {
      aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 8, aui_mix(dm_P->panel, col, 175));
      if (p->used_kb >= 0 && p->sectors > 0) {   // parte usada, a la izquierda
        long long fw2 = (long long)r.w * (p->used_kb * 2) / p->sectors; if (fw2 > r.w) fw2 = r.w;
        if (fw2 >= 6) aui_fill_round(&dm_g_cv, r.x, r.y, (int)fw2, r.h, 8, col);
      } else aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 8, aui_mix(dm_P->panel, col, 200));
    } else {
      aui_fill_round(&dm_g_cv, r.x, r.y, r.w, r.h, 8, dm_P->bg);
      aui_fill_round(&dm_g_cv, r.x + 1, r.y + 1, r.w - 2, r.h - 2, 7, aui_mix(dm_P->bg, dm_P->line, 120));
    }
    if (r.w > 44) {
      char l1[48], sz[32]; dm_fmt_sect(dm_g_seg[i].sectors, sz, sizeof(sz));
      uint32_t tc = isp ? 0xFF10131A : dm_P->dim;
      if (isp) dm_scpy(l1, p->dev + 5, sizeof(l1)); else dm_scpy(l1, "Libre", sizeof(l1));
      dm_clip_txt(r.x + 10, r.y + 10, r.w - 16, l1, tc, 1);
      if (isp && r.w > 70) dm_clip_txt(r.x + 10, r.y + 34, r.w - 16, p->fs[0] ? p->fs : dm_type_name(p->type), tc, 0);
      dm_clip_txt(r.x + 10, r.y + r.h - 28, r.w - 16, sz, tc, 0);
    }
  }
  { char t[40]; dm_fmt_kb(d->bytes / 1024, t, sizeof(t)); dm_txt(cx + 4, br.y + br.h + 6, "0", dm_P->dim, 0);
    dm_txt(cx + cw - dm_tw(t, 0) - 4, br.y + br.h + 6, t, dm_P->dim, 0); }
  // Tabla
  int ty = top + 96 + 32;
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
  if (dm_g_loading) dm_scpy(info, "Actualizando...", sizeof(info));
  else if (q) { dm_scpy(info, q->dev, sizeof(info)); dm_sadd(info, q->mount[0] ? "  -  montada en " : "  -  sin montar", sizeof(info)); dm_sadd(info, q->mount, sizeof(info)); dm_sadd(info, "   (doble clic: redimensionar o mover)", sizeof(info)); }
  else if (fr) dm_scpy(info, "Espacio libre: «Nueva» o doble clic para crear una partición.", sizeof(info));
  else dm_scpy(info, "Elige una partición o un hueco libre. Las montadas no se pueden modificar.", sizeof(info));
  dm_clip_txt(cx, H - 36, cw, info, dm_P->dim, 0);
}
static void dm_draw(void) {
  int sheet = dm_g_form.open || dm_g_modal.open || dm_g_ed.open || dm_g_running || dm_g_done_msg;
  size_t npx = (size_t)dm_g_cv.w * (size_t)dm_g_cv.h;
  if (sheet && dm_g_bgvalid && dm_g_bgc) memcpy(dm_g_cv.px, dm_g_bgc, npx * 4);   // fondo ya oscurecido
  else {
    dm_draw_main();
    if (sheet) {
      dm_dim();
      if (!dm_g_bgc) dm_g_bgc = (uint32_t *)malloc(npx * 4);
      if (dm_g_bgc) { memcpy(dm_g_bgc, dm_g_cv.px, npx * 4); dm_g_bgvalid = 1; }
    } else dm_g_bgvalid = 0;
  }
  if (dm_g_ed.open) dm_draw_editor();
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
static void dm_ed_action(int a) {
  dm_ed_t *e = &dm_g_ed; long long st = dm_ed_step();
  switch (a) {
  case 0: e->z -= st; break;
  case 1: e->z += st; break;
  case 2: e->z = e->minz; break;
  case 3: e->z = e->hi - e->s; break;
  case 4: if (e->s - st >= e->lo) e->s -= st; else e->s = e->lo; break;
  case 5: if (e->s + e->z + st <= e->hi) e->s += st; else e->s = e->hi - e->z; break;
  case 6: e->s = e->lo; e->z = e->hi - e->lo; break;
  case 7: e->s = e->s0; e->z = e->z0; break;
  }
  dm_ed_fix();
}
static void dm_ed_mouse(int x, int y, int phase) {
  dm_ed_t *e = &dm_g_ed; dm_rc_t tr = dm_g_ed_track;
  if (phase == 2) { e->drag = 0; dm_g_dirty = 1; return; }
  if (phase == 1) {
    if (!e->drag || tr.w <= 0) return;
    long long v = dm_ed_snap(dm_ed_px2sec(x));
    if (e->drag == 1) { long long ns = dm_ed_snap(dm_ed_px2sec(x) - e->gdx); if (ns + e->z > e->hi) ns = e->hi - e->z; if (ns < e->lo) ns = e->lo; e->s = ns; }
    else if (e->drag == 3) { long long z = v - e->s; if (z < e->minz) z = e->minz; if (e->s + z > e->hi) z = e->hi - e->s; e->z = z; }
    else if (e->drag == 2) { long long ns = v; if (ns > e->gend - e->minz) ns = e->gend - e->minz; if (ns < e->lo) ns = e->lo; e->s = ns; e->z = e->gend - ns; }
    dm_g_dirty = 1; return;
  }
  // pulsacion
  if (dm_hit(dm_g_ed_cancel, x, y)) { e->open = 0; dm_g_dirty = 1; return; }
  if (dm_hit(dm_g_ed_ok, x, y)) { dm_ed_accept(); dm_g_dirty = 1; return; }
  for (int i = 0; i < dm_g_ed_nbtn; i++) if (dm_hit(dm_g_ed_btn[i], x, y)) { dm_ed_action(dm_g_ed_act[i]); dm_g_dirty = 1; return; }
  if (e->kind == dm_E_NEW) {
    for (int i = 0; i < 5; i++) if (dm_hit(dm_g_ed_chip[i], x, y)) { e->choice = i; dm_g_dirty = 1; return; }
    if (dm_hit(dm_g_ed_lbl, x, y)) { e->focus = 1; dm_g_dirty = 1; return; }
  }
  int bx0 = dm_ed_sec2px(e->s), bx1 = dm_ed_sec2px(e->s + e->z);
  if (y >= tr.y - 14 && y < tr.y + tr.h + 14 && x >= tr.x - 16 && x < tr.x + tr.w + 16) {
    int near_l = x >= bx0 - 10 && x < bx0 + 16, near_r = x > bx1 - 16 && x <= bx1 + 10;
    if (near_r && e->can_size) { e->drag = 3; }
    else if (near_l && e->can_size && (e->kind == dm_E_NEW || e->can_move)) { e->drag = 2; e->gend = e->s + e->z; }
    else if (e->can_move) {
      e->drag = 1;
      if (x < bx0 || x > bx1) e->gdx = e->z / 2; else e->gdx = dm_ed_px2sec(x) - e->s;   // fuera del bloque: lo centra
      long long ns = dm_ed_snap(dm_ed_px2sec(x) - e->gdx); if (ns + e->z > e->hi) ns = e->hi - e->z; if (ns < e->lo) ns = e->lo; e->s = ns;
    }
    dm_g_dirty = 1;
  }
}
// Raton: phase 0 pulsar, 1 mover con boton pulsado, 2 soltar. Las coordenadas son del lienzo.
static void dm_on_mouse(int x, int y, int phase) {
  if (dm_g_ed.open) { dm_ed_mouse(x, y, phase); return; }
  if (phase != 0) return;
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
  for (int i = 0; i < dm_g_ns; i++) if (dm_hit(dm_g_bar_seg[i], x, y) || dm_hit(dm_g_row[i], x, y)) {
    uint64_t t = dm_now_ms();
    int dbl = (dm_g_last_click_seg == i && t - dm_g_last_click_ms < 450);
    dm_g_last_click_seg = i; dm_g_last_click_ms = t;
    dm_g_sel = i; dm_g_bgvalid = 0; dm_g_dirty = 1;
    if (dbl) { if (dm_g_seg[i].kind == 0) dm_do_resize(); else dm_do_new(); dm_g_last_click_seg = -2; }
    return;
  }
}
static void dm_on_click(int x, int y) { dm_on_mouse(x, y, 0); }
static void dm_on_char(int c) {
  if (dm_g_running) return;
  if (dm_g_done_msg) { if (c == 10 || c == 13 || c == 27) dm_g_done_msg = 0; dm_g_dirty = 1; return; }
  if (dm_g_modal.open) {
    if (c == 27) dm_modal_click(0);
    else if (c == 10 || c == 13) dm_modal_click(dm_g_modal.nbtn - 1);
    return;
  }
  if (dm_g_ed.open) {
    dm_ed_t *e = &dm_g_ed;
    if (c == 27) e->open = 0;
    else if (c == 10 || c == 13) dm_ed_accept();
    else if (e->kind == dm_E_NEW) {
      int n = dm_slen_(e->label);
      if (c == 8 || c == 127) { if (n) e->label[n - 1] = 0; }
      else if (c >= 32 && c < 127 && n < 30) { e->label[n] = (char)c; e->label[n + 1] = 0; }
    }
    dm_g_dirty = 1; return;
  }
  if (!dm_g_form.open) { if (c == 27 && dm_g_embedded) dm_g_close = 1; return; }
  dm_form_t *f = &dm_g_form;
  if (c == 27) f->open = 0;
  else if (c == 10 || c == 13) dm_form_accept();
  else if (f->nf) {
    char *b = f->fbuf[f->focus]; int n = dm_slen_(b);
    if (c == 8 || c == 127) { if (n) b[n - 1] = 0; }
    else if (c >= 32 && c < 127 && n < 40) { b[n] = (char)c; b[n + 1] = 0; }
  }
  dm_g_dirty = 1;
}
// Para quien aloja el modulo: sondeo periodico (cada 250-300 ms) y estado.
static void dm_tick(void) {
  if (dm_g_loading) { dm_poll_list(); dm_g_dirty = 1; }
  if (dm_g_ed.minbusy) { dm_poll_min(); dm_g_dirty = 1; }
  if (dm_g_running) dm_poll_op();
  if (dm_g_form.open && dm_g_form.nf) dm_g_dirty = 1;     // cursor parpadeante
  if (dm_g_ed.open && dm_g_ed.kind == dm_E_NEW && !dm_g_ed.drag) dm_g_dirty = 1;
}
static int dm_busy(void) { return dm_g_running || dm_g_done_msg; }
static void dm_open(aui_canvas_t cv, int embedded) {
  dm_g_f = font_system_ui(); dm_g_fb = font_system_ui_bold();
  if (cv.w != dm_g_cv.w || cv.h != dm_g_cv.h) { if (dm_g_bgc) free(dm_g_bgc); dm_g_bgc = NULL; }
  dm_g_cv = cv; dm_g_embedded = embedded; dm_g_close = 0; dm_P = aui_pal();
  dm_g_form.open = 0; dm_g_modal.open = 0; dm_g_ed.open = 0; dm_g_running = 0; dm_g_done_msg = 0; dm_g_sel = -1; dm_g_bgvalid = 0;
  dm_load_disks(); dm_g_dirty = 1;
}
