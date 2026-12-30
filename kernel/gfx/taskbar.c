#include "uiprefs.h"
#include "taskbar.h"
#include "../heap.h"
#include "../string.h"
#include "font_aa.h"
#include "font_manager.h"
#include "rtc.h"
#include "theme.h"

// Variables estáticas internas de la taskbar
static taskbar_item_t *taskbar_items = NULL;
static uint32_t next_item_id = 1;
static char clock_time_buffer[20]; // "HH:MM:SS" o "3:05:09 p. m."
static char clock_date_buffer[11]; // DD/MM/YYYY + nullo
static char clock_menubar_buffer[40]; // "vie 24 oct 2026" (UTF-8)

typedef struct {
  int advance_w;
  int ink_x0;
  int ink_y0;
  int ink_x1;
  int ink_y1;
  int ink_w;
  int ink_h;
} taskbar_text_metrics_t;

typedef struct {
  const font_aa_t *icon_font;
  const font_aa_t *label_font;
  const font_aa_t *clock_font;
} taskbar_fonts_t;

typedef struct {
  taskbar_text_metrics_t icon_metrics;
  taskbar_text_metrics_t label_metrics;
  int has_start_icon;
  int has_symbol;
  int has_label;
  int icon_w;
  int icon_h;
  int label_w;
  int label_h;
  int content_w;
  int content_h;
  int item_w;
} taskbar_item_layout_t;

static int taskbar_max(int a, int b) { return (a > b) ? a : b; }

// Actualiza el reloj leyendo del RTC y formatea hora y fecha.
// Forward declarations for functions used in taskbar_hit_test
static taskbar_fonts_t taskbar_get_fonts(void);
static int taskbar_items_block_width(taskbar_fonts_t fonts, int *out_count);
static int taskbar_clock_area_width(taskbar_fonts_t fonts);
static taskbar_item_layout_t taskbar_measure_item(taskbar_item_t *item,
                                                  taskbar_fonts_t fonts);

static size_t clk_put(char *o, size_t n, size_t cap, const char *s) {
  while (s && *s && n < cap - 1)
    o[n++] = *s++;
  o[n] = 0;
  return n;
}
static size_t clk_num(char *o, size_t n, size_t cap, int v, int two) {
  char t[8];
  int k = 0;
  if (v >= 1000) {
    t[k++] = (char)('0' + v / 1000 % 10);
    t[k++] = (char)('0' + v / 100 % 10);
  }
  if (two || v >= 10)
    t[k++] = (char)('0' + v / 10 % 10);
  t[k++] = (char)('0' + v % 10);
  t[k] = 0;
  return clk_put(o, n, cap, t);
}

/* Hora y fecha locales (zona horaria de Configuracion) con lo que pida la
 * barra superior: segundos, 12/24 h, dia de la semana, fecha y año. */
void taskbar_refresh_clock(void) {
  rtc_datetime_t now;
  if (!local_read_datetime(&now))
    return;
  rtc_format_date(&now, clock_date_buffer, sizeof(clock_date_buffer));
  uint32_t fl = g_uip_bar;

  char *o = clock_time_buffer;
  size_t n = 0, cap = sizeof(clock_time_buffer);
  int h = now.hour;
  if (fl & UIP_BAR_12H) {
    int h12 = h % 12 ? h % 12 : 12;
    n = clk_num(o, n, cap, h12, 0);
  } else {
    n = clk_num(o, n, cap, h, 1);
  }
  n = clk_put(o, n, cap, ":");
  n = clk_num(o, n, cap, now.minute, 1);
  if (fl & UIP_BAR_SECONDS) {
    n = clk_put(o, n, cap, ":");
    n = clk_num(o, n, cap, now.second, 1);
  }
  if (fl & UIP_BAR_12H)
    n = clk_put(o, n, cap, h < 12 ? " a. m." : " p. m.");

  /* Formato de la barra de menús de macOS en español: "vie 24 oct". */
  static const char *const k_wday[] = {"dom", "lun", "mar", "mié",
                                       "jue", "vie", "sáb"};
  static const char *const k_mon[] = {"ene", "feb", "mar", "abr",
                                      "may", "jun", "jul", "ago",
                                      "sept", "oct", "nov", "dic"};
  clock_menubar_buffer[0] = '\0';
  if (now.month < 1 || now.month > 12 || now.day < 1 || now.day > 31)
    return;
  /* Día de la semana (Sakamoto). */
  static const int k_t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  int y = now.year - (now.month < 3);
  int wd = (y + y / 4 - y / 100 + y / 400 + k_t[now.month - 1] + now.day) % 7;
  o = clock_menubar_buffer;
  n = 0;
  cap = sizeof(clock_menubar_buffer);
  if (fl & UIP_BAR_WEEKDAY)
    n = clk_put(o, n, cap, k_wday[wd]);
  if (fl & UIP_BAR_DATE) {
    if (n)
      n = clk_put(o, n, cap, " ");
    n = clk_num(o, n, cap, now.day, 0);
    n = clk_put(o, n, cap, " ");
    n = clk_put(o, n, cap, k_mon[now.month - 1]);
    if (fl & UIP_BAR_YEAR) {
      n = clk_put(o, n, cap, " ");
      n = clk_num(o, n, cap, now.year, 0);
    }
  }
}

const char *taskbar_clock_time_str(void) { return clock_time_buffer; }
const char *taskbar_clock_date_str(void) { return clock_date_buffer; }
const char *taskbar_clock_menubar_date_str(void) {
  return clock_menubar_buffer;
}

taskbar_item_t *taskbar_add_item_bmp(taskbar_item_type_t type,
                                     const char *label, tar_node_t *bmp_file,
                                     void (*on_click)(taskbar_item_t *)) {
  // Si ya existe un ítem del tipo START_BTN, lo actualizamos en lugar de
  // duplicarlo
  if (type == TASKBAR_ITEM_START_BTN && taskbar_items) {
    taskbar_item_t *curr = taskbar_items;
    while (curr) {
      if (curr->type == TASKBAR_ITEM_START_BTN) {
        curr->icon_bmp_node = bmp_file;
        if (on_click)
          curr->on_click = on_click;
        int i = 0;
        while (label && label[i] && i < 31) {
          curr->label[i] = label[i];
          i++;
        }
        curr->label[i] = '\0';
        // [FIX] Igual que abajo: si nos pasan un bmp_file, hay que
        // decodificarlo YA en la cache, o el item se queda con
        // has_icon_cache=0 e icon_bmp_node!=NULL (el estado "roto" que
        // taskbar_render tenía que parchear en tiempo de render).
        if (bmp_file) {
          for (int i2 = 0; i2 < 20 * 20; i2++)
            curr->icon_cache[i2] = 0;
          curr->has_icon_cache =
              (bmp_draw_icon_scaled(bmp_file, curr->icon_cache, 20, 20) == 0);
        } else {
          curr->has_icon_cache = 0;
        }
        return curr;
      }
      curr = curr->next;
    }
  }

  // TODO SMP (Fase 5): taskbar_items es una lista global sin lock. Con
  // SMP, dos CPUs podrían añadir/quitar items a la vez. Añadir spinlock.
  taskbar_item_t *item = taskbar_add_item(type, label, "", 0, on_click);
  if (item) {
    item->icon_bmp_node = bmp_file;
    if (bmp_file) {
      for (int i = 0; i < 20 * 20; i++)
        item->icon_cache[i] = 0;
      item->has_icon_cache =
          (bmp_draw_icon_scaled(bmp_file, item->icon_cache, 20, 20) == 0);
    } else {
      item->has_icon_cache = 0;
    }
  }
  return item;
}

// Establece el ítem activo de la taskbar (por puntero)
void taskbar_set_active_item(taskbar_item_t *item) {
  // Desactivar todos los ítems
  taskbar_item_t *curr = taskbar_items;
  while (curr) {
    curr->is_active = 0;
    curr = curr->next;
  }
  // Activar el ítem proporcionado (si no es NULL)
  if (item) {
    item->is_active = 1;
  }
  // Dañar el área de la taskbar para que se vuelva a dibujar
  // Nota: Esta función se llama desde el hilo del compositor, así que podemos
  // invalidar directamente el área de la taskbar.
  // Usamos las variables externas del compositor (fb_width, fb_height) mediante
  // una llamada a taskbar_get_bounds y luego invalidamos un rectángulo
  // ligeramente mayor para incluir el efecto de sombra. Sin embargo, no tenemos
  // acceso a fb_width y fb_height aquí. En su lugar, dejaremos que el llamador
  // (compositor_focus_window) se encargue de invalidar. Alternativamente,
  // podemos hacer que esta función devuelva un rectángulo de daño, pero para
  // simplificar, asumiremos que el llamador ya sabe que debe invalidar. En el
  // plan, el llamador invalidará la pantalla/taskbar.
}

// Busca el ítem de taskbar bajo las coordenadas (x, y) relativas a la pantalla.
// Devuelve NULL si no hay ningún ítem en esa posición.
taskbar_item_t *taskbar_hit_test(int screen_x, int screen_y, int screen_w,
                                 int screen_h) {
  // Usamos las mismas fuentes y métricas que en el render para lograr
  // coherencia.
  taskbar_fonts_t fonts = taskbar_get_fonts();
  if (!fonts.icon_font || !fonts.label_font || !fonts.clock_font)
    return NULL;

  rect_t bar_rect = taskbar_get_bounds(screen_w, screen_h);
  int item_y = bar_rect.y + (TASKBAR_BAR_H - TASKBAR_ITEM_H) / 2;

  // Si el punto está fuera de la barra verticalmente, no hay hit.
  if (screen_y < item_y || screen_y >= item_y + TASKBAR_ITEM_H) {
    return NULL;
  }

  int item_count = 0;
  int items_w = taskbar_items_block_width(fonts, &item_count);
  int clock_area_w = taskbar_clock_area_width(fonts);
  int clock_area_x = screen_w - TASKBAR_BAR_PADDING_X - clock_area_w;
  int centered_x = (screen_w - items_w) / 2;
  int max_items_x = clock_area_x - TASKBAR_CLOCK_GAP - items_w;
  int current_x = centered_x;

  if (current_x < TASKBAR_BAR_PADDING_X)
    current_x = TASKBAR_BAR_PADDING_X;
  if (item_count > 0 && current_x > max_items_x)
    current_x = max_items_x;
  if (current_x < TASKBAR_BAR_PADDING_X)
    current_x = TASKBAR_BAR_PADDING_X;

  taskbar_item_t *curr = taskbar_items;
  while (curr) {
    taskbar_item_layout_t layout = taskbar_measure_item(curr, fonts);
    rect_t item_rect = {current_x, item_y, layout.item_w, TASKBAR_ITEM_H};
    if (screen_x >= item_rect.x && screen_x < item_rect.x + item_rect.w) {
      // Hit! El punto está dentro del rectángulo del ítem (en Y ya lo
      // comprobamos).
      return curr;
    }
    current_x += layout.item_w + TASKBAR_ITEM_GAP;
    curr = curr->next;
  }

  // También podríamos comprobar el área del reloj, pero no tiene ítems
  // asociados.
  return NULL;
}

static int taskbar_min(int a, int b) { return (a < b) ? a : b; }

static taskbar_fonts_t taskbar_get_fonts(void) {
  taskbar_fonts_t fonts;
  fonts.icon_font = font_manager_get(FONT_ID_MONO_BOLD);
  fonts.label_font = font_manager_get(FONT_ID_MAIN_BOLD);
  fonts.clock_font = font_manager_get(FONT_ID_MONO_BOLD);

  if (!fonts.label_font)
    fonts.label_font = fonts.icon_font;
  if (!fonts.clock_font)
    fonts.clock_font = fonts.icon_font;
  if (!fonts.icon_font)
    fonts.icon_font = fonts.label_font;
  return fonts;
}

/**
 * Calcula la caja visible real de una cadena con la fuente AA usada.
 * El advance se conserva para contenido sin píxeles visibles (p.ej. espacios),
 * pero el centrado usa ink_* para que bearing_x/bearing_y no desplacen el
 * texto.
 */
static taskbar_text_metrics_t taskbar_measure_text(const font_aa_t *font,
                                                   const char *text) {
  taskbar_text_metrics_t m = {0, 0, 0, 0, 0, 0, 0};
  if (!font || !text || !text[0])
    return m;

  int cur_x = 0;
  int has_ink = 0;
  int min_x = 0, min_y = 0, max_x = 0, max_y = 0;

  while (*text) {
    unsigned char c = (unsigned char)*text;
    if (c < 128) {
      const glyph_aa_t *g = &font->glyphs[c];
      if (g->bitmap && g->width > 0 && g->height > 0) {
        int gx0 = cur_x + g->bearing_x;
        int gy0 = font->height - g->bearing_y;
        int gx1 = gx0 + g->width;
        int gy1 = gy0 + g->height;

        if (!has_ink) {
          min_x = gx0;
          min_y = gy0;
          max_x = gx1;
          max_y = gy1;
          has_ink = 1;
        } else {
          min_x = taskbar_min(min_x, gx0);
          min_y = taskbar_min(min_y, gy0);
          max_x = taskbar_max(max_x, gx1);
          max_y = taskbar_max(max_y, gy1);
        }
      }
      cur_x += g->advance;
    }
    text++;
  }

  m.advance_w = cur_x;
  if (has_ink) {
    m.ink_x0 = min_x;
    m.ink_y0 = min_y;
    m.ink_x1 = max_x;
    m.ink_y1 = max_y;
    m.ink_w = max_x - min_x;
    m.ink_h = max_y - min_y;
  } else if (cur_x > 0) {
    m.ink_x0 = 0;
    m.ink_y0 = 0;
    m.ink_x1 = cur_x;
    m.ink_y1 = font->height;
    m.ink_w = cur_x;
    m.ink_h = font->height;
  }

  return m;
}

static int taskbar_metric_width(taskbar_text_metrics_t m) {
  return (m.ink_w > 0) ? m.ink_w : m.advance_w;
}

static int taskbar_text_width(const font_aa_t *font, const char *text) {
  return taskbar_metric_width(taskbar_measure_text(font, text));
}

static void taskbar_draw_text_centered(uint32_t *dst, int stride, rect_t clip,
                                       int center_x, int center_y,
                                       const char *text, uint32_t color,
                                       font_id_t font_id, const font_aa_t *font,
                                       taskbar_text_metrics_t metrics) {
  if (!text || !text[0] || !font)
    return;

  int tx = center_x - (metrics.ink_x0 + metrics.ink_x1) / 2;
  int ty = center_y - (metrics.ink_y0 + metrics.ink_y1) / 2;

  // Sombra de 1px para que iconos/textos finos no se pierdan sobre el Mica.
  gfx_draw_string(dst, stride, clip, tx, ty + 1, text, 0x78000000, font_id);
  gfx_draw_string(dst, stride, clip, tx, ty, text, color, font_id);
}

static void taskbar_draw_start_icon(uint32_t *dst, int stride, rect_t clip,
                                    int left, int center_y, uint32_t color) {
  int top = center_y - TASKBAR_START_ICON_SIZE / 2;
  int sq = TASKBAR_START_ICON_SQ;
  int gap = TASKBAR_START_ICON_GAP;

  gfx_fill_rounded_rect(dst, stride, clip, (rect_t){left, top, sq, sq}, 2,
                        color);
  gfx_fill_rounded_rect(dst, stride, clip,
                        (rect_t){left + sq + gap, top, sq, sq}, 2, color);
  gfx_fill_rounded_rect(dst, stride, clip,
                        (rect_t){left, top + sq + gap, sq, sq}, 2, color);
  gfx_fill_rounded_rect(dst, stride, clip,
                        (rect_t){left + sq + gap, top + sq + gap, sq, sq}, 2,
                        color);
}

static taskbar_item_layout_t taskbar_measure_item(taskbar_item_t *item,
                                                  taskbar_fonts_t fonts) {
  taskbar_item_layout_t layout;
  layout.icon_metrics = (taskbar_text_metrics_t){0, 0, 0, 0, 0, 0, 0};
  layout.label_metrics = (taskbar_text_metrics_t){0, 0, 0, 0, 0, 0, 0};
  layout.has_start_icon = 0;
  layout.has_symbol = 0;
  layout.has_label = 0;
  layout.icon_w = 0;
  layout.icon_h = 0;
  layout.label_w = 0;
  layout.label_h = 0;
  layout.content_w = 0;
  layout.content_h = 0;
  layout.item_w = TASKBAR_ITEM_MIN_W;

  if (!item)
    return layout;

  // Prioridad: Icono BMP -> Icono vectorial Start -> Símbolo de texto
  if (item->icon_bmp_node) {
    layout.icon_w = 20;
    layout.icon_h = 20;
  } else if (item->type == TASKBAR_ITEM_START_BTN) {
    layout.has_start_icon = 1;
    layout.icon_w = TASKBAR_START_ICON_SIZE;
    layout.icon_h = TASKBAR_START_ICON_SIZE;
  } else if (item->icon_symbol[0]) {
    layout.has_symbol = 1;
    layout.icon_metrics =
        taskbar_measure_text(fonts.icon_font, item->icon_symbol);
    layout.icon_w = taskbar_metric_width(layout.icon_metrics);
    layout.icon_h = layout.icon_metrics.ink_h;
  }

  if (item->label[0]) {
    layout.has_label = 1;
    layout.label_metrics = taskbar_measure_text(fonts.label_font, item->label);
    layout.label_w = taskbar_metric_width(layout.label_metrics);
    layout.label_h = layout.label_metrics.ink_h;
  }

  if (layout.icon_w > 0)
    layout.content_w += layout.icon_w;
  if (layout.label_w > 0) {
    if (layout.content_w > 0)
      layout.content_w += TASKBAR_CONTENT_GAP;
    layout.content_w += layout.label_w;
  }

  layout.content_h = taskbar_max(layout.icon_h, layout.label_h);
  if (layout.content_w <= 0) {
    layout.content_w = TASKBAR_START_ICON_SIZE;
    layout.content_h = TASKBAR_START_ICON_SIZE;
  }

  if (item->width > 0) {
    layout.item_w = item->width;
  } else {
    layout.item_w = layout.content_w + TASKBAR_ITEM_PADDING_X * 2;
    layout.item_w = taskbar_max(layout.item_w, TASKBAR_ITEM_MIN_W);
  }

  return layout;
}

static int taskbar_items_block_width(taskbar_fonts_t fonts, int *out_count) {
  int width = 0;
  int count = 0;
  taskbar_item_t *curr = taskbar_items;

  while (curr) {
    taskbar_item_layout_t layout = taskbar_measure_item(curr, fonts);
    if (count > 0)
      width += TASKBAR_ITEM_GAP;
    width += layout.item_w;
    count++;
    curr = curr->next;
  }

  if (out_count)
    *out_count = count;
  return width;
}

static int taskbar_clock_area_width(taskbar_fonts_t fonts) {
  int time_w = taskbar_text_width(fonts.clock_font, clock_time_buffer);
  int date_w = taskbar_text_width(fonts.clock_font, clock_date_buffer);
  int clock_w = taskbar_max(time_w, date_w);
  return taskbar_max(TASKBAR_CLOCK_MIN_W,
                     clock_w + TASKBAR_CLOCK_PADDING_X * 2);
}

rect_t taskbar_get_bounds(int screen_w, int screen_h) {
  int y = screen_h - TASKBAR_BAR_H - TASKBAR_BAR_MARGIN_BOTTOM;
  return (rect_t){0, y, screen_w, TASKBAR_BAR_H};
}

void taskbar_init(void) {
  taskbar_items = NULL;
  // Sin botón Start: el escritorio es estilo macOS (Dock + barra de menús).
  // Inicializar buffers de reloj
  clock_time_buffer[0] = '\0';
  clock_date_buffer[0] = '\0';
  taskbar_refresh_clock();
}

taskbar_item_t *taskbar_add_item_custom_width(
    taskbar_item_type_t type, const char *label, const char *symbol,
    uint32_t color, int explicit_width, void (*on_click)(taskbar_item_t *)) {
  taskbar_item_t *item = (taskbar_item_t *)kmalloc(sizeof(taskbar_item_t));
  if (!item)
    return NULL;

  // [FIX] kmalloc no zeroa. Sin esto, has_icon_cache/icon_bmp_node/icon_cache
  // arrancan con basura del heap y taskbar_render elige un branch al azar
  // entre "blit de basura", "draw BMP aleatorio" o "no dibujar".
  memset(item, 0, sizeof(*item));

  item->id = next_item_id++;
  item->type = type;
  item->icon_color = color;
  item->is_active = 0;
  item->width = explicit_width; // 0 para automático, >0 para explícito
  item->on_click = on_click;
  item->next = NULL;
  item->hover_t = 0;
  item->is_hovered = 0;
  item->dock_icon = NULL;
  item->dock_icon_state = 0;

  int i = 0;
  while (label && label[i] && i < 31) {
    item->label[i] = label[i];
    i++;
  }
  item->label[i] = '\0';

  i = 0;
  while (symbol && symbol[i] && i < 7) {
    item->icon_symbol[i] = symbol[i];
    i++;
  }
  item->icon_symbol[i] = '\0';

  if (!taskbar_items) {
    taskbar_items = item;
  } else {
    taskbar_item_t *curr = taskbar_items;
    while (curr->next)
      curr = curr->next;
    curr->next = item;
  }
  return item;
}

taskbar_item_t *taskbar_add_item(taskbar_item_type_t type, const char *label,
                                 const char *symbol, uint32_t color,
                                 void (*on_click)(taskbar_item_t *)) {
  return taskbar_add_item_custom_width(
      type, label, symbol, color, 0,
      on_click); // width = 0 activa auto-sizing y auto-centering
}

void taskbar_remove_item(uint32_t id) {
  taskbar_item_t *curr = taskbar_items;
  taskbar_item_t *prev = NULL;
  while (curr) {
    if (curr->id == id) {
      if (prev)
        prev->next = curr->next;
      else
        taskbar_items = curr->next;
      // Free the item
      if (curr->dock_icon)
        kfree(curr->dock_icon);
      kfree(curr);
      return;
    }
    prev = curr;
    curr = curr->next;
  }
}

void taskbar_render(uint32_t *dst, int stride, rect_t clip, int screen_w,
                    int screen_h) {
  taskbar_fonts_t fonts = taskbar_get_fonts();
  if (!fonts.icon_font || !fonts.label_font || !fonts.clock_font)
    return;

  rect_t bar_rect = taskbar_get_bounds(screen_w, screen_h);
  int item_y = bar_rect.y + (TASKBAR_BAR_H - TASKBAR_ITEM_H) / 2;

  /* --- Fondo de la barra: gradiente vertical sutil (Mica) --- */
  uint32_t bar_top = AURORA_TASKBAR_BG;
  uint32_t bar_bot = 0xE8151520;
  gfx_gradient_rect_v(dst, stride, clip, bar_rect, bar_top, bar_bot);

  /* Línea de luz superior */
  gfx_blend_rect(dst, stride, clip, (rect_t){0, bar_rect.y, screen_w, 1},
                 AURORA_TASKBAR_TOPLIGHT);
  /* Segunda línea (por dentro, oscura) */
  gfx_blend_rect(dst, stride, clip, (rect_t){0, bar_rect.y + 1, screen_w, 1},
                 0x10000000);

  int item_count = 0;
  int items_w = taskbar_items_block_width(fonts, &item_count);
  int clock_area_w = taskbar_clock_area_width(fonts);
  int clock_area_x = screen_w - TASKBAR_BAR_PADDING_X - clock_area_w;
  int centered_x = (screen_w - items_w) / 2;
  int max_items_x = clock_area_x - TASKBAR_CLOCK_GAP - items_w;
  int current_x = centered_x;

  if (current_x < TASKBAR_BAR_PADDING_X)
    current_x = TASKBAR_BAR_PADDING_X;
  if (item_count > 0 && current_x > max_items_x)
    current_x = max_items_x;
  if (current_x < TASKBAR_BAR_PADDING_X)
    current_x = TASKBAR_BAR_PADDING_X;

  taskbar_item_t *curr = taskbar_items;

  while (curr) {
    taskbar_item_layout_t layout = taskbar_measure_item(curr, fonts);
    rect_t item_rect = {current_x, item_y, layout.item_w, TASKBAR_ITEM_H};
    int center_x = current_x + layout.item_w / 2;
    int center_y = item_y + TASKBAR_ITEM_H / 2;

    /* --- Fondo del item con hover animado --- */
    uint32_t base_a =
        curr->is_active ? TASKBAR_ACTIVE_ALPHA : TASKBAR_INACTIVE_ALPHA;
    int hv = curr->hover_t;
    if (hv < 0)
      hv = 0;
    if (hv > 256)
      hv = 256;
    uint32_t a =
        base_a +
        (uint32_t)(((int)TASKBAR_HOVER_ALPHA - (int)base_a) * hv) / 256;

    gfx_fill_rounded_rect(dst, stride, clip, item_rect, TASKBAR_ITEM_RADIUS,
                          (a << 24) | 0x00FFFFFF);

    if (curr->is_active) {
      gfx_draw_rounded_border(dst, stride, clip, item_rect, TASKBAR_ITEM_RADIUS,
                              0x18FFFFFF);
    }

    int content_x = current_x + (layout.item_w - layout.content_w) / 2;

    /* --- Icono --- */
    if (curr->has_icon_cache) {
      gfx_bit_blat(dst, stride, curr->icon_cache, 20, clip, content_x,
                   center_y - 10, 20, 20);
      content_x += 20;
      if (layout.has_label && layout.label_w > 0)
        content_x += TASKBAR_CONTENT_GAP;
    } else if (curr->icon_bmp_node) {
      for (int i = 0; i < 20 * 20; i++)
        curr->icon_cache[i] = 0;
      curr->has_icon_cache =
          (bmp_draw_icon_scaled(curr->icon_bmp_node, curr->icon_cache, 20,
                                20) == 0);
      gfx_bit_blat(dst, stride, curr->icon_cache, 20, clip, content_x,
                   center_y - 10, 20, 20);
      content_x += 20;
      if (layout.has_label && layout.label_w > 0)
        content_x += TASKBAR_CONTENT_GAP;
    } else if (layout.has_start_icon) {
      /* Logo Start: 4 cuadrados. Azul (principal), blanco, 2 grises. */
      int sz = TASKBAR_START_ICON_SQ;
      int gap = TASKBAR_START_ICON_GAP;
      int left = content_x;
      int top = center_y - TASKBAR_START_ICON_SIZE / 2;

      uint32_t c_blue = 0xFF3B82F6;  /* azul */
      uint32_t c_white = 0xFFFFFFFF; /* blanco */
      uint32_t c_gray = 0xFF808090;  /* gris medio */

      gfx_fill_rounded_rect(dst, stride, clip, (rect_t){left, top, sz, sz}, 2,
                            c_blue);
      gfx_fill_rounded_rect(dst, stride, clip,
                            (rect_t){left + sz + gap, top, sz, sz}, 2, c_white);
      gfx_fill_rounded_rect(dst, stride, clip,
                            (rect_t){left, top + sz + gap, sz, sz}, 2, c_gray);
      gfx_fill_rounded_rect(dst, stride, clip,
                            (rect_t){left + sz + gap, top + sz + gap, sz, sz},
                            2, c_gray);

      content_x += TASKBAR_START_ICON_SIZE;
      if (layout.has_label && layout.label_w > 0)
        content_x += TASKBAR_CONTENT_GAP;
    } else if (layout.has_symbol && layout.icon_w > 0) {
      taskbar_draw_text_centered(
          dst, stride, clip, content_x + layout.icon_w / 2, center_y,
          curr->icon_symbol, curr->icon_color, FONT_ID_MONO_BOLD,
          fonts.icon_font, layout.icon_metrics);
      content_x += layout.icon_w;
      if (layout.has_label && layout.label_w > 0)
        content_x += TASKBAR_CONTENT_GAP;
    }

    /* --- Etiqueta --- */
    if (layout.has_label && layout.label_w > 0) {
      taskbar_draw_text_centered(
          dst, stride, clip, content_x + layout.label_w / 2, center_y,
          curr->label, AURORA_TEXT_PRIMARY, FONT_ID_MAIN_BOLD, fonts.label_font,
          layout.label_metrics);
    }

    /* --- Indicador inferior de app activa --- */
    if (curr->is_active) {
      int ind_w = 16;
      int ind_h = 3;
      int ind_x = center_x - ind_w / 2;
      int ind_y = bar_rect.y + TASKBAR_BAR_H - 5;
      gfx_fill_rounded_rect(dst, stride, clip,
                            (rect_t){ind_x, ind_y, ind_w, ind_h}, 2,
                            0xFFFFFFFF);
    }

    current_x += layout.item_w + TASKBAR_ITEM_GAP;
    curr = curr->next;
  }

  /* --- Reloj --- */
  gfx_blend_rect(dst, stride, clip,
                 (rect_t){clock_area_x - TASKBAR_CLOCK_GAP / 2, bar_rect.y + 9,
                          TASKBAR_SEPARATOR_W, TASKBAR_BAR_H - 18},
                 0x22FFFFFF);

  rect_t clock_rect = {clock_area_x, item_y, clock_area_w, TASKBAR_ITEM_H};
  gfx_fill_rounded_rect(dst, stride, clip, clock_rect, TASKBAR_ITEM_RADIUS,
                        0x04FFFFFF);

  taskbar_text_metrics_t time_metrics =
      taskbar_measure_text(fonts.clock_font, clock_time_buffer);
  taskbar_text_metrics_t date_metrics =
      taskbar_measure_text(fonts.clock_font, clock_date_buffer);
  int clock_center_x = clock_area_x + clock_area_w / 2;
  int time_y = bar_rect.y + TASKBAR_BAR_H / 2 - 6;
  int date_y = bar_rect.y + TASKBAR_BAR_H / 2 + 6;
  taskbar_draw_text_centered(dst, stride, clip, clock_center_x, time_y,
                             clock_time_buffer, 0xFFEEEEF5, FONT_ID_MONO_BOLD,
                             fonts.clock_font, time_metrics);
  taskbar_draw_text_centered(dst, stride, clip, clock_center_x, date_y,
                             clock_date_buffer, 0xCCDDDDE8, FONT_ID_MONO_BOLD,
                             fonts.clock_font, date_metrics);
}

void taskbar_remove_item_ptr(taskbar_item_t *item) {
  if (!item)
    return;
  taskbar_item_t *curr = taskbar_items;
  taskbar_item_t *prev = NULL;
  while (curr) {
    if (curr == item) {
      if (prev)
        prev->next = curr->next;
      else
        taskbar_items = curr->next;
      if (curr->dock_icon)
        kfree(curr->dock_icon);
      kfree(curr);
      return;
    }
    prev = curr;
    curr = curr->next;
  }
}

void taskbar_set_hover(taskbar_item_t *item, int hovered) {
  if (!item)
    return;
  item->is_hovered = hovered ? 1 : 0;
}

int taskbar_tick_hover(int dt_ms) {
  int step = (256 * dt_ms) / 90;
  if (step < 4)
    step = 4;

  int changed = 0;
  taskbar_item_t *it = taskbar_items;
  while (it) {
    if (it->is_hovered && it->hover_t < 256) {
      it->hover_t += step;
      if (it->hover_t > 256)
        it->hover_t = 256;
      changed = 1;
    } else if (!it->is_hovered && it->hover_t > 0) {
      it->hover_t -= step;
      if (it->hover_t < 0)
        it->hover_t = 0;
      changed = 1;
    }
    it = it->next;
  }
  return changed;
}

rect_t taskbar_item_get_bounds(taskbar_item_t *item, int screen_w,
                               int screen_h) {
  if (!item)
    return (rect_t){0, 0, 0, 0};

  taskbar_fonts_t fonts = taskbar_get_fonts();
  rect_t bar_rect = taskbar_get_bounds(screen_w, screen_h);
  int item_y = bar_rect.y + (TASKBAR_BAR_H - TASKBAR_ITEM_H) / 2;

  int item_count = 0;
  int items_w = taskbar_items_block_width(fonts, &item_count);
  int clock_area_w = taskbar_clock_area_width(fonts);
  int clock_area_x = screen_w - TASKBAR_BAR_PADDING_X - clock_area_w;
  int centered_x = (screen_w - items_w) / 2;
  int max_items_x = clock_area_x - TASKBAR_CLOCK_GAP - items_w;
  int current_x = centered_x;

  if (current_x < TASKBAR_BAR_PADDING_X)
    current_x = TASKBAR_BAR_PADDING_X;
  if (item_count > 0 && current_x > max_items_x)
    current_x = max_items_x;
  if (current_x < TASKBAR_BAR_PADDING_X)
    current_x = TASKBAR_BAR_PADDING_X;

  taskbar_item_t *curr = taskbar_items;
  while (curr) {
    taskbar_item_layout_t layout = taskbar_measure_item(curr, fonts);
    if (curr == item) {
      return (rect_t){current_x, item_y, layout.item_w, TASKBAR_ITEM_H};
    }
    current_x += layout.item_w + TASKBAR_ITEM_GAP;
    curr = curr->next;
  }
  return (rect_t){0, 0, 0, 0};
}

taskbar_item_t *taskbar_get_item_at(int sx, int sy, int sw, int sh) {
  return taskbar_hit_test(sx, sy, sw, sh);
}

taskbar_item_t *taskbar_items_head(void) { return taskbar_items; }

int taskbar_has_active_hover(void) {
  taskbar_item_t *it = taskbar_items;
  while (it) {
    if (it->hover_t > 0 && it->hover_t < 256)
      return 1;
    if (it->is_hovered && it->hover_t < 256)
      return 1;
    if (!it->is_hovered && it->hover_t > 0)
      return 1;
    it = it->next;
  }
  return 0;
}