#ifndef AURORA_OSD_H
#define AURORA_OSD_H
#include "gfx.h"

/* Indicador de volumen y brillo: una pastilla de cristal que baja de la barra
 * de menús al usar las teclas o la rueda, y se va sola. */
enum { OSD_VOLUME = 1, OSD_BRIGHTNESS = 2 };

/* Seguro desde cualquier contexto (también IRQ de teclado). */
void osd_show(int kind);

/* Hilo del compositor. */
void osd_init(int screen_w);
int osd_tick(int dt_ms); /* 1 mientras se ve */
int osd_glass_rects(glass_rect_t *out, int max);
void osd_render(uint32_t *d, int st, rect_t clip);
int osd_contains(int x, int y);
void osd_mouse_move(int x, int y, int pressed); /* hover y arrastre */
int osd_mouse_press(int x, int y);              /* 1 si la consumió */
void osd_mouse_release(void);
int osd_wheel(int x, int y, int v); /* 1 si la consumió */

/* Cambia el nivel `steps` pasos (rueda) o a `pct`. */
void osd_level_step(int kind, int steps);
void osd_level_set(int kind, int pct);

#endif
