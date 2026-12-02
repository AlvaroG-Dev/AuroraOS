#ifndef AURORA_NOTIFY_H
#define AURORA_NOTIFY_H
#include "gfx.h"

/* Notificaciones del escritorio (burbujas arriba a la derecha). */
void notify_init(int screen_w, int screen_h);
/* Seguro desde cualquier hilo. icon_path: BMP absoluto o NULL (genérico). */
void notify_post(const char *app, const char *title, const char *body,
                 const char *icon_path);
/* Hilo del compositor. */
int notify_tick(int dt_ms); /* 1 mientras haya burbujas */
void notify_render(uint32_t *dst, int dst_stride, rect_t clip);
int notify_glass_rects(glass_rect_t *out, int max);
int notify_mouse_move(int x, int y);  /* 1 si está encima de una */
int notify_mouse_press(int x, int y); /* 1 si la consumió (la cierra) */

#endif
