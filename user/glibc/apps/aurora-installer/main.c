// user/glibc/apps/aurora-installer/main.c
//
// Instalador grafico de AuroraOS, al estilo del Asistente de macOS. Pantalla
// completa negra-grafito (el kernel quita Dock y barra de menus con aur.kiosk=1) y
// una unica ventana de tamano fijo, centrada, con los tres botones de ventana: solo
// el rojo esta activo y apaga el equipo. Es la cara de /usr/sbin/aurora-install:
// recoge disco, cuenta y extras opcionales, lanza el motor y muestra su progreso
// (/run/aurora-install.progress). Colores solidos, verde aurora solo como acento.
//
// Pasos: Bienvenida -> Disco -> Cuenta -> Sistema (equipo, inicio de sesion, reparto del disco)
// -> Extras -> (confirmacion con resumen) -> Instalando -> Listo. En un disco que ya tiene
// AuroraOS ofrece tambien "Reparar arranque" (repone cargador, kernel e initrd sin borrar nada).
// Teclado: Tab/Intro cambian de campo, Intro continua y confirma, Esc cancela.

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/font_aa.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../syscall.h"
#include <stdlib.h>
#include <time.h>

#undef puts
#undef printf

#include <stdio.h>
#include "../../../lib/font_system.h"
#include "../../../lib/text_aa.h"
#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_dialogs.h"
#include "../discos/discos_ui.h"
#include "fonts/interregular_13.h"
#include "fonts/interregular_15.h"
#include "fonts/intersemibold_15.h"
#include "fonts/intersemibold_34.h"
#include "fonts/intersemibold_48.h"

// libc (glibc estatica): se declaran a mano para no chocar con syscall.h.
extern int fork(void);
extern int execv(const char *path, char *const argv[]);
extern int c_waitpid(int pid, int *status, int options) __asm__("waitpid");
extern int usleep(unsigned usec);
extern int openat(int dirfd, const char *path, int flags, ...);
extern char *crypt(const char *key, const char *salt);
extern void _exit(int status) __attribute__((noreturn));

#define O_RDONLY_ 0
#define O_WRONLY_ 1
#define O_CREAT_ 0100
#define O_TRUNC_ 01000
#define WNOHANG_ 1

typedef struct { int x, y, w, h; } rect_t;
typedef struct {
  uint32_t bg, shadow, win, bar, card, line, text, dim, accent, accent_text, danger, field, off;
} palette_t;
// Solo modo oscuro: fondo negro grafito, ventana gris oscuro.
static const palette_t PAL = {0xFF111113, 0xFF08080A, 0xFF242427, 0xFF2D2D31, 0xFF2D2D31, 0xFF3C3C41,
                              0xFFF2F2F4, 0xFF9C9CA3, 0xFF3EE89B, 0xFF04261A, 0xFFFF6A3D, 0xFF19191B,
                              0xFF55555B};
static const palette_t *P = &PAL;

static int W, H;
static uint32_t *g_px;
static int g_win = -1, g_dirty = 1;

// ---- Pasos ----
enum { S_WELCOME, S_DISK, S_ACCOUNT, S_SYSTEM, S_EXTRAS, S_INSTALL, S_DONE, S_DISKMGR, S_N };
#define N_DOTS 4 // pasos con puntos: Bienvenida, Disco, Cuenta, Sistema
static int g_step = S_WELCOME;
static int g_confirm; // hoja "borrar el disco e instalar"
static int g_user_touched;
static int g_repair;              // reparar el arranque en vez de instalar
static int g_autologin = 0;       // iniciar sesion sin pedir la contrasena
static int g_show_pass;           // mostrar las contrasenas al escribirlas
static char g_host[40] = "aurora"; // nombre del equipo
// Reparto del disco (lo calcula el motor: aurora-install --plan). Tamanos en MiB.
static int g_root_custom;         // 0 = recomendado
static int g_plan_ok, g_plan_root, g_plan_data, g_plan_esp = 512, g_plan_min, g_plan_max, g_plan_disk;
static char g_plan_why[96];
static uint64_t g_t_start, g_t_copy0;
static uint32_t *g_dm_px; // lienzo del gestor de discos (dentro de la ventana)
static int g_dm_from = S_WELCOME;

// ---- Discos ----
#define MAX_DISKS 8
typedef struct {
  char name[24];
  unsigned long long mb;
  int is_boot, too_small;
  int parts, aurora; // particiones y si ya hay un AuroraOS instalado
  char os[40];       // sistemas detectados (Windows, Linux...)
} disk_t;
static disk_t g_disks[MAX_DISKS];
static int g_ndisks, g_sel_disk = -1;

// Destinos dentro de un disco ocupado: hueco libre o particion sin sistema de ficheros.
#define MAX_TG 12
typedef struct {
  int disk, kind;               // kind 1 = hueco libre, 2 = particion vacia (se borra)
  unsigned long long s, e, mb;  // sectores inicio/fin (inclusive) y tamano en MiB
  char part[24];                // kind 2: nombre de la particion (sda3)
} tgt_t;
static tgt_t g_tg[MAX_TG];
static int g_ntg, g_sel_tg = -1;
static char g_fw[8] = "uefi";   // como se arranco el instalador: "bios" o "uefi"

// ---- Cuenta ----
static char g_user[33], g_pass[65], g_pass2[65], g_full[49];
static int g_field; // 0 nombre completo, 1 usuario, 2 clave, 3 repetir
static char g_err[96];

// ---- Paquetes ----
static const char *k_pkg_id[] = {"devtools", "python", "perl", "gtk", "qt"};
static const char *k_pkg_name[] = {"Herramientas de desarrollo", "Python 3", "Perl",
                                   "Apps GTK", "Apps Qt"};
static const char *k_pkg_desc[] = {"GCC, make, nasm y utilidades", "Intérprete y biblioteca estándar",
                                   "Intérprete y módulos", "Librerías GTK 3 y 4", "Librerías Qt 5"};
static const char *k_pkg_size[] = {"250 MB", "25 MB", "35 MB", "60 MB", "70 MB"};
#define N_PKG 5
static int g_pkg_on[N_PKG];

// ---- Instalacion ----
static int g_pid = -1, g_pct, g_failed;
static char g_msg[200];


// ---- Dibujo ----
static void fill(int x, int y, int w, int h, uint32_t c) {
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > W) w = W - x;
  if (y + h > H) h = H - y;
  for (int j = 0; j < h; j++) {
    uint32_t *r = &g_px[(y + j) * W + x];
    for (int i = 0; i < w; i++)
      r[i] = c;
  }
}
static void fill_round(int x, int y, int w, int h, int r, uint32_t c) {
  if (r * 2 > h) r = h / 2;
  fill(x + r, y, w - 2 * r, h, c);
  fill(x, y + r, r, h - 2 * r, c);
  fill(x + w - r, y + r, r, h - 2 * r, c);
  aui_corners(g_px, W, H, x, y, w, h, r, c);
}
static void ring(int x, int y, int w, int h, int r, uint32_t line, uint32_t inner) {
  int t = line == P->accent ? 2 : 1; // lo elegido se marca más
  fill_round(x, y, w, h, r, line);
  fill_round(x + t, y + t, w - 2 * t, h - 2 * t, r > t ? r - t : r, inner);
}
// Círculo con borde suave (muestreo 4x4 en el contorno).
static void circle(int cx, int cy, int r, uint32_t c) {
  aui_canvas_t cv = {g_px, W, H};
  int R = (2 * r + 1) * 4; // radio r+0.5 en 1/8 px
  for (int j = -r - 1; j <= r + 1; j++)
    for (int i = -r - 1; i <= r + 1; i++) {
      int n = 0;
      for (int k = 0; k < 16; k++) {
        int x = i * 8 + (k & 3) * 2 - 3, y = j * 8 + (k >> 2) * 2 - 3;
        n += x * x + y * y <= R * R;
      }
      if (n)
        aui_blend(&cv, cx + i, cy + j, c, (uint32_t)(n * 255 / 16));
    }
}
// Fuentes del sistema (Inter): cuerpo, pequena, botones, titulo y cifra grande.
enum { F_SMALL, F_BODY, F_BTN, F_TITLE, F_BIG };
static const font_aa_t *k_fonts[] = {&font_inter_regular_regular_13, &font_inter_regular_regular_15,
                                     &font_inter_semibold_regular_15, &font_inter_semibold_regular_34,
                                     &font_inter_semibold_regular_48};
static int text_wf(const char *s, int f) { return ui_text_width(k_fonts[f], s); }
static void textf(int x, int y, const char *s, uint32_t col, int f) {
  ui_draw_text(g_px, W, W, H, x, y, s, col & 0xFFFFFF, k_fonts[f]);
}
// Igual, pero acabado en «…» si pasa de maxw.
static void textm(int x, int y, int maxw, const char *s, uint32_t col, int f) {
  aui_canvas_t cv = {g_px, W, H};
  aui_text_fit(&cv, x, y, maxw, s, col & 0xFFFFFF, k_fonts[f]);
}
static void text(int x, int y, const char *s, uint32_t col) { textf(x, y, s, col, F_BODY); }

// ---- Utilidades ----
static void scopy(char *d, const char *s, int cap) {
  int i = 0;
  for (; s[i] && i < cap - 1; i++) d[i] = s[i];
  d[i] = 0;
}
static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int sequal(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return *a == *b;
}
static void sappend(char *d, const char *s, int cap) {
  int n = slen(d);
  scopy(d + n, s, cap - n);
}
static void utoa_(unsigned long long v, char *out) {
  char t[24]; int n = 0;
  if (!v) t[n++] = '0';
  while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
  for (int i = 0; i < n; i++) out[i] = t[n - 1 - i];
  out[n] = 0;
}
static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void run_cmd(const char *path, const char *a1) {
  int pid = fork();
  if (pid == 0) {
    char *argv[] = {(char *)path, (char *)a1, NULL};
    execv(path, argv);
    _exit(127);
  }
}

// ---- Discos: /proc/partitions, sin particiones ni el medio de arranque ----
static int read_file(const char *path, char *buf, int cap) {
  int fd = open(path, O_RDONLY_);
  if (fd < 0) return -1;
  long n = read(fd, buf, (unsigned long)cap - 1);
  close(fd);
  if (n < 0) return -1;
  buf[n] = 0;
  return (int)n;
}
static int is_whole_disk(const char *n) {
  int l = slen(n);
  if (l < 3) return 0;
  if (n[0] == 'n' && n[1] == 'v') { // nvme0n1 (entero) vs nvme0n1p1
    for (int i = 0; i + 1 < l; i++)
      if (n[i] == 'p' && n[i + 1] >= '0' && n[i + 1] <= '9') return 0;
    return 1;
  }
  if (n[0] == 'm' && n[1] == 'm') { // mmcblk0 vs mmcblk0p1
    for (int i = 3; i + 1 < l; i++)
      if (n[i] == 'p' && n[i + 1] >= '0' && n[i + 1] <= '9') return 0;
    return 1;
  }
  return !(n[l - 1] >= '0' && n[l - 1] <= '9'); // sda, vda, hda
}
static int has_iso(const char *name) {
  char p[48] = "/dev/";
  sappend(p, name, sizeof(p));
  int fd = sys_open(p, 0);
  if (fd < 0) return 0;
  char sig[6] = {0};
  int r = 0;
  if (sys_seek(fd, 32769, 0) >= 0 && sys_read(fd, sig, 5) == 5)
    r = sig[0] == 'C' && sig[1] == 'D' && sig[2] == '0' && sig[3] == '0' && sig[4] == '1';
  sys_close(fd);
  return r;
}
static int starts(const char *s, const char *pre) {
  while (*pre && *s == *pre) { s++; pre++; }
  return *pre == 0;
}
static char *find_str(char *s, const char *needle) {
  for (; *s; s++) if (starts(s, needle)) return s;
  return NULL;
}
// Ejecuta un programa y deja su salida en `out` (espera a que termine).
static int run_capture(char *const argv[], const char *out) {
  int pid = fork();
  if (pid == 0) {
    int fd = openat(-100, out, O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    execv(argv[0], argv);
    _exit(127);
  }
  int st = 0;
  if (pid > 0) c_waitpid(pid, &st, 0);
  return st;
}
// Valor numerico de "clave=N" en una linea "clave=N clave=N ...".
static long kv_num(const char *buf, const char *key) {
  int kl = slen(key);
  for (const char *p = buf; *p; p++) {
    if ((p == buf || p[-1] == ' ' || p[-1] == '\n') && starts(p, key) && p[kl] == '=') {
      long v = 0;
      for (const char *q = p + kl + 1; *q >= '0' && *q <= '9'; q++) v = v * 10 + (*q - '0');
      return v;
    }
  }
  return -1;
}
static void probe_disk(disk_t *d) {
  char dev[40] = "/dev/"; sappend(dev, d->name, sizeof(dev));
  char *argv[] = {"/usr/sbin/aurora-install", "--probe", "--disk", dev, NULL};
  char b[256];
  run_capture(argv, "/run/aurora-probe.txt");
  if (read_file("/run/aurora-probe.txt", b, sizeof(b)) > 0) {
    long a = kv_num(b, "aurora"), n = kv_num(b, "parts");
    d->aurora = a > 0; d->parts = n > 0 ? (int)n : 0;
    char *o = find_str(b, "os=");
    if (o) { scopy(d->os, o + 3, sizeof(d->os)); int l = slen(d->os); while (l > 0 && (d->os[l - 1] == '\n' || d->os[l - 1] == ' ')) d->os[--l] = 0; }
  }
}
// Pide al motor el reparto del disco elegido (con el tamano de sistema a medida si lo hay).
static void load_plan(void) {
  g_plan_ok = 0; g_plan_why[0] = 0;
  if (g_sel_disk < 0) return;
  char dev[40] = "/dev/", rm[24];
  sappend(dev, g_disks[g_sel_disk].name, sizeof(dev));
  char *argv[10]; int a = 0;
  argv[a++] = "/usr/sbin/aurora-install"; argv[a++] = "--plan"; argv[a++] = "--disk"; argv[a++] = dev;
  if (g_root_custom > 0) { utoa_((unsigned long long)g_root_custom, rm); argv[a++] = "--root-mb"; argv[a++] = rm; }
  static char reg[48];
  if (g_sel_tg >= 0) {
    char t[24]; reg[0] = 0;
    utoa_(g_tg[g_sel_tg].s, t); sappend(reg, t, sizeof(reg)); sappend(reg, ":", sizeof(reg));
    utoa_(g_tg[g_sel_tg].e, t); sappend(reg, t, sizeof(reg));
    argv[a++] = "--region"; argv[a++] = reg;
  }
  argv[a] = NULL;
  char b[400];
  run_capture(argv, "/run/aurora-plan.txt");
  if (read_file("/run/aurora-plan.txt", b, sizeof(b)) <= 0) { scopy(g_plan_why, "No se pudo calcular el reparto del disco", sizeof(g_plan_why)); return; }
  g_plan_ok = kv_num(b, "ok") == 1;
  g_plan_disk = (int)kv_num(b, "disk"); g_plan_esp = (int)kv_num(b, "esp");
  g_plan_root = (int)kv_num(b, "root"); g_plan_data = (int)kv_num(b, "data");
  g_plan_min = (int)kv_num(b, "min_root"); g_plan_max = (int)kv_num(b, "max_root");
  char *w = find_str(b, "why=");
  if (w) { scopy(g_plan_why, w + 4, sizeof(g_plan_why)); int l = slen(g_plan_why); while (l > 0 && (g_plan_why[l - 1] == '\n' || g_plan_why[l - 1] == ' ')) g_plan_why[--l] = 0; }
}
static unsigned long long ull_(const char *s) {
  unsigned long long v = 0;
  for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (unsigned long long)(*s - '0');
  return v;
}
static int split_fields(char *line, char **f, int max) {
  int n = 0;
  while (*line && n < max) {
    while (*line == ' ') line++;
    if (!*line) break;
    f[n++] = line;
    while (*line && *line != ' ') line++;
    if (*line) *line++ = 0;
  }
  return n;
}
#define MIN_TG_MB 4096
// Huecos y particiones vacias de los discos ocupados (de `aurora-disk list`).
static void scan_targets(void) {
  static char buf[24576];
  g_ntg = 0; g_sel_tg = -1;
  static char cmd[256];
  if (read_file("/proc/cmdline", cmd, sizeof(cmd)) > 0 && find_str(cmd, "aur.fw=bios")) scopy(g_fw, "bios", sizeof(g_fw));
  else scopy(g_fw, "uefi", sizeof(g_fw));
  char *argv[] = {"/usr/sbin/aurora-disk", "list", NULL};
  run_capture(argv, "/run/aurora-tg.txt");
  if (read_file("/run/aurora-tg.txt", buf, sizeof(buf)) <= 0) return;
  char *p = buf;
  while (*p && g_ntg < MAX_TG) {
    char *e = p;
    while (*e && *e != '\n') e++;
    char sv = *e; *e = 0;
    char *f[14];
    int n = split_fields(p, f, 14), di = -1;
    if (n >= 4 && (f[0][0] == 'F' || f[0][0] == 'P'))
      for (int i = 0; i < g_ndisks; i++) if (sequal(g_disks[i].name, f[1])) di = i;
    if (di >= 0 && !g_disks[di].is_boot && !g_disks[di].too_small && g_disks[di].parts) {
      if (f[0][0] == 'F') {
        unsigned long long st = ull_(f[2]), sec = ull_(f[3]);
        if (sec / 2048 >= MIN_TG_MB) {
          tgt_t *t = &g_tg[g_ntg++];
          t->disk = di; t->kind = 1; t->s = st; t->e = st + sec - 1; t->mb = sec / 2048; t->part[0] = 0;
        }
      } else if (n >= 11 && sequal(f[5], "-") && sequal(f[9], "-") && !sequal(f[10], "82") &&
                 !sequal(f[10], "5") && !sequal(f[10], "f") && !sequal(f[10], "85")) {
        unsigned long long st = ull_(f[3]), sec = ull_(f[4]);
        if (sec / 2048 >= MIN_TG_MB) {
          tgt_t *t = &g_tg[g_ntg++];
          t->disk = di; t->kind = 2; t->s = st; t->e = st + sec - 1; t->mb = sec / 2048;
          scopy(t->part, f[1], sizeof(t->part));
          char l = t->part[slen(t->part) - 1];
          if (l >= '0' && l <= '9') sappend(t->part, "p", sizeof(t->part));
          sappend(t->part, f[2], sizeof(t->part));
        }
      }
    }
    *e = sv;
    p = *e ? e + 1 : e;
  }
}
static void scan_disks(void) {
  static char buf[8192];
  g_ndisks = 0;
  if (read_file("/proc/partitions", buf, sizeof(buf)) < 0) return;
  char *p = buf;
  while (*p && g_ndisks < MAX_DISKS) {
    char *e = p;
    while (*e && *e != '\n') e++;
    char save = *e; *e = 0;
    // "major minor #blocks name"
    char *t = p; unsigned long long blocks = 0; int field = 0; char *name = NULL;
    while (*t) {
      while (*t == ' ') t++;
      if (!*t) break;
      char *s = t;
      while (*t && *t != ' ') t++;
      char ch = *t; *t = 0;
      if (field == 2) { blocks = 0; for (char *q = s; *q >= '0' && *q <= '9'; q++) blocks = blocks * 10 + (unsigned)(*q - '0'); }
      if (field == 3) name = s;
      field++;
      if (!ch) break;
      t++;
    }
    if (name && is_whole_disk(name) && blocks > 0) {
      disk_t *d = &g_disks[g_ndisks++];
      scopy(d->name, name, sizeof(d->name));
      d->mb = blocks / 1024;
      d->is_boot = has_iso(name);
      d->too_small = d->mb < 2048;
      d->parts = d->aurora = 0; d->os[0] = 0;
      if (!d->is_boot) probe_disk(d);
    }
    *e = save;
    p = *e ? e + 1 : e;
  }
  g_sel_disk = -1;
  for (int i = 0; i < g_ndisks && g_sel_disk < 0; i++)
    if (!g_disks[i].is_boot && !g_disks[i].too_small && !g_disks[i].parts) g_sel_disk = i;
  for (int i = 0; i < g_ndisks && g_sel_disk < 0; i++)
    if (!g_disks[i].is_boot && !g_disks[i].too_small) g_sel_disk = i;
  scan_targets();
  if (g_sel_disk >= 0 && g_disks[g_sel_disk].parts && g_ntg > 0) { g_sel_tg = 0; g_sel_disk = g_tg[0].disk; load_plan(); }
}

// ---- Cuenta ----
static int valid_user(const char *u) {
  int l = slen(u);
  if (l < 1 || l > 32) return 0;
  if (sequal(u, "root") || sequal(u, "nobody")) return 0;
  for (; *u; u++)
    if (!((*u >= 'a' && *u <= 'z') || (*u >= '0' && *u <= '9') || *u == '_' || *u == '-')) return 0;
  return 1;
}
static int validate_account(void) {
  g_err[0] = 0;
  if (!valid_user(g_user)) { scopy(g_err, "Usa solo minúsculas, números, _ y - (no 'root')", sizeof(g_err)); return 0; }
  if (slen(g_pass) < 4) { scopy(g_err, "La contraseña necesita al menos 4 caracteres", sizeof(g_err)); return 0; }
  if (!sequal(g_pass, g_pass2)) { scopy(g_err, "Las contraseñas no coinciden", sizeof(g_err)); return 0; }
  return 1;
}

// ---- Instalacion ----
static void write_hash_file(void) {
  unsigned char rnd[12] = {0};
  int fd = open("/dev/urandom", O_RDONLY_);
  if (fd >= 0) { read(fd, rnd, sizeof(rnd)); close(fd); }
  else { uint64_t t = now_ms() * 6364136223846793005ULL; for (int i = 0; i < 12; i++) rnd[i] = (unsigned char)(t >> (i * 5)); }
  static const char al[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  char salt[32] = "$6$";
  int n = 3;
  for (int i = 0; i < 12; i++) salt[n++] = al[rnd[i] & 63];
  salt[n++] = '$'; salt[n] = 0;
  char *h = crypt(g_pass, salt);
  fd = openat(-100, "/run/aurora-install.hash", O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0600);
  if (fd >= 0) {
    if (h) { write(fd, h, (unsigned long)slen(h)); write(fd, "\n", 1); }
    close(fd);
  }
}
static void start_install(void) {
  if (!g_repair) write_hash_file();
  static char disk[40], pk[160];
  disk[0] = 0; scopy(disk, "/dev/", sizeof(disk)); sappend(disk, g_disks[g_sel_disk].name, sizeof(disk));
  pk[0] = 0;
  for (int i = 0; i < N_PKG; i++)
    if (g_pkg_on[i]) { if (pk[0]) sappend(pk, " ", sizeof(pk)); sappend(pk, k_pkg_id[i], sizeof(pk)); }
  g_pct = 1; g_failed = 0; g_t_start = now_ms(); g_t_copy0 = 0;
  scopy(g_msg, g_repair ? "Reparando el arranque..." : "Iniciando la instalación...", sizeof(g_msg));
  unlink("/run/aurora-install.progress");
  static char rootmb[16];
  utoa_((unsigned long long)g_root_custom, rootmb);
  int pid = fork();
  if (pid == 0) {
    int fd = open("/dev/kmsg", O_WRONLY_);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); }
    char *argv[28]; int a = 0;
    argv[a++] = "aurora-install"; argv[a++] = "--disk"; argv[a++] = disk; argv[a++] = "--yes"; argv[a++] = "--no-reboot";
    char reg[48], rdev[40];
    if (g_sel_tg >= 0 && !g_repair) {
      char t[24]; reg[0] = 0;
      utoa_(g_tg[g_sel_tg].s, t); sappend(reg, t, sizeof(reg)); sappend(reg, ":", sizeof(reg));
      utoa_(g_tg[g_sel_tg].e, t); sappend(reg, t, sizeof(reg));
      argv[a++] = "--region"; argv[a++] = reg;
      if (g_tg[g_sel_tg].kind == 2) {
        rdev[0] = 0; scopy(rdev, "/dev/", sizeof(rdev)); sappend(rdev, g_tg[g_sel_tg].part, sizeof(rdev));
        argv[a++] = "--replace"; argv[a++] = rdev;
      }
    }
    if (g_repair) argv[a++] = "--repair";
    else {
      argv[a++] = "--user"; argv[a++] = g_user; argv[a++] = "--hash-file"; argv[a++] = "/run/aurora-install.hash";
      if (g_full[0]) { argv[a++] = "--full-name"; argv[a++] = g_full; }
      if (g_host[0]) { argv[a++] = "--hostname"; argv[a++] = g_host; }
      if (!g_autologin) argv[a++] = "--no-autologin";
      if (g_root_custom > 0) { argv[a++] = "--root-mb"; argv[a++] = rootmb; }
      if (pk[0]) { argv[a++] = "--packages"; argv[a++] = pk; }
    }
    argv[a] = NULL;
    execv("/usr/sbin/aurora-install", argv);
    {
      static const char m[] = "-1 No se encuentra /usr/sbin/aurora-install: la ISO está incompleta o desactualizada (reconstruye con make installer-iso)\n";
      int pf = openat(-100, "/run/aurora-install.progress", O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0644);
      if (pf >= 0) { write(pf, m, sizeof(m) - 1); close(pf); }
    }
    _exit(127);
  }
  g_pid = pid;
  g_step = S_INSTALL;
}
static void poll_install(void) {
  char b[256];
  if (read_file("/run/aurora-install.progress", b, sizeof(b)) > 0) {
    int neg = b[0] == '-', v = 0, i = neg ? 1 : 0;
    while (b[i] >= '0' && b[i] <= '9') v = v * 10 + (b[i++] - '0');
    while (b[i] == ' ') i++;
    int l = slen(b + i); while (l > 0 && (b[i + l - 1] == '\n' || b[i + l - 1] == '\r')) b[i + --l] = 0;
    if (neg) { g_failed = 1; scopy(g_msg, b + i, sizeof(g_msg)); }
    else { g_pct = v; scopy(g_msg, b + i, sizeof(g_msg)); if (v >= 20 && !g_t_copy0) g_t_copy0 = now_ms(); }
  }
  if (g_pid > 0) {
    int st = 0;
    int r = c_waitpid(g_pid, &st, WNOHANG_);
    if (r == g_pid) {
      g_pid = -1;
      if (st != 0 || g_failed) { g_failed = 1; if (g_msg[0] == 0) scopy(g_msg, "La instalación ha fallado", sizeof(g_msg)); }
      else g_pct = 100;
      g_step = S_DONE;
    }
  }
  g_dirty = 1;
}


// ---- Emblema de AuroraOS (assets/brand/aurora-emblem-192.argb: w,h y BGRA con alfa) ----
static uint32_t *g_emb;
static int g_emb_w, g_emb_h;
static void load_emblem(void) {
  static char *buf;
  buf = (char *)malloc(8 + 192 * 192 * 4);
  if (!buf) return;
  int fd = open("/system/brand/aurora-emblem-192.argb", O_RDONLY_);
  if (fd < 0) { free(buf); return; }
  long tot = 0, n;
  while (tot < 8 + 192 * 192 * 4 && (n = read(fd, buf + tot, (unsigned long)(8 + 192 * 192 * 4 - tot))) > 0) tot += n;
  close(fd);
  g_emb_w = *(int *)buf; g_emb_h = *(int *)(buf + 4);
  if (tot < 8 + g_emb_w * g_emb_h * 4 || g_emb_w != 192 || g_emb_h != 192) { free(buf); return; }
  g_emb = (uint32_t *)(buf + 8);
}
// Dibuja el emblema centrado en cx con ancho `size` (muestreo bilineal).
static void draw_emblem(int cx, int top, int size) {
  if (!g_emb) { // sin el recurso: baldosa verde
    fill_round(cx - size / 2, top, size, size, size / 4, P->accent);
    return;
  }
  int x0 = cx - size / 2;
  for (int j = 0; j < size; j++)
    for (int i = 0; i < size; i++) {
      int fx = i * (g_emb_w - 1) * 256 / (size - 1), fy = j * (g_emb_h - 1) * 256 / (size - 1);
      int ix = fx >> 8, iy = fy >> 8, ax = fx & 255, ay = fy & 255;
      int ix1 = ix + 1 < g_emb_w ? ix + 1 : ix, iy1 = iy + 1 < g_emb_h ? iy + 1 : iy;
      uint32_t p[4] = {g_emb[iy * g_emb_w + ix], g_emb[iy * g_emb_w + ix1], g_emb[iy1 * g_emb_w + ix], g_emb[iy1 * g_emb_w + ix1]};
      uint32_t w[4] = {(256 - ax) * (256 - ay), ax * (256 - ay), (256 - ax) * ay, ax * ay};
      uint32_t ch[4] = {0, 0, 0, 0}; // a, r, g, b ponderados (premultiplicados por alfa)
      for (int k = 0; k < 4; k++) {
        uint32_t a = p[k] >> 24;
        ch[0] += a * w[k];
        ch[1] += ((p[k] >> 16) & 0xFF) * a * w[k] / 255;
        ch[2] += ((p[k] >> 8) & 0xFF) * a * w[k] / 255;
        ch[3] += (p[k] & 0xFF) * a * w[k] / 255;
      }
      uint32_t a = ch[0] >> 16;
      if (!a) continue;
      uint32_t r = ch[1] >> 16, g = ch[2] >> 16, b = ch[3] >> 16;
      int x = x0 + i, y = top + j;
      if (x < 0 || y < 0 || x >= W || y >= H) continue;
      uint32_t d = g_px[y * W + x];
      uint32_t inv = 255 - a;
      uint32_t or_ = r + ((d >> 16) & 0xFF) * inv / 255, og = g + ((d >> 8) & 0xFF) * inv / 255, ob = b + (d & 0xFF) * inv / 255;
      g_px[y * W + x] = 0xFF000000u | (or_ > 255 ? 255 : or_) << 16 | (og > 255 ? 255 : og) << 8 | (ob > 255 ? 255 : ob);
    }
}

// ---- Interfaz ----
#define BTN_H 40
#define WIN_W 900
#define WIN_H 640
#define BAR_H 44
static int WX, WY, WW, WH; // ventana (posicion y tamano fijo)
static int g_mx = -1, g_my = -1; // puntero
static rect_t g_btn_next, g_btn_back, g_btn_a, g_btn_ok, g_btn_cancel;
static int g_next_on, g_back_on, g_a_on;
static const char *g_next_lbl, *g_a_lbl;
static rect_t g_disk_rect[MAX_DISKS], g_tg_rect[MAX_TG], g_pkg_rect[N_PKG], g_field_rect[5];
static rect_t g_btn_disks;
static rect_t g_show_rect, g_auto_rect, g_root_minus, g_root_plus, g_root_auto;
#define MAX_VIS_DISKS 5
static int g_close_on;

static int hit(rect_t r, int x, int y) { return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }
static void ctext(int cx, int y, const char *s, uint32_t col, int f) {
  int w = text_wf(s, f), m = WW - 72; // nunca se sale de la ventana
  if (w > m) textm(cx - m / 2, y, m, s, col, f);
  else textf(cx - w / 2, y, s, col, f);
}
static void button(rect_t r, const char *lbl, int primary, uint32_t bg_override) {
  int hov = hit(r, g_mx, g_my);
  uint32_t base = bg_override ? bg_override : primary ? P->accent : P->card;
  if (hov) base = aui_mix(base, 0xFFFFFF, primary || bg_override ? 40 : 18);
  if (primary || bg_override) fill_round(r.x, r.y, r.w, r.h, 10, base);
  else ring(r.x, r.y, r.w, r.h, 10, P->line, base);
  uint32_t fg = (primary || bg_override) ? P->accent_text : P->text;
  textf(r.x + (r.w - text_wf(lbl, F_BTN)) / 2, r.y + (r.h - 19) / 2, lbl, fg, F_BTN);
}
// Fuerza de la contrasena: 0 vacia, 1 debil ... 4 fuerte (longitud y variedad de caracteres).
static int pass_score(const char *p) {
  int n = slen(p), lo = 0, up = 0, di = 0, ot = 0;
  if (!n) return 0;
  for (; *p; p++) {
    if (*p >= 'a' && *p <= 'z') lo = 1; else if (*p >= 'A' && *p <= 'Z') up = 1;
    else if (*p >= '0' && *p <= '9') di = 1; else ot = 1;
  }
  int sc = lo + up + di + ot + (n >= 8) + (n >= 12) - 1;
  if (n < 6 && sc > 1) sc = 1;
  return sc < 1 ? 1 : sc > 4 ? 4 : sc;
}
static void draw_field(int idx, int x, int y, int w, const char *label, const char *val, int secret) {
  text(x, y, label, P->dim);
  rect_t r = {x, y + 22, w, 42};
  g_field_rect[idx] = r;
  ring(r.x, r.y, r.w, r.h, 9, g_field == idx ? P->accent : P->line, P->field);
  char buf[260]; int n = 0;
  for (int i = 0; val[i] && n < 250; i++) {
    if (!secret) buf[n++] = val[i];
    else if (((unsigned char)val[i] & 0xC0) != 0x80) { buf[n++] = '\xE2'; buf[n++] = '\x80'; buf[n++] = '\xA2'; } // •
  }
  buf[n] = 0;
  const char *shown = buf; // si no cabe se ve el final, donde está el cursor
  while (*shown && text_wf(shown, F_BODY) > r.w - 32)
    do shown++; while (((unsigned char)*shown & 0xC0) == 0x80);
  text(r.x + 14, r.y + 11, shown, P->text);
  if (g_field == idx && ((now_ms() / 500) & 1)) fill(r.x + 14 + text_wf(shown, F_BODY), r.y + 9, 2, 24, P->accent);
}
static void thick_line(int x0, int y0, int x1, int y1, int r, uint32_t c) {
  int dx = x1 - x0, dy = y1 - y0, n = (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy);
  if (n == 0) n = 1;
  for (int i = 0; i <= n; i++) circle(x0 + dx * i / n, y0 + dy * i / n, r, c);
}
static void switch_ctl(int x, int y, int on) {
  fill_round(x, y, 46, 26, 13, on ? P->accent : P->off);
  circle(on ? x + 33 : x + 13, y + 13, 10, 0xFFFFFFFF);
}

static int valid_host(const char *h);
// Ultimas lineas del registro del motor (para ver por que falla una instalacion).
static void draw_log_tail(int cxm, int y) {
  static char b[4096];
  int n = read_file("/run/aurora-install.log", b, sizeof(b));
  if (n <= 0) return;
  char *ln[5]; int cnt = 0;
  for (int i = 0; i < n; ) {
    char *e = b + i; while (b[i] && b[i] != '\n') i++;
    if (b[i]) b[i++] = 0;
    if (!*e) continue;
    if (cnt == 5) { for (int k = 1; k < 5; k++) ln[k - 1] = ln[k]; cnt = 4; }
    ln[cnt++] = e;
  }
  fill_round(cxm - 300, y - 8, 600, 24 * cnt + 16, 10, P->field);
  for (int k = 0; k < cnt; k++) {
    textm(cxm - 284, y + k * 24, 568, ln[k], P->dim, F_SMALL);
  }
}
static void draw(void) {
  int cxm = WX + WW / 2; // centro horizontal de la ventana
  fill(0, 0, W, H, P->bg);
  // Sombra y ventana
  fill_round(WX - 10, WY - 2, WW + 20, WH + 22, 22, P->shadow);
  fill_round(WX - 1, WY - 1, WW + 2, WH + 2, 15, P->line);
  fill_round(WX, WY, WW, WH, 14, P->win);
  fill_round(WX, WY, WW, BAR_H, 14, P->bar);
  fill(WX, WY + BAR_H / 2, WW, BAR_H / 2, P->bar);
  fill(WX, WY + BAR_H, WW, 1, P->line);
  // Semaforo: solo el rojo funciona (apaga). Minimizar y maximizar, apagados.
  g_close_on = g_step != S_INSTALL;
  circle(WX + 24, WY + BAR_H / 2, 7, g_close_on ? 0xFFFF6A3D : P->off);
  circle(WX + 48, WY + BAR_H / 2, 7, P->off);
  circle(WX + 72, WY + BAR_H / 2, 7, P->off);
  if (g_close_on) { // aspa del boton cerrar
    thick_line(WX + 21, WY + BAR_H / 2 - 3, WX + 27, WY + BAR_H / 2 + 3, 0, 0xFF5A1A08);
    thick_line(WX + 27, WY + BAR_H / 2 - 3, WX + 21, WY + BAR_H / 2 + 3, 0, 0xFF5A1A08);
  }
  ctext(cxm, WY + 14, "Instalar AuroraOS", P->dim, F_BODY);

  int by = WY + WH - 70; // fila de botones
  int pad = 44;
  g_next_on = g_back_on = g_a_on = 0;
  int cw = 600, cx = cxm - cw / 2; // columna de contenido centrada
  int ty = WY + BAR_H + 44;         // y del titulo

  if (g_step == S_DISKMGR) {
    dm_draw();   // el gestor dibuja en su propio lienzo y solo se envia ese rectangulo
    sys_win_blit(g_win, WX, WY + BAR_H + 1, WW, WH - BAR_H - 1, 0, 0, WW, g_dm_px);
    g_dirty = 0;
    return;
  }
  switch (g_step) {
  case S_WELCOME:
    draw_emblem(cxm, ty + 4, 128);
        ctext(cxm, ty + 150, "Te damos la bienvenida", P->text, F_BIG);
    ctext(cxm, ty + 220, "Vamos a instalar AuroraOS en este equipo.", P->dim, F_BODY);
    ctext(cxm, ty + 246, "Solo te harán falta unos minutos.", P->dim, F_BODY);
    g_next_lbl = "Empezar"; g_next_on = 1;
    g_a_lbl = "Abrir terminal"; g_a_on = 1;
    g_btn_disks = (rect_t){WX + pad + 172, by, 150, BTN_H};
    button(g_btn_disks, "Discos", 0, 0);
    break;
  case S_DISK: {
    ctext(cxm, ty - 14, "Elige dónde instalar", P->text, F_TITLE);
    {
      char fw[80] = "Arranque: ";
      sappend(fw, sequal(g_fw, "bios") ? "BIOS (heredado)" : "UEFI", sizeof(fw));
      ctext(cxm, ty + 40, "Elige un disco libre, o un hueco o una partición vacía junto a otro sistema.", P->dim, F_BODY);
      ctext(cxm, ty + 62, fw, P->dim, F_SMALL);
    }
    if (!g_ndisks) ctext(cxm, ty + 140, "No se ha encontrado ningún disco.", P->dim, F_BODY);
    int yy = ty + 84, limit = WY + WH - 150;
    for (int i = 0; i < MAX_DISKS && i < g_ndisks; i++) g_disk_rect[i] = (rect_t){0, 0, 0, 0};
    for (int i = 0; i < MAX_TG; i++) g_tg_rect[i] = (rect_t){0, 0, 0, 0};
    for (int i = 0; i < g_ndisks && yy + 62 <= limit; i++) {
      rect_t r = {cx, yy, cw, 62};
      g_disk_rect[i] = r;
      int dis = g_disks[i].is_boot || g_disks[i].too_small || g_disks[i].parts;
      int sel = g_sel_tg < 0 && i == g_sel_disk && !dis;
      ring(r.x, r.y, r.w, r.h, 12, sel ? P->accent : P->line, P->card);
      circle(r.x + 32, r.y + 31, 10, sel ? P->accent : P->off);
      if (!sel) circle(r.x + 32, r.y + 31, 7, P->card);
      else circle(r.x + 32, r.y + 31, 4, P->accent_text);
      char l[96] = "Disco "; sappend(l, g_disks[i].name, sizeof(l));
      text(r.x + 62, r.y + 11, l, dis ? P->dim : P->text);
      char sz[110];
      if (g_disks[i].mb >= 1024) { utoa_(g_disks[i].mb / 1024, sz); sappend(sz, " GB", sizeof(sz)); }
      else { utoa_(g_disks[i].mb, sz); sappend(sz, " MB", sizeof(sz)); }
      if (g_disks[i].is_boot) sappend(sz, "  ·  medio de instalación", sizeof(sz));
      else if (g_disks[i].too_small) sappend(sz, "  ·  demasiado pequeño", sizeof(sz));
      else if (g_disks[i].parts) {
        char n[12]; utoa_((unsigned long long)g_disks[i].parts, n);
        sappend(sz, "  ·  Ocupado", sizeof(sz));
        if (g_disks[i].os[0]) { sappend(sz, " por ", sizeof(sz)); sappend(sz, g_disks[i].os, sizeof(sz)); }
        sappend(sz, " (", sizeof(sz)); sappend(sz, n, sizeof(sz)); sappend(sz, g_disks[i].parts == 1 ? " partición)" : " particiones)", sizeof(sz));
      }
      else sappend(sz, "  ·  libre", sizeof(sz));
      textm(r.x + 62, r.y + 34, r.w - 78, sz, (!g_disks[i].is_boot && !g_disks[i].too_small && g_disks[i].parts) ? P->danger : P->dim, F_BODY);
      yy += 70;
      // destinos junto a los otros sistemas de este disco
      int any = 0;
      for (int k = 0; k < g_ntg; k++) {
        if (g_tg[k].disk != i) continue;
        any = 1;
        if (yy + 44 > limit) break;
        rect_t t = {cx + 28, yy, cw - 28, 44};
        g_tg_rect[k] = t;
        int ts = k == g_sel_tg;
        ring(t.x, t.y, t.w, t.h, 10, ts ? P->accent : P->line, P->card);
        circle(t.x + 24, t.y + 22, 8, ts ? P->accent : P->off);
        if (!ts) circle(t.x + 24, t.y + 22, 5, P->card); else circle(t.x + 24, t.y + 22, 3, P->accent_text);
        char d[120], n2[24];
        d[0] = 0;
        utoa_(g_tg[k].mb / 1024, n2);
        if (g_tg[k].kind == 1) { sappend(d, "Espacio libre de ", sizeof(d)); sappend(d, n2, sizeof(d)); sappend(d, " GB (sin tocar nada más)", sizeof(d)); }
        else { sappend(d, "Partición ", sizeof(d)); sappend(d, g_tg[k].part, sizeof(d)); sappend(d, " de ", sizeof(d)); sappend(d, n2, sizeof(d)); sappend(d, " GB sin datos (se borra y se usa)", sizeof(d)); }
        textm(t.x + 46, t.y + 13, t.w - 60, d, P->text, F_BODY);
        yy += 52;
      }
      if (g_disks[i].parts && !any && !g_disks[i].is_boot && !g_disks[i].too_small && yy + 22 <= limit) {
        textm(cx + 28, yy, cw - 28, "Sin sitio libre de 4 GB o más. Hazlo en «Discos».", P->dim, F_BODY);
        yy += 28;
      }
    }
    g_next_lbl = "Continuar"; g_back_on = 1;
    {
      int ok = g_sel_tg >= 0 ? g_plan_ok : (g_sel_disk >= 0 && !g_disks[g_sel_disk].parts);
      g_next_on = ok;
      if (g_sel_tg >= 0 && !g_plan_ok && g_plan_why[0]) ctext(cxm, WY + WH - 118, g_plan_why, P->danger, F_SMALL);
    }
    if (g_sel_disk >= 0 && g_disks[g_sel_disk].aurora) g_a_lbl = "Reparar arranque";
    else g_a_lbl = "Buscar discos";
    g_a_on = 1;
    g_btn_disks = (rect_t){WX + pad + 172, by, 150, BTN_H};
    button(g_btn_disks, "Discos", 0, 0);
    break;
  }
  case S_ACCOUNT: {
    ctext(cxm, ty - 8, "Crea tu cuenta", P->text, F_TITLE);
    int fy = ty + 44;
    draw_field(0, cx, fy, cw, "Nombre completo", g_full, 0);
    draw_field(1, cx, fy + 84, cw, "Nombre de usuario", g_user, 0);
    draw_field(2, cx, fy + 168, cw, "Contraseña", g_pass, !g_show_pass);
    draw_field(3, cx, fy + 260, cw, "Repetir contraseña", g_pass2, !g_show_pass);
    {
      const char *sl = g_show_pass ? "Ocultar" : "Mostrar";
      g_show_rect = (rect_t){cx + cw - text_wf(sl, F_SMALL) - 8, fy + 164, text_wf(sl, F_SMALL) + 16, 22};
      textf(g_show_rect.x + 8, fy + 168, sl, P->accent, F_SMALL);
      int sc = pass_score(g_pass);
      static const char *k_sn[] = {"", "Débil", "Aceptable", "Buena", "Fuerte"};
      uint32_t scol = sc <= 1 ? P->danger : sc == 2 ? 0xFFFFB84D : P->accent;
      for (int i = 0; i < 4; i++) fill_round(cx + i * 54, fy + 238, 50, 4, 2, i < sc ? scol : P->line);
      if (sc) textf(cx + 4 * 54 + 6, fy + 233, k_sn[sc], P->dim, F_SMALL);
    }
    if (g_err[0]) ctext(cxm, fy + 340, g_err, P->danger, F_BODY);
    g_next_lbl = "Continuar"; g_next_on = 1; g_back_on = 1;
    break;
  }
  case S_SYSTEM: {
    ctext(cxm, ty - 8, "Tu equipo", P->text, F_TITLE);
    int fy = ty + 40;
    draw_field(4, cx, fy, cw, "Nombre del equipo", g_host, 0);
    if (!valid_host(g_host)) textf(cx, fy + 68, "Usa minúsculas, números y guiones (no al principio ni al final)", P->danger, F_SMALL);
    // Inicio de sesion automatico
    rect_t a = {cx, fy + 84, cw, 54};
    g_auto_rect = a;
    ring(a.x, a.y, a.w, a.h, 12, P->line, P->card);
    text(a.x + 20, a.y + 8, "Iniciar sesión automáticamente", P->text);
    text(a.x + 20, a.y + 29, g_autologin ? "Entras al escritorio sin escribir la contraseña" : "Se pedirá la contraseña al arrancar", P->dim);
    switch_ctl(a.x + a.w - 46 - 18, a.y + 14, g_autologin);
    // Reparto del disco
    int ly = fy + 156;
    text(cx, ly, "Reparto del disco", P->dim);
    if (!g_plan_ok) {
      ctext(cxm, ly + 40, g_plan_why[0] ? g_plan_why : "No se puede instalar en este disco", P->danger, F_BODY);
    } else {
      int total = g_plan_esp + g_plan_root + g_plan_data;
      rect_t br = {cx, ly + 26, cw, 18};
      int w1 = br.w * g_plan_esp / total; if (w1 < 6) w1 = 6;
      int w2 = br.w * g_plan_root / total;
      fill_round(br.x, br.y, w1 - 2, br.h, 5, P->dim);
      fill_round(br.x + w1, br.y, w2 - 2, br.h, 5, P->accent);
      fill_round(br.x + w1 + w2, br.y, br.w - w1 - w2, br.h, 5, P->off);
      char l[64];
      #define SZSTR(mb) do { if ((mb) >= 1024) { utoa_((unsigned long long)(mb) / 1024, l); sappend(l, " GB", sizeof(l)); } else { utoa_((unsigned long long)(mb), l); sappend(l, " MB", sizeof(l)); } } while (0)
      l[0] = 0; sappend(l, "Arranque ", sizeof(l)); { char t[24]; if (g_plan_esp >= 1024) { utoa_((unsigned long long)g_plan_esp / 1024, t); sappend(t, " GB", sizeof(t)); } else { utoa_((unsigned long long)g_plan_esp, t); sappend(t, " MB", sizeof(t)); } sappend(l, t, sizeof(l)); }
      textf(cx, ly + 52, l, P->dim, F_SMALL);
      l[0] = 0; SZSTR(g_plan_root); { char t[64] = "Sistema "; sappend(t, l, sizeof(t)); textf(cx + 150, ly + 52, t, P->text, F_SMALL); }
      l[0] = 0; SZSTR(g_plan_data); { char t[64] = "Datos y archivos personales "; sappend(t, l, sizeof(t)); textf(cx + 290, ly + 52, t, P->text, F_SMALL); }
      #undef SZSTR
      // Ajuste del tamano del sistema (el resto es para tus datos)
      int by2 = ly + 82;
      g_root_minus = (rect_t){cx, by2, 40, 34};
      g_root_plus = (rect_t){cx + 48, by2, 40, 34};
      g_root_auto = (rect_t){cx + cw - 150, by2, 150, 34};
      button(g_root_minus, "−", 0, 0); button(g_root_plus, "+", 0, 0);
      button(g_root_auto, "Recomendado", g_root_custom == 0, 0);
      textf(cx + 100, by2 + 8, "Tamaño del sistema. El resto es para tus archivos.", P->dim, F_SMALL);
    }
    g_next_lbl = "Instalar"; g_next_on = g_plan_ok; g_back_on = 1;
    break;
  }
  case S_EXTRAS:
    ctext(cxm, ty - 8, "Extras opcionales", P->text, F_TITLE);
    ctext(cxm, ty + 38, "Se descargan después, la primera vez que haya red.", P->dim, F_BODY);
    ctext(cxm, ty + 60, "Puedes saltarte esto y añadirlos más tarde.", P->dim, F_BODY);
    for (int i = 0; i < N_PKG; i++) {
      rect_t r = {cx, ty + 98 + i * 64, cw, 54};
      g_pkg_rect[i] = r;
      ring(r.x, r.y, r.w, r.h, 12, P->line, P->card);
      text(r.x + 20, r.y + 8, k_pkg_name[i], P->text);
      char d[64]; d[0] = 0; scopy(d, k_pkg_desc[i], sizeof(d)); sappend(d, "  ·  ", sizeof(d)); sappend(d, k_pkg_size[i], sizeof(d));
      text(r.x + 20, r.y + 29, d, P->dim);
      switch_ctl(r.x + r.w - 46 - 18, r.y + 14, g_pkg_on[i]);
    }
    g_next_lbl = "Instalar"; g_next_on = 1; g_back_on = 1;
    break;
  case S_INSTALL: {
    ctext(cxm, ty + 10, g_repair ? "Reparando el arranque" : "Instalando AuroraOS", P->text, F_TITLE);
    char pc[16]; utoa_((unsigned long long)g_pct, pc); sappend(pc, " %", sizeof(pc));
    ctext(cxm, ty + 62, pc, P->accent, F_BIG);
    rect_t r = {cxm - 240, ty + 132, 480, 10};
    fill_round(r.x, r.y, r.w, r.h, 5, P->line);
    int fw = r.w * g_pct / 100;
    if (fw > 10) fill_round(r.x, r.y, fw, r.h, 5, P->accent);
    ctext(cxm, ty + 156, g_msg, P->dim, F_BODY);
    if (!g_repair) {
      static const char *k_st[] = {"Preparar el disco", "Copiar el sistema", "Crear tu cuenta", "Instalar el arranque", "Comprobar la instalación"};
      int cur = g_pct < 20 ? 0 : g_pct < 80 ? 1 : g_pct < 86 ? 2 : g_pct < 94 ? 3 : 4;
      for (int i = 0; i < 5; i++) {
        int y = ty + 206 + i * 30, x = cxm - 150;
        if (i < cur) {
          circle(x + 9, y + 10, 9, P->accent);
          thick_line(x + 4, y + 10, x + 8, y + 14, 1, P->accent_text);
          thick_line(x + 8, y + 14, x + 15, y + 6, 1, P->accent_text);
        } else if (i == cur) { circle(x + 9, y + 10, 9, P->accent); circle(x + 9, y + 10, 4, P->accent_text); }
        else { circle(x + 9, y + 10, 9, P->off); circle(x + 9, y + 10, 6, P->win); }
        text(x + 30, y, k_st[i], i <= cur ? P->text : P->dim);
      }
    }
    // Tiempo transcurrido y, durante la copia, el que queda
    char tm[96] = "Han pasado ";
    uint64_t el = (now_ms() - g_t_start) / 1000;
    { char t[16]; utoa_(el / 60, t); sappend(tm, t, sizeof(tm)); sappend(tm, " min ", sizeof(tm)); utoa_(el % 60, t); sappend(tm, t, sizeof(tm)); sappend(tm, " s", sizeof(tm)); }
    if (g_t_copy0 && g_pct > 24 && g_pct < 80) {
      uint64_t ce = (now_ms() - g_t_copy0) / 1000;
      uint64_t left = ce * (uint64_t)(80 - g_pct) / (uint64_t)(g_pct - 20);
      char t[16]; utoa_(left / 60 + 1, t);
      sappend(tm, "  ·  quedan unos ", sizeof(tm)); sappend(tm, t, sizeof(tm)); sappend(tm, " min", sizeof(tm));
    }
    ctext(cxm, ty + 372, tm, P->dim, F_SMALL);
    ctext(cxm, ty + 394, "No apagues el equipo.", P->dim, F_SMALL);
    break;
  }
  case S_DONE:
    if (g_failed) {
      circle(cxm, ty + 52, 40, P->danger);
      ctext(cxm, ty + 30, "!", P->accent_text, F_BIG);
      ctext(cxm, ty + 120, "No se ha podido instalar", P->text, F_TITLE);
      ctext(cxm, ty + 164, g_msg, P->text, F_BODY);
      draw_log_tail(cxm, ty + 202);
      ctext(cxm, ty + 316, "Puedes reintentarlo o abrir un terminal. El registro está en /run/aurora-install.log.", P->dim, F_SMALL);
      g_next_lbl = "Reintentar"; g_next_on = 1;
      g_a_lbl = "Abrir terminal"; g_a_on = 1;
    } else {
      circle(cxm, ty + 52, 40, P->accent);
      thick_line(cxm - 16, ty + 54, cxm - 5, ty + 66, 3, P->accent_text);
      thick_line(cxm - 5, ty + 66, cxm + 18, ty + 38, 3, P->accent_text);
      if (g_repair) {
        ctext(cxm, ty + 120, "Arranque reparado", P->text, F_TITLE);
        ctext(cxm, ty + 172, "Se han repuesto el cargador, el kernel y el initrd. No se ha borrado nada.", P->text, F_BODY);
      } else {
        ctext(cxm, ty + 120, "AuroraOS está instalado", P->text, F_TITLE);
        char l[96] = "Tu usuario es "; sappend(l, g_user, sizeof(l));
        ctext(cxm, ty + 172, l, P->text, F_BODY);
      }
      ctext(cxm, ty + 204, "Retira el medio de instalación y reinicia para empezar.", P->dim, F_BODY);
      g_next_lbl = "Reiniciar"; g_next_on = 1;
      g_a_lbl = "Apagar"; g_a_on = 1;
    }
    break;
  }

  // Puntos de progreso (solo en los pasos de datos)
  if (g_step < N_DOTS)
    for (int i = 0; i < N_DOTS; i++)
      circle(cxm - (N_DOTS - 1) * 12 + i * 24, by + BTN_H / 2, i == g_step ? 5 : 4, i == g_step ? P->text : P->off);
  g_btn_next = (rect_t){WX + WW - pad - 160, by, 160, BTN_H};
  g_btn_back = (rect_t){WX + WW - pad - 160 - 12 - 120, by, 120, BTN_H};
  g_btn_a = (rect_t){WX + pad, by, 160, BTN_H};
  if (g_step == S_WELCOME || g_step == S_DONE) g_btn_next.x = WX + WW - pad - 160;
  if (g_next_on) button(g_btn_next, g_next_lbl, 1, 0);
  if (g_back_on) button(g_btn_back, "Atrás", 0, 0);
  if (g_a_on) button(g_btn_a, g_a_lbl, 0, 0);

  // Hoja de confirmacion (sobre la ventana)
  if (g_confirm) {
    // Oscurecer la ventana tras la hoja (respetando las esquinas redondeadas).
    for (int j = WY; j < WY + WH && j < H; j++)
      for (int i = WX; i < WX + WW && i < W; i++) {
        int ex = i < WX + 14 ? WX + 14 - i : (i >= WX + WW - 14 ? i - (WX + WW - 15) : 0);
        int ey = j < WY + 14 ? WY + 14 - j : (j >= WY + WH - 14 ? j - (WY + WH - 15) : 0);
        if (ex && ey && ex * ex + ey * ey > 196) continue;
        uint32_t c = g_px[j * W + i];
        g_px[j * W + i] = 0xFF000000u | (((c >> 16 & 0xFF) * 45 / 100) << 16) | (((c >> 8 & 0xFF) * 45 / 100) << 8) | ((c & 0xFF) * 45 / 100);
      }
    rect_t sh = {cxm - 290, WY + WH / 2 - 170, 580, 340};
    fill_round(sh.x - 1, sh.y - 1, sh.w + 2, sh.h + 2, 17, P->line);
    fill_round(sh.x, sh.y, sh.w, sh.h, 16, P->bar);
    ctext(cxm, sh.y + 28, g_sel_tg >= 0 ? "¿Instalar junto a otros sistemas?" : "¿Borrar el disco e instalar?", P->text, F_TITLE);
    {
      char l[120];
      int ly = sh.y + 92, lx = sh.x + 44;
      l[0] = 0; sappend(l, "Disco: ", sizeof(l)); sappend(l, g_disks[g_sel_disk].name, sizeof(l));
      if (g_sel_tg < 0) sappend(l, "  (se borra todo su contenido)", sizeof(l));
      else if (g_tg[g_sel_tg].kind == 2) { sappend(l, "  (se borra solo ", sizeof(l)); sappend(l, g_tg[g_sel_tg].part, sizeof(l)); sappend(l, ")", sizeof(l)); }
      else sappend(l, "  (solo el espacio libre elegido)", sizeof(l));
      textm(lx, ly, 492, l, P->danger, F_BODY);
      l[0] = 0; sappend(l, "Usuario: ", sizeof(l)); sappend(l, g_user, sizeof(l)); sappend(l, g_autologin ? "  (entra sin contraseña)" : "  (pide contraseña)", sizeof(l));
      text(lx, ly + 28, l, P->text);
      l[0] = 0; sappend(l, "Equipo: ", sizeof(l)); sappend(l, g_host, sizeof(l));
      text(lx, ly + 56, l, P->text);
      { char t[24]; l[0] = 0; sappend(l, "Sistema: ", sizeof(l)); utoa_((unsigned long long)g_plan_root / 1024, t); sappend(l, t, sizeof(l)); sappend(l, " GB   Datos: ", sizeof(l)); utoa_((unsigned long long)g_plan_data / 1024, t); sappend(l, t, sizeof(l)); sappend(l, " GB", sizeof(l)); text(lx, ly + 84, l, P->text); }
      text(lx, ly + 112, "Aplicaciones: todas (los extras se descargan con red)", P->text);
      ctext(cxm, ly + 150, "Esta acción no se puede deshacer.", P->dim, F_SMALL);
    }
    g_btn_cancel = (rect_t){sh.x + 36, sh.y + sh.h - 64, 200, BTN_H};
    g_btn_ok = (rect_t){sh.x + sh.w - 36 - 240, sh.y + sh.h - 64, 240, BTN_H};
    button(g_btn_cancel, "Cancelar", 0, 0);
    button(g_btn_ok, "Borrar e instalar", 0, P->danger);
  }
  sys_win_blit(g_win, 0, 0, W, H, 0, 0, W, g_px);
  g_dirty = 0;
}

static int valid_host(const char *h) {
  int l = slen(h);
  if (l < 1 || l > 32 || h[0] == '-' || h[l - 1] == '-') return 0;
  for (; *h; h++)
    if (!((*h >= 'a' && *h <= 'z') || (*h >= '0' && *h <= '9') || *h == '-')) return 0;
  return 1;
}
static void start_repair(void) {
  g_repair = 1;
  start_install();
}
static void open_diskmgr(void) {
  int w = WW, h = WH - BAR_H - 1;
  if (!g_dm_px) g_dm_px = (uint32_t *)malloc((size_t)w * h * 4);
  if (!g_dm_px) return;
  g_dm_from = g_step == S_DISK ? S_DISK : S_WELCOME;
  dm_open((aui_canvas_t){g_dm_px, w, h}, 1);
  g_step = S_DISKMGR; g_dirty = 1;
}
static void close_diskmgr(void) {
  if (dm_busy()) return;
  g_step = g_dm_from;
  scan_disks();   // el usuario pudo borrar o crear particiones
  if (g_step == S_DISK) scan_disks();
  g_dirty = 1;
}
static void go_next(void) {
  switch (g_step) {
  case S_WELCOME: g_repair = 0; scan_disks(); g_step = S_DISK; break;
  case S_DISK:
    if (g_sel_tg >= 0) { load_plan(); if (!g_plan_ok) break; g_err[0] = 0; g_step = S_ACCOUNT; }
    else if (g_sel_disk >= 0 && !g_disks[g_sel_disk].parts) { load_plan(); g_err[0] = 0; g_step = S_ACCOUNT; }
    break;
  case S_ACCOUNT: if (validate_account()) { g_field = 4; g_err[0] = 0; g_step = S_SYSTEM; } break;
  case S_SYSTEM:
    if (!g_plan_ok) break;
    if (!valid_host(g_host)) break;
    // Sin pregunta de extras: se instalan todos (se descargan con red al primer arranque).
    for (int i = 0; i < N_PKG; i++) g_pkg_on[i] = 1;
    g_confirm = 1; break;
  case S_EXTRAS: g_confirm = 1; break;
  case S_DONE:
    if (g_failed) { g_step = g_repair ? S_DISK : S_SYSTEM; if (g_repair) g_repair = 0; g_failed = 0; }
    else run_cmd("/usr/bin/reboot", NULL);
    break;
  }
  g_dirty = 1;
}
static void go_back(void) {
  if (g_step > S_WELCOME && g_step < S_INSTALL) g_step--;
  if (g_step == S_ACCOUNT) g_field = 0;
  g_err[0] = 0;
  g_dirty = 1;
}
static char *field_buf(int f, int *cap) {
  switch (f) {
  case 0: *cap = sizeof(g_full); return g_full;
  case 1: *cap = sizeof(g_user); return g_user;
  case 2: *cap = sizeof(g_pass); return g_pass;
  default: *cap = sizeof(g_pass2); return g_pass2;
  }
}
// Sugiere el usuario a partir del nombre completo (primera palabra, minusculas).
static void suggest_user(void) {
  int n = 0;
  for (int i = 0; g_full[i] && g_full[i] != ' ' && n < 20; i++) {
    char c = g_full[i];
    if (c >= 'A' && c <= 'Z') c += 32;
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) g_user[n++] = c;
  }
  g_user[n] = 0;
}
static void on_char(int c) {
  if (g_step == S_DISKMGR) {
    dm_on_char(c);
    if (dm_g_close) { dm_g_close = 0; close_diskmgr(); }
    g_dirty = 1; return;
  }
  if (g_confirm) {
    if (c == 27) { g_confirm = 0; g_dirty = 1; }
    else if (c == 10 || c == 13) { g_confirm = 0; start_install(); g_dirty = 1; }
    return;
  }
  if (g_step == S_SYSTEM) {
    int n = slen(g_host);
    if (c == 10 || c == 13) go_next();
    else if (c == 8 || c == 127) { if (n) g_host[n - 1] = 0; }
    else if (c >= 32 && c < 127 && n < 32) {
      if (c >= 'A' && c <= 'Z') c += 32;
      if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') { g_host[n] = (char)c; g_host[n + 1] = 0; }
    }
    g_dirty = 1;
    return;
  }
  if (g_step == S_ACCOUNT) {
    int cap; char *b;
    if (c == 9) { g_field = (g_field + 1) % 4; g_dirty = 1; return; }
    if (c == 10 || c == 13) {
      if (g_field < 3) { g_field++; g_dirty = 1; } else go_next();
      return;
    }
    b = field_buf(g_field, &cap);
    int n = slen(b);
    if (c == 8 || c == 127) {
      /* borra un caracter entero (UTF-8: tambien sus bytes de continuacion) */
      while (n > 0 && ((unsigned char)b[n - 1] & 0xC0) == 0x80) b[--n] = 0;
      if (n) b[n - 1] = 0;
    }
    else if (((c >= 32 && c < 127) || (c >= 0x80 && c <= 0xFF && g_field != 1)) && n < cap - 1) {
      /* ñ, ¿, ¡, º, € llegan como bytes UTF-8 (igual que en la Terminal, donde
         luego se escribe la clave para sudo): antes se descartaban y la clave
         guardada no coincidia con la tecleada. */
      if (g_field == 1 && c >= 'A' && c <= 'Z') c += 32;
      b[n] = (char)c; b[n + 1] = 0;
    }
    if (g_field == 0 && !g_user_touched) suggest_user();
    if (g_field == 1) g_user_touched = 1;
    g_dirty = 1;
  } else if (c == 10 || c == 13) {
    if (g_step != S_INSTALL) go_next();
  }
}
static void on_click(int x, int y) {
  if (g_step == S_DISKMGR) {
    int dx0 = x - (WX + 24), dy0 = y - (WY + BAR_H / 2);
    if (dx0 * dx0 + dy0 * dy0 <= 100) { close_diskmgr(); return; }
    dm_on_click(x - WX, y - (WY + BAR_H + 1));
    if (dm_g_close) { dm_g_close = 0; close_diskmgr(); }
    g_dirty = 1; return;
  }
  if (g_confirm) {
    if (hit(g_btn_ok, x, y)) { g_confirm = 0; start_install(); }
    else if (hit(g_btn_cancel, x, y)) g_confirm = 0;
    g_dirty = 1;
    return;
  }
  // Boton rojo: apagar (no durante la instalacion)
  int dx = x - (WX + 24), dy = y - (WY + BAR_H / 2);
  if (g_close_on && dx * dx + dy * dy <= 100) { run_cmd("/usr/bin/poweroff", NULL); return; }
  if ((g_step == S_WELCOME || g_step == S_DISK) && hit(g_btn_disks, x, y)) { open_diskmgr(); return; }
  if (g_a_on && hit(g_btn_a, x, y)) {
    if (g_step == S_DISK) {
      if (g_sel_disk >= 0 && g_disks[g_sel_disk].aurora) start_repair();
      else scan_disks();
      g_dirty = 1;
      return;
    }
    if (g_step == S_DONE && !g_failed) run_cmd("/usr/bin/poweroff", NULL);
    else run_cmd("/usr/bin/terminal", NULL);
    return;
  }
  if (g_next_on && hit(g_btn_next, x, y)) { go_next(); return; }
  if (g_back_on && hit(g_btn_back, x, y)) { go_back(); return; }
  if (g_step == S_DISK)
    {
      for (int i = 0; i < g_ndisks; i++)
        if (hit(g_disk_rect[i], x, y) && !g_disks[i].is_boot && !g_disks[i].too_small && !g_disks[i].parts) { g_sel_disk = i; g_sel_tg = -1; g_dirty = 1; }
      for (int k = 0; k < g_ntg; k++)
        if (hit(g_tg_rect[k], x, y)) { g_sel_tg = k; g_sel_disk = g_tg[k].disk; load_plan(); g_dirty = 1; }
    }
  if (g_step == S_EXTRAS)
    for (int i = 0; i < N_PKG; i++)
      if (hit(g_pkg_rect[i], x, y)) { g_pkg_on[i] ^= 1; g_dirty = 1; }
  if (g_step == S_ACCOUNT) {
    for (int i = 0; i < 4; i++)
      if (hit(g_field_rect[i], x, y)) { g_field = i; g_dirty = 1; }
    if (hit(g_show_rect, x, y)) { g_show_pass ^= 1; g_dirty = 1; }
  }
  if (g_step == S_SYSTEM) {
    if (hit(g_auto_rect, x, y)) { g_autologin ^= 1; g_dirty = 1; }
    if (g_plan_ok) {
      if (hit(g_root_minus, x, y) || hit(g_root_plus, x, y)) {
        int cur = g_plan_root, nv = cur + (hit(g_root_plus, x, y) ? 4096 : -4096);
        if (nv < g_plan_min) nv = g_plan_min;
        if (nv > g_plan_max) nv = g_plan_max;
        g_root_custom = nv; load_plan(); g_dirty = 1;
      } else if (hit(g_root_auto, x, y)) { g_root_custom = 0; load_plan(); g_dirty = 1; }
    }
  }
}

int main(void) {
  extern int execl(const char *, const char *, ...);
  if (getuid() != 0) { // instalar es de root (en el LiveUSB sudo no pide clave)
    execl("/usr/bin/sudo", "sudo", "-n", "/usr/bin/aurora-installer", (char *)NULL);
    perror("sudo");
  }
  uint32_t sz = sys_screen_size();
  W = (int)(sz >> 16); H = (int)(sz & 0xFFFF);
  if (W < 640 || H < 480) { W = 1024; H = 768; }
  if (W > 4096) W = 4096;
  if (H > 4096) H = 4096;
  g_px = (uint32_t *)malloc((size_t)W * H * 4);
  if (!g_px) return 1;
  g_win = sys_win_create(0, 0, W, H, "Instalador de AuroraOS");
  if (g_win < 0) return 1;
  sys_win_set_icon(g_win, "/system/icons/app-generic.bmp");
  load_emblem();
  WW = WIN_W; WH = WIN_H;
  if (WW > W - 40) WW = W - 40;
  if (WH > H - 40) WH = H - 40;
  WX = (W - WW) / 2; WY = (H - WH) / 2;

  uint64_t last = 0;
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF);
        int pressed = ((ev.data >> 8) & 1) == 0;
        int motion = (int)((ev.data >> 9) & 1);
        if (motion && g_step != S_DISKMGR) { // resaltar el botón bajo el puntero
          const rect_t *b[] = {&g_btn_next, &g_btn_back, &g_btn_a, &g_btn_disks, &g_btn_ok, &g_btn_cancel, &g_root_minus, &g_root_plus, &g_root_auto};
          for (unsigned i = 0; i < sizeof(b) / sizeof(b[0]); i++)
            if (hit(*b[i], g_mx, g_my) != hit(*b[i], ev.x, ev.y)) g_dirty = 1;
          g_mx = ev.x; g_my = ev.y;
        }
        if (g_step == S_DISKMGR && (btn == 64 || btn == 65)) { dm_wheel(btn == 64 ? -1 : 1); g_dirty = 1; continue; }
        if (g_step == S_DISKMGR && btn == 0) {
          int dx0 = ev.x - WX, dy0 = ev.y - (WY + BAR_H + 1);
          if (pressed && !motion) on_click(ev.x, ev.y);
          else if (motion) { dm_on_mouse(dx0, dy0, 1); if (dm_g_dirty) g_dirty = 1; }
          else if (!pressed) { dm_on_mouse(dx0, dy0, 2); if (dm_g_dirty) g_dirty = 1; }
        } else if (btn == 0 && pressed && !motion) on_click(ev.x, ev.y);
      } else if (ev.type == WINSRV_EV_TTY_INPUT) {
        on_char(ev.x);
      } else if (ev.type == WINSRV_EV_FOCUS) {
        g_dirty = 1;
      }
    }
    uint64_t t = now_ms();
    if (t - last >= 250) {
      last = t;
      if (g_step == S_INSTALL) poll_install();
      if (g_step == S_ACCOUNT) g_dirty = 1; // cursor parpadeante
      if (g_step == S_DISKMGR) { dm_tick(); if (dm_g_dirty) g_dirty = 1; }
    }
    if (g_dirty) draw();
    usleep(30000);
  }
  return 0;
}
