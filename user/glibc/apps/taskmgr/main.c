// user/glibc/apps/taskmgr/main.c
//
// Monitor de rendimiento de Aurora OS, al estilo del Administrador de tareas
// de Windows:
//   - Procesos: aplicaciones con todos sus procesos dentro, segundo plano y
//     sistema; CPU, memoria y disco con la celda más intensa cuanto más uso.
//   - Rendimiento: CPU (y cada núcleo), memoria, cada disco y cada red con su
//     historial de 60 s y sus datos.
//   - Usuarios: lo mismo que Procesos, agrupado por usuario.
//   - Detalles: tabla técnica (PID, estado, usuario, hilos, orden completa).
// Datos: ASYS_SYSINFO, ASYS_PROCLIST y /proc (status, io, cmdline, cpuinfo,
// meminfo, diskstats, partitions, net/dev). La ventana se puede redimensionar.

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
#include "../../../syscall.h"
#include <stdlib.h>
#include <time.h>

#undef puts
#undef printf
#undef readdir
#include <dirent.h>
#include <stdio.h>

#include "../../../lib/text_aa.h"
#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_icons.h"

extern void _exit(int status) __attribute__((noreturn));

#define TITLEBAR_H 38 // = AURORA_TITLEBAR_HEIGHT (kernel/gfx/theme.h)
#define HIST_N 61
#define MAX_PROCS 256
#define MAX_ROWS (MAX_PROCS * 2 + 8)
#define ROW_H 32
#define BAR_H 60  // título, buscador y botón
#define HEAD_H 56 // cabecera de la tabla
#define FOOT_H 38

typedef struct {
  uint32_t bg, side, line, text, dim, accent, accent_text, sel, danger, field, hover;
} palette_t;

static const palette_t PAL_DARK = {0xFF171C2C, 0xFF1E2335, 0xFF2C344A, 0xFFFFFFFF,
                                   0xFFA9B1CC, 0xFFA47CFF, 0xFFFFFFFF, 0xFF4D359E,
                                   0xFFFF6A3D, 0xFF252B3F, 0xFF23293D};
static const palette_t PAL_LIGHT = {0xFFF5F7FF, 0xFFFFFFFF, 0xFFDADFF0, 0xFF151B33,
                                    0xFF596382, 0xFF6B3BE8, 0xFFFFFFFF, 0xFFDCCBFF,
                                    0xFFD9481F, 0xFFE8ECFA, 0xFFE8ECFA};
static const palette_t *P = &PAL_DARK;

static aui_canvas_t cv;
#define W cv.w
#define H cv.h
static const font_aa_t *g_font, *g_bold, *g_small, *g_big;
static int g_win = -1;
enum { TAB_PROC, TAB_PERF, TAB_USERS, TAB_DET, N_TABS };
static int g_tab = TAB_PROC;
static int g_dirty = 1;
static uint32_t g_theme_seen;

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

// ---- Dibujo básico ----
static void fill(int x, int y, int w, int h, uint32_t c) { aui_fill(&cv, x, y, w, h, c); }
static void fill_round(int x, int y, int w, int h, int r, uint32_t c) {
  if (w > 0 && h > 0)
    aui_fill_round(&cv, x, y, w, h, r, c);
}
static void box(int x, int y, int w, int h, const char *s, uint32_t c, const font_aa_t *f) {
  aui_text_box(&cv, x, y, w, h, s, c, f, 0);
}
static void box_r(int x, int y, int w, int h, const char *s, uint32_t c, const font_aa_t *f) {
  aui_text_box(&cv, x, y, w, h, s, c, f, 1);
}

// Zonas pulsables: se apuntan al dibujar y se consultan al mover o pulsar.
enum {
  Z_NONE, Z_NAV, Z_SEARCH, Z_CLEAR, Z_KILL, Z_COL, Z_ROW, Z_ARROW, Z_RES, Z_CORES, Z_MENU, Z_SCROLL
};
typedef struct { int x, y, w, h, id, arg; } zone_t;
static zone_t g_z[400];
static int g_nz, g_hover_id, g_hover_arg = -1;
static void zone(int x, int y, int w, int h, int id, int arg) {
  if (g_nz < (int)(sizeof(g_z) / sizeof(g_z[0])))
    g_z[g_nz++] = (zone_t){x, y, w, h, id, arg};
}
static int hot(int id, int arg) { return g_hover_id == id && g_hover_arg == arg; }

// ---- Textos de magnitudes (coma decimal) ----
static void fmt_bytes(char *o, size_t cap, double b, const char *suffix) {
  static const char *const u[] = {"B", "KB", "MB", "GB", "TB"};
  int i = 0;
  while (b >= 1000 && i < 4) {
    b /= 1024;
    i++;
  }
  if (i == 0 || b >= 99.95)
    snprintf(o, cap, "%d %s%s", (int)(b + 0.5), u[i], suffix);
  else {
    int d = (int)(b * 10 + 0.5);
    snprintf(o, cap, "%d,%d %s%s", d / 10, d % 10, u[i], suffix);
  }
}
static void fmt_kb(char *o, size_t cap, uint64_t kb) { fmt_bytes(o, cap, (double)kb * 1024.0, ""); }
static void fmt_pct(char *o, size_t cap, float p) {
  int d = (int)(p * 10 + 0.5f);
  if (d >= 1000)
    snprintf(o, cap, "100 %%");
  else
    snprintf(o, cap, "%d,%d %%", d / 10, d % 10);
}
static void fmt_time(char *o, size_t cap, uint64_t s) {
  if (s >= 86400)
    snprintf(o, cap, "%u d %u:%02u:%02u", (unsigned)(s / 86400), (unsigned)(s / 3600 % 24),
             (unsigned)(s / 60 % 60), (unsigned)(s % 60));
  else
    snprintf(o, cap, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
}

static int slurp(const char *path, char *buf, int cap) {
  FILE *f = fopen(path, "r");
  if (!f)
    return -1;
  int n = (int)fread(buf, 1, (size_t)cap - 1, f);
  fclose(f);
  if (n < 0)
    n = 0;
  buf[n] = 0;
  return n;
}
static uint64_t field_u64(const char *txt, const char *key) {
  const char *p = strstr(txt, key);
  return p ? strtoull(p + strlen(key), NULL, 10) : 0;
}

// ---------------------------------------------------------------------------
// Aplicaciones conocidas: proceso -> nombre e icono
// ---------------------------------------------------------------------------
typedef struct { char proc[24], name[40], icon[64]; } known_t;
static known_t g_apps[256];
static int g_napps;

static void app_add(const char *proc, const char *name, const char *icon) {
  if (g_napps >= (int)(sizeof(g_apps) / sizeof(g_apps[0])) || !proc[0])
    return;
  known_t *a = &g_apps[g_napps++];
  snprintf(a->proc, sizeof(a->proc), "%s", proc);
  snprintf(a->name, sizeof(a->name), "%s", name);
  snprintf(a->icon, sizeof(a->icon), "%s", icon);
}

static int exists(const char *p) {
  FILE *f = fopen(p, "rb");
  if (f)
    fclose(f);
  return f != NULL;
}

static void find_icon(const char *icon, const char *id, char *out, size_t cap) {
  out[0] = 0;
  if (icon[0] == '/') {
    if (strlen(icon) < cap && exists(icon))
      snprintf(out, cap, "%s", icon);
    return;
  }
  static const char *const pat[] = {"/tmp/aurora-icons/app-%s.bmp",
                                    "/usr/share/icons/hicolor/128x128/apps/%s.png",
                                    "/usr/share/icons/hicolor/64x64/apps/%s.png",
                                    "/usr/share/icons/hicolor/48x48/apps/%s.png",
                                    "/usr/share/icons/hicolor/256x256/apps/%s.png",
                                    "/usr/share/pixmaps/%s.png"};
  for (int i = 0; i < 6; i++) {
    char p[160];
    snprintf(p, sizeof(p), pat[i], i == 0 ? id : icon);
    if (strlen(p) < cap && exists(p)) {
      snprintf(out, cap, "%s", p);
      return;
    }
  }
}

static void load_apps(void) {
  static const char *const native[][3] = {
      {"notas", "Notas", "notas"}, {"archivos", "Archivos", "archivos"},
      {"taskmgr", "Monitor de rendimiento", "monitor"}, {"terminal", "Terminal", "terminal"},
      {"calculadora", "Calculadora", "calculadora"}, {"configuracion", "Configuración", "configuracion"},
      {"imagenes", "Imágenes", "imagenes"}, {"tienda", "Tienda", "tienda"},
      {"discos", "Discos", "generic"}, {"aurora-installer", "Instalador de AuroraOS", "generic"}};
  for (unsigned i = 0; i < sizeof(native) / sizeof(native[0]); i++) {
    char ic[64];
    snprintf(ic, sizeof(ic), "/system/icons/app-%s.bmp", native[i][2]);
    app_add(native[i][0], native[i][1], ic);
  }
  DIR *d = opendir("/usr/share/applications");
  if (!d)
    return;
  struct dirent *e;
  static char txt[16384];
  while ((e = readdir(d))) {
    size_t l = strlen(e->d_name);
    char path[320];
    if (l < 9 || strcmp(e->d_name + l - 8, ".desktop"))
      continue;
    snprintf(path, sizeof(path), "/usr/share/applications/%s", e->d_name);
    if (slurp(path, txt, sizeof(txt)) <= 0 || strstr(txt, "NoDisplay=true"))
      continue;
    char name[40] = "", exec[128] = "", icon[64] = "", id[64];
    snprintf(id, sizeof(id), "%.*s", (int)(l - 8), e->d_name);
    for (char *ln = strtok(txt, "\n"); ln; ln = strtok(NULL, "\n")) {
      if (ln[0] == '[' && strcmp(ln, "[Desktop Entry]"))
        break;
      if (!strncmp(ln, "Name=", 5) && !name[0])
        snprintf(name, sizeof(name), "%s", ln + 5);
      else if (!strncmp(ln, "Name[es]=", 9))
        snprintf(name, sizeof(name), "%s", ln + 9);
      else if (!strncmp(ln, "Exec=", 5) && !exec[0])
        snprintf(exec, sizeof(exec), "%s", ln + 5);
      else if (!strncmp(ln, "Icon=", 5) && !icon[0])
        snprintf(icon, sizeof(icon), "%s", ln + 5);
    }
    char *sp = strchr(exec, ' ');
    if (sp)
      *sp = 0;
    const char *b = strrchr(exec, '/');
    b = b ? b + 1 : exec;
    if (!name[0] || !b[0] || !strcmp(b, "env") || !strcmp(b, "sh") || !strcmp(b, "aurora-run"))
      continue;
    char ip[64];
    find_icon(icon, id, ip, sizeof(ip));
    app_add(b, name, ip);
  }
  closedir(d);
}

static const known_t *app_of(const char *proc, const char *exe) {
  for (int i = 0; i < g_napps; i++)
    // El kernel corta el nombre del proceso a 15 letras.
    if (!strncmp(g_apps[i].proc, proc, 15) || (exe[0] && !strcmp(g_apps[i].proc, exe)))
      return &g_apps[i];
  return NULL;
}

// Procesos de Aurora con un nombre que se entienda.
static const char *service_name(const char *n) {
  static const char *const m[][2] = {
      {"init", "Arranque del sistema"}, {"escritorio", "Servicio del escritorio"},
      {"aplicaciones", "Panel de aplicaciones"}, {"bloqueo", "Pantalla de bloqueo"},
      {"aurora-wayland", "Ventanas de apps de Linux"}, {"Xwayland", "Ventanas de apps X11"},
      {"pulseaudio", "Sonido"}, {"dbus-daemon", "Mensajes entre aplicaciones"},
      {"aurora-run", "Lanzador de apps de Linux"}, {"aurora-bt", "Bluetooth"},
      {"wpa_supplicant", "Conexión Wi-Fi"}, {"aurora-notify", "Notificaciones"},
      {"wineserver", "Servidor de Wine"}, {"bash", "Consola (bash)"}, {"sh", "Consola (sh)"}};
  for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++)
    if (!strncmp(n, m[i][0], 15))
      return m[i][1];
  return NULL;
}

// ---- Usuarios ----
static const char *user_name(int uid) {
  static struct { int uid; char n[32]; } c[32];
  static int n, loaded;
  if (!loaded) {
    static char t[8192];
    loaded = 1;
    if (slurp("/etc/passwd", t, sizeof(t)) > 0)
      for (char *l = strtok(t, "\n"); l && n < 32; l = strtok(NULL, "\n")) {
        char *a = strchr(l, ':'), *b = a ? strchr(a + 1, ':') : NULL;
        if (!b)
          continue;
        c[n].uid = atoi(b + 1);
        snprintf(c[n++].n, sizeof(c[0].n), "%.*s", (int)(a - l), l);
      }
  }
  for (int i = 0; i < n; i++)
    if (c[i].uid == uid)
      return c[i].n;
  static char t[4][16];
  static int k;
  k = (k + 1) & 3;
  snprintf(t[k], sizeof(t[0]), "%d", uid);
  return t[k];
}

// ---------------------------------------------------------------------------
// Muestreo de procesos
// ---------------------------------------------------------------------------
typedef struct {
  int pid, ppid, uid, threads;
  char state;
  char name[17], exe[32], cmd[160];
  uint64_t cpu_ms, rss_kb, io; // io: bytes acumulados en disco
  float cpu;                   // % del equipo entero
  double iorate;               // bytes/s
  const known_t *app;
  int owner; // índice del proceso que hace de cabeza de su grupo
} proc_t;
static proc_t g_p[MAX_PROCS], g_old[MAX_PROCS];
static int g_np, g_nold, g_nthreads;
static uint64_t g_proc_t;

static aurora_sysinfo_t g_si, g_sip;
static int g_have_prev;

static void sample_procs(void) {
  static aurora_procinfo_t raw[MAX_PROCS];
  int n = sys_proclist(raw, MAX_PROCS);
  if (n < 0)
    return;
  memcpy(g_old, g_p, sizeof(proc_t) * (size_t)g_np);
  g_nold = g_np;
  uint64_t t = now_ms(), dt = g_proc_t ? t - g_proc_t : 0;
  g_proc_t = t;
  g_np = 0;
  g_nthreads = 0;
  int nc = g_si.ncpu ? (int)g_si.ncpu : 1;
  static char txt[4096];
  for (int i = 0; i < n; i++) {
    proc_t *p = &g_p[g_np];
    memset(p, 0, sizeof(*p));
    p->pid = (int)raw[i].pid;
    p->ppid = (int)raw[i].ppid;
    p->state = (char)raw[i].state;
    memcpy(p->name, raw[i].name, 16);
    p->cpu_ms = raw[i].cpu_ticks;
    p->uid = 0;
    p->threads = 1;
    const proc_t *o = NULL;
    for (int j = 0; j < g_nold && !o; j++)
      if (g_old[j].pid == p->pid && !strcmp(g_old[j].name, p->name))
        o = &g_old[j];
    char path[48];
    snprintf(path, sizeof(path), "/proc/%d/status", p->pid);
    if (slurp(path, txt, sizeof(txt)) > 0) {
      p->uid = (int)field_u64(txt, "\nUid:");
      p->rss_kb = field_u64(txt, "\nVmRSS:");
      p->threads = (int)field_u64(txt, "\nThreads:");
    } else {
      p->rss_kb = raw[i].vsize_kb;
    }
    snprintf(path, sizeof(path), "/proc/%d/io", p->pid);
    if (slurp(path, txt, sizeof(txt)) > 0)
      p->io = field_u64(txt, "\nread_bytes:") + field_u64(txt, "\nwrite_bytes:");
    if (o) {
      memcpy(p->cmd, o->cmd, sizeof(p->cmd));
      memcpy(p->exe, o->exe, sizeof(p->exe));
    } else {
      snprintf(path, sizeof(path), "/proc/%d/cmdline", p->pid);
      FILE *f = fopen(path, "r");
      if (f) {
        int k = (int)fread(p->cmd, 1, sizeof(p->cmd) - 1, f);
        fclose(f);
        snprintf(p->exe, sizeof(p->exe), "%s", strrchr(p->cmd, '/') ? strrchr(p->cmd, '/') + 1 : p->cmd);
        for (int c = 0; c < k - 1; c++)
          if ((unsigned char)p->cmd[c] < 32)
            p->cmd[c] = ' ';
      }
    }
    if (o && dt) {
      uint64_t dc = p->cpu_ms > o->cpu_ms ? p->cpu_ms - o->cpu_ms : 0;
      p->cpu = (float)dc * 100.0f / (float)dt / (float)nc;
      if (p->cpu > 100)
        p->cpu = 100;
      p->iorate = p->io > o->io ? (double)(p->io - o->io) * 1000.0 / (double)dt : 0;
    }
    p->app = app_of(p->name, p->exe);
    g_nthreads += p->threads;
    g_np++;
  }
  // Cabeza de grupo: la app más cercana subiendo por los padres.
  for (int i = 0; i < g_np; i++) {
    int own = i, cur = i;
    for (int hop = 0; hop < 32; hop++) {
      if (g_p[cur].app && (own == i ? !g_p[i].app || g_p[i].app == g_p[cur].app : g_p[own].app == g_p[cur].app))
        own = cur;
      else if (g_p[cur].app)
        break;
      int par = -1;
      for (int j = 0; j < g_np; j++)
        if (g_p[j].pid == g_p[cur].ppid && j != cur)
          par = j;
      if (par < 0 || g_p[cur].ppid <= 1)
        break;
      cur = par;
    }
    g_p[i].owner = own;
  }
}

static const char *nice_name(const proc_t *p) {
  if (p->app)
    return p->app->name;
  const char *s = service_name(p->name);
  return s ? s : p->name[0] ? p->name : "?";
}

// ---------------------------------------------------------------------------
// Recursos: CPU, memoria, discos y redes
// ---------------------------------------------------------------------------
enum { R_CPU, R_MEM, R_DISK, R_NET };
typedef struct {
  int kind;
  char dev[20], title[32];
  float h1[HIST_N], h2[HIST_N]; // CPU/mem: %; disco: % activo y bytes/s; red: recibe y envía
  float h3[HIST_N];             // disco: escritura bytes/s
  uint64_t a, b, ms;            // contadores anteriores
  uint64_t tot_a, tot_b;
  double ra, rb;
  uint64_t size_kb;
  int seen, primed;
} res_t;
static res_t g_r[24];
static int g_nr, g_rsel, g_rscroll, g_show_cores;
static float g_core_h[AURORA_SYSINFO_MAX_CPUS][HIST_N];
static float g_cpu_pct;

static uint64_t g_mt, g_mavail, g_mfree, g_mcache, g_mbuf, g_mswt, g_mswf, g_mslab;
static char g_cpu_model[96] = "Procesador", g_cpu_cache[24];
static int g_cpu_mhz, g_cpu_cores, g_cpu_virt;

static void push(float *h, float v) {
  memmove(h, h + 1, sizeof(float) * (HIST_N - 1));
  h[HIST_N - 1] = v;
}

static res_t *res_get(int kind, const char *dev) {
  for (int i = 0; i < g_nr; i++)
    if (g_r[i].kind == kind && !strcmp(g_r[i].dev, dev))
      return &g_r[i];
  if (g_nr >= (int)(sizeof(g_r) / sizeof(g_r[0])))
    return NULL;
  int at = g_nr;
  while (at > 0 && g_r[at - 1].kind > kind)
    at--;
  memmove(&g_r[at + 1], &g_r[at], sizeof(res_t) * (size_t)(g_nr - at));
  if (g_nr && g_rsel >= at)
    g_rsel++;
  g_nr++;
  memset(&g_r[at], 0, sizeof(res_t));
  g_r[at].kind = kind;
  snprintf(g_r[at].dev, sizeof(g_r[at].dev), "%s", dev);
  return &g_r[at];
}

static void load_cpuinfo(void) {
  static char t[16384];
  if (slurp("/proc/cpuinfo", t, sizeof(t)) <= 0)
    return;
  char *m = strstr(t, "model name");
  if (m && (m = strchr(m, ':'))) {
    char *e = strchr(m, '\n'), *o = g_cpu_model;
    // Sin (R), (TM) ni espacios repetidos.
    for (m += 2; m < e && o < g_cpu_model + sizeof(g_cpu_model) - 1; m++) {
      if (!strncmp(m, "(R)", 3)) { m += 2; continue; }
      if (!strncmp(m, "(TM)", 4)) { m += 3; continue; }
      if (*m == ' ' && (o == g_cpu_model || o[-1] == ' '))
        continue;
      *o++ = *m;
    }
    *o = 0;
  }
  if ((m = strstr(t, "cpu MHz")) && (m = strchr(m, ':')))
    g_cpu_mhz = atoi(m + 1);
  if ((m = strstr(t, "cpu cores")) && (m = strchr(m, ':')))
    g_cpu_cores = atoi(m + 1);
  if ((m = strstr(t, "cache size")) && (m = strchr(m, ':')))
    fmt_kb(g_cpu_cache, sizeof(g_cpu_cache), (uint64_t)atoi(m + 1));
  g_cpu_virt = strstr(t, " vmx") || strstr(t, " svm");
}

static int is_partition(const char *n, const char *all) {
  // sda1, nvme0n1p2, mmcblk0p1: existe otro disco cuyo nombre es su principio.
  int l = (int)strlen(n), k = l;
  while (k > 0 && n[k - 1] >= '0' && n[k - 1] <= '9')
    k--;
  if (k == l || k == 0)
    return 0;
  char base[24];
  snprintf(base, sizeof(base), " %.*s ", k, n);
  if (strstr(all, base))
    return 1;
  if (n[k - 1] == 'p') {
    snprintf(base, sizeof(base), " %.*s ", k - 1, n);
    return strstr(all, base) != NULL;
  }
  return 0;
}

static void sample_res(void) {
  static uint64_t last;
  uint64_t t = now_ms(), dt = last ? t - last : 0;
  last = t;
  // CPU
  if (sys_sysinfo(&g_si) >= 0) {
    uint64_t tb = 0, ti = 0;
    for (uint32_t c = 0; g_have_prev && c < g_si.ncpu && c < AURORA_SYSINFO_MAX_CPUS; c++) {
      uint64_t b = g_si.cpu_busy[c] - g_sip.cpu_busy[c], i = g_si.cpu_idle[c] - g_sip.cpu_idle[c];
      push(g_core_h[c], b + i ? (float)b * 100.0f / (float)(b + i) : 0);
      tb += b;
      ti += i;
    }
    g_cpu_pct = tb + ti ? (float)tb * 100.0f / (float)(tb + ti) : 0;
    g_sip = g_si;
    res_t *r = res_get(R_CPU, "cpu");
    if (r) {
      snprintf(r->title, sizeof(r->title), "CPU");
      if (g_have_prev)
        push(r->h1, g_cpu_pct);
      r->seen = 1;
    }
    g_have_prev = 1;
  }
  static char txt[16384];
  // Memoria
  g_mt = g_si.mem_total_kb;
  g_mfree = g_mavail = g_si.mem_free_kb;
  if (slurp("/proc/meminfo", txt, sizeof(txt)) > 0) {
    g_mt = field_u64(txt, "MemTotal:");
    g_mfree = field_u64(txt, "MemFree:");
    g_mavail = field_u64(txt, "MemAvailable:");
    g_mbuf = field_u64(txt, "Buffers:");
    g_mcache = field_u64(txt, "\nCached:");
    g_mswt = field_u64(txt, "SwapTotal:");
    g_mswf = field_u64(txt, "SwapFree:");
    g_mslab = field_u64(txt, "\nSlab:");
    if (g_mavail < g_mfree || g_mavail > g_mt)
      g_mavail = g_mfree;
  }
  res_t *r = res_get(R_MEM, "mem");
  if (r) {
    snprintf(r->title, sizeof(r->title), "Memoria");
    push(r->h1, g_mt ? (float)(g_mt - g_mavail) * 100.0f / (float)g_mt : 0);
    r->seen = 1;
  }
  // Discos
  for (int i = 0; i < g_nr; i++)
    if (g_r[i].kind >= R_DISK)
      g_r[i].seen = 0;
  static char parts[8192];
  if (slurp("/proc/partitions", parts, sizeof(parts)) < 0)
    parts[0] = 0;
  for (char *c = parts; *c; c++)
    if (*c == '\n' || *c == '\t')
      *c = ' ';
  if (slurp("/proc/diskstats", txt, sizeof(txt)) > 0) {
    int nd = 0;
    for (char *l = strtok(txt, "\n"); l; l = strtok(NULL, "\n")) {
      char dev[32];
      unsigned long long v[8] = {0};
      if (sscanf(l, "%*u %*u %31s %llu %llu %llu %llu %llu %llu %llu %llu", dev, &v[0], &v[1], &v[2],
                 &v[3], &v[4], &v[5], &v[6], &v[7]) < 5)
        continue;
      if (!strncmp(dev, "loop", 4) || !strncmp(dev, "ram", 3) || !strncmp(dev, "zram", 4) ||
          strstr(dev, "cow") || !strncmp(dev, "dm-", 3) || is_partition(dev, parts))
        continue;
      char key[40];
      snprintf(key, sizeof(key), " %s ", dev);
      char *q = strstr(parts, key);
      uint64_t kb = 0;
      if (q) {
        while (q > parts && *q == ' ') q--;
        while (q > parts && *q != ' ') q--;
        kb = strtoull(q, NULL, 10);
      }
      if (!kb && dev[0] != 's')
        continue;
      if (!(r = res_get(R_DISK, dev)))
        continue;
      if (!strncmp(dev, "sr", 2))
        snprintf(r->title, sizeof(r->title), "CD/DVD (%s)", dev);
      else
        snprintf(r->title, sizeof(r->title), "Disco %d (%s)", nd++, dev);
      r->size_kb = kb;
      uint64_t rd = v[2] * 512, wr = v[6] * 512, ms = v[3] + v[7];
      if (r->primed && dt) {
        r->ra = (double)(rd - r->a) * 1000.0 / (double)dt;
        r->rb = (double)(wr - r->b) * 1000.0 / (double)dt;
        float act = (float)(ms - r->ms) * 100.0f / (float)dt;
        push(r->h1, act > 100 ? 100 : act);
        push(r->h2, (float)r->ra);
        push(r->h3, (float)r->rb);
      }
      r->a = r->tot_a = rd;
      r->b = r->tot_b = wr;
      r->ms = ms;
      r->primed = r->seen = 1;
    }
  }
  // Redes
  if (slurp("/proc/net/dev", txt, sizeof(txt)) > 0)
    for (char *l = strtok(txt, "\n"); l; l = strtok(NULL, "\n")) {
      char *c = strchr(l, ':');
      if (!c)
        continue;
      *c = 0;
      while (*l == ' ')
        l++;
      if (!strcmp(l, "lo") || !strncmp(l, "ifb", 3) || !strncmp(l, "sit", 3) || strlen(l) > 15)
        continue;
      unsigned long long rx = 0, tx = 0;
      if (sscanf(c + 1, "%llu %*u %*u %*u %*u %*u %*u %*u %llu", &rx, &tx) < 2)
        continue;
      if (!(r = res_get(R_NET, l)))
        continue;
      snprintf(r->title, sizeof(r->title), "%s", l[0] == 'w' ? "Wi-Fi" : "Ethernet");
      if (r->primed && dt) {
        r->ra = rx >= r->a ? (double)(rx - r->a) * 1000.0 / (double)dt : 0;
        r->rb = tx >= r->b ? (double)(tx - r->b) * 1000.0 / (double)dt : 0;
        push(r->h1, (float)r->ra);
        push(r->h2, (float)r->rb);
      }
      r->a = r->tot_a = rx;
      r->b = r->tot_b = tx;
      r->primed = r->seen = 1;
    }
  for (int i = 0; i < g_nr; i++)
    if (!g_r[i].seen) {
      memmove(&g_r[i], &g_r[i + 1], sizeof(res_t) * (size_t)(g_nr - i - 1));
      g_nr--;
      if (g_rsel > i || g_rsel >= g_nr)
        g_rsel--;
      i--;
    }
  if (g_rsel < 0)
    g_rsel = 0;
}

static float disk_pct(void) {
  float m = 0;
  for (int i = 0; i < g_nr; i++)
    if (g_r[i].kind == R_DISK && g_r[i].h1[HIST_N - 1] > m)
      m = g_r[i].h1[HIST_N - 1];
  return m;
}
static float mem_pct(void) { return g_mt ? (float)(g_mt - g_mavail) * 100.0f / (float)g_mt : 0; }

// ---------------------------------------------------------------------------
// Tabla: filas a partir de los grupos
// ---------------------------------------------------------------------------
typedef struct {
  int kind; // 0 cabecera de sección, 1 grupo, 2 proceso suelto o hijo
  int head; // proceso cabeza (grupo) o proceso; en usuarios, uid en `uid`
  int uid, n, open;
  char label[48];
  float cpu;
  uint64_t rss;
  double io;
} row_t;
static row_t g_row[MAX_ROWS];
static int g_nrow;
static int g_scroll, g_sel = -1; // PID elegido
static int g_sel_group;          // 1: la fila elegida es un grupo entero
static int g_sort[N_TABS] = {1, 0, 1, 3}, g_desc[N_TABS] = {1, 0, 1, 1};
static int g_open_pid[64], g_nopen; // grupos desplegados (en usuarios, -1-uid)
static char g_filter[48];
static int g_filter_len, g_search_focus;

static int is_open(int key) {
  for (int i = 0; i < g_nopen; i++)
    if (g_open_pid[i] == key)
      return 1;
  return 0;
}
static void toggle_open(int key) {
  for (int i = 0; i < g_nopen; i++)
    if (g_open_pid[i] == key) {
      g_open_pid[i] = g_open_pid[--g_nopen];
      return;
    }
  if (g_nopen < 64)
    g_open_pid[g_nopen++] = key;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int name_cmp(const char *a, const char *b) {
  for (;; a++, b++) {
    int x = lower((unsigned char)*a), y = lower((unsigned char)*b);
    if (x != y || !x)
      return x - y;
  }
}
static int ci_has(const char *hay, const char *nd) {
  for (; *hay || !*nd; hay++) {
    const char *a = hay, *b = nd;
    while (*a && *b && lower((unsigned char)*a) == lower((unsigned char)*b))
      a++, b++;
    if (!*b)
      return 1;
    if (!*hay)
      break;
  }
  return 0;
}
static int matches(const proc_t *p) {
  char pid[16];
  snprintf(pid, sizeof(pid), "%d", p->pid);
  return ci_has(p->name, g_filter) || ci_has(nice_name(p), g_filter) || ci_has(pid, g_filter) ||
         ci_has(p->cmd, g_filter);
}

static int cmp_row(const void *va, const void *vb) {
  const row_t *a = va, *b = vb;
  int s = g_sort[g_tab], r = 0;
  if (s == 1)
    r = a->cpu < b->cpu ? -1 : a->cpu > b->cpu;
  else if (s == 2)
    r = a->rss < b->rss ? -1 : a->rss > b->rss;
  else if (s == 3)
    r = a->io < b->io ? -1 : a->io > b->io;
  if (g_desc[g_tab])
    r = -r;
  if (!r) {
    r = name_cmp(a->label, b->label);
    if (s == 0 && g_desc[g_tab])
      r = -r;
  }
  return r ? r : a->head - b->head;
}

static void row_set(row_t *r, int kind, int head) {
  const proc_t *p = &g_p[head];
  memset(r, 0, sizeof(*r));
  r->kind = kind;
  r->head = head;
  r->n = 1;
  r->uid = p->uid;
  snprintf(r->label, sizeof(r->label), "%s", nice_name(p));
  r->cpu = p->cpu;
  r->rss = p->rss_kb;
  r->io = p->iorate;
}

// Pone un grupo y, si está desplegado, sus procesos.
static void emit_group(const row_t *g, int by_user) {
  if (g_nrow >= MAX_ROWS)
    return;
  int key = by_user ? -1 - g->uid : g_p[g->head].pid;
  g_row[g_nrow] = *g;
  g_row[g_nrow].open = g->n > 1 || by_user ? is_open(key) : 0;
  if (!g_row[g_nrow++].open)
    return;
  static row_t kids[MAX_PROCS];
  int nk = 0;
  for (int i = 0; i < g_np; i++)
    if (by_user ? g_p[i].uid == g->uid : g_p[i].owner == g->head)
      row_set(&kids[nk++], 2, i);
  qsort(kids, (size_t)nk, sizeof(row_t), cmp_row);
  for (int i = 0; i < nk && g_nrow < MAX_ROWS; i++)
    g_row[g_nrow++] = kids[i];
}

static int cmp_det(const void *va, const void *vb) {
  const proc_t *a = &g_p[((const row_t *)va)->head], *b = &g_p[((const row_t *)vb)->head];
  int r = 0;
  switch (g_sort[TAB_DET]) {
  case 0: r = name_cmp(a->name, b->name); break;
  case 1: r = a->pid - b->pid; break;
  case 2: r = name_cmp(user_name(a->uid), user_name(b->uid)); break;
  case 3: r = a->cpu < b->cpu ? -1 : a->cpu > b->cpu; break;
  case 4: r = a->rss_kb < b->rss_kb ? -1 : a->rss_kb > b->rss_kb; break;
  case 5: r = a->threads - b->threads; break;
  case 6: r = (int)a->state - (int)b->state; break;
  default: r = name_cmp(a->cmd, b->cmd);
  }
  if (g_desc[TAB_DET])
    r = -r;
  return r ? r : a->pid - b->pid;
}

static void build_rows(void) {
  g_nrow = 0;
  if (g_tab == TAB_DET) {
    for (int i = 0; i < g_np; i++)
      if (matches(&g_p[i]))
        row_set(&g_row[g_nrow++], 2, i);
    qsort(g_row, (size_t)g_nrow, sizeof(row_t), cmp_det);
    return;
  }
  static row_t gr[MAX_PROCS];
  int ng = 0;
  if (g_tab == TAB_USERS) {
    for (int i = 0; i < g_np; i++) {
      if (!matches(&g_p[i]))
        continue;
      int k = 0;
      while (k < ng && gr[k].uid != g_p[i].uid)
        k++;
      if (k == ng) {
        row_set(&gr[ng++], 1, i);
        const char *u = user_name(g_p[i].uid);
        snprintf(gr[k].label, sizeof(gr[k].label), "%s", g_p[i].uid == 0 ? "Sistema (root)" : u);
      } else {
        gr[k].n++;
        gr[k].cpu += g_p[i].cpu;
        gr[k].rss += g_p[i].rss_kb;
        gr[k].io += g_p[i].iorate;
      }
    }
    qsort(gr, (size_t)ng, sizeof(row_t), cmp_row);
    for (int i = 0; i < ng; i++)
      emit_group(&gr[i], 1);
    return;
  }
  // Procesos: aplicaciones, segundo plano y sistema.
  static int sec[MAX_PROCS];
  for (int i = 0; i < g_np; i++) {
    int h = g_p[i].owner, k = 0;
    if (!matches(&g_p[i]) && !matches(&g_p[h]))
      continue;
    while (k < ng && gr[k].head != h)
      k++;
    if (k == ng) {
      row_set(&gr[ng++], 1, h);
      gr[k].cpu = 0;
      gr[k].rss = 0;
      gr[k].io = 0;
      gr[k].n = 0;
    }
    gr[k].n++;
    gr[k].cpu += g_p[i].cpu;
    gr[k].rss += g_p[i].rss_kb;
    gr[k].io += g_p[i].iorate;
  }
  static const char *const names[3] = {"Aplicaciones", "Procesos en segundo plano", "Procesos del sistema"};
  qsort(gr, (size_t)ng, sizeof(row_t), cmp_row);
  for (int i = 0; i < ng; i++) {
    const proc_t *p = &g_p[gr[i].head];
    sec[i] = p->app ? 0 : p->uid == 0 ? 2 : 1;
  }
  for (int s = 0; s < 3; s++) {
    int n = 0;
    for (int i = 0; i < ng; i++)
      n += sec[i] == s;
    if (!n || g_nrow >= MAX_ROWS)
      continue;
    row_t *h = &g_row[g_nrow++];
    memset(h, 0, sizeof(*h));
    snprintf(h->label, sizeof(h->label), "%s (%d)", names[s], n);
    for (int i = 0; i < ng; i++)
      if (sec[i] == s)
        emit_group(&gr[i], 0);
  }
}

// ---------------------------------------------------------------------------
// Dibujo
// ---------------------------------------------------------------------------
static int side_w(void) { return W < 820 ? 60 : 196; }
static int vis_rows(void) {
  int v = (H - BAR_H - (g_tab == TAB_DET ? HEAD_H - 22 : HEAD_H) - FOOT_H - 2) / ROW_H;
  return v < 1 ? 1 : v;
}

static void draw_nav(void) {
  static const char *const nm[N_TABS] = {"Procesos", "Rendimiento", "Usuarios", "Detalles"};
  static const char *const ic[N_TABS] = {"sim-view-grid", "sim-power-profile-performance", "sim-avatar-default",
                                         "sim-view-list"};
  int sw = side_w();
  fill(0, 0, sw, H, P->side);
  fill(sw - 1, 0, 1, H, P->line);
  for (int i = 0; i < N_TABS; i++) {
    int y = 14 + i * 44, on = g_tab == i;
    if (on || hot(Z_NAV, i))
      fill_round(10, y, sw - 20, 38, 10, on ? P->sel : P->hover);
    aic_draw(&cv, ic[i], sw < 100 ? sw / 2 - 9 : 24, y + 10, 18, on ? P->accent : P->dim);
    if (sw >= 100)
      box(54, y, sw - 66, 38, nm[i], P->text, on ? g_bold : g_font);
    zone(10, y, sw - 20, 38, Z_NAV, i);
  }
  if (sw >= 100 && H > 300) {
    char b[48];
    box(22, H - 62, sw - 40, 18, "Encendido desde hace", P->dim, g_small);
    fmt_time(b, sizeof(b), g_si.uptime_ms / 1000);
    box(22, H - 42, sw - 40, 20, b, P->text, g_font);
  }
}

static void draw_icon(const proc_t *p, int x, int y, int size) {
  if (p->app && p->app->icon[0]) {
    char path[80];
    snprintf(path, sizeof(path), "%s", p->app->icon);
    size_t l = strlen(path);
    if (P == &PAL_LIGHT && !strncmp(path, "/system/icons/", 14) && l > 4 && l < 60) {
      strcpy(path + l - 4, "-claro.bmp");
      if (!aic_get(path, size))
        snprintf(path, sizeof(path), "%s", p->app->icon);
    }
    if (aic_get(path, size)) {
      aic_draw(&cv, path, x, y, size, 0);
      return;
    }
  }
  aic_draw(&cv, p->app ? "sim-application-x-executable" : "sim-emblem-system", x + 1, y + 1, size - 2, P->dim);
}

static int sel_index(void) {
  for (int i = 0; i < g_np; i++)
    if (g_p[i].pid == g_sel)
      return i;
  return -1;
}

static void draw_bar(const char *title) {
  int x0 = side_w() + 24;
  const font_aa_t *f = g_big;
  aui_title(&cv, x0, (BAR_H - f->glyphs['H'].height) / 2, title, P->text);
  if (g_tab == TAB_PERF)
    return;
  int bw = aui_cmd_w("sim-process-stop", "Finalizar tarea"), bx = W - 20 - bw;
  int can = sel_index() >= 0;
  aui_cmd(&cv, bx, 13, bw, 34, "sim-process-stop", "Finalizar tarea", can ? AUI_BTN_DANGER : AUI_BTN_OFF,
             can && hot(Z_KILL, 0), P->accent);
  zone(bx, 13, bw, 34, Z_KILL, 0);
  int left = x0 + ui_text_width(f, title) + 20, sw = bx - 12 - left;
  if (sw > 250)
    sw = 250;
  if (sw < 90)
    return;
  int sx = bx - 12 - sw;
  if (g_search_focus)
    fill_round(sx - 1, 12, sw + 2, 36, 10, P->accent);
  fill_round(sx, 13, sw, 34, 9, P->field);
  aic_draw(&cv, "sim-edit-find", sx + 10, 22, 16, P->dim);
  box(sx + 34, 13, sw - 62, 34, g_filter_len ? g_filter : "Buscar por nombre o PID",
      g_filter_len ? P->text : P->dim, g_font);
  if (g_search_focus && ((now_ms() / 500) & 1) == 0) {
    int cw = g_filter_len ? ui_text_width(g_font, g_filter) : 0;
    fill(sx + 35 + (cw > sw - 62 ? sw - 62 : cw), 21, 1, 18, P->text);
  }
  zone(sx, 13, sw, 34, Z_SEARCH, 0);
  if (g_filter_len) {
    aic_draw(&cv, "sim-window-close", sx + sw - 24, 23, 14, hot(Z_CLEAR, 0) ? P->text : P->dim);
    zone(sx + sw - 30, 13, 30, 34, Z_CLEAR, 0);
  }
}

static void draw_foot(void) {
  int x0 = side_w(), y = H - FOOT_H;
  fill(x0, y, W - x0, 1, P->line);
  char b[160], cp[16];
  int i = sel_index();
  if (i >= 0) {
    const proc_t *p = &g_p[i];
    const char *st = p->state == 'R' ? "en ejecución" : p->state == 'S' ? "en espera"
                     : p->state == 'T' ? "detenido" : p->state == 'Z' ? "terminado" : "otro estado";
    snprintf(b, sizeof(b), "%s   ·   PID %d   ·   %s   ·   %d %s", nice_name(p), p->pid, st, p->threads,
             p->threads == 1 ? "hilo" : "hilos");
  } else {
    fmt_pct(cp, sizeof(cp), g_cpu_pct);
    snprintf(b, sizeof(b), "%d procesos   ·   %d hilos   ·   CPU %s   ·   Memoria %d %%", g_np, g_nthreads, cp,
             (int)(mem_pct() + 0.5f));
  }
  box(x0 + 24, y, W - x0 - 48, FOOT_H, b, P->dim, g_font);
}

static void sort_mark(int xr, int y) {
  aic_draw(&cv, g_desc[g_tab] ? "sim-pan-down" : "sim-pan-up", xr - 10, y, 10, P->accent);
}

// Celda numérica con el fondo tanto más intenso cuanto mayor es `heat` (0..1).
static void heat_cell(int x, int y, int w, const char *s, float heat, int plain) {
  if (!plain && heat > 0) {
    float k = 0.10f + 0.55f * aui_sqrt(aui_clamp01(heat));
    fill(x, y, w - 2, ROW_H, aui_mix(P->bg, P->accent, (int)(k * 255 * (P == &PAL_LIGHT ? 0.62f : 0.80f))));
  }
  box_r(x + 6, y, w - 20, ROW_H, s, heat > 0 || plain ? P->text : P->dim, g_font);
}

static void draw_scroll(int top) {
  int vis = vis_rows();
  aui_scrollbar(&cv, W - 9, top + 2, H - FOOT_H - top - 4, g_nrow, vis, g_scroll, aui_mix(P->line, P->dim, 90));
  if (g_nrow > vis)
    zone(W - 14, top, 14, H - FOOT_H - top, Z_SCROLL, 0);
}

static void clamp_scroll(void) {
  int m = g_nrow - vis_rows();
  if (g_scroll > m)
    g_scroll = m;
  if (g_scroll < 0)
    g_scroll = 0;
}

static void draw_table(void) {
  draw_bar(g_tab == TAB_USERS ? "Usuarios" : "Procesos");
  int x0 = side_w(), tw = W - x0;
  int cw = tw > 700 ? 124 : tw > 520 ? 104 : 86;
  int cx[4] = {x0 + 24, W - 16 - 3 * cw, W - 16 - 2 * cw, W - 16 - cw};
  static const char *const cn[4] = {"Nombre", "CPU", "Memoria", "Disco"};
  int hy = BAR_H;
  fill(x0, hy, tw, 1, P->line);
  for (int i = 0; i < 4; i++) {
    int w = i ? cw : cx[1] - cx[0], on = g_sort[g_tab] == i;
    if (hot(Z_COL, i))
      fill(i ? cx[i] : x0, hy + 1, i ? cw - 2 : w + 22, HEAD_H - 2, P->hover);
    if (i) {
      char b[16];
      float v = i == 1 ? g_cpu_pct : i == 2 ? mem_pct() : disk_pct();
      snprintf(b, sizeof(b), "%d %%", (int)(v + 0.5f));
      box_r(cx[i] + 6, hy + 6, cw - 20, 24, b, P->text, g_bold);
      box_r(cx[i] + 6, hy + 29, cw - 20, 18, cn[i], on ? P->accent : P->dim, g_small);
      if (on)
        sort_mark(cx[i] + cw - 20 - ui_text_width(g_small, cn[i]), hy + 34);
    } else {
      box(cx[0], hy + 27, w, 22, cn[0], on ? P->accent : P->dim, g_small);
      if (on)
        sort_mark(cx[0] + ui_text_width(g_small, cn[0]) + 16, hy + 33);
    }
    zone(i ? cx[i] : x0, hy, i ? cw : w + 24, HEAD_H, Z_COL, i);
  }
  fill(x0, hy + HEAD_H - 1, tw, 1, P->line);
  int top = hy + HEAD_H, vis = vis_rows();
  clamp_scroll();
  for (int i = 0; i < vis && g_scroll + i < g_nrow; i++) {
    const row_t *r = &g_row[g_scroll + i];
    int y = top + i * ROW_H;
    if (y + ROW_H > H - FOOT_H)
      break;
    if (r->kind == 0) {
      box(cx[0], y + 2, cx[1] - cx[0], ROW_H - 2, r->label, P->accent, g_bold);
      continue;
    }
    const proc_t *p = &g_p[r->head];
    int user = g_tab == TAB_USERS && r->kind == 1;
    int sel = !user && p->pid == g_sel && g_sel_group == (r->kind == 1);
    int plain = sel || hot(Z_ROW, g_scroll + i);
    char b[32];
    float mh = g_mt ? (float)r->rss / (float)g_mt * 4.0f : 0;
    if (plain)
      fill_round(x0 + 8, y + 1, tw - 24, ROW_H - 2, 8, sel ? P->sel : P->hover);
    fmt_pct(b, sizeof(b), r->cpu);
    heat_cell(cx[1], y, cw, b, r->cpu / 100.0f, plain);
    fmt_kb(b, sizeof(b), r->rss);
    heat_cell(cx[2], y, cw, b, r->rss && mh < 0.004f ? 0.004f : mh, plain);
    fmt_bytes(b, sizeof(b), r->io, "/s");
    heat_cell(cx[3], y, cw, b, (float)(r->io / 50e6), plain);
    zone(x0 + 8, y, tw - 24, ROW_H, Z_ROW, g_scroll + i);
    int many = r->kind == 1 && (r->n > 1 || user);
    int ix = cx[0] + (r->kind == 2 ? 40 : 16);
    if (many) {
      aic_draw(&cv, r->open ? "sim-pan-down" : "sim-pan-end", cx[0] - 2, y + 10, 12,
               hot(Z_ARROW, g_scroll + i) ? P->text : P->dim);
      zone(x0 + 8, y, 32, ROW_H, Z_ARROW, g_scroll + i);
    }
    if (user)
      aic_draw(&cv, "sim-avatar-default", ix, y + 7, 18, P->accent);
    else
      draw_icon(p, ix, y + 6, 20);
    char lab[72];
    if (many)
      snprintf(lab, sizeof(lab), "%s (%d)", r->label, r->n);
    else
      snprintf(lab, sizeof(lab), "%s", r->label);
    int tx = ix + 30, room = cx[1] - tx - 12;
    box(tx, y, room, ROW_H, lab, P->text, r->kind == 1 && user ? g_bold : g_font);
    if (p->state == 'T' && !user) {
      int w = ui_text_width(g_font, lab);
      box(tx + w + 10, y, room - w - 10, ROW_H, "En pausa", P->danger, g_small);
    }
  }
  if (!g_nrow)
    aui_empty(&cv, x0, top, tw, H - FOOT_H - top, "sim-edit-find", "Sin resultados",
              "Ningún proceso coincide con la búsqueda. Pulsa Esc para verlos todos.");
  draw_scroll(top);
  draw_foot();
}

static void draw_details(void) {
  draw_bar("Detalles");
  static const char *const cn[8] = {"Nombre", "PID", "Usuario", "CPU", "Memoria", "Hilos", "Estado", "Orden"};
  int x0 = side_w(), tw = W - x0, wide = tw > 640;
  int w[8] = {tw > 900 ? 170 : 140, 62, wide ? 96 : 0, 76, 92, wide ? 62 : 0, tw > 520 ? 104 : 0, 0};
  int used = 0;
  for (int i = 0; i < 7; i++)
    used += w[i];
  w[7] = tw - 40 - used;
  if (w[7] < 80)
    w[7] = 0;
  int hy = BAR_H, x = x0 + 24, cx[8];
  fill(x0, hy, tw, 1, P->line);
  for (int i = 0; i < 8; i++) {
    cx[i] = x;
    x += w[i];
    if (!w[i])
      continue;
    int num = i == 1 || (i >= 3 && i <= 5), on = g_sort[TAB_DET] == i;
    if (hot(Z_COL, i))
      fill(cx[i] - (i ? 0 : 24), hy + 1, w[i] + (i ? 0 : 24), HEAD_H - 24, P->hover);
    if (num)
      box_r(cx[i], hy, w[i] - 16, HEAD_H - 22, cn[i], on ? P->accent : P->dim, g_small);
    else
      box(cx[i], hy, w[i] - 16, HEAD_H - 22, cn[i], on ? P->accent : P->dim, g_small);
    if (on)
      sort_mark(num ? cx[i] + w[i] - 3 : cx[i] + ui_text_width(g_small, cn[i]) + 15, hy + 12);
    zone(cx[i] - (i ? 0 : 24), hy, w[i] + (i ? 0 : 24), HEAD_H - 22, Z_COL, i);
  }
  int top = hy + HEAD_H - 22, vis = vis_rows();
  fill(x0, top - 1, tw, 1, P->line);
  clamp_scroll();
  for (int i = 0; i < vis && g_scroll + i < g_nrow; i++) {
    const proc_t *p = &g_p[g_row[g_scroll + i].head];
    int y = top + i * ROW_H, sel = p->pid == g_sel;
    if (y + ROW_H > H - FOOT_H)
      break;
    if (sel || hot(Z_ROW, g_scroll + i))
      fill_round(x0 + 8, y + 1, tw - 24, ROW_H - 2, 8, sel ? P->sel : P->hover);
    zone(x0 + 8, y, tw - 24, ROW_H, Z_ROW, g_scroll + i);
    draw_icon(p, cx[0] - 8, y + 7, 18);
    box(cx[0] + 18, y, w[0] - 26, ROW_H, p->name, P->text, g_font);
    char b[32];
    snprintf(b, sizeof(b), "%d", p->pid);
    box_r(cx[1], y, w[1] - 16, ROW_H, b, P->dim, g_font);
    if (w[2])
      box(cx[2], y, w[2] - 12, ROW_H, user_name(p->uid), P->dim, g_font);
    fmt_pct(b, sizeof(b), p->cpu);
    box_r(cx[3], y, w[3] - 16, ROW_H, b, p->cpu >= 0.05f ? P->text : P->dim, g_font);
    fmt_kb(b, sizeof(b), p->rss_kb);
    box_r(cx[4], y, w[4] - 16, ROW_H, b, P->text, g_font);
    if (w[5]) {
      snprintf(b, sizeof(b), "%d", p->threads);
      box_r(cx[5], y, w[5] - 16, ROW_H, b, P->dim, g_font);
    }
    if (w[6])
      box(cx[6], y, w[6] - 12, ROW_H,
          p->state == 'R' ? "Activo" : p->state == 'S' ? "En espera" : p->state == 'T' ? "En pausa"
          : p->state == 'Z' ? "Terminado" : "Otro",
          p->state == 'T' ? P->danger : P->dim, g_font);
    if (w[7])
      box(cx[7], y, w[7] - 8, ROW_H, p->cmd[0] ? p->cmd : p->name, P->dim, g_font);
  }
  if (!g_nrow)
    aui_empty(&cv, x0, top, tw, H - FOOT_H - top, "sim-edit-find", "Sin resultados",
              "Ningún proceso coincide con la búsqueda. Pulsa Esc para verlos todos.");
  draw_scroll(top);
  draw_foot();
}

// ---- Rendimiento ----
static uint32_t res_color(int kind) {
  int l = P == &PAL_LIGHT;
  switch (kind) {
  case R_CPU: return P->accent;
  case R_MEM: return l ? 0xFF1F7FD6 : 0xFF4DA3FF;
  case R_DISK: return l ? 0xFF17885A : 0xFF45C48B;
  default: return l ? 0xFFC36A10 : 0xFFF0A04B;
  }
}

static float nice_max(const float *a, const float *b, float min) {
  float m = min;
  for (int i = 0; i < HIST_N; i++) {
    if (a[i] > m) m = a[i];
    if (b && b[i] > m) m = b[i];
  }
  float s = min;
  while (s < m)
    s *= s * 2 >= m ? 2 : 2;
  return s;
}

static void chart(int x, int y, int w, int h, const float *a, const float *b, float max, uint32_t col, int grid,
                  uint32_t under) {
  if (w < 8 || h < 8)
    return;
  int r = h > 80 ? 10 : 6;
  uint32_t bg = aui_mix(P->bg, P->field, 150);
  fill_round(x, y, w, h, r, aui_mix(bg, col, 90));
  fill_round(x + 1, y + 1, w - 2, h - 2, r - 1, bg);
  if (grid) {
    uint32_t g = aui_mix(bg, P->line, 170);
    for (int k = 1; k < 4; k++)
      fill(x + 1, y + h * k / 4, w - 2, 1, g);
    for (int k = 1; k < 6; k++)
      fill(x + w * k / 6, y + 1, 1, h - 2, g);
  }
  aui_area(&cv, x + 1, y + 2, w - 2, h - 3, a, HIST_N, max, col, 60, h > 80 ? 2.0f : 1.5f);
  if (b)
    aui_area(&cv, x + 1, y + 2, w - 2, h - 3, b, HIST_N, max, aui_mix(col, P->text, 110), 0, 1.6f);
  // Las esquinas del trazo quedan bajo el borde redondeado del panel.
  for (int j = 0; j < r; j++)
    for (int i = 0; i < r; i++) {
      uint32_t out = 255 - aui_corner_cov(r, i, j);
      if (!out)
        continue;
      uint32_t o = under;
      aui_blend(&cv, x + i, y + j, o, out);
      aui_blend(&cv, x + w - 1 - i, y + j, o, out);
      aui_blend(&cv, x + i, y + h - 1 - j, o, out);
      aui_blend(&cv, x + w - 1 - i, y + h - 1 - j, o, out);
    }
}

static void res_summary(const res_t *r, char *a, size_t na, char *b, size_t nb) {
  char t[24], u[24];
  b[0] = 0;
  if (r->kind == R_CPU) {
    snprintf(a, na, "%d %%", (int)(g_cpu_pct + 0.5f));
    if (g_cpu_mhz)
      snprintf(b, nb, "%d,%02d GHz", g_cpu_mhz / 1000, g_cpu_mhz % 1000 / 10);
  } else if (r->kind == R_MEM) {
    fmt_kb(t, sizeof(t), g_mt - g_mavail);
    fmt_kb(u, sizeof(u), g_mt);
    snprintf(a, na, "%s de %s", t, u);
    snprintf(b, nb, "%d %%", (int)(mem_pct() + 0.5f));
  } else if (r->kind == R_DISK) {
    snprintf(a, na, "%d %%", (int)(r->h1[HIST_N - 1] + 0.5f));
    fmt_bytes(b, nb, r->ra + r->rb, "/s");
  } else {
    fmt_bytes(t, sizeof(t), r->ra, "/s");
    fmt_bytes(u, sizeof(u), r->rb, "/s");
    snprintf(a, na, "Baja %s", t);
    snprintf(b, nb, "Sube %s", u);
  }
}

// Ficha de datos: valores grandes a la izquierda y lista a la derecha.
typedef struct { char k[28], v[72]; } kv_t;
static kv_t g_big_kv[8], g_kv[12];
static int g_nbig, g_nkv;
static void big_kv(const char *k, const char *v) {
  if (g_nbig < 8) {
    snprintf(g_big_kv[g_nbig].k, sizeof(g_big_kv[0].k), "%s", k);
    snprintf(g_big_kv[g_nbig++].v, sizeof(g_big_kv[0].v), "%s", v);
  }
}
static void add_kv(const char *k, const char *v) {
  if (v[0] && g_nkv < 12) {
    snprintf(g_kv[g_nkv].k, sizeof(g_kv[0].k), "%s", k);
    snprintf(g_kv[g_nkv++].v, sizeof(g_kv[0].v), "%s", v);
  }
}
#define STAT_H 56
#define KV_H 24
static int facts_height(int w) {
  int lw = w >= 470 ? w * 46 / 100 : w;
  int cols = lw / 112 < 1 ? 1 : lw / 112;
  if (cols > 3)
    cols = 3;
  int a = (g_nbig + cols - 1) / cols * STAT_H, b = g_nkv * KV_H;
  return w >= 470 ? (a > b ? a : b) : a + b + 8;
}
static void draw_facts(int x, int y, int w) {
  int two = w >= 470, lw = two ? w * 46 / 100 : w;
  int cols = lw / 112 < 1 ? 1 : lw / 112;
  if (cols > 3)
    cols = 3;
  for (int i = 0; i < g_nbig; i++) {
    int cx = x + i % cols * (lw / cols), cy = y + i / cols * STAT_H;
    box(cx, cy, lw / cols - 8, 18, g_big_kv[i].k, P->dim, g_small);
    box(cx, cy + 18, lw / cols - 8, 28, g_big_kv[i].v, P->text, ui_text_width(g_big, g_big_kv[i].v) > lw / cols - 8 ? g_bold : g_big);
  }
  int rx = two ? x + lw + 12 : x, ry = two ? y : y + (g_nbig + cols - 1) / cols * STAT_H + 8;
  int rw = two ? w - lw - 12 : w;
  int kw = 0;
  for (int i = 0; i < g_nkv; i++) {
    int k = ui_text_width(g_font, g_kv[i].k);
    kw = k > kw ? k : kw;
  }
  kw += 14;
  if (kw > rw * 65 / 100)
    kw = rw * 65 / 100;
  for (int i = 0; i < g_nkv; i++) {
    box(rx, ry + i * KV_H, kw - 8, KV_H, g_kv[i].k, P->dim, g_font);
    // Un valor largo empieza justo tras su etiqueta en vez de cortarse.
    int vx = kw, vw = ui_text_width(g_font, g_kv[i].v), own = ui_text_width(g_font, g_kv[i].k) + 10;
    if (vw > rw - kw)
      vx = rw - vw - 2 > own ? rw - vw - 2 : own;
    box(rx + vx, ry + i * KV_H, rw - vx, KV_H, g_kv[i].v, P->text, g_font);
  }
}

static void axis(int x, int y, int w, const char *l, const char *r) {
  box(x, y, w / 2, 18, l, P->dim, g_small);
  box_r(x + w / 2, y, w - w / 2, 18, r, P->dim, g_small);
}

// Bytes ocupados y totales de lo montado de un disco.
static int disk_space(const char *dev, uint64_t *used_kb, uint64_t *tot_kb, char *where, size_t cap) {
  static char t[8192];
  *used_kb = *tot_kb = 0;
  where[0] = 0;
  if (slurp("/proc/mounts", t, sizeof(t)) <= 0)
    return 0;
  char seen[8][40];
  int ns = 0;
  size_t dl = strlen(dev);
  for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
    char d[64], m[128];
    if (sscanf(l, "%63s %127s", d, m) < 2 || strncmp(d, "/dev/", 5) || strncmp(d + 5, dev, dl))
      continue;
    int dup = 0;
    for (int i = 0; i < ns; i++)
      dup |= !strcmp(seen[i], d);
    if (dup || ns >= 8)
      continue;
    snprintf(seen[ns++], sizeof(seen[0]), "%.39s", d);
    long st[15] = {0};
    if (syscall(137 /* statfs */, (uint64_t)m, (uint64_t)st, 0, 0, 0) != 0 || st[1] <= 0)
      continue;
    *tot_kb += (uint64_t)st[2] * (uint64_t)st[1] / 1024;
    *used_kb += (uint64_t)(st[2] - st[3]) * (uint64_t)st[1] / 1024;
    size_t o = strlen(where);
    snprintf(where + o, cap - o, "%s%s", o ? ", " : "", m);
  }
  return ns;
}

static void net_addr(const char *ifn, char *ip, size_t ni, char *mac, size_t nm) {
  ip[0] = mac[0] = 0;
  int sd = (int)syscall(41 /* socket */, 2, 2, 0, 0, 0);
  if (sd < 0)
    return;
  struct { char n[16]; uint8_t d[24]; } q;
  memset(&q, 0, sizeof(q));
  snprintf(q.n, sizeof(q.n), "%s", ifn);
  if (syscall(16 /* ioctl */, (uint64_t)sd, 0x8915, (uint64_t)&q, 0, 0) == 0 && q.d[4])
    snprintf(ip, ni, "%u.%u.%u.%u", q.d[4], q.d[5], q.d[6], q.d[7]);
  memset(q.d, 0, sizeof(q.d));
  if (syscall(16, (uint64_t)sd, 0x8927, (uint64_t)&q, 0, 0) == 0)
    snprintf(mac, nm, "%02x:%02x:%02x:%02x:%02x:%02x", q.d[2], q.d[3], q.d[4], q.d[5], q.d[6], q.d[7]);
  close(sd);
}

static void draw_perf(void) {
  draw_bar("Rendimiento");
  int x0 = side_w(), cwid = W - x0 > 640 ? 224 : 150, ch = 74;
  int vis = (H - BAR_H - 12) / ch;
  if (vis < 1)
    vis = 1;
  if (g_rscroll > g_nr - vis)
    g_rscroll = g_nr - vis;
  if (g_rscroll < 0)
    g_rscroll = 0;
  for (int i = 0; i < vis && g_rscroll + i < g_nr; i++) {
    int k = g_rscroll + i;
    const res_t *r = &g_r[k];
    int x = x0 + 12, y = BAR_H + i * ch, on = g_rsel == k;
    if (on || hot(Z_RES, k))
      fill_round(x, y, cwid, ch - 6, 10, on ? P->sel : P->hover);
    int gw = cwid > 200 ? 60 : 0;
    if (gw) {
      float mx = r->kind == R_NET ? nice_max(r->h1, r->h2, 16384) : 100;
      chart(x + 10, y + 12, gw, ch - 30, r->h1, r->kind == R_NET ? r->h2 : NULL, mx, res_color(r->kind), 0,
            on ? P->sel : hot(Z_RES, k) ? P->hover : P->bg);
    }
    char a[48], b[48];
    res_summary(r, a, sizeof(a), b, sizeof(b));
    int tx = x + 12 + (gw ? gw + 8 : 0), rw = cwid - (tx - x) - 6;
    box(tx, y + 7, rw, 20, r->title, P->text, g_bold);
    box(tx, y + 27, rw, 17, a, P->text, g_small);
    box(tx, y + 44, rw, 17, b, P->dim, g_small);
    zone(x, y, cwid, ch - 6, Z_RES, k);
  }
  if (g_nr > vis)
    aui_scrollbar(&cv, x0 + 3, BAR_H, vis * ch - 6, g_nr, vis, g_rscroll, aui_mix(P->line, P->dim, 90));
  if (g_rsel >= g_nr)
    return;
  const res_t *r = &g_r[g_rsel];
  int x = x0 + cwid + 32, w = W - x - 24, y = BAR_H;
  if (w < 80)
    return;
  uint32_t col = res_color(r->kind);
  char b[96], t[32], u[32], right[96] = "", top_l[64] = "Uso (%)", top_r[32] = "100 %";
  g_nbig = g_nkv = 0;
  const float *s1 = r->h1, *s2 = NULL;
  float mx = 100;
  if (r->kind == R_CPU) {
    snprintf(right, sizeof(right), "%s", g_cpu_model);
    snprintf(b, sizeof(b), "%d %%", (int)(g_cpu_pct + 0.5f));
    big_kv("Uso", b);
    snprintf(b, sizeof(b), "%d", g_np);
    big_kv("Procesos", b);
    snprintf(b, sizeof(b), "%d", g_nthreads);
    big_kv("Hilos", b);
    fmt_time(b, sizeof(b), g_si.uptime_ms / 1000);
    big_kv("Tiempo activo", b);
    if (g_cpu_mhz) {
      snprintf(b, sizeof(b), "%d,%02d GHz", g_cpu_mhz / 1000, g_cpu_mhz % 1000 / 10);
      add_kv("Velocidad base", b);
    }
    if (g_cpu_cores) {
      snprintf(b, sizeof(b), "%d", g_cpu_cores);
      add_kv("Núcleos", b);
    }
    snprintf(b, sizeof(b), "%u", g_si.ncpu);
    add_kv("Procesadores lógicos", b);
    add_kv("Virtualización", g_cpu_virt ? "Disponible" : "No disponible");
    add_kv("Caché", g_cpu_cache);
    float best = -1;
    const proc_t *bp = NULL;
    for (int i = 0; i < g_np; i++)
      if (g_p[i].cpu > best) {
        best = g_p[i].cpu;
        bp = &g_p[i];
      }
    if (bp && best >= 0.05f)
      add_kv("Más activo", nice_name(bp));
  } else if (r->kind == R_MEM) {
    fmt_kb(right, sizeof(right), g_mt);
    fmt_kb(b, sizeof(b), g_mt - g_mavail);
    big_kv("En uso", b);
    fmt_kb(b, sizeof(b), g_mavail);
    big_kv("Disponible", b);
    fmt_kb(b, sizeof(b), g_mcache + g_mbuf);
    big_kv("En caché", b);
    fmt_kb(b, sizeof(b), g_mfree);
    add_kv("Sin usar", b);
    if (g_mslab) {
      fmt_kb(b, sizeof(b), g_mslab);
      add_kv("Del sistema", b);
    }
    if (g_mswt) {
      fmt_kb(t, sizeof(t), g_mswt - g_mswf);
      fmt_kb(u, sizeof(u), g_mswt);
      snprintf(b, sizeof(b), "%s de %s", t, u);
    } else {
      snprintf(b, sizeof(b), "Sin configurar");
    }
    add_kv("Intercambio", b);
    uint64_t best = 0;
    const proc_t *bp = NULL;
    for (int i = 0; i < g_np; i++)
      if (g_p[i].rss_kb > best) {
        best = g_p[i].rss_kb;
        bp = &g_p[i];
      }
    if (bp)
      add_kv("Más activo", nice_name(bp));
  } else if (r->kind == R_DISK) {
    fmt_kb(right, sizeof(right), r->size_kb);
    snprintf(top_l, sizeof(top_l), "Tiempo activo (%%)");
    snprintf(b, sizeof(b), "%d %%", (int)(r->h1[HIST_N - 1] + 0.5f));
    big_kv("Tiempo activo", b);
    fmt_bytes(b, sizeof(b), r->ra, "/s");
    big_kv("Lectura", b);
    fmt_bytes(b, sizeof(b), r->rb, "/s");
    big_kv("Escritura", b);
    fmt_kb(b, sizeof(b), r->size_kb);
    add_kv("Capacidad", b);
    uint64_t us, tt;
    char wh[72];
    if (disk_space(r->dev, &us, &tt, wh, sizeof(wh)) && tt) {
      fmt_kb(t, sizeof(t), us);
      fmt_kb(u, sizeof(u), tt);
      snprintf(b, sizeof(b), "%s de %s", t, u);
      add_kv("Ocupado", b);
      add_kv("Montado en", wh);
    }
    fmt_bytes(b, sizeof(b), (double)r->tot_a, "");
    add_kv("Leído en total", b);
    fmt_bytes(b, sizeof(b), (double)r->tot_b, "");
    add_kv("Escrito en total", b);
  } else {
    char ip[24], mac[24];
    net_addr(r->dev, ip, sizeof(ip), mac, sizeof(mac));
    snprintf(right, sizeof(right), "%s", r->dev);
    snprintf(top_l, sizeof(top_l), "Velocidad");
    s2 = r->h2;
    mx = nice_max(r->h1, r->h2, 16384);
    fmt_bytes(top_r, sizeof(top_r), mx, "/s");
    fmt_bytes(b, sizeof(b), r->ra, "/s");
    big_kv("Bajada", b);
    fmt_bytes(b, sizeof(b), r->rb, "/s");
    big_kv("Subida", b);
    add_kv("Dirección IP", ip[0] ? ip : "Sin conexión");
    add_kv("Dirección física", mac);
    fmt_bytes(b, sizeof(b), (double)r->tot_a, "");
    add_kv("Recibido", b);
    fmt_bytes(b, sizeof(b), (double)r->tot_b, "");
    add_kv("Enviado", b);
  }
  // Cabecera del recurso, sobre el gráfico.
  int cores = r->kind == R_CPU && g_show_cores;
  int hw = ui_text_width(g_bold, r->title);
  if (r->kind == R_CPU && g_si.ncpu > 1) {
    const char *l = g_show_cores ? "Ver el total" : "Ver cada núcleo";
    int bw = aui_cmd_w(NULL, l);
    aui_cmd(&cv, W - 24 - bw, 15, bw, 30, NULL, l, AUI_BTN_NORMAL, hot(Z_CORES, 0), P->accent);
    zone(W - 24 - bw, 15, bw, 30, Z_CORES, 0);
  }
  box(x, y, hw + 4, 24, r->title, P->text, g_bold);
  box_r(x + hw + 16, y, w - hw - 16, 24, right, P->dim, g_font);
  y += 28;
  int fh = facts_height(w), avail = H - y - 24 - fh - 18;
  int second = r->kind == R_DISK || r->kind == R_MEM;
  int gh = avail - 40 - (r->kind == R_DISK ? 0 : 0);
  if (second)
    gh -= r->kind == R_DISK ? 0 : 58;
  if (gh < 70)
    gh = 70;
  if (cores) {
    int n = (int)g_si.ncpu > AURORA_SYSINFO_MAX_CPUS ? AURORA_SYSINFO_MAX_CPUS : (int)g_si.ncpu;
    int cols = 1;
    while (cols * cols * gh < n * w * 6 / 10 && cols < n)
      cols++;
    int rows = (n + cols - 1) / cols, cw = (w + 8) / cols, chh = (gh + 40) / rows;
    for (int i = 0; i < n; i++) {
      int gx = x + i % cols * cw, gy = y + i / cols * chh;
      int lab = chh > 46 ? 18 : 0;
      chart(gx, gy + lab, cw - 8, chh - lab - 6, g_core_h[i], NULL, 100, col, 0, P->bg);
      if (lab) {
        snprintf(b, sizeof(b), "%d", i);
        box(gx + 2, gy, 30, lab, b, P->dim, g_small);
        snprintf(b, sizeof(b), "%d %%", (int)(g_core_h[i][HIST_N - 1] + 0.5f));
        box_r(gx + 30, gy, cw - 42, lab, b, P->text, g_small);
      }
    }
    y += gh + 40;
  } else {
    axis(x, y, w, top_l, top_r);
    y += 20;
    if (r->kind == R_DISK) {
      int g1 = (gh - 20) / 2;
      chart(x, y, w, g1, s1, NULL, 100, col, 1, P->bg);
      y += g1 + 4;
      mx = nice_max(r->h2, r->h3, 1048576);
      fmt_bytes(top_r, sizeof(top_r), mx, "/s");
      axis(x, y, w, "Lectura y escritura", top_r);
      y += 18;
      chart(x, y, w, g1, r->h2, r->h3, mx, col, 1, P->bg);
      y += g1;
    } else {
      chart(x, y, w, gh, s1, s2, mx, col, 1, P->bg);
      y += gh;
    }
    axis(x, y + 2, w, "Hace 60 segundos", "Ahora");
    y += 20;
  }
  if (r->kind == R_MEM && g_mt) {
    // Reparto: en uso, caché y libre.
    y += 4;
    axis(x, y, w, "Reparto de la memoria", "");
    uint64_t use = g_mt - g_mavail, ca = g_mavail > g_mfree ? g_mavail - g_mfree : 0;
    int wu = (int)((uint64_t)w * use / g_mt), wc = (int)((uint64_t)w * ca / g_mt);
    fill_round(x, y + 20, w, 14, 5, P->field);
    if (wu + wc > 10)
      fill_round(x, y + 20, wu + wc, 14, 5, aui_mix(P->field, col, 90));
    if (wu > 10)
      fill_round(x, y + 20, wu, 14, 5, col);
    int lx = x;
    static const char *const ln[3] = {"En uso", "Caché", "Libre"};
    for (int i = 0; i < 3; i++) {
      aui_disc(&cv, (float)lx + 5, (float)y + 47, 4,
               i == 0 ? col : i == 1 ? aui_mix(P->field, col, 90) : aui_mix(P->field, P->dim, 70));
      box(lx + 14, y + 38, 80, 18, ln[i], P->dim, g_small);
      lx += 14 + ui_text_width(g_small, ln[i]) + 16;
    }
    y += 54;
  }
  draw_facts(x, y + 16, w);
}

// ---- Menú contextual ----
static int g_menu, g_mx, g_my, g_mn;
static struct { const char *t; int act; } g_mi[5];
enum { M_KILL, M_KILLALL, M_STOP, M_CONT, M_DETAIL };
static void open_menu(int x, int y) {
  int i = sel_index();
  if (i < 0)
    return;
  g_mn = 0;
  g_mi[g_mn].t = "Finalizar tarea";
  g_mi[g_mn++].act = M_KILL;
  g_mi[g_mn].t = g_p[i].state == 'T' ? "Reanudar" : "Poner en pausa";
  g_mi[g_mn++].act = g_p[i].state == 'T' ? M_CONT : M_STOP;
  if (g_tab != TAB_DET) {
    g_mi[g_mn].t = "Ver en Detalles";
    g_mi[g_mn++].act = M_DETAIL;
  }
  int h = g_mn * 34 + 12;
  g_mx = x + 190 > W ? W - 194 : x;
  g_my = y + h > H ? H - h - 4 : y;
  g_menu = 1;
}
static void draw_menu(void) {
  int h = g_mn * 34 + 12;
  fill_round(g_mx - 1, g_my - 1, 192, h + 2, 12, P->line);
  fill_round(g_mx, g_my, 190, h, 11, P->side);
  g_nz = 0; // con el menú abierto solo cuenta el menú
  for (int i = 0; i < g_mn; i++) {
    int y = g_my + 6 + i * 34;
    if (hot(Z_MENU, i))
      fill_round(g_mx + 6, y, 178, 34, 8, g_mi[i].act == M_KILL ? aui_mix(P->side, P->danger, 50) : P->sel);
    box(g_mx + 18, y, 160, 34, g_mi[i].t, g_mi[i].act == M_KILL ? P->danger : P->text, g_font);
    zone(g_mx, y, 190, 34, Z_MENU, i);
  }
}

static void redraw(void) {
  g_nz = 0;
  fill(0, 0, W, H, P->bg);
  draw_nav();
  if (g_tab == TAB_PERF)
    draw_perf();
  else if (g_tab == TAB_DET)
    draw_details();
  else
    draw_table();
  if (g_menu)
    draw_menu();
  sys_win_blit(g_win, 0, 0, W, H, 0, 0, W, cv.px);
  g_dirty = 0;
}

// ---------------------------------------------------------------------------
// Acciones y entrada
// ---------------------------------------------------------------------------
static void signal_sel(int sig) {
  int i = sel_index();
  if (i < 0)
    return;
  const proc_t *p = &g_p[i];
  char q[96];
  if (sig == SIGKILL && (p->pid <= 1 || (!p->app && p->uid == 0))) {
    snprintf(q, sizeof(q), "¿Finalizar “%s”?", nice_name(p));
    if (p->pid <= 1) {
      aui_warning("Este proceso no se puede finalizar", "AuroraOS lo necesita para seguir encendido.");
      return;
    }
    if (!aui_confirm_warning(q, "Es un proceso del sistema. Si lo cierras, alguna función puede dejar de ir hasta "
                                "que reinicies.", "Finalizar"))
      return;
  }
  int bad = 0;
  int self = (int)getpid();
  // En un grupo, todos sus procesos (los hijos antes que la cabeza).
  for (int k = 0; g_sel_group && k < g_np; k++)
    if (k != i && g_p[k].owner == i && g_p[k].pid != self)
      kill(g_p[k].pid, sig);
  if (p->pid == self) {
    if (sig == SIGKILL) {
      sys_win_destroy(g_win);
      _exit(0);
    }
    return; // pausarse a sí mismo dejaría la ventana colgada
  }
  bad = kill(p->pid, sig) < 0;
  if (bad) {
    snprintf(q, sizeof(q), "No se pudo cambiar “%s”", nice_name(p));
    aui_error(q, "Es de otro usuario o ya había terminado.");
  }
  if (sig == SIGKILL)
    g_sel = -1;
  sample_procs();
  build_rows();
}

static void set_tab(int t) {
  g_tab = t;
  g_scroll = 0;
  build_rows();
}

static int row_of_sel(void) {
  for (int i = 0; i < g_nrow; i++)
    if (g_row[i].kind && g_p[g_row[i].head].pid == g_sel && (g_tab == TAB_DET || g_sel_group == (g_row[i].kind == 1)))
      return i;
  return -1;
}
static void show_row(int r) {
  if (r < g_scroll)
    g_scroll = r;
  if (r >= g_scroll + vis_rows())
    g_scroll = r - vis_rows() + 1;
}
static void select_row(int r) {
  if (r < 0 || r >= g_nrow || !g_row[r].kind)
    return;
  if (g_tab == TAB_USERS && g_row[r].kind == 1) {
    toggle_open(-1 - g_row[r].uid);
    g_sel = -1;
    build_rows();
    return;
  }
  g_sel = g_p[g_row[r].head].pid;
  g_sel_group = g_tab != TAB_DET && g_row[r].kind == 1;
}

static const zone_t *hit(int x, int y) {
  for (int i = g_nz - 1; i >= 0; i--)
    if (x >= g_z[i].x && x < g_z[i].x + g_z[i].w && y >= g_z[i].y && y < g_z[i].y + g_z[i].h)
      return &g_z[i];
  return NULL;
}

static int g_drag_scroll;
static void scroll_to(int y) {
  int top = BAR_H + HEAD_H, h = H - FOOT_H - top, m = g_nrow - vis_rows();
  if (h > 0 && m > 0)
    g_scroll = (y - top) * (m + 1) / h;
  clamp_scroll();
}

static void menu_do(int act) {
  if (act == M_KILL)
    signal_sel(SIGKILL);
  else if (act == M_STOP)
    signal_sel(19); // SIGSTOP
  else if (act == M_CONT)
    signal_sel(18); // SIGCONT
  else if (act == M_DETAIL) {
    g_filter[0] = 0;
    g_filter_len = 0;
    set_tab(TAB_DET);
    int r = row_of_sel();
    if (r >= 0)
      show_row(r);
  }
}

static void on_press(int btn, int x, int y) {
  static uint64_t last_t;
  static int last_row = -1;
  const zone_t *z = hit(x, y);
  zone_t c = z ? *z : (zone_t){0, 0, 0, 0, Z_NONE, 0};
  g_dirty = 1;
  if (g_menu) {
    g_menu = 0;
    if (c.id == Z_MENU && btn == 0)
      menu_do(g_mi[c.arg].act);
    return;
  }
  g_search_focus = c.id == Z_SEARCH;
  if (btn == 2) {
    if (c.id == Z_ROW && !(g_tab == TAB_USERS && g_row[c.arg].kind == 1)) {
      select_row(c.arg);
      open_menu(x, y);
    }
    return;
  }
  switch (c.id) {
  case Z_NAV: set_tab(c.arg); break;
  case Z_CLEAR:
    g_filter[0] = 0;
    g_filter_len = 0;
    build_rows();
    break;
  case Z_KILL: signal_sel(SIGKILL); break;
  case Z_COL:
    if (g_sort[g_tab] == c.arg)
      g_desc[g_tab] = !g_desc[g_tab];
    else {
      g_sort[g_tab] = c.arg;
      g_desc[g_tab] = g_tab == TAB_DET ? c.arg >= 3 && c.arg <= 5 : c.arg > 0;
    }
    build_rows();
    break;
  case Z_ARROW: {
    const row_t *r = &g_row[c.arg];
    toggle_open(g_tab == TAB_USERS ? -1 - r->uid : g_p[r->head].pid);
    build_rows();
    break;
  }
  case Z_ROW: {
    uint64_t t = now_ms();
    int dbl = last_row == c.arg && t - last_t < 400;
    const row_t *r = &g_row[c.arg];
    if (dbl && r->kind == 1 && r->n > 1 && g_tab == TAB_PROC) {
      toggle_open(g_p[r->head].pid);
      build_rows();
    } else {
      select_row(c.arg);
    }
    last_row = c.arg;
    last_t = t;
    break;
  }
  case Z_RES: g_rsel = c.arg; break;
  case Z_CORES: g_show_cores = !g_show_cores; break;
  case Z_SCROLL:
    g_drag_scroll = 1;
    scroll_to(y);
    break;
  case Z_SEARCH: break;
  default:
    if (x > side_w() && g_tab != TAB_PERF)
      g_sel = -1; // clic en vacío: nada elegido
  }
}

static void on_byte(unsigned char c) {
  static int esc, num;
  g_dirty = 1;
  if (esc == 1 && (c == '[' || c == 'O')) {
    esc = 2;
    num = 0;
    return;
  }
  if (esc == 2) {
    if (c >= '0' && c <= '9') {
      num = num * 10 + c - '0';
      return;
    }
    esc = 0;
    if (g_tab == TAB_PERF) {
      if (c == 'A' && g_rsel > 0)
        g_rsel--;
      else if (c == 'B' && g_rsel < g_nr - 1)
        g_rsel++;
      int vis = (H - BAR_H - 12) / 74;
      if (g_rsel < g_rscroll)
        g_rscroll = g_rsel;
      if (vis > 0 && g_rsel >= g_rscroll + vis)
        g_rscroll = g_rsel - vis + 1;
      return;
    }
    if (c == '~' && num == 3) {
      signal_sel(SIGKILL);
      return;
    }
    int step = c == 'A' ? -1 : c == 'B' ? 1 : c == '~' && num == 5 ? -vis_rows() : c == '~' && num == 6 ? vis_rows() : 0;
    int r = row_of_sel();
    if ((c == 'C' || c == 'D') && r >= 0 && g_row[r].kind == 1 && g_row[r].n > 1 && g_row[r].open != (c == 'C')) {
      toggle_open(g_p[g_row[r].head].pid);
      build_rows();
      return;
    }
    if (!step || !g_nrow)
      return;
    int n = r < 0 ? 0 : r + step;
    if (n < 0)
      n = 0;
    if (n >= g_nrow)
      n = g_nrow - 1;
    int dir = step < 0 ? -1 : 1;
    while (n >= 0 && n < g_nrow && (!g_row[n].kind || (g_tab == TAB_USERS && g_row[n].kind == 1)))
      n += dir;
    if (n >= 0 && n < g_nrow) {
      select_row(n);
      show_row(n);
      if (n == 1)
        g_scroll = 0; // deja a la vista el título de la sección
    }
    return;
  }
  if (esc == 1)
    esc = 0;
  if (c == 0x1B) {
    esc = 1;
    if (g_menu) {
      g_menu = 0;
    } else if (g_filter_len || g_search_focus) {
      g_filter[0] = 0;
      g_filter_len = 0;
      g_search_focus = 0;
      build_rows();
    }
    return;
  }
  if (c == 0x06) { // Ctrl+F
    if (g_tab == TAB_PERF)
      set_tab(TAB_PROC);
    g_search_focus = 1;
    return;
  }
  if (c == '\t') {
    set_tab((g_tab + 1) % N_TABS);
    return;
  }
  if (g_tab == TAB_PERF)
    return;
  if (c == '\r' || c == '\n') {
    g_search_focus = 0;
  } else if (c == 0x7F || c == 0x08) {
    // Borra una letra entera (UTF-8).
    while (g_filter_len > 0 && ((unsigned char)g_filter[--g_filter_len] & 0xC0) == 0x80)
      ;
    g_filter[g_filter_len] = 0;
    build_rows();
  } else if (c >= 0x20 && g_filter_len < (int)sizeof(g_filter) - 1) {
    g_search_focus = 1;
    g_filter[g_filter_len++] = (char)c;
    g_filter[g_filter_len] = 0;
    g_scroll = 0;
    build_rows();
  }
}

int main(int argc, char **argv) {
  static const char *const tabs[N_TABS] = {"--procesos", "--rendimiento", "--usuarios", "--detalles"};
  for (int i = 0; argc > 1 && i < N_TABS; i++)
    if (!strcmp(argv[1], tabs[i]))
      g_tab = i;
  g_font = font_system_ui();
  g_bold = font_system_ui_bold();
  g_small = font_system_ui_small();
  g_big = font_system_ui_title();
  uint32_t scr = sys_screen_size();
  int sw = (int)(scr >> 16), sh = (int)(scr & 0xFFFF), w = 980, h = 640;
  if (sw > 0 && w > sw - 40)
    w = sw - 40;
  if (sh > 0 && h > sh - 160)
    h = sh - 160;
  if (!aui_canvas_resize(&cv, w, h))
    return 1;
  g_win = sys_win_create(sw > w ? (sw - w) / 2 : 20, sh > h + 160 ? (sh - h) / 3 : 40, w, h + TITLEBAR_H,
                         "Monitor de rendimiento");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-monitor.bmp");
  g_theme_seen = sys_theme_get();
  P = (g_theme_seen & 1) ? &PAL_LIGHT : &PAL_DARK;
  load_cpuinfo();
  load_apps();
  sample_res();
  sample_procs();
  build_rows();
  uint64_t last = now_ms() - 600, blink = 0; // la segunda muestra llega antes
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) {
        sys_win_destroy(g_win);
        _exit(0);
      } else if (ev.type == WINSRV_EV_TTY_INPUT) {
        on_byte((unsigned char)ev.x);
      } else if (ev.type == WINSRV_EV_RESIZE) {
        if ((ev.x != W || ev.y != H) && aui_canvas_resize(&cv, ev.x, ev.y)) {
          g_menu = 0;
          redraw(); // antes de seguir: las zonas son las del tamaño nuevo
        }
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF), released = (int)((ev.data >> 8) & 1);
        int motion = (int)((ev.data >> 9) & 1);
        if (btn == 64 || btn == 65) {
          int d = btn == 64 ? -3 : 3;
          if (g_tab == TAB_PERF)
            g_rscroll += d > 0 ? 1 : -1;
          else
            g_scroll += d;
          clamp_scroll();
          g_menu = 0;
          g_dirty = 1;
        } else if (motion) {
          if (g_drag_scroll) {
            scroll_to(ev.y);
            g_dirty = 1;
          }
          const zone_t *z = hit(ev.x, ev.y);
          int id = z ? z->id : Z_NONE, arg = z ? z->arg : -1;
          if (id != g_hover_id || arg != g_hover_arg) {
            g_hover_id = id;
            g_hover_arg = arg;
            g_dirty = 1;
          }
        } else if (released) {
          g_drag_scroll = 0;
        } else if (btn == 0 || btn == 2) {
          on_press(btn, ev.x, ev.y);
          if (g_dirty)
            redraw();
        }
      } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
        if (ev.type == WINSRV_EV_BLUR)
          g_menu = 0;
        g_dirty = 1;
      }
    }
    uint32_t th = sys_theme_get();
    if (th != g_theme_seen) {
      g_theme_seen = th;
      P = (th & 1) ? &PAL_LIGHT : &PAL_DARK;
      g_dirty = 1;
    }
    uint64_t t = now_ms();
    if (t - last >= 1000) {
      last = t;
      sample_res();
      sample_procs();
      if (!g_menu)
        build_rows();
      g_dirty = 1;
    }
    if (g_search_focus && t / 500 != blink) {
      blink = t / 500;
      g_dirty = 1;
    }
    if (g_dirty)
      redraw();
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 30);
  }
  return 0;
}
