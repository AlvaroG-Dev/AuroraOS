// kernel/gfx/window.h
#pragma once
#include "../spinlock.h"
#include "../tarfs.h"
#include "gfx.h"
#include "taskbar.h"
#include <stdint.h>

#define WIN_FLAGS_FOCUSED (1 << 0)
#define WIN_FLAGS_INACTIVE (1 << 1)
#define WIN_FLAGS_NODECORATION (1 << 2)
#define WIN_FLAGS_MOVABLE (1 << 3)
#define WIN_FLAGS_HIDDEN (1 << 4)
#define WIN_FLAGS_FIXED_SIZE (1 << 5) /* sin redimensionar ni Zoom */
#define WIN_FLAGS_RAW_INPUT (1 << 6)  /* el cliente quiere WINSRV_EV_PTR */
/* Menu/popup de un cliente: sin Dock, sin tomar el foco ni al crearse ni al
 * hacer clic (el cliente sigue recibiendo el puntero). */
#define WIN_FLAGS_POPUP (1 << 7)
/* Pantalla de bloqueo/inicio de sesion (solo root): ventana a pantalla
 * completa y siempre arriba que esconde el Dock y la barra de menus y se
 * queda con todo el teclado y el raton hasta que se cierra. */
#define WIN_FLAGS_LOCK (1 << 8)
/* Panel superpuesto (lanzador Aplicaciones): sin marco, cubre la zona bajo la
 * barra de menus, desenfoca lo que hay debajo (los pixeles ARGB de la app se
 * mezclan encima), aparece y desaparece con un fundido y no es una ventana
 * normal (sin sombra ni genie). El Dock y la barra siguen visibles. */
#define WIN_FLAGS_OVERLAY (1 << 9)
/* Popup con transparencia (menus de Firefox/GTK): el contenido lleva alfa y se
 * mezcla con lo de debajo en vez de darse por opaco. Solo con NODECORATION. */
#define WIN_FLAGS_ALPHA (1 << 10)
/* Popup que ya trae su propia sombra dentro del contenido: sin la de Aurora. */
#define WIN_FLAGS_NOSHADOW (1 << 11)
/* Aparece sin animacion: sustituye a otra ventana (popup que cambia de tamano). */
#define WIN_FLAGS_NOANIM (1 << 12)

#define ALIGN_LEFT (1 << 0)
#define ALIGN_RIGHT (1 << 1)
#define ALIGN_CENTER_H (1 << 2)
#define ALIGN_TOP (1 << 3)
#define ALIGN_BOTTOM (1 << 4)
#define ALIGN_CENTER_V (1 << 5)

#define WIN_ICON_SIZE 18

/* Geometría de los semáforos (relativa a la esquina sup-izq. de la ventana).
 * Toda la geometría de la decoración vive aquí y en window_hit_test(): el
 * compositor ya no contiene números mágicos de la barra de título. */
#define WIN_TL_DIAM 14  /* diámetro del círculo */
#define WIN_TL_PITCH 22 /* distancia entre centros */
#define WIN_TL_X 17     /* x del borde izquierdo del primer círculo */
#define WIN_TL_HIT 20   /* lado de la zona de clic de cada botón */
/* Zona de redimensionado, como en macOS: unos píxeles dentro y fuera del
 * borde, y más larga junto a las esquinas (que son redondas). */
#define WIN_RESIZE_IN 4
#define WIN_RESIZE_IN_TOP 3 /* arriba está la barra de título */
#define WIN_RESIZE_OUT 5
#define WIN_RESIZE_CORNER 16

typedef enum {
  WIN_BTN_NONE = 0,
  WIN_BTN_CLOSE_PRESSED,
  WIN_BTN_MAXIMIZE_PRESSED,
  WIN_BTN_MINIMIZE_PRESSED
} window_btn_state_t;

typedef enum {
  WIN_HIT_NONE = 0, /* fuera de la ventana */
  WIN_HIT_CLIENT,
  WIN_HIT_TITLEBAR,
  WIN_HIT_CLOSE,
  WIN_HIT_MINIMIZE,
  WIN_HIT_MAXIMIZE,
  WIN_HIT_RESIZE_R,
  WIN_HIT_RESIZE_B,
  WIN_HIT_RESIZE_BR,
  WIN_HIT_RESIZE_L,
  WIN_HIT_RESIZE_T,
  WIN_HIT_RESIZE_TL,
  WIN_HIT_RESIZE_TR,
  WIN_HIT_RESIZE_BL
} win_hit_t;

static inline int win_hit_is_resize(win_hit_t h) {
  return h >= WIN_HIT_RESIZE_R && h <= WIN_HIT_RESIZE_BL;
}

typedef struct window {
  uint32_t bar_ref; /* color de fondo de la app con el que se pintó la barra de título */
  int x;
  int y;
  int width;
  int height;
  int content_w;
  int content_h;

  // Dimensiones totales del Surface (incluyendo sombras)
  int surface_w;
  int surface_h;
  uint32_t *surface; // Buffer offscreen precacheado
  int dirty;         // 1 = hay que redibujar TODO (sombra, chrome, contenido)
  int content_dirty; // 1 = solo cambió el contenido (camino barato)
  int content_opaque; // 1 = el contenido es opaco (Firefox, Wine...): el cristal solo en la barra de título

  uint32_t flags;
  uint32_t menu_caps; /* MENU_CAP_* que declara la app (ASYS_WIN_SET_MENU) */
  uint8_t cursor; /* cursor_shape_t sobre el area de cliente (por defecto flecha) */
  int z_order;

  char title[64];
  tar_node_t *icon_bmp_node;
  uint32_t icon_cache[WIN_ICON_SIZE * WIN_ICON_SIZE]; /* legado, sin usar */
  int has_icon_cache; /* 1 = la ventana tiene icono BMP asignado */
  char icon_symbol[8];
  uint32_t icon_bg_color;
  const uint32_t *icon_buffer;
  taskbar_item_t *taskbar_item;

  uint32_t *content_buffer;
  /* Píxeles que caben en cada buffer. Al redimensionar en vivo se reservan con
   * holgura y el contenido alterna entre content_buffer y content_spare: así
   * arrastrar un borde no pide memoria en cada fotograma. */
  size_t content_cap, surface_cap, spare_cap;
  uint32_t *content_spare;
  // Protege el intercambio de content_buffer/content_w/h en window_resize
  // frente a winsrv_blit (que corre en otra CPU), y content_dmg. Orden de
  // locks: winsrv_lock -> content_lock.
  spinlock_t content_lock;
  // Parte del contenido (coordenadas del content_buffer) que cambió desde el
  // último redibujado. Solo se recompone esa zona de la superficie: el
  // parpadeo del cursor del terminal ya no repinta la ventana entera.
  rect_t content_dmg;
  // Parte de la decoración (coordenadas de la superficie) que hay que
  // redibujar: el hover de los semáforos no repinta la sombra ni el resto.
  rect_t chrome_dmg;

  struct window *next;
  struct window *prev;

  /* Estado de animación */
  int anim_state;      // WIN_ANIM_*
  int anim_t;          // 0..256 (progreso)
  int anim_alpha;      // 0..255
  int anim_dy;         // offset vertical durante animación
  int anim_scale;      // 0..256: escala de la superficie (abrir/cerrar)
  int pending_destroy; // 1 = al terminar anim, destruir
  rect_t genie_to;     // icono del Dock destino del efecto genie
  int minimized;       // 1 = oculta por minimizar (vuelve con genie)
  // Rectángulo de pantalla que ocupaba la ventana en el último frame
  // compuesto. Con él se invalida exactamente lo que deja al animarse.
  rect_t last_vis;

  /* Hover sobre los semáforos. hover_controls = el cursor está sobre el
   * grupo (muestra los glifos). hover_btn: 0 ninguno, 1 min, 2 max, 3 cerrar.
   * pressed_btn: botón pulsado (mismos valores), se dibuja oscurecido. */
  int hover_btn;
  int hover_controls;
  int pressed_btn;

  /* Maximizado / restauración */
  int maximized;
  int solid_x0, solid_x1, solid_y0, solid_y1; /* contenido que no se vuelve cristal */
  int min_w, min_h; /* tamaño exterior mínimo pedido por la app (0 = el general) */
  int tiled; /* ocupa media pantalla (arrastrada a un borde); restore_* guarda su tamaño */
  int pending_max; // 0 = ninguna, 1 = maximizar, 2 = restaurar al acabar la anim
  int restore_x, restore_y, restore_w, restore_h;
  int pending_w, pending_h; /* tamaño pedido por la app durante una animación */

  /* Diálogos: `parent` es la ventana de la que cuelga (siempre debajo de esta).
   * `modal` = mientras siga abierta, el resto de ventanas de su grupo no
   * reciben clics ni el foco (ver modal_target en compositor.c). */
  struct window *parent;
  int modal;
  int min_group; /* minimizada junto con otra de su grupo: vuelve con ella */
} window_t;

/* Lado máximo de una ventana normal (un monitor 4K entero). */
#define WINDOW_MAX_DIM 4096

window_t *window_create(int x, int y, int w, int h, const char *title,
                        uint32_t flags);
void window_destroy(window_t *win);
void window_set_visible(window_t *win, int visible);
int window_is_visible(window_t *win);

// Alto de la barra de título (0 si NODECORATION).
int window_titlebar_h(const window_t *win);
// Zona de la ventana bajo (sx, sy) en coordenadas de pantalla.
win_hit_t window_hit_test(const window_t *win, int sx, int sy);
// 1 si (sx, sy) está sobre el grupo de semáforos.
int window_in_controls(const window_t *win, int sx, int sy);

// Dibuja la ventana y sus marcos dentro de win->surface
void window_redraw_surface(window_t *win);

// Rectángulo de pantalla que la ventana ocupa ahora mismo (sombra incluida y
// con la animación en curso aplicada). Vacío si está oculta.
rect_t window_visual_rect(const window_t *win);

// 1 si la ventana es opaca en todo `r` (coordenadas de pantalla): lo que haya
// debajo no se ve y el compositor puede no pintarlo.
int window_covers(const window_t *win, rect_t r);
/* Zona de pantalla donde el contenido opaco tapa todo lo de debajo (o vacia). */
rect_t window_opaque_rect(const window_t *win);

// Marca como cambiada la zona `r` del contenido (coordenadas del
// content_buffer). Llamar con content_lock cogido.
void window_mark_content_locked(window_t *win, rect_t r);

// El aspecto de los semáforos cambió (hover/pulsación): solo esa zona se
// redibuja. Devuelve el rectángulo de pantalla a invalidar.
rect_t window_invalidate_controls(window_t *win);

// Copia veloz del surface al destino (Backbuffer del Compositor)
void window_render_frame(window_t *win, uint32_t *dst, int dst_stride,
                         rect_t clip);

void win_set_icon_bmp(window_t *win, tar_node_t *bmp_file);
void win_set_icon_text(window_t *win, const char *symbol, uint32_t bg_color);
void win_set_icon_image(window_t *win, const uint32_t *icon_18x18);
void win_clear(window_t *win, uint32_t color);
void win_draw_rect(window_t *win, int x, int y, int w, int h, uint32_t color);
void win_draw_rounded_rect(window_t *win, int x, int y, int w, int h,
                           int radius, uint32_t color);
void win_draw_string(window_t *win, int x, int y, const char *str,
                     uint32_t color, font_id_t font);
void win_draw_string_aligned(window_t *win, rect_t rect, const char *str,
                             uint32_t color, font_id_t font, uint32_t align);
void win_draw_image(window_t *win, int x, int y, int w, int h,
                    const uint32_t *img_data);
void win_draw_image_scaled(window_t *win, int dst_x, int dst_y, int dst_w,
                           int dst_h, const uint32_t *img_data, int src_w,
                           int src_h);
void win_draw_image_full(window_t *win, const uint32_t *img_data, int src_w,
                         int src_h);
void win_update(window_t *win);

/* Animaciones */
#define WIN_ANIM_NONE 0
#define WIN_ANIM_OPENING 1
#define WIN_ANIM_CLOSING 2
#define WIN_ANIM_MINIMIZING 3 /* genie hacia genie_to */
#define WIN_ANIM_RESTORING 4  /* genie inverso desde genie_to */

void window_start_open_animation(window_t *win);
void window_start_close_animation(window_t *win);
void window_advance_animation(window_t *win, int dt_ms);
int window_is_animating(window_t *win);
// target: icono del Dock al que se "absorbe" la ventana (vacío = fundido).
void window_start_minimize_animation(window_t *win, rect_t target);
void window_start_restore_animation(window_t *win, rect_t target);

// Cambia el tamaño exterior conservando el contenido; lo que se descubre se
// rellena repitiendo el borde, no de negro, hasta que la app pinte. Con `live`
// (arrastrando un borde) guarda los buffers para el siguiente cambio;
// window_resize_done() suelta lo que sobra. Solo desde el hilo del compositor.
// No emite WINSRV_EV_RESIZE. Devuelve 1 si la ventana queda con ese tamaño.
int window_resize(window_t *win, int new_w, int new_h, int live);
void window_resize_done(window_t *win);
