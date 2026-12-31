// user/glibc/apps/discos/main.c — Discos como app independiente (ventana propia).
// Toda la logica esta en discos_ui.h (el instalador la muestra dentro de su ventana).
#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/font_system.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../lib/text_aa.h"
#include "../../../syscall.h"
#include <stdlib.h>
#include <time.h>

#undef puts
#undef printf

#include <errno.h>
#include <stdio.h>

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_dialogs.h"
#include "discos_ui.h"

static aui_canvas_t cv;
#define WIN_W cv.w
#define WIN_H cv.h
#define px cv.px
#define TITLEBAR_H 38

int main(void) {
  if (!aui_canvas_resize(&cv, 1040, 660)) return 1;
  int win = sys_win_create(110, 60, WIN_W, WIN_H + TITLEBAR_H, "Discos");
  if (win < 0) return 1;
  sys_win_set_icon(win, "/system/icons/app-generic.bmp");
  sys_win_set_min_size(win, 800, 600); // las hojas de edición necesitan este hueco
  dm_open(cv, 0);
  uint32_t theme = sys_theme_get();
  uint64_t last = 0;
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) { if (dm_busy()) continue; sys_win_destroy(win); _exit(0); }
      else if (ev.type == WINSRV_EV_RESIZE) { if (aui_canvas_resize(&cv, ev.x, ev.y)) dm_resize(cv); }
      else if (ev.type == WINSRV_EV_TTY_INPUT) dm_on_char(ev.x);
      else if (ev.type == WINSRV_EV_MENU && ev.x == MENU_CMD_PASTE) dm_on_char(0x16);
      else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF), released = (int)((ev.data >> 8) & 1), motion = (int)((ev.data >> 9) & 1);
        if (btn == 64 || btn == 65) dm_wheel(btn == 64 ? -1 : 1);
        else if (btn == 0) dm_on_mouse(ev.x, ev.y, released ? 2 : (motion ? 1 : 0));
      } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) dm_g_dirty = 1;
    }
    uint64_t t = dm_now_ms();
    uint32_t th = sys_theme_get();
    if (th != theme) { theme = th; dm_P = aui_pal(); dm_g_dirty = 1; }
    if (t - last >= 300) { last = t; dm_tick(); }
    if (dm_g_dirty) { dm_draw(); sys_win_blit(win, 0, 0, WIN_W, WIN_H, 0, 0, WIN_W, px); }
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 30);
  }
  return 0;
}
