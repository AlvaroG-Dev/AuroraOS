// user/glibc/apps/taskmgr/main.c
//
// Monitor de rendimiento de Aurora OS: el Administrador de tareas de Windows
// mezclado con el Monitor de actividad de macOS.
//   - Procesos: tabla ordenable con CPU y memoria resaltadas por uso, buscador
//     y "Finalizar tarea" (SIGKILL). Resumen de CPU, memoria y procesos arriba.
//   - Rendimiento: tarjetas de CPU y memoria con su historial; al elegir una
//     se ve el gráfico grande, los datos y el uso por núcleo (ASYS_SYSINFO).
// Colores neutros del tema de Aurora; el violeta de su icono como acento.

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
#include <time.h>

#undef puts
#undef printf

#include "../../../lib/text_aa.h"
#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_icons.h"

extern void _exit(int status) __attribute__((noreturn));

#define WIN_W 940
#define WIN_H 600
#define TITLEBAR_H 38 // = AURORA_TITLEBAR_HEIGHT (kernel/gfx/theme.h)
#define SIDE_W 196
#define HIST_N 60
#define MAX_PROCS 256
#define ROW_H 32
#define HEAD_H 54
#define CMD_H 56

typedef struct {
  uint32_t bg, side, line, text, dim, accent, accent_text, sel, danger, field, hover;
} palette_t;

static const palette_t PAL_DARK = {0xFF1E1E1E, 0xFF262628, 0xFF38383B, 0xFFFFFFFF,
                                   0xFFA3A3A8, 0xFF8A63E8, 0xFFFFFFFF, 0xFF3A3150,
                                   0xFFFF6A3D, 0xFF2E2E31, 0xFF2C2C2F};
static const palette_t PAL_LIGHT = {0xFFF4F7F5, 0xFFFFFFFF, 0xFFDCE2DF, 0xFF14211B,
                                    0xFF5F6E66, 0xFF6D45D1, 0xFFFFFFFF, 0xFFE4DCF8,
                                    0xFFD9481F, 0xFFE9EEEB, 0xFFE9EEEB};
static const palette_t *P = &PAL_DARK;

static uint32_t g_px[WIN_W * WIN_H];
static aui_canvas_t cv = {g_px, WIN_W, WIN_H};
static const font_aa_t *g_font, *g_bold;
static int g_win = -1;
static int g_tab = 0; // 0 procesos, 1 rendimiento
static int g_perf_sel = 0; // 0 CPU, 1 memoria
static int g_dirty = 1;
static uint32_t g_theme_seen;
static int g_hover = -1;

// ---- Muestras ----
static aurora_sysinfo_t g_si, g_si_prev;
static int g_have_prev;
static uint8_t g_cpu_hist[HIST_N];
static uint8_t g_mem_hist[HIST_N];
static int g_cpu_pct_core[AURORA_SYSINFO_MAX_CPUS];
static int g_cpu_pct_total;

typedef struct {
  aurora_procinfo_t p;
  int cpu_pct; // % de un núcleo
} proc_row_t;
static proc_row_t g_rows[MAX_PROCS];
static int g_nrows;
static aurora_procinfo_t g_prev_procs[MAX_PROCS];
static int g_nprev;
static uint64_t g_prev_proc_ms;
static int g_selected_pid = -1;
static int g_scroll;
static int g_sort = 2, g_sort_desc = 1; // 0 nombre, 1 PID, 2 CPU, 3 memoria
static char g_filter[48];
static int g_filter_len, g_search_focus;

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void fill(int x, int y, int w, int h, uint32_t c) { aui_fill(&cv, x, y, w, h, c); }
static void fill_round(int x, int y, int w, int h, int r, uint32_t c) {
  aui_fill_round(&cv, x, y, w, h, r, c);
}
static int text_w(const char *s) { return ui_text_width(g_font, s); }
static void text(int x, int y, const char *s, uint32_t col) {
  ui_draw_text(g_px, WIN_W, WIN_W, WIN_H, x, y - aui_cap_shift(g_font), s, col & 0xFFFFFF, g_font);
}
static void text_b(int x, int y, const char *s, uint32_t col) {
  aui_text_bold(&cv, x, y - aui_cap_shift(g_bold), s, col, g_bold);
}
static void text_right(int xr, int y, const char *s, uint32_t col) { text(xr - text_w(s), y, s, col); }

// ---- Muestreo ----
static int g_hist_head;

static void sample_sysinfo(void) {
  if (sys_sysinfo(&g_si) < 0)
    return;
  uint64_t tb = 0, ti = 0;
  if (g_have_prev) {
    for (uint32_t c = 0; c < g_si.ncpu; c++) {
      uint64_t db = g_si.cpu_busy[c] - g_si_prev.cpu_busy[c];
      uint64_t di = g_si.cpu_idle[c] - g_si_prev.cpu_idle[c];
      g_cpu_pct_core[c] = (db + di) ? (int)(db * 100 / (db + di)) : 0;
      tb += db;
      ti += di;
    }
    g_cpu_pct_total = (tb + ti) ? (int)(tb * 100 / (tb + ti)) : 0;
  }
  g_si_prev = g_si;
  g_have_prev = 1;
  g_cpu_hist[g_hist_head] = (uint8_t)g_cpu_pct_total;
  int mp = g_si.mem_total_kb
               ? (int)((g_si.mem_total_kb - g_si.mem_free_kb) * 100 /
                       g_si.mem_total_kb)
               : 0;
  g_mem_hist[g_hist_head] = (uint8_t)mp;
  g_hist_head = (g_hist_head + 1) % HIST_N;
}

static int name_lt(const char *a, const char *b) {
  for (;; a++, b++) {
    int ca = (unsigned char)*a, cb = (unsigned char)*b;
    if (ca >= 'A' && ca <= 'Z') ca += 32;
    if (cb >= 'A' && cb <= 'Z') cb += 32;
    if (ca != cb || !ca)
      return ca - cb;
  }
}

static int cmp_rows(const void *a, const void *b) {
  const proc_row_t *x = a, *y = b;
  int r = 0;
  if (g_sort == 0)
    r = name_lt(x->p.name, y->p.name);
  else if (g_sort == 1)
    r = (int)x->p.pid - (int)y->p.pid;
  else if (g_sort == 2)
    r = x->cpu_pct - y->cpu_pct;
  else
    r = x->p.vsize_kb < y->p.vsize_kb ? -1 : x->p.vsize_kb > y->p.vsize_kb;
  if (g_sort_desc)
    r = -r;
  return r ? r : (int)x->p.pid - (int)y->p.pid;
}

static void sample_procs(void) {
  static aurora_procinfo_t cur[MAX_PROCS];
  int n = sys_proclist(cur, MAX_PROCS);
  if (n < 0)
    return;
  uint64_t t = now_ms();
  uint64_t dt = g_prev_proc_ms ? t - g_prev_proc_ms : 0;
  g_nrows = n;
  for (int i = 0; i < n; i++) {
    g_rows[i].p = cur[i];
    g_rows[i].cpu_pct = 0;
    if (dt > 0) {
      for (int j = 0; j < g_nprev; j++) {
        if (g_prev_procs[j].pid == cur[i].pid) {
          uint64_t d = cur[i].cpu_ticks - g_prev_procs[j].cpu_ticks;
          g_rows[i].cpu_pct = (int)(d * 100 / dt);
          break;
        }
      }
    }
  }
  for (int i = 0; i < n; i++)
    g_prev_procs[i] = cur[i];
  g_nprev = n;
  g_prev_proc_ms = t;
  qsort(g_rows, (size_t)n, sizeof(proc_row_t), cmp_rows);
}

static void fmt_kb(char *out, size_t cap, uint64_t kb) {
  if (kb >= 1024 * 1024)
    snprintf(out, cap, "%u.%u GB", (unsigned)(kb / (1024 * 1024)),
             (unsigned)((kb % (1024 * 1024)) * 10 / (1024 * 1024)));
  else if (kb >= 1024)
    snprintf(out, cap, "%u MB", (unsigned)(kb / 1024));
  else
    snprintf(out, cap, "%u KB", (unsigned)kb);
}


// ---- Vista filtrada ----
static int g_view[MAX_PROCS], g_nview;

static int ci_has(const char *hay, const char *needle) {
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

static void rebuild_view(void) {
  qsort(g_rows, (size_t)g_nrows, sizeof(proc_row_t), cmp_rows);
  g_nview = 0;
  for (int i = 0; i < g_nrows; i++) {
    char nm[17];
    memcpy(nm, g_rows[i].p.name, 16);
    nm[16] = 0;
    char pid[16];
    snprintf(pid, sizeof(pid), "%u", (unsigned)g_rows[i].p.pid);
    if (ci_has(nm, g_filter) || ci_has(pid, g_filter))
      g_view[g_nview++] = i;
  }
}

static int visible_rows(void) { return (WIN_H - CMD_H - HEAD_H - 40) / ROW_H; }

// ---- Dibujo ----
static void graph(int x, int y, int w, int h, const uint8_t *hist, int head, uint32_t col) {
  fill_round(x, y, w, h, 8, P->field);
  for (int k = 1; k < 4; k++)
    fill(x + 6, y + h * k / 4, w - 12, 1, aui_mix(P->field, P->line, 200));
  // Área bajo la curva y línea.
  int px0 = 0, py0 = 0;
  for (int i = 0; i < HIST_N; i++) {
    int v = hist[(head + i) % HIST_N];
    int gx = x + 4 + (w - 8) * i / (HIST_N - 1);
    int gh = (h - 10) * v / 100;
    int gy = y + h - 5 - gh;
    uint32_t fillc = aui_mix(P->field, col, 70);
    for (int yy = gy; yy < y + h - 5; yy++)
      aui_blend(&cv, gx, yy, fillc & 0xFFFFFF, 255);
    if (i > 0)
      aui_line(&cv, (float)px0, (float)py0, (float)gx, (float)gy, 1.8f, col);
    px0 = gx;
    py0 = gy;
  }
}

static void bar(int x, int y, int w, int h, int pct, uint32_t col) {
  fill_round(x, y, w, h, h / 2, P->line);
  int fw = w * pct / 100;
  if (fw >= h)
    fill_round(x, y, fw, h, h / 2, col);
  else if (pct > 0)
    fill_round(x, y, h, h, h / 2, col);
}

static const char *k_nav[2] = {"Procesos", "Rendimiento"};

static void draw_nav(void) {
  fill(0, 0, SIDE_W, WIN_H, P->side);
  fill(SIDE_W - 1, 0, 1, WIN_H, P->line);
  for (int i = 0; i < 2; i++) {
    int y = 18 + i * 44;
    int on = g_tab == i;
    if (on)
      fill_round(10, y, SIDE_W - 20, 38, 10, P->sel);
    else if (g_hover == 10 + i)
      fill_round(10, y, SIDE_W - 20, 38, 10, P->hover);
    uint32_t ic = on ? P->accent : P->dim;
    aic_draw(&cv, i == 0 ? "sim-view-list" : "sim-power-profile-performance", 24, y + 10, 18, ic);
    text(54, y + (38 - g_font->height) / 2, k_nav[i], on ? P->text : P->text);
  }
  // Pie: tiempo activo.
  char b[64];
  uint64_t s = g_si.uptime_ms / 1000;
  snprintf(b, sizeof(b), "Activo %u:%02u:%02u", (unsigned)(s / 3600), (unsigned)((s / 60) % 60), (unsigned)(s % 60));
  text(20, WIN_H - 36, b, P->dim);
}

static const char *k_col[4] = {"Nombre", "ID", "CPU", "Memoria"};
static int col_x(int i) {
  const int x0 = SIDE_W + 24, xr = WIN_W - 24;
  switch (i) {
  case 0: return x0 + 30;
  case 1: return xr - 400;
  case 2: return xr - 270; // columna numérica alineada a la derecha en x+110
  default: return xr - 130;
  }
}


// Apps nativas de Aurora: proceso -> icono del initrd (/system/icons/app-*.bmp).
static const char *proc_app_icon(const char *name) {
  static const struct { const char *proc, *icon; } m[] = {
      {"notas", "notas"}, {"archivos", "archivos"}, {"taskmgr", "monitor"},
      {"terminal", "terminal"}, {"calculadora", "calculadora"},
      {"configuracion", "configuracion"}, {"imagenes", "imagenes"},
      {"aplicaciones", "aplicaciones"}};
  for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++)
    if (!strcmp(name, m[i].proc))
      return m[i].icon;
  return NULL;
}

static void draw_proc_icon(const char *name, int x, int y, int size) {
  const char *ic = proc_app_icon(name);
  if (ic) {
    char path[96];
    snprintf(path, sizeof(path), "/system/icons/app-%s%s.bmp", ic, (sys_theme_get() & 1) ? "-claro" : "");
    if (aic_get(path, size)) {
      aic_draw(&cv, path, x, y, size, 0);
      return;
    }
  }
  aic_draw(&cv, "sim-emblem-system", x, y, size, P->dim); // engranaje predefinido
}

static void draw_procs(void) {
  const int fh = g_font->height;
  int px0 = SIDE_W;
  // Barra superior: título, buscador y finalizar.
  text_b(px0 + 24, 16, "Procesos", P->text);
  {
    char b[64];
    snprintf(b, sizeof(b), "%d en ejecución", g_nrows);
    text(px0 + 24, 16 + g_bold->height + 4, b, P->dim);
  }
  int sx = WIN_W - 24 - 232 - 12 - 150;
  fill_round(sx, 10, 232, 34, 10, g_search_focus ? P->accent : P->field);
  fill_round(sx + 1, 11, 230, 32, 9, P->field);
  aic_draw(&cv, "sim-edit-find", sx + 9, 18, 18, P->dim);
  if (g_filter_len)
    text(sx + 36, 10 + (34 - fh) / 2, g_filter, P->text);
  else
    text(sx + 36, 10 + (34 - fh) / 2, "Buscar procesos", P->dim);
  if (g_search_focus && ((now_ms() / 500) & 1) == 0)
    fill(sx + 37 + (g_filter_len ? text_w(g_filter) : 0), 17, 1, 20, P->text);
  int can = g_selected_pid > 1 && g_selected_pid != (int)getpid();
  int bx = WIN_W - 24 - 150;
  fill_round(bx, 10, 150, 34, 10, can ? (g_hover == 20 ? aui_mix(P->field, P->danger, 60) : aui_mix(P->field, P->danger, 30)) : P->field);
  {
    const char *lbl = "Finalizar tarea";
    text(bx + (150 - text_w(lbl)) / 2, 10 + (34 - fh) / 2, lbl, can ? P->danger : P->dim);
  }
  fill(px0, CMD_H - 1, WIN_W - px0, 1, P->line);

  // Cabecera con resumen (como el Administrador de tareas).
  int hy = CMD_H;
  int mem_pct = g_si.mem_total_kb ? (int)((g_si.mem_total_kb - g_si.mem_free_kb) * 100 / g_si.mem_total_kb) : 0;
  for (int i = 0; i < 4; i++) {
    int right = i >= 2;
    int x = col_x(i);
    if (g_hover == 30 + i)
      fill_round(x - 8, hy + 4, i == 0 ? 120 : (i == 1 ? 80 : 130), HEAD_H - 8, 8, P->hover);
    char sum[24] = "";
    if (i == 2)
      snprintf(sum, sizeof(sum), "%d%%", g_cpu_pct_total);
    else if (i == 3)
      snprintf(sum, sizeof(sum), "%d%%", mem_pct);
    int cw = i == 2 ? 130 : 120;
    if (right) {
      if (sum[0])
        text_b(x + cw - 8 - ui_text_width(g_bold, sum), hy + 6, sum, P->accent);
      int lw = text_w(k_col[i]) + 14;
      text(x + cw - 8 - lw, hy + 8 + g_bold->height + 2, k_col[i], g_sort == i + 0 ? P->text : P->dim);
      if (g_sort == i + 0 && 0) {}
    } else {
      text(x, hy + (HEAD_H - fh) / 2 + 8, k_col[i], g_sort == i ? P->text : P->dim);
    }
    if (g_sort == i) {
      int ax = right ? x + cw - 8 - 5 : x + text_w(k_col[i]) + 14;
      int ay = hy + (right ? 8 + g_bold->height + 2 + fh / 2 : (HEAD_H - fh) / 2 + 8 + fh / 2);
      aic_draw(&cv, g_sort_desc ? "sim-pan-down" : "sim-pan-up", ax - 5, ay - 5, 10, P->accent);
    }
  }
  fill(px0, hy + HEAD_H - 1, WIN_W - px0, 1, P->line);

  int top = hy + HEAD_H, vis = visible_rows();
  if (g_scroll > g_nview - vis)
    g_scroll = g_nview - vis;
  if (g_scroll < 0)
    g_scroll = 0;
  for (int i = 0; i < vis && g_scroll + i < g_nview; i++) {
    const proc_row_t *r = &g_rows[g_view[g_scroll + i]];
    int y = top + i * ROW_H;
    int sel = (int)r->p.pid == g_selected_pid;
    uint32_t fg = P->text;
    if (sel) {
      fill_round(px0 + 10, y + 1, WIN_W - px0 - 20, ROW_H - 2, 8, P->sel);
    } else if (g_hover == 1000 + g_scroll + i) {
      fill_round(px0 + 10, y + 1, WIN_W - px0 - 20, ROW_H - 2, 8, P->hover);
    }
    int ty = y + (ROW_H - fh) / 2;
    char nm[17];
    memcpy(nm, r->p.name, 16);
    nm[16] = 0;
    // Icono pequeño: el de la app si es nativa (initrd); si no, un engranaje.
    draw_proc_icon(nm, col_x(0) - 26, y + (ROW_H - 16) / 2, 16);
    text(col_x(0), ty, nm[0] ? nm : "?", fg);
    char b[48];
    snprintf(b, sizeof(b), "%u", (unsigned)r->p.pid);
    text(col_x(1), ty, b, sel ? fg : P->dim);
    // CPU y memoria con celda resaltada por uso.
    int cpu = r->cpu_pct > 100 ? 100 : r->cpu_pct;
    uint32_t cbg = sel ? P->sel : (cpu > 0 ? aui_mix(P->bg, P->accent, 10 + cpu * 40 / 100) : P->bg);
    if (!sel && cpu > 0)
      fill_round(col_x(2) - 8, y + 3, 122, ROW_H - 6, 6, cbg);
    snprintf(b, sizeof(b), "%d%%", r->cpu_pct);
    text_right(col_x(2) + 114 - 8, ty, b, fg);
    uint64_t mpct = g_si.mem_total_kb ? r->p.vsize_kb * 100 / g_si.mem_total_kb : 0;
    if (!sel && mpct > 0)
      fill_round(col_x(3) - 8, y + 3, 122, ROW_H - 6, 6, aui_mix(P->bg, P->accent, 8 + (mpct > 50 ? 50 : (int)mpct) / 2));
    fmt_kb(b, sizeof(b), r->p.vsize_kb);
    text_right(col_x(3) + 114 - 8, ty, b, fg);
  }
  if (g_nview == 0)
    text(px0 + 30, top + 16, "Ningún proceso coincide", P->dim);

  // Pie: estado del proceso elegido.
  int fy = WIN_H - 40;
  fill(px0, fy, WIN_W - px0, 1, P->line);
  char b[96];
  if (g_selected_pid > 0) {
    const char *st = "";
    for (int i = 0; i < g_nrows; i++)
      if ((int)g_rows[i].p.pid == g_selected_pid) {
        char s = g_rows[i].p.state;
        st = s == 'R' ? "Activo" : s == 'S' ? "En espera" : s == 'T' ? "Detenido" : s == 'Z' ? "Zombi" : "?";
      }
    snprintf(b, sizeof(b), "Proceso %d seleccionado  ·  %s", g_selected_pid, st);
  } else {
    snprintf(b, sizeof(b), "%d procesos  ·  CPU %d%%  ·  Memoria %d%%", g_nrows, g_cpu_pct_total, mem_pct);
  }
  text(px0 + 24, fy + (40 - fh) / 2, b, P->dim);

  if (g_nview > vis) {
    int track = WIN_H - top - 48;
    int hh = track * vis / g_nview;
    if (hh < 24)
      hh = 24;
    int yy = top + 4 + (track - hh) * g_scroll / (g_nview - vis);
    fill_round(WIN_W - 8, yy, 4, hh, 2, P->line);
  }
}

static void stat_cell(int x, int y, const char *label, const char *val) {
  text(x, y, label, P->dim);
  text_b(x, y + g_font->height + 2, val, P->text);
}

static void draw_perf(void) {
  const int fh = g_font->height;
  int px0 = SIDE_W;
  text_b(px0 + 24, 16, "Rendimiento", P->text);
  char b[96], b2[48];
  uint64_t used = g_si.mem_total_kb - g_si.mem_free_kb;
  int mp = g_si.mem_total_kb ? (int)(used * 100 / g_si.mem_total_kb) : 0;
  // Tarjetas de recursos (izquierda).
  for (int i = 0; i < 2; i++) {
    int x = px0 + 20, y = 60 + i * 96, w = 214, h = 86;
    int on = g_perf_sel == i;
    fill_round(x, y, w, h, 12, on ? P->sel : (g_hover == 40 + i ? P->hover : P->side));
    graph(x + 10, y + 12, 62, 62, i == 0 ? g_cpu_hist : g_mem_hist, g_hist_head, P->accent);
    text_b(x + 82, y + 14, i == 0 ? "CPU" : "Memoria", P->text);
    if (i == 0)
      snprintf(b, sizeof(b), "%d%%", g_cpu_pct_total);
    else {
      fmt_kb(b2, sizeof(b2), used);
      snprintf(b, sizeof(b), "%s", b2);
    }
    text(x + 82, y + 14 + g_bold->height + 4, b, P->text);
    snprintf(b, sizeof(b), i == 0 ? "%u núcleos" : "%d%% en uso", i == 0 ? g_si.ncpu : (unsigned)mp);
    text(x + 82, y + 14 + g_bold->height + 4 + fh + 2, b, P->dim);
  }
  // Panel de detalle.
  int dx = px0 + 20 + 214 + 20, dw = WIN_W - dx - 24;
  fill_round(dx, 60, dw, WIN_H - 60 - 24, 12, P->side);
  if (g_perf_sel == 0) {
    text_b(dx + 20, 76, "CPU", P->text);
    snprintf(b, sizeof(b), "%u núcleos", g_si.ncpu);
    text_right(dx + dw - 20, 76 + 2, b, P->dim);
    graph(dx + 20, 108, dw - 40, 170, g_cpu_hist, g_hist_head, P->accent);
    text(dx + 22, 284, "Uso durante los últimos 60 segundos", P->dim);
    snprintf(b, sizeof(b), "%d%%", g_cpu_pct_total);
    stat_cell(dx + 20, 316, "Utilización", b);
    snprintf(b, sizeof(b), "%d", g_nrows);
    stat_cell(dx + 160, 316, "Procesos", b);
    snprintf(b, sizeof(b), "%u", g_si.ncpu);
    stat_cell(dx + 280, 316, "Núcleos", b);
    uint64_t s = g_si.uptime_ms / 1000;
    snprintf(b, sizeof(b), "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)((s / 60) % 60), (unsigned)(s % 60));
    stat_cell(dx + 400, 316, "Tiempo activo", b);
    // Núcleos.
    text_b(dx + 20, 380, "Por núcleo", P->text);
    int nc = (int)g_si.ncpu > 16 ? 16 : (int)g_si.ncpu;
    int per = nc > 8 ? 8 : (nc > 0 ? nc : 1);
    int colw = (dw - 40) / per;
    for (int c = 0; c < nc; c++) {
      int cx = dx + 20 + (c % per) * colw, cy = 412 + (c / per) * 52;
      snprintf(b, sizeof(b), "N%d  %d%%", c, g_cpu_pct_core[c]);
      text(cx, cy, b, P->dim);
      bar(cx, cy + fh + 6, colw - 14, 8, g_cpu_pct_core[c], P->accent);
    }
  } else {
    text_b(dx + 20, 76, "Memoria", P->text);
    char u[24], t[24], f[24];
    fmt_kb(u, sizeof(u), used);
    fmt_kb(t, sizeof(t), g_si.mem_total_kb);
    fmt_kb(f, sizeof(f), g_si.mem_free_kb);
    snprintf(b, sizeof(b), "%s", t);
    text_right(dx + dw - 20, 78, b, P->dim);
    graph(dx + 20, 108, dw - 40, 170, g_mem_hist, g_hist_head, P->accent);
    text(dx + 22, 284, "Uso durante los últimos 60 segundos", P->dim);
    stat_cell(dx + 20, 316, "En uso", u);
    stat_cell(dx + 160, 316, "Disponible", f);
    stat_cell(dx + 300, 316, "Total", t);
    snprintf(b, sizeof(b), "%d%%", mp);
    stat_cell(dx + 420, 316, "Utilización", b);
    text_b(dx + 20, 380, "Ocupación", P->text);
    bar(dx + 20, 412, dw - 40, 12, mp, P->accent);
  }
}

static void redraw(void) {
  fill(0, 0, WIN_W, WIN_H, P->bg);
  draw_nav();
  if (g_tab == 0)
    draw_procs();
  else
    draw_perf();
  sys_win_blit(g_win, 0, 0, WIN_W, WIN_H, 0, 0, WIN_W, g_px);
  g_dirty = 0;
}

// ---- Entrada ----
static int hit_test(int x, int y) {
  if (x < SIDE_W) {
    for (int i = 0; i < 2; i++)
      if (y >= 18 + i * 44 && y < 18 + i * 44 + 38)
        return 10 + i;
    return -1;
  }
  if (g_tab == 1) {
    for (int i = 0; i < 2; i++) {
      int cx = SIDE_W + 20, cy = 60 + i * 96;
      if (x >= cx && x < cx + 214 && y >= cy && y < cy + 86)
        return 40 + i;
    }
    return -1;
  }
  if (y < CMD_H) {
    int sx = WIN_W - 24 - 232 - 12 - 150, bx = WIN_W - 24 - 150;
    if (y >= 10 && y < 44) {
      if (x >= bx && x < bx + 150)
        return 20;
      if (x >= sx && x < sx + 232)
        return 21;
    }
    return -1;
  }
  if (y < CMD_H + HEAD_H) {
    for (int i = 3; i >= 0; i--)
      if (x >= col_x(i) - 8)
        return 30 + i;
    return -1;
  }
  int vi = g_scroll + (y - CMD_H - HEAD_H) / ROW_H;
  if (y < WIN_H - 40 && vi < g_nview)
    return 1000 + vi;
  return -1;
}

static void select_pid_after_sort(void) { rebuild_view(); }

static void on_click(int x, int y) {
  int h = hit_test(x, y);
  int was = g_search_focus;
  g_search_focus = h == 21;
  if (was != g_search_focus)
    g_dirty = 1;
  if (h == 10 || h == 11) {
    g_tab = h - 10;
  } else if (h == 40 || h == 41) {
    g_perf_sel = h - 40;
  } else if (h == 20) {
    if (g_selected_pid > 1 && g_selected_pid != (int)getpid()) {
      kill(g_selected_pid, SIGKILL);
      g_selected_pid = -1;
      g_prev_proc_ms = 0;
      sample_procs();
      rebuild_view();
    }
  } else if (h >= 30 && h < 34) {
    int c = h - 30;
    if (g_sort == c)
      g_sort_desc = !g_sort_desc;
    else {
      g_sort = c;
      g_sort_desc = c >= 2;
    }
    select_pid_after_sort();
  } else if (h >= 1000) {
    g_selected_pid = (int)g_rows[g_view[h - 1000]].p.pid;
  }
  g_dirty = 1;
}

static void on_byte(unsigned char c) {
  static int esc;
  if (esc) {
    if (esc == 1 && (c == '[' || c == 'O')) {
      esc = 2;
      return;
    }
    esc = 0;
    if (g_tab == 0 && g_nview > 0 && (c == 'A' || c == 'B')) {
      int cur = -1;
      for (int i = 0; i < g_nview; i++)
        if ((int)g_rows[g_view[i]].p.pid == g_selected_pid)
          cur = i;
      cur += c == 'A' ? -1 : 1;
      if (cur < 0)
        cur = 0;
      if (cur >= g_nview)
        cur = g_nview - 1;
      g_selected_pid = (int)g_rows[g_view[cur]].p.pid;
      int vis = visible_rows();
      if (cur < g_scroll)
        g_scroll = cur;
      if (cur >= g_scroll + vis)
        g_scroll = cur - vis + 1;
      g_dirty = 1;
    }
    return;
  }
  if (c == 0x1B) {
    esc = 1;
    if (g_filter_len || g_search_focus) {
      g_filter[0] = 0;
      g_filter_len = 0;
      g_search_focus = 0;
      rebuild_view();
      g_dirty = 1;
    }
    return;
  }
  if (c == 0x06) { // Ctrl+F
    g_tab = 0;
    g_search_focus = 1;
    g_dirty = 1;
    return;
  }
  if (g_search_focus || (g_tab == 0 && c >= 0x20 && c < 0x7F)) {
    if (!g_search_focus && g_tab == 0)
      g_search_focus = 1;
    if (c == '\r' || c == '\n') {
      g_search_focus = 0;
    } else if (c == 0x7F || c == 0x08) {
      if (g_filter_len > 0)
        g_filter[--g_filter_len] = 0;
      rebuild_view();
    } else if (c >= 0x20 && g_filter_len < (int)sizeof(g_filter) - 1) {
      g_filter[g_filter_len++] = (char)c;
      g_filter[g_filter_len] = 0;
      rebuild_view();
    }
    g_dirty = 1;
  }
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--rendimiento")) // pruebas: abre la pestaña Rendimiento
    g_tab = 1;
  g_font = font_system_ui();
  g_bold = font_system_ui_bold();
  if (!g_font || !g_bold)
    return 1;
  g_win = sys_win_create(140, 90, WIN_W, WIN_H + TITLEBAR_H, "Monitor de rendimiento");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-monitor.bmp");

  g_theme_seen = sys_theme_get();
  P = (g_theme_seen & 1) ? &PAL_LIGHT : &PAL_DARK;

  uint64_t last = 0;
  sample_sysinfo();
  sample_procs();
  rebuild_view();
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) {
        sys_win_destroy(g_win);
        _exit(0);
      } else if (ev.type == WINSRV_EV_TTY_INPUT) {
        on_byte((unsigned char)ev.x);
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF);
        int pressed = ((ev.data >> 8) & 1) == 0;
        int motion = (int)((ev.data >> 9) & 1);
        if (btn == 64 || btn == 65) {
          g_scroll += btn == 64 ? -3 : 3;
          g_dirty = 1;
        } else if (btn == 0 && pressed && !motion) {
          on_click(ev.x, ev.y);
        }
        if (motion || btn != 0) {
          int h = hit_test(ev.x, ev.y);
          if (h != g_hover) {
            g_hover = h;
            g_dirty = 1;
          }
        }
      } else if (ev.type == WINSRV_EV_FOCUS) {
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
      sample_sysinfo();
      sample_procs();
      rebuild_view();
      g_dirty = 1;
    }
    if (g_search_focus)
      g_dirty = 1;
    if (g_dirty)
      redraw();

    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 30);
  }
  return 0;
}
