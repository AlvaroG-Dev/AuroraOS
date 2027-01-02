// user/glibc/apps/calculadora/main.c
//
// Calculadora de Aurora OS: las cuatro operaciones, %, cambio de signo y
// borrado, con el ratón o el teclado (cifras, + - * / del teclado numérico,
// '=' o Intro, Retroceso, Esc = AC). Encadena operaciones como una calculadora
// de bolsillo (2 + 3 × 4 = 20) y repite la última con '=' seguidos.
// La ventana se puede agrandar: las teclas crecen y, si hay sitio, sale al lado
// el historial (un clic recupera el resultado).
// Colores sólidos; el naranja de su icono como color propio; sigue el modo
// claro/oscuro (sys_theme_get).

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
#include <math.h>
#include <stdlib.h>

#undef puts
#undef printf
#include <stdio.h>

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "calc_fonts.h"

extern void _exit(int status) __attribute__((noreturn));

static aui_canvas_t cv; // cambia con la ventana
#define WIN_W cv.w
#define WIN_H cv.h
#define TITLEBAR_H 38 // = AURORA_TITLEBAR_HEIGHT (kernel/gfx/theme.h)
#define PAD 14
#define GAP 8
#define HIST_W 236
#define PANEL_W (WIN_W >= 560 ? WIN_W - HIST_W : WIN_W) // calculadora sin el historial
#define DISP_H (WIN_H / 4 < 84 ? 84 : WIN_H / 4 > 170 ? 170 : WIN_H / 4)
#define COLS 4
#define ROWS 5
#define ENTRY_MAX 16

typedef struct {
  uint32_t bg, disp_text, dim, num, num_text, fn, fn_text, op, op_text, pressed;
} palette_t;

static const palette_t PAL_DARK = {0xFF171C2C, 0xFFFFFFFF, 0xFFA9B1CC,
                                   0xFF293145, 0xFFFFFFFF, 0xFF3A455E,
                                   0xFFFFFFFF, 0xFFFF8526, 0xFF2A1404,
                                   0xFF495671};
static const palette_t PAL_LIGHT = {0xFFF5F7FF, 0xFF151B33, 0xFF596382,
                                    0xFFFFFFFF, 0xFF151B33, 0xFFDADFF0,
                                    0xFF151B33, 0xFFFF8526, 0xFF2A1404,
                                    0xFFC4CCE4};
static const palette_t *P = &PAL_DARK;

#define g_px cv.px
static const font_aa_t *g_font;
static int g_win = -1;
static int g_dirty = 1;
static uint32_t g_theme_seen;
static int g_hover = -1, g_hist_hover = -1;
static int g_pressed = -1; // botón pulsado con el ratón (índice) o -1

// ---- Botones ----
enum { K_DIGIT, K_DOT, K_OP, K_EQ, K_AC, K_SIGN, K_PCT, K_BACK };
typedef struct {
  const char *label;
  int kind;
  char arg; // cifra u operador
  int span; // columnas que ocupa
} calc_key_t;

static const calc_key_t k_keys[] = {
    {"AC", K_AC, 0, 1},     {"%", K_PCT, 0, 1},     {"", K_BACK, 0, 1},     {"/", K_OP, '/', 1},
    {"7", K_DIGIT, '7', 1}, {"8", K_DIGIT, '8', 1}, {"9", K_DIGIT, '9', 1}, {"x", K_OP, '*', 1},
    {"4", K_DIGIT, '4', 1}, {"5", K_DIGIT, '5', 1}, {"6", K_DIGIT, '6', 1}, {"-", K_OP, '-', 1},
    {"1", K_DIGIT, '1', 1}, {"2", K_DIGIT, '2', 1}, {"3", K_DIGIT, '3', 1}, {"+", K_OP, '+', 1},
    {"~", K_SIGN, 0, 1},    {"0", K_DIGIT, '0', 1}, {",", K_DOT, 0, 1},     {"=", K_EQ, 0, 1},
};
#define NKEYS ((int)(sizeof(k_keys) / sizeof(k_keys[0])))

static void key_rect(int i, int *x, int *y, int *w, int *h) {
  // Se reparte por bordes: así no se pierden píxeles con tamaños no exactos.
  int col = i % COLS, row = i / COLS;
  int aw = PANEL_W - 2 * PAD + GAP, ah = WIN_H - DISP_H - PAD + GAP - 4;
  *x = PAD + col * aw / COLS;
  *w = PAD + (col + 1) * aw / COLS - GAP - *x;
  *y = DISP_H + 4 + row * ah / ROWS;
  *h = DISP_H + 4 + (row + 1) * ah / ROWS - GAP - *y;
}

// ---- Estado de la calculadora ----
static char g_entry[ENTRY_MAX + 2] = "0"; // lo que se teclea
static int g_typing = 0;      // 1: g_entry es un número a medio escribir
static double g_acc = 0;      // resultado acumulado
static char g_op = 0;         // operación pendiente
static double g_last_rhs = 0; // para repetir '='
static char g_last_op = 0;
static int g_error = 0;
static char g_expr[80] = ""; // línea pequeña: "12 + "

// Historial: lo último, primero.
#define HIST_MAX 40
static struct { char expr[80]; char val[ENTRY_MAX + 4]; } g_hist[HIST_MAX];
static int g_nhist;

// "-1234567.5" -> "-1.234.567,5" (los signos los pone la fuente).
static void group(char *out, size_t cap, const char *in) {
  size_t o = 0;
  if (*in == '-' && cap > 1)
    out[o++] = *in++;
  int n = 0;
  while (in[n] >= '0' && in[n] <= '9')
    n++;
  for (int i = 0; i < n && o + 2 < cap; i++) {
    out[o++] = in[i];
    if ((n - i - 1) % 3 == 0 && i < n - 1)
      out[o++] = '.';
  }
  for (in += n; *in && o + 1 < cap; in++)
    out[o++] = *in == '.' ? ',' : *in;
  out[o] = 0;
}

static double entry_value(void) { return strtod(g_entry, NULL); }

static void fmt_num(char *out, size_t cap, double v) {
  if (!isfinite(v)) {
    snprintf(out, cap, "Error");
    return;
  }
  if (v == 0)
    v = 0; // sin -0
  snprintf(out, cap, "%.12g", v);
  if (strlen(out) > ENTRY_MAX)
    snprintf(out, cap, "%.8g", v);
}

static void set_entry_value(double v) {
  fmt_num(g_entry, sizeof(g_entry), v);
  if (!isfinite(v))
    g_error = 1;
  g_typing = 0;
}

static double apply(double a, char op, double b) {
  switch (op) {
  case '+':
    return a + b;
  case '-':
    return a - b;
  case '*':
    return a * b;
  case '/':
    return b == 0 ? NAN : a / b;
  }
  return b;
}

static const char *op_glyph(char op) {
  return op == '*' ? "x" : op == '/' ? "/" : op == '+' ? "+" : "-";
}

static void clear_all(void) {
  snprintf(g_entry, sizeof(g_entry), "0");
  g_typing = 0;
  g_acc = 0;
  g_op = 0;
  g_last_op = 0;
  g_error = 0;
  g_expr[0] = 0;
}

static void backspace(void);
static void press(int kind, char arg) {
  if (kind == K_BACK) {
    backspace();
    return;
  }
  if (g_error && kind != K_AC) {
    if (kind != K_DIGIT && kind != K_DOT)
      return;
    clear_all();
  }
  switch (kind) {
  case K_DIGIT: {
    if (!g_typing) {
      g_entry[0] = 0;
      g_typing = 1;
    }
    size_t n = strlen(g_entry);
    size_t digits = 0;
    for (size_t i = 0; i < n; i++)
      digits += g_entry[i] >= '0' && g_entry[i] <= '9';
    if (digits >= 15)
      break;
    if (!strcmp(g_entry, "0"))
      n = 0;
    else if (!strcmp(g_entry, "-0"))
      n = 1;
    g_entry[n] = arg;
    g_entry[n + 1] = 0;
    break;
  }
  case K_DOT:
    if (!g_typing) {
      snprintf(g_entry, sizeof(g_entry), "0");
      g_typing = 1;
    }
    if (!strchr(g_entry, '.') && strlen(g_entry) < ENTRY_MAX)
      strcat(g_entry, ".");
    break;
  case K_OP:
    if (g_op && g_typing) {
      g_acc = apply(g_acc, g_op, entry_value());
      set_entry_value(g_acc);
    } else if (!g_op || g_typing || g_expr[0] == 0) {
      g_acc = entry_value();
    }
    if (g_error)
      break;
    g_op = arg;
    g_typing = 0;
    g_last_op = 0;
    {
      char a[32], t[32];
      fmt_num(t, sizeof(t), g_acc);
      group(a, sizeof(a), t);
      snprintf(g_expr, sizeof(g_expr), "%s %s", a, op_glyph(arg));
    }
    break;
  case K_EQ: {
    double rhs;
    char op;
    if (g_op) {
      rhs = entry_value();
      op = g_op;
    } else if (g_last_op) {
      rhs = g_last_rhs; // '=' repetido: misma operación otra vez
      op = g_last_op;
      g_acc = entry_value();
    } else {
      break;
    }
    char a[32], b[32], t[32];
    fmt_num(t, sizeof(t), g_acc);
    group(a, sizeof(a), t);
    fmt_num(t, sizeof(t), rhs);
    group(b, sizeof(b), t);
    snprintf(g_expr, sizeof(g_expr), "%s %s %s =", a, op_glyph(op), b);
    g_acc = apply(g_acc, op, rhs);
    set_entry_value(g_acc);
    g_last_rhs = rhs;
    g_last_op = op;
    g_op = 0;
    if (!g_error) {
      memmove(&g_hist[1], &g_hist[0], sizeof(g_hist[0]) * (HIST_MAX - 1));
      snprintf(g_hist[0].expr, sizeof(g_hist[0].expr), "%s", g_expr);
      snprintf(g_hist[0].val, sizeof(g_hist[0].val), "%s", g_entry);
      if (g_nhist < HIST_MAX)
        g_nhist++;
    }
    break;
  }
  case K_AC:
    clear_all();
    break;
  case K_SIGN:
    if (g_op && !g_typing) { // "5 +" y luego +/-: empieza el segundo número
      snprintf(g_entry, sizeof(g_entry), "-0");
      g_typing = 1;
      break;
    }
    if (g_entry[0] == '-')
      memmove(g_entry, g_entry + 1, strlen(g_entry));
    else if (strcmp(g_entry, "0") && strlen(g_entry) < ENTRY_MAX) {
      memmove(g_entry + 1, g_entry, strlen(g_entry) + 1);
      g_entry[0] = '-';
    }
    if (!g_typing) // sobre un resultado: el resultado cambia de signo
      g_acc = entry_value();
    break;
  case K_PCT: {
    double v = entry_value();
    // Como las de bolsillo: "200 + 10 %" es 10 % de 200; solo, v / 100.
    if (g_op == '+' || g_op == '-')
      v = g_acc * v / 100.0;
    else
      v = v / 100.0;
    set_entry_value(v);
    g_typing = 1; // se puede seguir operando con él
    break;
  }
  }
  g_dirty = 1;
}

static void backspace(void) {
  if (g_error) {
    clear_all();
  } else if (g_typing) {
    size_t n = strlen(g_entry);
    if (n > 1 && !(n == 2 && g_entry[0] == '-'))
      g_entry[n - 1] = 0;
    else
      snprintf(g_entry, sizeof(g_entry), "0");
  }
  g_dirty = 1;
}

// ---- Dibujo ----
static void fill(int x, int y, int w, int h, uint32_t c) { aui_fill(&cv, x, y, w, h, c); }
static void fill_round(int x, int y, int w, int h, int r, uint32_t c) {
  aui_fill_round(&cv, x, y, w, h, r, c);
}
static void blend(int x, int y, uint32_t col, uint32_t a) { aui_blend(&cv, x, y, col, a); }

// Texto con fuentes ya rasterizadas a su tamaño (calc_fonts.h, Inter): sin
// escalar, las cifras salen nítidas.
static int text_w(const font_aa_t *f, const char *s) {
  int w = 0;
  for (; *s; s++)
    if ((unsigned char)*s < 128)
      w += f->glyphs[(unsigned char)*s].advance;
  return w;
}

// Altura y posición de las cifras (de '0'): para centrar en vertical.
static int digit_top(const font_aa_t *f) { return f->height - f->glyphs['0'].bearing_y; }
static int digit_h(const font_aa_t *f) { return f->glyphs['0'].height; }

// y es la parte de arriba de la celda de la fuente.
static void text_draw(const font_aa_t *f, int x, int y, const char *s, uint32_t col) {
  for (; *s; s++) {
    unsigned char ch = (unsigned char)*s;
    if (ch >= 128)
      continue;
    const glyph_aa_t *g = &f->glyphs[ch];
    if (g->bitmap && g->width && g->height) {
      int x0 = x + g->bearing_x, y0 = y + f->height - g->bearing_y;
      for (int j = 0; j < g->height; j++)
        for (int i = 0; i < g->width; i++)
          blend(x0 + i, y0 + j, col, g->bitmap[j * g->width + i]);
    }
    x += g->advance;
  }
}

static void draw_display(void) {
  // Expresión (pequeña) y número (grande), alineados a la derecha.
  int right = PANEL_W - PAD - 6, avail = PANEL_W - 2 * PAD - 12;
  if (g_expr[0]) {
    const char *e = g_expr; // si no cabe se ve el final, que es lo último tecleado
    while (*e && text_w(&calc_expr, e) > avail)
      e++;
    text_draw(&calc_expr, right - text_w(&calc_expr, e), PAD, e, P->dim);
  }
  char shown[48];
  group(shown, sizeof(shown), g_entry);
  if (g_error)
    snprintf(shown, sizeof(shown), "Error");
  // El tamaño más grande que quepa.
  static const font_aa_t *const k_disp[] = {&calc_disp64, &calc_disp54, &calc_disp44,
                                            &calc_disp36, &calc_disp30, &calc_disp24};
  const font_aa_t *f = k_disp[5];
  for (int i = 0; i < 6; i++)
    if (text_w(k_disp[i], shown) <= avail && digit_h(k_disp[i]) < DISP_H - 58) {
      f = k_disp[i];
      break;
    }
  // Base de las cifras a 14 px del borde de abajo del visor.
  int y = DISP_H - 14 - digit_h(f) - digit_top(f);
  text_draw(f, right - text_w(f, shown), y, shown, P->disp_text);
}

#define HIST_ROW 54
#define HIST_TOP 50
static int hist_rows(void) { return (WIN_H - HIST_TOP - 8) / HIST_ROW; }
static void draw_history(void) {
  if (PANEL_W == WIN_W)
    return;
  int x = PANEL_W;
  fill(x, 0, 1, WIN_H, aui_mix(P->bg, P->fn, 160));
  aui_text_box(&cv, x + 20, 12, HIST_W - 40, 28, "Historial", P->disp_text, font_system_ui_bold(), 0);
  if (!g_nhist) {
    aui_text_box(&cv, x + 20, HIST_TOP, HIST_W - 40, 24, "Aún no hay operaciones", P->dim, g_font, 0);
    return;
  }
  for (int i = 0; i < g_nhist && i < hist_rows(); i++) {
    int y = HIST_TOP + i * HIST_ROW;
    char v[48];
    if (g_hist_hover == i)
      fill_round(x + 8, y, HIST_W - 16, HIST_ROW - 2, 10, P->num);
    const char *e = g_hist[i].expr;
    while (*e && text_w(&calc_expr, e) > HIST_W - 40)
      e++;
    text_draw(&calc_expr, x + HIST_W - 20 - text_w(&calc_expr, e), y + 5, e, P->dim);
    group(v, sizeof(v), g_hist[i].val);
    const font_aa_t *f = text_w(&calc_key, v) <= HIST_W - 40 ? &calc_key : &calc_expr;
    text_draw(f, x + HIST_W - 20 - text_w(f, v), y + 22 + (24 - f->height) / 2, v, P->disp_text);
  }
}

static void draw_keys(void) {
  for (int i = 0; i < NKEYS; i++) {
    int x, y, w, h;
    key_rect(i, &x, &y, &w, &h);
    const calc_key_t *k = &k_keys[i];
    uint32_t bg, fg;
    if (k->kind == K_OP || k->kind == K_EQ) {
      bg = P->op;
      fg = P->op_text;
      if (k->kind == K_OP && g_op == k->arg && !g_typing) {
        bg = P->op_text; // operación pendiente: invertida
        fg = P->op;
      }
    } else if (k->kind == K_AC || k->kind == K_BACK || k->kind == K_PCT) {
      bg = P->fn;
      fg = P->fn_text;
    } else {
      bg = P->num;
      fg = P->num_text;
    }
    if (i == g_pressed)
      bg = k->kind == K_OP || k->kind == K_EQ ? aui_mix(P->op, 0xFF000000, 50) : P->pressed;
    else if (i == g_hover)
      bg = aui_mix(bg, P->disp_text, 22);
    int m = w < h ? w : h;
    fill_round(x, y, w, h, m / 2 < 18 ? m / 2 : 18, bg);
    if (k->kind == K_BACK) {
      // Tecla de borrar: flecha con aspa.
      float cx = (float)x + (float)w / 2, cy = (float)y + (float)h / 2, t = 1.9f;
      aui_line(&cv, cx - 13, cy, cx - 5, cy - 8, t, fg);
      aui_line(&cv, cx - 13, cy, cx - 5, cy + 8, t, fg);
      aui_line(&cv, cx - 5, cy - 8, cx + 12, cy - 8, t, fg);
      aui_line(&cv, cx - 5, cy + 8, cx + 12, cy + 8, t, fg);
      aui_line(&cv, cx + 12, cy - 8, cx + 12, cy + 8, t, fg);
      aui_line(&cv, cx, cy - 3.5f, cx + 7, cy + 3.5f, t, fg);
      aui_line(&cv, cx + 7, cy - 3.5f, cx, cy + 3.5f, t, fg);
      continue;
    }
    const char *lab = k->kind == K_AC && (g_typing && strcmp(g_entry, "0")) ? "C" : k->label;
    const font_aa_t *f = h > 70 && w > 70 ? &calc_key30 : &calc_key;
    int top = digit_top(f), hh = digit_h(f);
    if (k->kind == K_OP || k->kind == K_EQ || k->kind == K_SIGN) { // por su tinta
      const glyph_aa_t *g = &f->glyphs[(unsigned char)lab[0]];
      top = f->height - g->bearing_y;
      hh = g->height;
    }
    text_draw(f, x + (w - text_w(f, lab)) / 2, y + (h - hh) / 2 - top, lab, fg);
  }
}

static void redraw(void) {
  fill(0, 0, WIN_W, WIN_H, P->bg);
  draw_display();
  draw_keys();
  draw_history();
  sys_win_blit(g_win, 0, 0, WIN_W, WIN_H, 0, 0, WIN_W, g_px);
  g_dirty = 0;
}

static int key_at(int x, int y) {
  for (int i = 0; i < NKEYS; i++) {
    int kx, ky, kw, kh;
    key_rect(i, &kx, &ky, &kw, &kh);
    if (x >= kx && x < kx + kw && y >= ky && y < ky + kh)
      return i;
  }
  return -1;
}

// Portapapeles: copia el número de la pantalla; pegar acepta "1.234,5" o
// "1234.5" (con espacios), y lo demás se ignora.
static void copy_value(void) {
  if (!g_error)
    sys_clip_set(g_entry, (int)strlen(g_entry));
}

static void paste_value(void) {
  char buf[64];
  int n = sys_clip_get(buf, sizeof(buf) - 1);
  if (n <= 0)
    return;
  if (n > (int)sizeof(buf) - 1)
    n = sizeof(buf) - 1;
  buf[n] = 0;
  char num[ENTRY_MAX + 2];
  int k = 0, seen_digit = 0;
  int has_comma = strchr(buf, ',') != NULL;
  for (int i = 0; buf[i] && k < ENTRY_MAX; i++) {
    char c = buf[i];
    if (c >= '0' && c <= '9') {
      num[k++] = c;
      seen_digit = 1;
    } else if (c == '-' && k == 0) {
      num[k++] = c;
    } else if ((c == ',' && has_comma) || (c == '.' && !has_comma)) {
      int dot = 0;
      for (int j = 0; j < k; j++)
        dot |= num[j] == '.';
      if (!dot)
        num[k++] = '.';
    } else if (c == '.' || c == ' ' || c == '\n' || c == '\r') {
      continue; // separador de miles o espacio
    } else {
      return; // no es un número
    }
  }
  if (!seen_digit)
    return;
  num[k] = 0;
  if (g_error)
    clear_all();
  snprintf(g_entry, sizeof(g_entry), "%s", num);
  g_typing = 1;
  g_dirty = 1;
}

static void menu_cmd(int cmd) {
  if (cmd == MENU_CMD_COPY)
    copy_value();
  else if (cmd == MENU_CMD_PASTE)
    paste_value();
}

// Teclado. Las teclas normales llegan ya traducidas (con su Mayús y su
// distribución); el teclado numérico solo como scancode. Las flechas repiten
// los códigos del numérico y además mandan ESC [ x: ver el bucle de eventos.
static void on_char(int c) {
  if (c >= '0' && c <= '9')
    press(K_DIGIT, (char)c);
  else if (c == '+' || c == '-' || c == '*' || c == '/')
    press(K_OP, (char)c);
  else if (c == 'x' || c == 'X')
    press(K_OP, '*');
  else if (c == ',' || c == '.')
    press(K_DOT, 0);
  else if (c == '=' || c == '\r' || c == '\n')
    press(K_EQ, 0);
  else if (c == '%')
    press(K_PCT, 0);
  else if (c == 0x7F || c == 0x08)
    backspace();
  else if (c == 'c' || c == 'C')
    press(K_AC, 0);
  else if (c == 0x03) // Ctrl+C
    copy_value();
  else if (c == 0x16) // Ctrl+V
    paste_value();
}

// Carácter de una tecla del numérico, o 0.
static int keypad_char(int sc) {
  static const char k[] = {'7', '8', '9', 0, '4', '5', '6', 0, '1', '2', '3', '0', ','};
  if (sc >= 0x47 && sc <= 0x53)
    return sc == 0x4A ? '-' : sc == 0x4E ? '+' : k[sc - 0x47];
  return 0;
}

static int hist_at(int x, int y) {
  int i = (y - HIST_TOP) / HIST_ROW;
  return PANEL_W < WIN_W && x > PANEL_W && y >= HIST_TOP && i < g_nhist && i < hist_rows() ? i : -1;
}

int main(void) {
  g_font = font_system_ui();
  if (!g_font)
    return 1;
  if (!aui_canvas_resize(&cv, 340, 500))
    return 1;
  g_win = sys_win_create(220, 120, WIN_W, WIN_H + TITLEBAR_H, "Calculadora");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-calculadora.bmp");
  sys_win_set_menu(g_win, MENU_CAP(MENU_CMD_COPY) | MENU_CAP(MENU_CMD_PASTE));
  g_theme_seen = sys_theme_get();
  P = (g_theme_seen & 1) ? &PAL_LIGHT : &PAL_DARK;

  int esc = 0, pad = 0, pad_ms = 0;
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) {
        sys_win_destroy(g_win);
        _exit(0);
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF);
        int released = (ev.data >> 8) & 1;
        int motion = (int)((ev.data >> 9) & 1);
        int k = key_at(ev.x, ev.y), hi = hist_at(ev.x, ev.y);
        if (motion && (k != g_hover || hi != g_hist_hover)) {
          g_hover = k;
          g_hist_hover = hi;
          g_dirty = 1;
        }
        if (btn != 0 || motion)
          continue;
        if (!released && hi >= 0) {
          set_entry_value(strtod(g_hist[hi].val, NULL));
          g_typing = g_op != 0; // con una operación a medias, es su segundo número
          g_dirty = 1;
          continue;
        }
        if (!released) {
          g_pressed = k;
          g_dirty = 1;
        } else {
          if (k >= 0 && k == g_pressed)
            press(k_keys[k].kind, k_keys[k].arg);
          g_pressed = -1;
          g_dirty = 1;
        }
      } else if (ev.type == WINSRV_EV_KEY) {
        if ((pad = keypad_char(ev.x)) != 0)
          pad_ms = 2;
      } else if (ev.type == WINSRV_EV_TTY_INPUT) {
        if (ev.x == 0x1B) {
          esc = 1;
          pad = 0; // era una flecha, no el teclado numérico
        } else if (esc == 1 && (ev.x == '[' || ev.x == 'O')) {
          esc = 2;
        } else if (esc == 2) {
          if (ev.x == '~' || ev.x >= 'A')
            esc = 0;
        } else {
          esc = 0;
          on_char(ev.x);
        }
      } else if (ev.type == WINSRV_EV_RESIZE) {
        if (aui_canvas_resize(&cv, ev.x, ev.y))
          redraw();
      } else if (ev.type == WINSRV_EV_MENU) {
        menu_cmd(ev.x);
      } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
        g_pressed = -1;
        g_dirty = 1;
      }
    }
    if (esc == 1) { // Esc suelto
      esc = 0;
      press(K_AC, 0);
    }
    if (pad && --pad_ms <= 0) { // sin ESC detrás: era del teclado numérico
      on_char(pad);
      pad = 0;
    }
    uint32_t th = sys_theme_get();
    if (th != g_theme_seen) {
      g_theme_seen = th;
      P = (th & 1) ? &PAL_LIGHT : &PAL_DARK;
      g_dirty = 1;
    }
    if (g_dirty)
      redraw();
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 30);
  }
  return 0;
}
