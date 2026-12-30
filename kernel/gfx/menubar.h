// kernel/gfx/menubar.h — Barra de menús superior estilo macOS Tahoe.
//
// Transparente (solo texto sobre el fondo, con sombra). Menús: Aurora, el de
// la app activa, Archivo, Ventana (con la lista de ventanas) y Ayuda. Todas
// las entradas hacen algo real; Edición/Ver llegarán con el protocolo de
// menús por aplicación. Solo se usa desde el hilo del compositor.
#pragma once
#include "gfx.h"
#include <stdint.h>

#define MENUBAR_H AURORA_MENUBAR_H

typedef enum {
  MENU_ACT_NONE = 0,
  MENU_ACT_ABOUT,
  MENU_ACT_THEME,
  MENU_ACT_LAUNCH_TERMINAL,
  MENU_ACT_LAUNCH_TASKMGR,
  MENU_ACT_LAUNCH_CALC,
  MENU_ACT_LAUNCH_NOTAS,
  MENU_ACT_LAUNCH_ARCHIVOS,
  MENU_ACT_LAUNCH_CONFIG,
  MENU_ACT_LAUNCH_IMAGENES,
  MENU_ACT_LAUNCH_APLICACIONES,
  MENU_ACT_RESTART,
  MENU_ACT_SHUTDOWN,
  MENU_ACT_MINIMIZE,
  MENU_ACT_ZOOM,
  MENU_ACT_CLOSE,
  MENU_ACT_WIFI_PASSWORD, /* abrir Configuración > Wi-Fi para la clave de menubar_wifi_ssid() */
  MENU_ACT_SOUND_SETTINGS, /* abrir Configuración > Sonido */
  MENU_ACT_HIDE_OTHERS,
  MENU_ACT_QUIT,       /* cierra todas las ventanas de la app activa */
  MENU_ACT_NEW_WINDOW, /* vuelve a lanzar la app activa */
  MENU_ACT_FOCUS_BASE = 100, /* + índice de ventana */
  MENU_ACT_CMD_BASE = 200    /* + MENU_CMD_*: se manda a la app con foco */
} menu_action_t;

/* Órdenes de los menús Archivo/Edición que recibe la app (WINSRV_EV_MENU, x =
 * orden) y bits con que la app declara cuáles entiende (ASYS_WIN_SET_MENU).
 * MENU_CAP_NEW lo pone el compositor a las apps que sabe relanzar. */
#define MENU_CMD_UNDO 1
#define MENU_CMD_CUT 2
#define MENU_CMD_COPY 3
#define MENU_CMD_PASTE 4
#define MENU_CMD_SELALL 5
#define MENU_CMD_SAVE 6
#define MENU_CMD_NEW 7    /* Nuevo (documento / carpeta) */
#define MENU_CMD_OPEN 8
#define MENU_CMD_SAVEAS 9
#define MENU_CMD_RENAME 10
#define MENU_CMD_DELETE 11
#define MENU_CMD_REFRESH 12
#define MENU_CAP_UNDO (1u << MENU_CMD_UNDO)
#define MENU_CAP_CUT (1u << MENU_CMD_CUT)
#define MENU_CAP_COPY (1u << MENU_CMD_COPY)
#define MENU_CAP_PASTE (1u << MENU_CMD_PASTE)
#define MENU_CAP_SELALL (1u << MENU_CMD_SELALL)
#define MENU_CAP_SAVE (1u << MENU_CMD_SAVE)
#define MENU_CAP_NEWDOC (1u << MENU_CMD_NEW)
#define MENU_CAP_OPEN (1u << MENU_CMD_OPEN)
#define MENU_CAP_SAVEAS (1u << MENU_CMD_SAVEAS)
#define MENU_CAP_RENAME (1u << MENU_CMD_RENAME)
#define MENU_CAP_DELETE (1u << MENU_CMD_DELETE)
#define MENU_CAP_REFRESH (1u << MENU_CMD_REFRESH)
#define MENU_CAP_NEW (1u << 16)

// Datos dinámicos que el compositor aporta (ventanas abiertas y foco).
typedef struct {
  int (*window_count)(void);
  const char *(*window_title)(int i);
  int (*window_is_focused)(int i);
  int (*has_focused)(void);
  uint32_t (*focused_caps)(void); /* MENU_CAP_* de la ventana activa */
} menubar_provider_t;

void menubar_init(int screen_w, int screen_h);
void menubar_set_provider(const menubar_provider_t *p);

// Nombre de la app activa (título de la ventana con foco). NULL o "" =>
// "Aurora".
void menubar_set_app_name(const char *name);

// La hora cambió: repintar la barra.
void menubar_clock_changed(void);

// Si hay algo pendiente de repintar, devuelve 1 y rellena `out`.
/* Avanza el fundido de menús/paneles; 1 mientras anima. */
int menubar_tick(int dt_ms);
int menubar_take_damage(rect_t *out);

// Barra (+ menú desplegable si está abierto). El compositor repinta todo
// ello de una vez para que el desenfoque lea un fondo limpio.
rect_t menubar_get_damage_rect(void);

void menubar_render(uint32_t *dst, int dst_stride, rect_t clip);

// Paneles de cristal visibles (el menú desplegable abierto). Devuelve cuántos.
int menubar_glass_rects(glass_rect_t *out, int max);

int menubar_is_open(void);

// SSID elegido en el panel de red que necesita clave (MENU_ACT_WIFI_PASSWORD).
const char *menubar_wifi_ssid(void);
void menubar_close(void);

// "No molestar" activo (centro de control).
int menubar_dnd(void);

// Hover. Devuelve 1 si el cursor está sobre la barra o el menú abierto.
int menubar_mouse_move(int x, int y);

// Pulsación izquierda. Devuelve 1 si la barra/menú la consumió (el clic no
// debe llegar a las ventanas); *act recibe la acción elegida, si la hay.
int menubar_mouse_press(int x, int y, menu_action_t *act);

// Arrastre de los deslizadores del Centro de control (brillo/volumen): el compositor
// llama a drag mientras el botón izquierdo sigue pulsado y a release al soltar.
// menubar_dragging() = 1 mientras hay un arrastre, para que el clic no llegue a otras ventanas.
void menubar_mouse_drag(int x, int y);
void menubar_mouse_release(void);
int menubar_dragging(void);
// Rueda sobre el icono de volumen o los deslizadores. 1 si la consumió.
int menubar_wheel(int x, int y, int v);
// ¿Hay un panel abierto que ya enseña ese nivel (OSD_*)?
int menubar_shows_level(int kind);

// Iconos compartidos con el indicador (osd.c).
void menubar_draw_speaker(uint32_t *d, int st, rect_t c, float x, float y, float k, int pct, int muted, uint32_t col);
void menubar_draw_sun(uint32_t *d, int st, rect_t c, float cx, float cy, float k, uint32_t col);
