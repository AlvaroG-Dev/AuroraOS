// user/glibc/apps/terminal/terminal.c
#include "terminal.h"
#include "../../../lib/malloc.h"
#include "../../../lib/string.h"

// History de scrollback.
#define TERM_HISTORY_LINES_ (TERM_HISTORY_LINES)

// ============================================================================
// Colores por defecto
// ============================================================================
// Paleta de Aurora, en dos variantes (oscuro/claro). La activa se copia a
// PALETTE y a g_def_fg/g_def_bg; terminal_set_theme() reasigna los colores ya
// dibujados de una a otra por valor.
static const uint32_t PALETTE_DARK[16] = {
    0x1E2542, 0xFF6B6B, 0x3EE89B, 0xFFC93D, 0x5AB0FF, 0xC792EA,
    0x5EEAD4, 0xCBD3EA, 0x56618A, 0xFF8E8E, 0x6BF083, 0xFFD97A,
    0x8CC6FF, 0xDDB6F5, 0x8FF3E3, 0xFFFFFF,
};
static const uint32_t PALETTE_LIGHT[16] = {
    0x232B4A, 0xD93636, 0x16A15F, 0xB7791F, 0x2563C9, 0x9C4BC4,
    0x0F8F8A, 0x667196, 0x7A86AB, 0xE05757, 0x1FB872, 0xD08A2A,
    0x3F7FE0, 0xB466D8, 0x22A8A2, 0x2A3357,
};
#define DEF_FG_DARK 0xEAEFFF
#define DEF_BG_DARK 0x10152A
#define DEF_FG_LIGHT 0x1A2140
#define DEF_BG_LIGHT 0xF7F9FF

static uint32_t PALETTE[16] = {
    0x1E2542, 0xFF6B6B, 0x3EE89B, 0xFFC93D, 0x5AB0FF, 0xC792EA,
    0x5EEAD4, 0xCBD3EA, 0x56618A, 0xFF8E8E, 0x6BF083, 0xFFD97A,
    0x8CC6FF, 0xDDB6F5, 0x8FF3E3, 0xFFFFFF,
};
static uint32_t g_def_fg = DEF_FG_DARK;
static uint32_t g_def_bg = DEF_BG_DARK;
static int g_theme_light = 0;
static int g_hist_cols = 0; // ancho (en celdas) de cada línea del history

#define DEF_FG g_def_fg
#define DEF_BG g_def_bg

// [FIX #10a] Toggle del gradiente de fondo.
//
// A 1: degradado vertical sutil de base03 a un tono más oscuro.
// A 0: fondo sólido base03.
//
// Por defecto a 0 porque el gradiente con matemática entera en 8-bit
// produce banding visible (pasos de 1-2 unidades de G cada ~17 filas
// en una ventana de 560 px). Se nota más que el degradado aporta.
//
// Para arreglarlo bien si se quiere reactivar: dithering con matriz
// Bayer 4x4 (añadir ±1 LSB de ruido por píxel) o reducir el rango
// del gradiente a ~10 unidades. Ninguna de las dos merece el coste
// para una diferencia tan sutil.
#define TERM_GRADIENT 0

#if TERM_GRADIENT
#define DEF_BG_TOP_OPAQUE 0xFF002B36u
#define DEF_BG_BOTTOM_OPAQUE 0xFF000A0Eu
#endif

// ============================================================================
// DEC special graphics: mapea 0x60..0x7E a símbolos. Solo los más usados.
// ============================================================================
static uint32_t dec_special(uint32_t c) {
  switch (c) {
  case 0x60:
    return 0x25C6; // ◆
  case 0x61:
    return 0x2592; // ▒
  case 0x62:
    return 0x2409; // HT
  case 0x63:
    return 0x240C; // FF
  case 0x64:
    return 0x240D; // CR
  case 0x65:
    return 0x240A; // LF
  case 0x66:
    return 0x00B0; // °
  case 0x67:
    return 0x00B1; // ±
  case 0x68:
    return 0x2424; // NL
  case 0x69:
    return 0x240B; // VT
  case 0x6A:
    return 0x2518; // ┘
  case 0x6B:
    return 0x2510; // ┐
  case 0x6C:
    return 0x250C; // ┌
  case 0x6D:
    return 0x2514; // └
  case 0x6E:
    return 0x253C; // ┼
  case 0x6F:
    return 0x23BA; // ⎺
  case 0x70:
    return 0x23BB; // ⎻
  case 0x71:
    return 0x2500; // ─
  case 0x72:
    return 0x23BC; // ⎼
  case 0x73:
    return 0x23BD; // ⎽
  case 0x74:
    return 0x251C; // ├
  case 0x75:
    return 0x2524; // ┤
  case 0x76:
    return 0x2534; // ┴
  case 0x77:
    return 0x252C; // ┬
  case 0x78:
    return 0x2502; // │
  case 0x79:
    return 0x2264; // ≤
  case 0x7A:
    return 0x2265; // ≥
  case 0x7B:
    return 0x03C0; // π
  case 0x7C:
    return 0x2260; // ≠
  case 0x7D:
    return 0x00A3; // £
  case 0x7E:
    return 0x00B7; // ·
  default:
    return c;
  }
}

static uint32_t translate_charset(terminal_t *t, uint32_t c) {
  int cs = (t->active_charset == 0) ? t->g0_charset : t->g1_charset;
  if (cs == '0' && c >= 0x60 && c <= 0x7E)
    return dec_special(c);
  return c;
}

// ============================================================================
// Dirty tracking
// ============================================================================
static void dirty_mark(terminal_t *t, int x, int y) {
  if (x < t->dirty_min_x)
    t->dirty_min_x = x;
  if (y < t->dirty_min_y)
    t->dirty_min_y = y;
  if (x > t->dirty_max_x)
    t->dirty_max_x = x;
  if (y > t->dirty_max_y)
    t->dirty_max_y = y;
  t->any_dirty = 1;
}

void terminal_clear_dirty(terminal_t *t) {
  t->dirty_min_x = 0x7FFFFFFF;
  t->dirty_min_y = 0x7FFFFFFF;
  t->dirty_max_x = -1;
  t->dirty_max_y = -1;
  t->any_dirty = 0;
}

// ============================================================================
// Cell access
// ============================================================================
static inline cell_t *cell_at(screen_t *s, int x, int y) {
  return &s->cells[(y + s->y_top) * s->alloc_cols + x];
}

static void cell_clear(screen_t *s, int x, int y, uint32_t bg) {
  cell_t *c = cell_at(s, x, y);
  c->codepoint = ' ';
  c->wrapped = 0;
  c->fg = DEF_FG;
  c->bg = bg;
  c->attrs = 0;
}

static void screen_clear(screen_t *s, uint32_t bg) {
  for (int y = 0; y < s->rows; y++)
    for (int x = 0; x < s->cols; x++)
      cell_clear(s, x, y, bg);
}

// ============================================================================
// Scroll region helpers
// ============================================================================
static screen_t *cur_screen(terminal_t *t) {
  return t->using_alternate ? &t->alternate : &t->primary;
}

// Copia una fila al history ring. Cuando está lleno, sobreescribe la
// línea más vieja y avanza history_head.
static void history_push_line(terminal_t *t, const cell_t *src) {
  if (!t->history || t->history_size <= 0)
    return;
  int slot;
  if (t->history_count < t->history_size) {
    slot = (t->history_head + t->history_count) % t->history_size;
    t->history_count++;
  } else {
    slot = t->history_head;
    t->history_head = (t->history_head + 1) % t->history_size;
  }
  memcpy(&t->history[slot * t->primary.cols], src,
         sizeof(cell_t) * t->primary.cols);
}

// Desplaza la región [top, bottom] hacia arriba n filas.
//
// Cuando la región cubre la pantalla entera y no estamos en alternate
// screen, cada fila que sale por arriba se empuja al history. Scrolling
// dentro de una región (vim, less en modo alterno) NO contamina el
// history — eso es lo que hacen todas las terminales reales.
static void scroll_up(terminal_t *t, int n) {
  screen_t *s = cur_screen(t);
  if (n <= 0)
    return;
  int top = t->scroll_top;
  int bot = t->scroll_bottom;
  int h = bot - top + 1;
  if (n > h)
    n = h;

  int full_screen = (top == 0 && bot == s->rows - 1);
  int to_history = full_screen && !t->using_alternate;

  if (to_history) {
    for (int i = 0; i < n; i++)
      history_push_line(t, &s->cells[(s->y_top + top + i) * s->alloc_cols]);
  }

  // Mover filas (stride = alloc_cols, offset = y_top).
  for (int y = top; y <= bot - n; y++) {
    memcpy(&s->cells[(s->y_top + y) * s->alloc_cols],
           &s->cells[(s->y_top + y + n) * s->alloc_cols],
           sizeof(cell_t) * s->alloc_cols);
  }

  // Limpiar las n filas inferiores (solo columnas visibles).
  for (int y = bot - n + 1; y <= bot; y++) {
    for (int x = 0; x < s->cols; x++)
      cell_clear(s, x, y, t->cur_bg);
    // Las columnas x >= cols quedan con contenido viejo; no las
    // tocamos porque no se ven.
  }

  dirty_mark(t, 0, top);
  dirty_mark(t, s->cols - 1, bot);
}

// Desplaza la región hacia abajo n filas.
static void scroll_down(terminal_t *t, int n) {
  screen_t *s = cur_screen(t);
  if (n <= 0)
    return;
  int top = t->scroll_top;
  int bot = t->scroll_bottom;
  int h = bot - top + 1;
  if (n > h)
    n = h;

  for (int y = bot; y >= top + n; y--) {
    memcpy(&s->cells[(s->y_top + y) * s->alloc_cols],
           &s->cells[(s->y_top + y - n) * s->alloc_cols],
           sizeof(cell_t) * s->alloc_cols);
    for (int x = 0; x < s->cols; x++)
      dirty_mark(t, x, y);
  }
  for (int y = top; y < top + n; y++) {
    for (int x = 0; x < s->cols; x++) {
      cell_clear(s, x, y, t->cur_bg);
      dirty_mark(t, x, y);
    }
  }
}

// LF: baja el cursor. Si ya está en el fondo de la región, scrollea.
static void do_linefeed(terminal_t *t) {
  if (t->cy == t->scroll_bottom) {
    scroll_up(t, 1);
  } else {
    if (t->cy < cur_screen(t)->rows - 1)
      t->cy++;
  }
}

// RI: sube el cursor. Si ya está en el top de la región, scrollea hacia abajo.
static void do_reverse_index(terminal_t *t) {
  if (t->cy == t->scroll_top) {
    scroll_down(t, 1);
  } else {
    if (t->cy > 0)
      t->cy--;
  }
}

// ============================================================================
// Cursor
// ============================================================================
static void cursor_clamp(terminal_t *t) {
  screen_t *s = cur_screen(t);
  if (t->cx < 0)
    t->cx = 0;
  if (t->cx >= s->cols)
    t->cx = s->cols - 1;
  if (t->cy < 0)
    t->cy = 0;
  if (t->cy >= s->rows)
    t->cy = s->rows - 1;
}

static void cursor_set(terminal_t *t, int x, int y) {
  t->wrap_pending = 0;
  t->cx = x;
  t->cy = y;
  cursor_clamp(t);
}

// ============================================================================
// Escritura de celdas
// ============================================================================
static void put_cell(terminal_t *t, uint32_t cp) {
  screen_t *s = cur_screen(t);

  if (t->wrap_pending) {
    t->wrap_pending = 0;
    cell_at(s, s->cols - 1, t->cy)->wrapped = 1; // la línea sigue abajo
    dirty_mark(t, t->cx, t->cy);
    t->cx = 0;
    if (t->cy == t->scroll_bottom)
      scroll_up(t, 1);
    else if (t->cy < s->rows - 1)
      t->cy++;
  }

  if (t->mode_insert) {
    for (int x = s->cols - 1; x > t->cx; x--) {
      s->cells[(s->y_top + t->cy) * s->alloc_cols + x] =
          s->cells[(s->y_top + t->cy) * s->alloc_cols + x - 1];
      dirty_mark(t, x, t->cy);
    }
  }

  cell_t *c = cell_at(s, t->cx, t->cy);
  c->codepoint = cp;
  c->fg = t->cur_fg;
  c->bg = t->cur_bg;
  c->attrs = t->cur_attrs;
  c->wrapped = 0;
  dirty_mark(t, t->cx, t->cy);
  t->last_cp = cp;

  // Como xterm (terminfo `xenl`): tras escribir en la última columna el cursor
  // se queda en ella y el salto ocurre al llegar el carácter siguiente. Saltar ya
  // desplazaba la pantalla al escribir en la esquina inferior derecha.
  if (t->cx + 1 >= s->cols)
    t->wrap_pending = t->mode_autowrap;
  else
    t->cx++;
}

// ============================================================================
// Reset del terminal
// ============================================================================
static void reset_modes(terminal_t *t) {
  t->cur_fg = DEF_FG;
  t->cur_bg = DEF_BG;
  t->cur_attrs = 0;

  t->mode_autowrap = 1;
  t->mode_origin = 0;
  t->mode_insert = 0;
  t->mode_lnm = 0;
  t->mode_appcursor = 0;
  t->mode_appkeypad = 0;
  t->mode_bracketed_paste = 0;
  t->mode_mouse = 0;
  t->mode_mouse_sgr = 0;
  t->mode_focus_events = 0;

  t->scroll_top = 0;
  t->scroll_bottom = cur_screen(t)->rows - 1;

  t->cursor_visible = 1;

  // [FIX #5] Cursor de barra por defecto.
  t->cursor_shape = CUR_BAR;
  t->cursor_blink_on = 1;

  t->g0_charset = 'B';
  t->g1_charset = 'B';
  t->active_charset = 0;
  t->single_shift = 0;

  for (int i = 0; i < TERM_MAX_COLS; i++)
    t->tabs[i] = (i % 8 == 0) ? 1 : 0;
}

static void full_reset(terminal_t *t) {
  t->primary.y_top = 0;
  t->alternate.y_top = 0;
  screen_clear(&t->primary, DEF_BG);
  screen_clear(&t->alternate, DEF_BG);
  t->using_alternate = 0;
  reset_modes(t);
  cursor_set(t, 0, 0);
  terminal_clear_dirty(t);
  dirty_mark(t, 0, 0);
  dirty_mark(t, t->primary.cols - 1, t->primary.rows - 1);
}

int terminal_init(terminal_t *t, int cols, int rows) {
  if (!t || cols <= 0 || rows <= 0)
    return -1;
  memset(t, 0, sizeof(*t));

  t->primary.cols = cols;
  t->primary.rows = rows;
  t->primary.alloc_cols = cols;
  t->primary.alloc_rows = rows;
  t->primary.y_top = 0;
  t->primary.cells = malloc(sizeof(cell_t) * cols * rows);
  if (!t->primary.cells)
    return -1;

  t->alternate.cols = cols;
  t->alternate.rows = rows;
  t->alternate.alloc_cols = cols;
  t->alternate.alloc_rows = rows;
  t->alternate.y_top = 0;
  t->alternate.cells = malloc(sizeof(cell_t) * cols * rows);
  if (!t->alternate.cells) {
    free(t->primary.cells);
    return -1;
  }

  t->history_size = TERM_HISTORY_LINES;
  g_hist_cols = cols;
  t->history = malloc(sizeof(cell_t) * t->history_size * cols);
  if (!t->history) {
    free(t->primary.cells);
    free(t->alternate.cells);
    return -1;
  }
  t->history_head = 0;
  t->history_count = 0;
  t->scroll_offset = 0;

  t->parser_state = PS_GROUND;
  t->cursor_alpha = 255;
  full_reset(t);
  return 0;
}

void terminal_shutdown(terminal_t *t) {
  if (!t)
    return;
  free(t->primary.cells);
  free(t->alternate.cells);
  free(t->history);
  t->primary.cells = t->alternate.cells = NULL;
  t->history = NULL;
}

// ============================================================================
// Cambio de tamaño: el texto se vuelve a repartir al ancho nuevo
// ============================================================================
// El historial y la pantalla se recorren como una sola lista de filas. Las que
// siguen en la de abajo (wrapped) forman una línea, que se vuelve a cortar al
// ancho nuevo. Encoger y volver a agrandar deja todo como estaba.
static int cell_blank(const cell_t *c) {
  return (c->codepoint == ' ' || c->codepoint == 0) && c->bg == DEF_BG && !c->attrs;
}

static void cells_blank(cell_t *c, size_t n) {
  for (size_t i = 0; i < n; i++) {
    memset(&c[i], 0, sizeof(c[i]));
    c[i].codepoint = ' ';
    c[i].fg = DEF_FG;
    c[i].bg = DEF_BG;
  }
}

typedef struct {
  const terminal_t *t;
  int cols, total;   // ancho viejo y filas (historial + pantalla usada)
  int ccol, crow;    // cursor, en la lista de filas
  int top;           // primera fila de la pantalla, en la lista
} reflow_src_t;

static const cell_t *reflow_row(const reflow_src_t *r, int i) {
  const terminal_t *t = r->t;
  if (i < t->history_count)
    return &t->history[(size_t)((t->history_head + i) % t->history_size) * r->cols];
  const screen_t *p = &t->primary;
  return &p->cells[(size_t)(i - t->history_count + p->y_top) * p->alloc_cols];
}

// Reparte las líneas en filas de `nc` columnas. Con `out` las copia, salvo las
// `skip` primeras; sin él solo cuenta. Devuelve cuántas filas salen y dónde
// quedan el cursor y el principio de la pantalla.
static int reflow_run(const reflow_src_t *r, int nc, cell_t *out, int skip, int *cx,
                      int *cy, int *top) {
  int n = 0;
  for (int i = 0; i < r->total;) {
    int first = i, len = 0;
    while (i < r->total) { // filas de esta línea
      const cell_t *row = reflow_row(r, i++);
      if (row[r->cols - 1].wrapped && i < r->total) {
        len += r->cols;
        continue;
      }
      int w = r->cols;
      while (w > 0 && cell_blank(&row[w - 1]))
        w--;
      len += w;
      break;
    }
    int rows = len > 0 ? (len + nc - 1) / nc : 1;
    if (r->top >= first && r->top < i)
      *top = n + (r->top - first) * r->cols / nc;
    if (r->crow >= first && r->crow < i) {
      int off = (r->crow - first) * r->cols + r->ccol;
      *cx = off % nc;
      *cy = n + off / nc;
      if (off / nc >= rows)
        rows = off / nc + 1;
    }
    if (out)
      for (int k = 0; k < rows; k++) {
        if (n + k < skip)
          continue;
        cell_t *d = &out[(size_t)(n + k - skip) * nc];
        for (int x = 0; x < nc && k * nc + x < len; x++) {
          int o = k * nc + x;
          d[x] = reflow_row(r, first + o / r->cols)[o % r->cols];
          d[x].wrapped = 0;
        }
        if (k + 1 < rows && (k + 1) * nc < len)
          d[nc - 1].wrapped = 1;
      }
    n += rows;
  }
  return n;
}

void terminal_resize(terminal_t *t, int new_cols, int new_rows) {
  if (!t || new_cols <= 0 || new_rows <= 0)
    return;
  if (new_cols > TERM_MAX_COLS)
    new_cols = TERM_MAX_COLS;
  if (new_cols == t->primary.cols && new_rows == t->primary.rows)
    return;

  screen_t *p = &t->primary;
  const int alt = t->using_alternate;
  // Con un programa a pantalla completa, el cursor de la shell es el guardado.
  int cx = alt ? t->s_cx : t->cx, cy = alt ? t->s_cy : t->cy;
  cx = cx < 0 ? 0 : cx >= p->cols ? p->cols - 1 : cx;
  cy = cy < 0 ? 0 : cy >= p->rows ? p->rows - 1 : cy;
  int used = cy + 1;
  for (int y = p->rows - 1; y >= used; y--)
    for (int x = 0; x < p->cols; x++)
      if (!cell_blank(cell_at(p, x, y))) {
        used = y + 1;
        break;
      }

  reflow_src_t r = {t, p->cols, t->history_count + used, cx, t->history_count + cy,
                    t->history_count};
  int ncx = 0, ncy = 0, top = 0;
  int n = reflow_run(&r, new_cols, NULL, 0, &ncx, &ncy, &top);
  // La pantalla empieza donde estaba; si no cabe, lo de arriba pasa al historial,
  // y si estaba llena y ahora sobra sitio, baja de él.
  int s0 = top;
  if (used == p->rows || n - s0 > new_rows)
    s0 = n - new_rows;
  if (s0 > ncy)
    s0 = ncy;
  if (s0 < 0)
    s0 = 0;
  int hist = s0 < t->history_size ? s0 : t->history_size, skip = s0 - hist;

  cell_t *flat = malloc(sizeof(cell_t) * (size_t)(n - skip) * new_cols);
  cell_t *nh = malloc(sizeof(cell_t) * (size_t)t->history_size * new_cols);
  cell_t *np = malloc(sizeof(cell_t) * (size_t)new_rows * new_cols);
  cell_t *na = malloc(sizeof(cell_t) * (size_t)new_rows * new_cols);
  if (!flat || !nh || !np || !na) { // sin memoria: se queda como estaba
    free(flat);
    free(nh);
    free(np);
    free(na);
    return;
  }
  cells_blank(flat, (size_t)(n - skip) * new_cols);
  reflow_run(&r, new_cols, flat, skip, &ncx, &ncy, &top);
  memcpy(nh, flat, sizeof(cell_t) * (size_t)hist * new_cols);
  cells_blank(np, (size_t)new_rows * new_cols);
  int vis = n - s0 < new_rows ? n - s0 : new_rows;
  memcpy(np, flat + (size_t)hist * new_cols, sizeof(cell_t) * (size_t)vis * new_cols);
  free(flat);

  // La alterna no se reparte: el programa la redibuja entera al enterarse.
  cells_blank(na, (size_t)new_rows * new_cols);
  for (int y = 0; y < new_rows && y < t->alternate.rows; y++)
    for (int x = 0; x < new_cols && x < t->alternate.cols; x++)
      na[y * new_cols + x] = *cell_at(&t->alternate, x, y);

  free(p->cells);
  free(t->alternate.cells);
  free(t->history);
  p->cells = np;
  t->alternate.cells = na;
  t->history = nh;
  screen_t *both[2] = {p, &t->alternate};
  for (int k = 0; k < 2; k++) {
    both[k]->cols = both[k]->alloc_cols = new_cols;
    both[k]->rows = both[k]->alloc_rows = new_rows;
    both[k]->y_top = 0;
  }
  t->history_head = 0;
  t->history_count = hist;
  g_hist_cols = new_cols;

  if (alt) {
    t->s_cx = ncx;
    t->s_cy = ncy - s0;
  } else {
    t->cx = ncx;
    t->cy = ncy - s0;
  }
  t->wrap_pending = 0;
  t->scroll_top = 0;
  t->scroll_bottom = new_rows - 1;
  cursor_clamp(t);
  t->scroll_offset = 0;
  t->sel_on = 0;
  dirty_mark(t, 0, 0);
  dirty_mark(t, new_cols - 1, new_rows - 1);
}

// ============================================================================
// Cursor save/restore
// ============================================================================
static void decsc(terminal_t *t) {
  t->s_cx = t->cx;
  t->s_cy = t->cy;
  t->s_fg = t->cur_fg;
  t->s_bg = t->cur_bg;
  t->s_attrs = t->cur_attrs;
  t->s_origin = t->mode_origin;
  t->s_autowrap = t->mode_autowrap;
}

static void decrc(terminal_t *t) {
  cursor_set(t, t->s_cx, t->s_cy);
  t->cur_fg = t->s_fg;
  t->cur_bg = t->s_bg;
  t->cur_attrs = t->s_attrs;
  t->mode_origin = t->s_origin;
  t->mode_autowrap = t->s_autowrap;
}

// ============================================================================
// CSI dispatch
// ============================================================================
static int param(terminal_t *t, int i, int default_val) {
  if (i >= t->nparams)
    return default_val;
  int v = t->params[i];
  return v == 0 ? default_val : v;
}

static int strchr_csi(const char *set, int c) {
  while (*set && *set != c)
    set++;
  return *set != 0;
}

// Color 16..255 de la paleta de xterm: cubo 6x6x6 y 24 grises.
static uint32_t color256(int i) {
  if (i < 16)
    return PALETTE[i];
  if (i >= 232) {
    uint32_t v = 8 + 10 * (uint32_t)(i - 232);
    return v << 16 | v << 8 | v;
  }
  static const uint8_t lv[6] = {0, 95, 135, 175, 215, 255};
  i -= 16;
  return (uint32_t)lv[i / 36] << 16 | (uint32_t)lv[i / 6 % 6] << 8 | lv[i % 6];
}

static void sgr(terminal_t *t) {
  if (t->nparams == 0) {
    t->cur_fg = DEF_FG;
    t->cur_bg = DEF_BG;
    t->cur_attrs = 0;
    return;
  }
  for (int i = 0; i < t->nparams; i++) {
    int p = t->params[i];
    if (p == 0) {
      t->cur_fg = DEF_FG;
      t->cur_bg = DEF_BG;
      t->cur_attrs = 0;
    } else if (p == 1)
      t->cur_attrs |= CELL_BOLD;
    else if (p == 2)
      t->cur_attrs |= CELL_DIM;
    else if (p == 3)
      t->cur_attrs |= CELL_ITALIC;
    else if (p == 4)
      t->cur_attrs |= CELL_UNDERLINE;
    else if (p == 7)
      t->cur_attrs |= CELL_REVERSE;
    else if (p == 8)
      t->cur_attrs |= CELL_INVISIBLE;
    else if (p == 22)
      t->cur_attrs &= ~(CELL_BOLD | CELL_DIM);
    else if (p == 23)
      t->cur_attrs &= ~CELL_ITALIC;
    else if (p == 24)
      t->cur_attrs &= ~CELL_UNDERLINE;
    else if (p == 27)
      t->cur_attrs &= ~CELL_REVERSE;
    else if (p == 28)
      t->cur_attrs &= ~CELL_INVISIBLE;
    else if (p >= 30 && p <= 37)
      t->cur_fg = PALETTE[p - 30];
    else if (p == 38) {
      if (i + 2 < t->nparams && t->params[i + 1] == 5) {
        t->cur_fg = color256(t->params[i + 2] & 0xFF);
        i += 2;
      } else if (i + 4 < t->nparams && t->params[i + 1] == 2) {
        uint32_t r = t->params[i + 2] & 0xFF;
        uint32_t g = t->params[i + 3] & 0xFF;
        uint32_t b = t->params[i + 4] & 0xFF;
        t->cur_fg = (r << 16) | (g << 8) | b;
        i += 4;
      }
    } else if (p == 39)
      t->cur_fg = DEF_FG;
    else if (p >= 40 && p <= 47)
      t->cur_bg = PALETTE[p - 40];
    else if (p == 48) {
      if (i + 2 < t->nparams && t->params[i + 1] == 5) {
        t->cur_bg = color256(t->params[i + 2] & 0xFF);
        i += 2;
      } else if (i + 4 < t->nparams && t->params[i + 1] == 2) {
        uint32_t r = t->params[i + 2] & 0xFF;
        uint32_t g = t->params[i + 3] & 0xFF;
        uint32_t b = t->params[i + 4] & 0xFF;
        t->cur_bg = (r << 16) | (g << 8) | b;
        i += 4;
      }
    } else if (p == 49)
      t->cur_bg = DEF_BG;
    else if (p >= 90 && p <= 97)
      t->cur_fg = PALETTE[8 + (p - 90)];
    else if (p >= 100 && p <= 107)
      t->cur_bg = PALETTE[8 + (p - 100)];
  }
}

static void csi_dispatch(terminal_t *t, int final) {
  screen_t *s = cur_screen(t);

  // Con prefijo (CSI > 4 m, CSI ? 1 s...) son órdenes distintas que no
  // atendemos: tomarlas por SGR dejaba el texto subrayado al abrir vim.
  if (t->private_marker && final != 'h' && final != 'l' && final != 'c' &&
      final != 'n' && final != 'J' && final != 'K')
    return;
  if (!strchr_csi("mhlncqt", final))
    t->wrap_pending = 0;

  switch (final) {
  // ---- Cursor movement ----
  case 'A': {
    int n = param(t, 0, 1);
    t->cy -= n;
    cursor_clamp(t);
    break;
  }
  case 'B': {
    int n = param(t, 0, 1);
    t->cy += n;
    cursor_clamp(t);
    break;
  }
  case 'C': {
    int n = param(t, 0, 1);
    t->cx += n;
    cursor_clamp(t);
    break;
  }
  case 'D': {
    int n = param(t, 0, 1);
    t->cx -= n;
    cursor_clamp(t);
    break;
  }
  case 'E': {
    int n = param(t, 0, 1);
    t->cy += n;
    t->cx = 0;
    cursor_clamp(t);
    break;
  }
  case 'F': {
    int n = param(t, 0, 1);
    t->cy -= n;
    t->cx = 0;
    cursor_clamp(t);
    break;
  }
  case 'G': {
    int n = param(t, 0, 1);
    t->cx = n - 1;
    cursor_clamp(t);
    break;
  }
  case 'd': {
    int n = param(t, 0, 1);
    t->cy = n - 1;
    cursor_clamp(t);
    break;
  }
  case 'H':
  case 'f': {
    int row = param(t, 0, 1);
    int col = param(t, 1, 1);
    if (t->mode_origin) {
      t->cy = t->scroll_top + row - 1;
    } else {
      t->cy = row - 1;
    }
    t->cx = col - 1;
    cursor_clamp(t);
    break;
  }
  case '`': {
    int n = param(t, 0, 1);
    t->cx = n - 1;
    cursor_clamp(t);
    break;
  }
  case 'a': {
    int n = param(t, 0, 1);
    t->cx += n;
    cursor_clamp(t);
    break;
  }

  case 'b': { // REP: repite el último carácter
    int n = param(t, 0, 1);
    if (n > s->cols * s->rows)
      n = s->cols * s->rows;
    while (t->last_cp && n-- > 0)
      put_cell(t, t->last_cp);
    break;
  }
  case 'I': // tabuladores hacia delante
  case 'Z': // ...y hacia atrás
    for (int n = param(t, 0, 1); n > 0; n--) {
      int d = final == 'I' ? 1 : -1;
      do
        t->cx += d;
      while (t->cx > 0 && t->cx < s->cols - 1 && !t->tabs[t->cx]);
      cursor_clamp(t);
      if (t->cx == 0 || t->cx == s->cols - 1)
        break;
    }
    break;

  // ---- Erase ----
  case 'J': {
    int n = param(t, 0, 0);

    // [FIX] CSI 3J: borrar el scrollback. `clear` no lo envía (usa 2J),
    // pero `printf '\033[3J'` sí. Es un añadido pequeño y sin efectos
    // secundarios, y permite que un shell pueda limpiar el history
    // explícitamente.
    if (n == 3) {
      t->history_count = 0;
      t->history_head = 0;
      t->scroll_offset = 0;
      t->any_dirty = 1;
      t->dirty_min_x = 0;
      t->dirty_min_y = 0;
      t->dirty_max_x = s->cols - 1;
      t->dirty_max_y = s->rows - 1;
      break;
    }

    if (n == 0) {
      for (int x = t->cx; x < s->cols; x++) {
        cell_clear(s, x, t->cy, t->cur_bg);
        dirty_mark(t, x, t->cy);
      }
      for (int y = t->cy + 1; y < s->rows; y++)
        for (int x = 0; x < s->cols; x++) {
          cell_clear(s, x, y, t->cur_bg);
          dirty_mark(t, x, y);
        }
    } else if (n == 1) {
      for (int y = 0; y < t->cy; y++)
        for (int x = 0; x < s->cols; x++) {
          cell_clear(s, x, y, t->cur_bg);
          dirty_mark(t, x, y);
        }
      for (int x = 0; x <= t->cx; x++) {
        cell_clear(s, x, t->cy, t->cur_bg);
        dirty_mark(t, x, t->cy);
      }
    } else {
      // n == 2 (o cualquier otro): toda la pantalla visible.
      for (int y = 0; y < s->rows; y++)
        for (int x = 0; x < s->cols; x++) {
          cell_clear(s, x, y, t->cur_bg);
          dirty_mark(t, x, y);
        }
    }
    break;
  }
  case 'K': {
    int n = param(t, 0, 0);
    if (n == 0) {
      for (int x = t->cx; x < s->cols; x++) {
        cell_clear(s, x, t->cy, t->cur_bg);
        dirty_mark(t, x, t->cy);
      }
    } else if (n == 1) {
      for (int x = 0; x <= t->cx; x++) {
        cell_clear(s, x, t->cy, t->cur_bg);
        dirty_mark(t, x, t->cy);
      }
    } else {
      for (int x = 0; x < s->cols; x++) {
        cell_clear(s, x, t->cy, t->cur_bg);
        dirty_mark(t, x, t->cy);
      }
    }
    break;
  }
  case 'X': {
    int n = param(t, 0, 1);
    for (int i = 0; i < n && t->cx + i < s->cols; i++) {
      cell_clear(s, t->cx + i, t->cy, t->cur_bg);
      dirty_mark(t, t->cx + i, t->cy);
    }
    break;
  }

  // ---- Insert/delete ----
  case '@': {
    int n = param(t, 0, 1);
    if (n > s->cols - t->cx)
      n = s->cols - t->cx;
    for (int x = s->cols - 1; x >= t->cx + n; x--) {
      s->cells[(s->y_top + t->cy) * s->alloc_cols + x] =
          s->cells[(s->y_top + t->cy) * s->alloc_cols + x - n];
      dirty_mark(t, x, t->cy);
    }
    for (int x = t->cx; x < t->cx + n; x++) {
      cell_clear(s, x, t->cy, t->cur_bg);
      dirty_mark(t, x, t->cy);
    }
    break;
  }
  case 'P': {
    int n = param(t, 0, 1);
    if (n > s->cols - t->cx)
      n = s->cols - t->cx;
    for (int x = t->cx; x < s->cols - n; x++) {
      s->cells[(s->y_top + t->cy) * s->alloc_cols + x] =
          s->cells[(s->y_top + t->cy) * s->alloc_cols + x + n];
      dirty_mark(t, x, t->cy);
    }
    for (int x = s->cols - n; x < s->cols; x++) {
      cell_clear(s, x, t->cy, t->cur_bg);
      dirty_mark(t, x, t->cy);
    }
    break;
  }
  case 'L': {
    int n = param(t, 0, 1);
    if (t->cy < t->scroll_top || t->cy > t->scroll_bottom)
      break;
    int save_top = t->scroll_top;
    int save_bot = t->scroll_bottom;
    t->scroll_top = t->cy;
    scroll_down(t, n);
    t->scroll_top = save_top;
    t->scroll_bottom = save_bot;
    break;
  }
  case 'M': {
    int n = param(t, 0, 1);
    if (t->cy < t->scroll_top || t->cy > t->scroll_bottom)
      break;
    int save_top = t->scroll_top;
    int save_bot = t->scroll_bottom;
    t->scroll_top = t->cy;
    scroll_up(t, n);
    t->scroll_top = save_top;
    t->scroll_bottom = save_bot;
    break;
  }
  case 'S': {
    int n = param(t, 0, 1);
    scroll_up(t, n);
    break;
  }
  case 'T': {
    int n = param(t, 0, 1);
    scroll_down(t, n);
    break;
  }

  // ---- SGR ----
  case 'm':
    sgr(t);
    break;

  // ---- Save/restore cursor ----
  case 's':
    decsc(t);
    break;
  case 'u':
    decrc(t);
    break;

  // ---- Scroll region ----
  case 'r': {
    int top = param(t, 0, 1);
    int bot = param(t, 1, s->rows);
    if (top < 1)
      top = 1;
    if (bot > s->rows)
      bot = s->rows;
    if (top < bot) {
      t->scroll_top = top - 1;
      t->scroll_bottom = bot - 1;
      cursor_set(t, 0, t->mode_origin ? t->scroll_top : 0);
    }
    break;
  }

  // ---- Modes ----
  case 'h':
  case 'l': {
    int set = (final == 'h');
    for (int i = 0; i < t->nparams; i++) {
      int p = t->params[i];
      if (t->private_marker == '?') {
        switch (p) {
        case 1:
          t->mode_appcursor = set;
          break;
        case 6:
          t->mode_origin = set;
          if (set)
            cursor_set(t, 0, t->scroll_top);
          else
            cursor_set(t, 0, 0);
          break;
        case 7:
          t->mode_autowrap = set;
          break;
        case 25:
          t->cursor_visible = set;
          break;
        case 47:
        case 1047:
        case 1049: {
          if (set && !t->using_alternate) {
            decsc(t);
            t->using_alternate = 1;
            screen_clear(&t->alternate, DEF_BG);
            cursor_set(t, 0, 0);
            t->any_dirty = 1;
            t->dirty_min_x = t->dirty_min_y = 0;
            t->dirty_max_x = t->alternate.cols - 1;
            t->dirty_max_y = t->alternate.rows - 1;
          } else if (!set && t->using_alternate) {
            t->using_alternate = 0;
            // [FIX] Al volver a primaria, snap a live view. Si el usuario
            // había dejado scroll_offset > 0 (por el bug de arriba),
            // el prompt aparecería en una posición virtual incorrecta.
            t->scroll_offset = 0;
            decrc(t);
            t->any_dirty = 1;
            t->dirty_min_x = t->dirty_min_y = 0;
            t->dirty_max_x = t->primary.cols - 1;
            t->dirty_max_y = t->primary.rows - 1;
          }
          break;
        }
        case 1000:
          t->mode_mouse = set;
          break;
        case 1004:
          t->mode_focus_events = set;
          break;
        case 1006:
          t->mode_mouse_sgr = set;
          break;
        case 2004:
          t->mode_bracketed_paste = set;
          break;
        default:
          break;
        }
      } else {
        switch (p) {
        case 4:
          t->mode_insert = set;
          break;
        case 20:
          t->mode_lnm = set;
          break;
        default:
          break;
        }
      }
    }
    break;
  }

  // ---- Cursor shape ----
  case 'q': {
    // DECSCUSR: CSI Ps SP q. El SP es un intermediate byte, no private
    // marker. Comprobar t->inter[] (donde el parser acumula 0x20-0x2F).
    if (t->n_inter > 0 && t->inter[0] == ' ') {
      int n = param(t, 0, 0);
      if (n == 0 || n == 1)
        t->cursor_shape = CUR_BLOCK;
      else if (n == 3 || n == 4)
        t->cursor_shape = CUR_UNDERLINE;
      else if (n == 5 || n == 6)
        t->cursor_shape = CUR_BAR;
    }
    break;
  }

  // ---- Tabs ----
  case 'g': {
    int n = param(t, 0, 0);
    if (n == 0)
      t->tabs[t->cx] = 0;
    else if (n == 3)
      for (int i = 0; i < TERM_MAX_COLS; i++)
        t->tabs[i] = 0;
    break;
  }

  // ---- DSR: responde con el cursor position ----
  case 'n': {
    int n = param(t, 0, 0);
    if (n == 6) {
      int row = t->cy + 1;
      int col = t->cx + 1;
      int l = 0;
      char buf[32];
      buf[l++] = 0x1B;
      buf[l++] = '[';
      char tmp[8];
      int tn = 0;
      int v = row;
      if (v == 0)
        tmp[tn++] = '0';
      while (v > 0) {
        tmp[tn++] = '0' + v % 10;
        v /= 10;
      }
      while (tn > 0)
        buf[l++] = tmp[--tn];
      buf[l++] = ';';
      tn = 0;
      v = col;
      if (v == 0)
        tmp[tn++] = '0';
      while (v > 0) {
        tmp[tn++] = '0' + v % 10;
        v /= 10;
      }
      while (tn > 0)
        buf[l++] = tmp[--tn];
      buf[l++] = 'R';
      if (t->response_len + l < (int)sizeof(t->response)) {
        memcpy(&t->response[t->response_len], buf, l);
        t->response_len += l;
      }
    }
    break;
  }

  // ---- Device Attributes ----
  case 'c': {
    // Query vs response: las queries reales (CSI c / CSI > c) NUNCA
    // llevan parámetros. Las responses (CSI ? ... c / CSI > ... c)
    // siempre. Si llegamos aquí con params, es una response que se
    // coló por el eco del slave → ignorar. Sin este check, el terminal
    // responde a su propia respuesta → bucle infinito (nano lo
    // disparaba al inicializar ncurses).
    if (t->nparams > 0) {
      break;
    }
    if (t->private_marker == '>') {
      const char *r = "\033[>0;10;1c";
      int l = (int)strlen(r);
      if (t->response_len + l < (int)sizeof(t->response)) {
        memcpy(&t->response[t->response_len], r, l);
        t->response_len += l;
      }
    } else if (t->private_marker == '?') {
      // Primary DA response sin params (raro pero posible) → ignorar.
      break;
    } else {
      const char *r = "\033[?6c";
      int l = (int)strlen(r);
      if (t->response_len + l < (int)sizeof(t->response)) {
        memcpy(&t->response[t->response_len], r, l);
        t->response_len += l;
      }
    }
    break;
  }

  default:
    break;
  }
}

// ============================================================================
// Parser principal
// ============================================================================
static void parser_reset_params(terminal_t *t) {
  t->nparams = 0;
  t->cur_param = 0;
  t->has_cur_param = 0;
  t->private_marker = 0;
  t->n_inter = 0;
}

static void parser_push_param(terminal_t *t) {
  if (t->nparams < 32) {
    t->params[t->nparams++] = t->has_cur_param ? t->cur_param : 0;
  }
  t->cur_param = 0;
  t->has_cur_param = 0;
}

static void parser_execute_control(terminal_t *t, uint8_t c) {
  screen_t *s = cur_screen(t);
  if (c >= 0x08 && c <= 0x0D)
    t->wrap_pending = 0;
  switch (c) {
  case 0x07:
    break;
  case 0x08:
    if (t->cx > 0)
      t->cx--;
    break;
  case 0x09: {
    int x = t->cx + 1;
    while (x < s->cols && x < TERM_MAX_COLS && !t->tabs[x])
      x++;
    if (x >= s->cols)
      x = s->cols - 1;
    t->cx = x;
  } break;
  case 0x0A:
  case 0x0B:
  case 0x0C:
    do_linefeed(t);
    if (t->mode_lnm) // el CR lo pone el tty (ONLCR), no el terminal
      t->cx = 0;
    break;
  case 0x0D:
    t->cx = 0;
    break;
  case 0x0E:
    t->active_charset = 1;
    break;
  case 0x0F:
    t->active_charset = 0;
    break;
  default:
    break;
  }
}

// UTF-8: junta los bytes de un carácter. Lo mal formado sale como U+FFFD.
static void ground_utf8(terminal_t *t, uint8_t c) {
  if (t->utf8_left && (c & 0xC0) == 0x80) {
    t->utf8_cp = t->utf8_cp << 6 | (c & 0x3F);
    if (--t->utf8_left)
      return;
    uint32_t cp = t->utf8_cp;
    // Sin ancho propio (acentos sueltos, uniones, selectores): no ocupan celda.
    if ((cp >= 0x300 && cp <= 0x36F) || (cp >= 0x200B && cp <= 0x200F) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) || cp == 0xFEFF)
      return;
    put_cell(t, cp >= 0xA0 ? cp : 0xFFFD);
    return;
  }
  if (t->utf8_left) { // cortado por otro carácter
    t->utf8_left = 0;
    put_cell(t, 0xFFFD);
  }
  if (c < 0x80)
    put_cell(t, translate_charset(t, c));
  else if (c >= 0xC2 && c <= 0xF4) {
    t->utf8_left = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
    t->utf8_cp = c & (0x3F >> t->utf8_left);
  } else
    put_cell(t, 0xFFFD);
}

static void parser_feed_one(terminal_t *t, uint8_t c) {
  switch (t->parser_state) {
  case PS_GROUND:
    if (c == 0x1B) {
      t->parser_state = PS_ESCAPE;
      return;
    }
    if (c < 0x20) {
      parser_execute_control(t, c);
      return;
    }
    if (c == 0x7F)
      return;
    ground_utf8(t, c);
    return;

  case PS_ESCAPE:
    if (c == '[') {
      t->parser_state = PS_CSI_ENTRY;
      parser_reset_params(t);
      return;
    }
    if (c == ']') {
      t->parser_state = PS_OSC_STRING;
      return;
    }
    if (c == 'P') {
      t->parser_state = PS_DCS_STRING;
      return;
    }
    if (c == '(' || c == ')') {
      t->private_marker = c;
      return;
    }
    if (c == '#') {
      t->private_marker = '#';
      return;
    }
    if (t->private_marker == '(' || t->private_marker == ')') {
      if (t->private_marker == '(')
        t->g0_charset = c;
      else
        t->g1_charset = c;
      t->private_marker = 0;
      t->parser_state = PS_GROUND;
      return;
    }
    if (t->private_marker == '#') {
      if (c == '8') {
        screen_t *s = cur_screen(t);
        for (int y = 0; y < s->rows; y++)
          for (int x = 0; x < s->cols; x++) {
            cell_t *cl = cell_at(s, x, y);
            cl->codepoint = 'E';
            cl->fg = DEF_FG;
            cl->bg = DEF_BG;
            cl->attrs = 0;
            dirty_mark(t, x, y);
          }
      }
      t->private_marker = 0;
      t->parser_state = PS_GROUND;
      return;
    }
    switch (c) {
    case '7':
      decsc(t);
      break;
    case '8':
      decrc(t);
      break;
    case 'D':
      t->wrap_pending = 0;
      do_linefeed(t);
      break;
    case 'E':
      t->wrap_pending = 0;
      do_linefeed(t);
      t->cx = 0;
      break;
    case 'H':
      t->tabs[t->cx] = 1;
      break;
    case 'M':
      t->wrap_pending = 0;
      do_reverse_index(t);
      break;
    case 'c':
      full_reset(t);
      break;
    case '=':
      t->mode_appkeypad = 1;
      break;
    case '>':
      t->mode_appkeypad = 0;
      break;
    default:
      break;
    }
    t->parser_state = PS_GROUND;
    return;

  case PS_CSI_ENTRY:
    if (c >= '0' && c <= '9') {
      t->cur_param = c - '0';
      t->has_cur_param = 1;
      t->parser_state = PS_CSI_PARAM;
      return;
    }
    if (c == ';') {
      parser_push_param(t);
      t->parser_state = PS_CSI_PARAM;
      return;
    }
    if (c == '<' || c == '=' || c == '>' || c == '?') {
      t->private_marker = c;
      t->parser_state = PS_CSI_PARAM;
      return;
    }
    if (c >= 0x20 && c <= 0x2F) {
      if (t->n_inter < 4)
        t->inter[t->n_inter++] = c;
      t->parser_state = PS_CSI_INTERMEDIATE;
      return;
    }
    if (c >= 0x40 && c <= 0x7E) {
      csi_dispatch(t, c);
      t->parser_state = PS_GROUND;
      return;
    }
    t->parser_state = PS_CSI_IGNORE;
    return;

  case PS_CSI_PARAM:
    if (c >= '0' && c <= '9') {
      t->cur_param = t->cur_param * 10 + (c - '0');
      t->has_cur_param = 1;
      return;
    }
    if (c == ';') {
      parser_push_param(t);
      return;
    }
    if (c == ':') {
      parser_push_param(t);
      return;
    }
    if (c >= 0x20 && c <= 0x2F) {
      if (t->n_inter < 4)
        t->inter[t->n_inter++] = c;
      parser_push_param(t); // CSI 5 SP q: el 5 también cuenta
      t->parser_state = PS_CSI_INTERMEDIATE;
      return;
    }
    if (c >= 0x40 && c <= 0x7E) {
      parser_push_param(t);
      csi_dispatch(t, c);
      t->parser_state = PS_GROUND;
      return;
    }
    t->parser_state = PS_CSI_IGNORE;
    return;

  case PS_CSI_INTERMEDIATE:
    if (c >= 0x20 && c <= 0x2F) {
      if (t->n_inter < 4)
        t->inter[t->n_inter++] = c;
      return;
    }
    if (c >= 0x40 && c <= 0x7E) {
      csi_dispatch(t, c);
      t->parser_state = PS_GROUND;
      return;
    }
    t->parser_state = PS_CSI_IGNORE;
    return;

  case PS_CSI_IGNORE:
    if (c >= 0x40 && c <= 0x7E)
      t->parser_state = PS_GROUND;
    return;

  case PS_OSC_STRING:
  case PS_DCS_STRING:
    if (c == 0x07) {
      t->parser_state = PS_GROUND;
      return;
    }
    if (c == 0x1B) {
      t->parser_state = PS_ESCAPE;
      return;
    }
    return;
  }
}

void terminal_feed(terminal_t *t, const uint8_t *buf, size_t n) {
  int old_cx = t->cx;
  int old_cy = t->cy;

  if (t->scroll_offset != 0) {
    t->scroll_offset = 0;
    t->any_dirty = 1;
    t->dirty_min_x = 0;
    t->dirty_min_y = 0;
    t->dirty_max_x = cur_screen(t)->cols - 1;
    t->dirty_max_y = cur_screen(t)->rows - 1;
  }

  for (size_t i = 0; i < n; i++)
    parser_feed_one(t, buf[i]);

  if (t->cx != old_cx || t->cy != old_cy) {
    dirty_mark(t, old_cx, old_cy);
    dirty_mark(t, t->cx, t->cy);
  }
}

// ============================================================================
// Blink
// ============================================================================
// [FIX #10b] El blink binario ya no se usa: cursor_alpha lo reemplaza.
void terminal_blink_toggle(terminal_t *t) { (void)t; }

// ============================================================================
// Render
// ============================================================================
// Marcos y bloques (U+2500..U+259F): los rectos se trazan de borde a borde de la
// celda para que las líneas se unan sin cortes; el resto usa el glifo.
static void box_rect(uint32_t *px, int stride, int x, int y, int w, int h,
                     uint32_t c, uint32_t a) {
  for (int j = 0; j < h; j++)
    for (int i = 0; i < w; i++) {
      uint32_t *d = &px[(y + j) * stride + x + i];
      *d = ui_over(*d, c, a);
    }
}
static void draw_box(uint32_t *pix, int stride, int px, int py, int w, int h,
                     uint32_t cp, uint32_t c, const glyph_aa_t *g, int gx, int gy) {
  // brazos: 1 izquierda, 2 derecha, 4 arriba, 8 abajo; 16 = grueso
  static const struct { uint16_t cp; uint8_t arms; } k[] = {
      {0x2500, 3},  {0x2501, 19}, {0x2502, 12}, {0x2503, 28}, {0x250C, 10}, {0x250F, 26},
      {0x2510, 9},  {0x2513, 25}, {0x2514, 6},  {0x2517, 22}, {0x2518, 5},  {0x251B, 21},
      {0x251C, 14}, {0x2523, 30}, {0x2524, 13}, {0x252B, 29}, {0x252C, 11}, {0x2533, 27},
      {0x2534, 7},  {0x253B, 23}, {0x253C, 15}, {0x254B, 31}, {0x2574, 1},  {0x2575, 4},
      {0x2576, 2},  {0x2577, 8}};
  if (cp == 0x2588 || (cp >= 0x2581 && cp <= 0x2587)) { // █ y ▁..▇
    int e = cp == 0x2588 ? 8 : (int)(cp - 0x2580), hh = (h * e + 4) / 8;
    box_rect(pix, stride, px, py + h - hh, w, hh, c, 255);
    return;
  }
  if (cp >= 0x2589 && cp <= 0x258F) { // ▉..▏
    box_rect(pix, stride, px, py, (w * (int)(0x2590 - cp) + 4) / 8, h, c, 255);
    return;
  }
  if (cp == 0x2580 || cp == 0x2590) {
    box_rect(pix, stride, cp == 0x2590 ? px + w / 2 : px, py, cp == 0x2590 ? w - w / 2 : w,
             cp == 0x2580 ? h / 2 : h, c, 255);
    return;
  }
  if (cp >= 0x2591 && cp <= 0x2593) {
    box_rect(pix, stride, px, py, w, h, c, (cp - 0x2590) * 64);
    return;
  }
  for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++)
    if (k[i].cp == cp) {
      int a = k[i].arms, t = a & 16 ? 2 : 1, mx = px + (w - t) / 2, my = py + (h - t) / 2;
      if (a & 1) box_rect(pix, stride, px, my, mx - px, t, c, 255);
      if (a & 2) box_rect(pix, stride, mx + t, my, px + w - mx - t, t, c, 255);
      if (a & 4) box_rect(pix, stride, mx, py, t, my - py, c, 255);
      if (a & 8) box_rect(pix, stride, mx, my + t, t, py + h - my - t, c, 255);
      box_rect(pix, stride, mx, my, t, t, c, 255);
      return;
    }
  for (int y = 0; g->bitmap && y < g->height; y++)
    for (int x = 0; x < g->width; x++)
      if (gx + x >= px && gx + x < px + w && gy + y >= py && gy + y < py + h)
        box_rect(pix, stride, gx + x, gy + y, 1, 1, c, g->bitmap[y * g->width + x]);
}

static void draw_glyph(uint32_t *pixels, int stride, int px, int py, int cell_w,
                       int cell_h, uint32_t cp, uint32_t fg, uint32_t bg,
                       uint8_t attrs, const font_aa_t *font, int font_h,
                       int total_h_px) {
  int reverse = attrs & CELL_REVERSE;
  uint32_t bgc = reverse ? fg : bg;
  uint32_t fgc = reverse ? bg : fg;

  uint32_t bg_solid = 0xFF000000u | bgc;

  // [FIX #10a] Fondo de la celda. Bloque completo bajo #if para que el
  // compilador no vea DEF_BG_TOP_OPAQUE / DEF_BG_BOTTOM_OPAQUE cuando
  // TERM_GRADIENT=0 (donde no están definidos).
#if TERM_GRADIENT
  int use_gradient = (bgc == DEF_BG);
  for (int y = 0; y < cell_h; y++) {
    uint32_t bg_row;
    if (use_gradient && total_h_px > 0) {
      int gy = py + y;
      if (gy < 0)
        gy = 0;
      if (gy >= total_h_px)
        gy = total_h_px - 1;
      uint32_t a = DEF_BG_TOP_OPAQUE, b = DEF_BG_BOTTOM_OPAQUE;
      int ra = (a >> 16) & 0xFF, ga = (a >> 8) & 0xFF, ba = a & 0xFF;
      int rb = (b >> 16) & 0xFF, gb = (b >> 8) & 0xFF, bb = b & 0xFF;
      int r = ra + ((rb - ra) * gy) / total_h_px;
      int g = ga + ((gb - ga) * gy) / total_h_px;
      int bl = ba + ((bb - ba) * gy) / total_h_px;
      bg_row = 0xFF000000u | (r << 16) | (g << 8) | bl;
    } else {
      bg_row = bg_solid;
    }
    uint32_t *row = &pixels[(py + y) * stride + px];
    for (int x = 0; x < cell_w; x++)
      row[x] = bg_row;
  }
#else
  (void)total_h_px;
  for (int y = 0; y < cell_h; y++) {
    uint32_t *row = &pixels[(py + y) * stride + px];
    for (int x = 0; x < cell_w; x++)
      row[x] = bg_solid;
  }
#endif

  if (attrs & CELL_INVISIBLE)
    return;
  // Negrita de verdad, no solo un color más claro. La tabla ampliada trae
  // acentos, comillas, flechas y los marcos y bloques de los programas de texto.
  if (attrs & CELL_BOLD)
    font = font_system_mono_bold();
  int gi = font->ext ? font_aa_index(font, cp) : cp < 128 ? (int)cp : '?';
  if (gi < 0)
    gi = '?';
  const glyph_aa_t *g = font->ext ? &font->ext[gi] : &font->glyphs[gi];
  int no_ink = !g->bitmap || g->width == 0 || g->height == 0;
  if (no_ink && !(attrs & CELL_UNDERLINE))
    return;

  if (attrs & CELL_BOLD) {
    uint32_t r = (fgc >> 16) & 0xFF;
    uint32_t gg = (fgc >> 8) & 0xFF;
    uint32_t b = fgc & 0xFF;
    if (!g_theme_light) { // en claro aclarar el texto le quita contraste
      r = r + (255 - r) / 5;
      gg = gg + (255 - gg) / 5;
      b = b + (255 - b) / 5;
    }
    fgc = (r << 16) | (gg << 8) | b;
  }
  if (attrs & CELL_DIM) {
    uint32_t r = ((fgc >> 16) & 0xFF) / 2;
    uint32_t gg = ((fgc >> 8) & 0xFF) / 2;
    uint32_t b = (fgc & 0xFF) / 2;
    fgc = (r << 16) | (gg << 8) | b;
  }

  (void)font_h;
  int box = cp >= 0x2500 && cp < 0x25A0; // marcos y bloques: llenan la celda
  int gx = px + g->bearing_x;
  // Línea base tal que lo más alto y lo más bajo de la letra (la barra vertical
  // va de arriba a abajo) queden centrados en la celda: g, p e y no se cortan.
  const glyph_aa_t *bar = &font->glyphs['|'];
  int gy = py + (cell_h - bar->height + 1) / 2 + bar->bearing_y - g->bearing_y;

  uint32_t sr = (fgc >> 16) & 0xFF;
  uint32_t sg = (fgc >> 8) & 0xFF;
  uint32_t sb = fgc & 0xFF;

  for (int y = 0; !no_ink && !box && y < g->height; y++) {
    int yy = gy + y;
    if (yy < py || yy >= py + cell_h)
      continue;
    const uint8_t *srow = &g->bitmap[y * g->width];
    uint32_t *drow = &pixels[yy * stride];
    for (int x = 0; x < g->width; x++) {
      int xx = gx + x;
      if (xx < px || xx >= px + cell_w)
        continue;
      uint8_t a = srow[x];
      if (!a)
        continue;
      uint32_t inv = 255 - a;
      uint32_t d = drow[xx];
      uint32_t dr = (d >> 16) & 0xFF;
      uint32_t dg = (d >> 8) & 0xFF;
      uint32_t db = d & 0xFF;
      uint32_t r = (sr * a + dr * inv) / 255;
      uint32_t gg = (sg * a + dg * inv) / 255;
      uint32_t b = (sb * a + db * inv) / 255;
      drow[xx] = 0xFF000000u | (r << 16) | (gg << 8) | b;
    }
  }

  if (box)
    draw_box(pixels, stride, px, py, cell_w, cell_h, cp, fgc, g, gx, gy);

  if (attrs & CELL_UNDERLINE) {
    int uy = py + cell_h - 2;
    for (int x = 0; x < cell_w; x++)
      pixels[uy * stride + px + x] = 0xFF000000u | fgc;
  }
}

// --- Scrollback -----------------------------------------------------------

void terminal_scroll(terminal_t *t, int delta) {
  // [FIX] En alternate screen no hay scrollback. top/vim/less usan la
  // pantalla alterna y no esperan que el terminal guarde nada. Si el
  // usuario intenta scrollear, ignorarlo — PgUp/PgDn irán al PTY (ver
  // process_input en main.c).
  if (t->using_alternate)
    return;
  if (!t->history || t->history_size <= 0)
    return;
  int max_off = t->history_count;
  int new_off = t->scroll_offset + delta;
  if (new_off < 0)
    new_off = 0;
  if (new_off > max_off)
    new_off = max_off;
  if (new_off == t->scroll_offset)
    return;
  t->scroll_offset = new_off;

  t->any_dirty = 1;
  t->dirty_min_x = 0;
  t->dirty_min_y = 0;
  t->dirty_max_x = t->primary.cols - 1;
  t->dirty_max_y = t->primary.rows - 1;
}

int terminal_is_scrolled(const terminal_t *t) { return t->scroll_offset > 0; }

void terminal_scroll_to_bottom(terminal_t *t) {
  if (t->scroll_offset != 0)
    terminal_scroll(t, -t->scroll_offset);
}

static const cell_t *virtual_row(const terminal_t *t, int y,
                                 int *out_is_history) {
  const screen_t *s = t->using_alternate ? &t->alternate : &t->primary;
  int H = t->history_count;
  int off = t->scroll_offset;
  int logical = H - off + y;

  if (logical < 0) {
    *out_is_history = 1;
    return NULL;
  }
  if (logical < H) {
    *out_is_history = 1;
    int slot = (t->history_head + logical) % t->history_size;
    return &t->history[slot * s->cols];
  }
  int live_y = logical - H;
  if (live_y < 0 || live_y >= s->rows) {
    *out_is_history = 1;
    return NULL;
  }
  *out_is_history = 0;
  return &s->cells[(live_y + s->y_top) * s->alloc_cols];
}

static void sel_order(const terminal_t *t, int *sx, int *sy, int *ex, int *ey) {
  int ax = t->sel_ax, ay = t->sel_ay, bx = t->sel_bx, by = t->sel_by;
  if (by < ay || (by == ay && bx < ax)) {
    int tx = ax, ty = ay;
    ax = bx; ay = by; bx = tx; by = ty;
  }
  *sx = ax; *sy = ay; *ex = bx; *ey = by;
}

static int sel_has(const terminal_t *t, int x, int y) {
  if (!t->sel_on)
    return 0;
  int sx, sy, ex, ey;
  sel_order(t, &sx, &sy, &ex, &ey);
  if (y < sy || y > ey)
    return 0;
  if (y == sy && x < sx)
    return 0;
  if (y == ey && x > ex)
    return 0;
  return 1;
}

static void sel_dirty_all(terminal_t *t) {
  t->any_dirty = 1;
  t->dirty_min_x = 0;
  t->dirty_min_y = 0;
  t->dirty_max_x = t->primary.cols - 1;
  t->dirty_max_y = t->primary.rows - 1;
}

void terminal_sel_set(terminal_t *t, int ax, int ay, int bx, int by) {
  t->sel_on = 1;
  t->sel_ax = ax; t->sel_ay = ay; t->sel_bx = bx; t->sel_by = by;
  sel_dirty_all(t);
}

void terminal_sel_clear(terminal_t *t) {
  if (!t->sel_on)
    return;
  t->sel_on = 0;
  sel_dirty_all(t);
}

// Copia el texto seleccionado (UTF-8, sin espacios finales por fila).
int terminal_sel_text(terminal_t *t, char *out, int cap) {
  if (!t->sel_on || cap < 2)
    return 0;
  int sx, sy, ex, ey, n = 0;
  sel_order(t, &sx, &sy, &ex, &ey);
  int cols = t->primary.cols;
  for (int y = sy; y <= ey; y++) {
    int is_h = 0;
    const cell_t *row = virtual_row(t, y, &is_h);
    int x0 = (y == sy) ? sx : 0;
    int x1 = (y == ey) ? ex : cols - 1;
    if (x1 >= cols)
      x1 = cols - 1;
    int last = x1;
    // Una línea larga partida al borde de la ventana se copia entera.
    int joined = row && x1 == cols - 1 && row[x1].wrapped;
    if (joined)
      ;
    else if (row)
      while (last >= x0 && (row[last].codepoint == ' ' || row[last].codepoint == 0))
        last--;
    else
      last = x0 - 1;
    for (int x = x0; x <= last; x++) {
      uint32_t cp = row[x].codepoint ? row[x].codepoint : ' ';
      if (n + 5 >= cap)
        goto done;
      if (cp < 0x80)
        out[n++] = (char)cp;
      else if (cp < 0x800) {
        out[n++] = (char)(0xC0 | (cp >> 6));
        out[n++] = (char)(0x80 | (cp & 0x3F));
      } else if (cp < 0x10000) {
        out[n++] = (char)(0xE0 | (cp >> 12));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
      } else {
        out[n++] = (char)(0xF0 | (cp >> 18));
        out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
      }
    }
    if (y < ey && !joined && n + 1 < cap)
      out[n++] = '\n';
  }
done:
  out[n] = 0;
  return n;
}

term_rect_t terminal_render(terminal_t *t, uint32_t *pixels, int stride,
                            int pad_x, int pad_y, int cell_w, int cell_h,
                            const void *font_p) {
  term_rect_t r = {0, 0, 0, 0};
  if (!t->any_dirty)
    return r;

  const font_aa_t *font = (const font_aa_t *)font_p;
  int font_h = font->height;
  screen_t *s = cur_screen(t);

  int total_h_px = t->primary.rows * cell_h + 2 * pad_y;

  int scrolled = (t->scroll_offset > 0);
  int x0, y0, x1, y1;

  if (scrolled) {
    x0 = 0;
    y0 = 0;
    x1 = s->cols - 1;
    y1 = s->rows - 1;
  } else {
    x0 = t->dirty_min_x;
    y0 = t->dirty_min_y;
    x1 = t->dirty_max_x;
    y1 = t->dirty_max_y;
    if (x0 < 0)
      x0 = 0;
    if (y0 < 0)
      y0 = 0;
    if (x1 >= s->cols)
      x1 = s->cols - 1;
    if (y1 >= s->rows)
      y1 = s->rows - 1;
  }

  for (int y = y0; y <= y1; y++) {
    int is_history = 0;
    const cell_t *row = virtual_row(t, y, &is_history);
    for (int x = x0; x <= x1; x++) {
      cell_t c;
      if (row) {
        c = row[x];
      } else {
        c.codepoint = ' ';
        c.fg = DEF_FG;
        c.bg = DEF_BG;
        c.attrs = 0;
      }
      if (t->sel_on && sel_has(t, x, y))
        c.attrs ^= CELL_REVERSE;
      draw_glyph(pixels, stride, pad_x + x * cell_w, pad_y + y * cell_h, cell_w,
                 cell_h, c.codepoint, c.fg, c.bg, c.attrs, font, font_h,
                 total_h_px);
    }
  }

  // [FIX #10b] Cursor con alpha en lugar de blink binario.
  if (!scrolled && t->cursor_visible && t->cursor_alpha > 0) {
    int cur_in_bbox =
        (t->cx >= x0 && t->cx <= x1 && t->cy >= y0 && t->cy <= y1);
    if (!cur_in_bbox) {
      cell_t *c = cell_at(s, t->cx, t->cy);
      draw_glyph(pixels, stride, pad_x + t->cx * cell_w, pad_y + t->cy * cell_h,
                 cell_w, cell_h, c->codepoint, c->fg, c->bg, c->attrs, font,
                 font_h, total_h_px);
      if (t->cx < x0)
        x0 = t->cx;
      if (t->cy < y0)
        y0 = t->cy;
      if (t->cx > x1)
        x1 = t->cx;
      if (t->cy > y1)
        y1 = t->cy;
    }

    int px = pad_x + t->cx * cell_w;
    int py = pad_y + t->cy * cell_h;
    const uint32_t CUR_BG = 0xFF93A1A1u;
    const uint32_t CUR_FG = 0xFF002B36u;
    uint32_t alpha = t->cursor_alpha;

    if (t->cursor_shape == CUR_BLOCK) {
      for (int y = 0; y < cell_h; y++) {
        uint32_t *row2 = &pixels[(py + y) * stride + px];
        for (int x = 0; x < cell_w; x++) {
          uint32_t d = row2[x];
          uint32_t dr = (d >> 16) & 0xFF;
          uint32_t dg = (d >> 8) & 0xFF;
          uint32_t db = d & 0xFF;
          uint32_t r = (0x93 * alpha + dr * (255 - alpha)) / 255;
          uint32_t g = (0xA1 * alpha + dg * (255 - alpha)) / 255;
          uint32_t b = (0xA1 * alpha + db * (255 - alpha)) / 255;
          row2[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
      }
      cell_t *c = cell_at(s, t->cx, t->cy);
      if (c->codepoint != ' ' && alpha > 128) {
        draw_glyph(pixels, stride, px, py, cell_w, cell_h, c->codepoint, CUR_FG,
                   CUR_BG, 0, font, font_h, total_h_px);
      }
    } else if (t->cursor_shape == CUR_UNDERLINE) {
      int uy = py + cell_h - 2;
      for (int x = 0; x < cell_w; x++) {
        uint32_t d = pixels[uy * stride + px + x];
        uint32_t dr = (d >> 16) & 0xFF;
        uint32_t dg = (d >> 8) & 0xFF;
        uint32_t db = d & 0xFF;
        uint32_t r = (0x93 * alpha + dr * (255 - alpha)) / 255;
        uint32_t g = (0xA1 * alpha + dg * (255 - alpha)) / 255;
        uint32_t b = (0xA1 * alpha + db * (255 - alpha)) / 255;
        pixels[uy * stride + px + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
      }
    } else if (t->cursor_shape == CUR_BAR) {
      for (int y = 0; y < cell_h; y++) {
        for (int x = 0; x < 2 && x < cell_w; x++) {
          int idx = (py + y) * stride + px + x;
          uint32_t d = pixels[idx];
          uint32_t dr = (d >> 16) & 0xFF;
          uint32_t dg = (d >> 8) & 0xFF;
          uint32_t db = d & 0xFF;
          uint32_t r = (0x93 * alpha + dr * (255 - alpha)) / 255;
          uint32_t g = (0xA1 * alpha + dg * (255 - alpha)) / 255;
          uint32_t b = (0xA1 * alpha + db * (255 - alpha)) / 255;
          pixels[idx] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
      }
    }
  }

  // Scrollbar lateral.
  if (scrolled && t->history_count > 0) {
    int track_x = pad_x + s->cols * cell_w - 3;
    int track_y = pad_y;
    int track_h = s->rows * cell_h;
    int track_w = 2;
    int total = t->history_count + s->rows;
    int thumb_h = (s->rows * track_h) / total;
    if (thumb_h < 20)
      thumb_h = 20;
    if (thumb_h > track_h)
      thumb_h = track_h;
    int pos_from_top = t->history_count - t->scroll_offset;
    if (pos_from_top < 0)
      pos_from_top = 0;
    int thumb_y = track_y + (pos_from_top * track_h) / total;
    if (thumb_y + thumb_h > track_y + track_h)
      thumb_y = track_y + track_h - thumb_h;
    const uint32_t THUMB = 0xFF93A1A1u;
    for (int y = 0; y < thumb_h; y++) {
      uint32_t *row = &pixels[(thumb_y + y) * stride + track_x];
      for (int x = 0; x < track_w; x++)
        row[x] = THUMB;
    }
  }

  r.x = pad_x + x0 * cell_w;
  r.y = pad_y + y0 * cell_h;
  r.w = (x1 - x0 + 1) * cell_w;
  r.h = (y1 - y0 + 1) * cell_h;
  return r;
}

// [FIX #10b] Actualiza el alpha del cursor. 0 = invisible, 255 = opaco.
void terminal_set_cursor_alpha(terminal_t *t, uint8_t alpha) {
  if (t->cursor_alpha == alpha)
    return;
  t->cursor_alpha = alpha;
  dirty_mark(t, t->cx, t->cy);
}

// [FIX #6] Mouse tracking.
void terminal_mouse_event(terminal_t *t, int col, int row, int button,
                          int pressed, int mods) {
  if (!t || !t->mode_mouse)
    return;
  if (col < 0 || col >= t->primary.cols)
    return;
  if (row < 0 || row >= t->primary.rows)
    return;

  int b = button;
  if (mods & 1)
    b += 4;
  if (mods & 2)
    b += 8;
  if (mods & 4)
    b += 16;

  char buf[32];
  int n;

  if (t->mode_mouse_sgr) {
    n = snprintf(buf, sizeof(buf), "\033[<%d;%d;%d%c", b, col + 1, row + 1,
                 pressed ? 'M' : 'm');
  } else {
    int bb = b;
    if (!pressed && button < 64)
      bb = 3;
    int x = col + 1 + 32;
    int y = row + 1 + 32;
    if (x > 255 || y > 255)
      return;
    buf[0] = 0x1B;
    buf[1] = '[';
    buf[2] = 'M';
    buf[3] = (char)(bb + 32);
    buf[4] = (char)x;
    buf[5] = (char)y;
    n = 6;
  }

  if (t->response_len + n <= (int)sizeof(t->response)) {
    memcpy(&t->response[t->response_len], buf, n);
    t->response_len += n;
  }
}


// ============================================================================
// Tema claro / oscuro
// ============================================================================
static uint32_t remap_color(uint32_t c, const uint32_t *from, uint32_t from_fg,
                            uint32_t from_bg, const uint32_t *to,
                            uint32_t to_fg, uint32_t to_bg) {
  c &= 0x00FFFFFF;
  if (c == from_bg)
    return to_bg;
  if (c == from_fg)
    return to_fg;
  for (int i = 0; i < 16; i++)
    if (c == from[i])
      return to[i];
  return c; // color de 256/truecolor: se deja
}

static void remap_cells(cell_t *cells, size_t n, const uint32_t *from,
                        uint32_t ffg, uint32_t fbg, const uint32_t *to,
                        uint32_t tfg, uint32_t tbg) {
  if (!cells)
    return;
  for (size_t i = 0; i < n; i++) {
    cells[i].fg = remap_color(cells[i].fg, from, ffg, fbg, to, tfg, tbg);
    cells[i].bg = remap_color(cells[i].bg, from, ffg, fbg, to, tfg, tbg);
  }
}

// Cambia el modo y reasigna los colores del contenido ya escrito.
void terminal_set_theme(terminal_t *t, int light) {
  light = light ? 1 : 0;
  if (light == g_theme_light)
    return;
  uint32_t from[16], ffg = g_def_fg, fbg = g_def_bg;
  for (int i = 0; i < 16; i++)
    from[i] = PALETTE[i];
  const uint32_t *to = light ? PALETTE_LIGHT : PALETTE_DARK;
  uint32_t tfg = light ? DEF_FG_LIGHT : DEF_FG_DARK;
  uint32_t tbg = light ? DEF_BG_LIGHT : DEF_BG_DARK;
  remap_cells(t->primary.cells, (size_t)t->primary.alloc_rows * t->primary.alloc_cols, from, ffg, fbg, to, tfg, tbg);
  remap_cells(t->alternate.cells, (size_t)t->alternate.alloc_rows * t->alternate.alloc_cols, from, ffg, fbg, to, tfg, tbg);
  if (t->history)
    remap_cells(t->history, (size_t)t->history_size * (size_t)g_hist_cols, from, ffg, fbg, to, tfg, tbg);
  t->cur_fg = remap_color(t->cur_fg, from, ffg, fbg, to, tfg, tbg);
  t->cur_bg = remap_color(t->cur_bg, from, ffg, fbg, to, tfg, tbg);
  t->s_fg = remap_color(t->s_fg, from, ffg, fbg, to, tfg, tbg);
  t->s_bg = remap_color(t->s_bg, from, ffg, fbg, to, tfg, tbg);
  for (int i = 0; i < 16; i++)
    PALETTE[i] = to[i];
  g_def_fg = tfg;
  g_def_bg = tbg;
  g_theme_light = light;
  dirty_mark(t, 0, 0);
  dirty_mark(t, t->primary.cols - 1, t->primary.rows - 1);
}

static uint32_t term_default_bg(void) { return g_def_bg; }
