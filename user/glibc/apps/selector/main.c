// user/glibc/apps/selector/main.c
//
// El selector de archivos de Aurora para cualquier programa: lo lanza el portal
// (user/aurora-portal) cuando una app de Linux quiere abrir o guardar algo.
//
// La petición llega por la entrada estándar y la respuesta sale por la estándar,
// las dos como registros "clave=valor" acabados en NUL (las rutas pueden llevar
// cualquier otra cosa). Dentro de un valor, los campos se separan con \x1f.
//
//   kind=file | list | ask      qué se pide (file por omisión)
//   title= accept= cancel= text= dir= name=
//   save=1 folder=1 both=1 (archivo o carpeta) multi=1 modal=0 parent=<id de ventana> (sin él, la de delante)
//   filter=Nombre\x1f*.a;*.b     uno por tipo;  current=<índice>
//   choice=id\x1ftexto\x1fvalor  opción de la app;  opt=id\x1ftexto (de la última)
//   item=texto                  (list) una fila
//
// Respuesta: file=<ruta> (una o más), filter=<índice>, choice=id\x1fvalor; en list,
// item=<índice>. Sale con 0 si se aceptó, 1 si se canceló y 2 si la petición no vale.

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
#include <stdio.h>

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_dialogs.h"

static aui_fd_req_t rq;

static void put(const char *k, const char *v) {
  fputs(k, stdout);
  fputc('=', stdout);
  fputs(v, stdout);
  fputc(0, stdout);
}

// Corta `s` en el siguiente \x1f y devuelve lo que sigue ("" si no hay más).
static char *cut(char *s) {
  char *p = strchr(s, 0x1f);
  if (!p)
    return s + strlen(s);
  *p = 0;
  return p + 1;
}

// Una lista corta de la que se elige una fila ("Abrir con..."). -1 si se cancela.
static int list_dialog(const char *text, const char **item, int n) {
  const font_aa_t *fr = font_system_ui(), *fb = font_system_ui_bold();
  const int W = 440, ROW = 36, bw = 116, bh = 36;
  int vis = n < 8 ? n : 8, H = 64 + vis * ROW + 12 + 20 + bh + 16;
  uint32_t *px = malloc((size_t)W * (size_t)H * 4);
  if (!fr || !fb || !px)
    return -1;
  const char *title = rq.title && rq.title[0] ? rq.title : "Abrir con";
  int win = aui__create_fixed_window(W, H + AUI_TITLEBAR_H, title);
  if (win < 0)
    return -1;
  if (rq.parent >= 0)
    sys_win_set_parent(win, rq.parent, rq.modal);
  aui_canvas_t cv = {px, W, H};
  const int by = H - 16 - bh, bx[2] = {W - 20 - 2 * bw - 10, W - 20 - bw};
  const char *lab[2] = {"Cancelar", rq.accept && rq.accept[0] ? rq.accept : "Abrir"};
  int sel = 0, scroll = 0, hover = -1, pressed = -1, dirty = 1, res = -2, esc = 0;
  uint64_t last = 0;
  while (res == -2) {
    if (dirty) {
      const aui_pal_t *P = (sys_theme_get() & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
      aui_fill(&cv, 0, 0, W, H, P->bg);
      aui_text_box(&cv, 20, 14, W - 40, 36, text, P->text, fb, 0);
      aui_fill_round(&cv, 20, 58, W - 40, vis * ROW + 12, 10, P->panel);
      for (int i = 0; i < vis; i++) {
        int k = scroll + i, y = 64 + i * ROW;
        if (k == sel || k == hover)
          aui_fill_round(&cv, 26, y, W - 62, ROW - 2, 8,
                         k == sel ? aui_mix(P->panel, aui_dlg_accent, 90) : P->hover);
        aic_draw(&cv, "app", 36, y + 7, 20, 0);
        aui_text_box(&cv, 68, y, W - 112, ROW - 2, item[k], P->text, fr, 0);
      }
      aui_scrollbar(&cv, W - 32, 64, vis * ROW, n, vis, scroll, aui_mix(P->line, P->dim, 90));
      for (int i = 0; i < 2; i++)
        aui_button(&cv, P, bx[i], by, bw, bh, lab[i], i == 1, hover == 1000 + i, pressed == 1000 + i, fr);
      sys_win_blit(win, 0, 0, W, H, 0, 0, W, px);
      dirty = 0;
    }
    winsrv_event_t ev;
    if (sys_win_poll_event(win, &ev, 0) <= 0) {
      if (esc == 1)
        res = -1;
      struct pollfd none = {-1, 0, 0};
      poll(&none, 1, 30);
      continue;
    }
    dirty = 1;
    if (ev.type == WINSRV_EV_CLOSE)
      res = -1;
    else if (ev.type == WINSRV_EV_TTY_INPUT) {
      int c = ev.x;
      if (esc == 1)
        esc = c == '[' || c == 'O' ? 2 : 0;
      else if (esc == 2) {
        esc = 0;
        if (c == 'A' && sel > 0) sel--;
        if (c == 'B' && sel < n - 1) sel++;
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + vis) scroll = sel - vis + 1;
      } else if (c == 0x1B)
        esc = 1;
      else if (c == '\r' || c == '\n')
        res = sel;
    } else if (ev.type == WINSRV_EV_MOUSE) {
      int btn = (int)(ev.data & 0xFF), up = (ev.data >> 8) & 1, mv = (int)((ev.data >> 9) & 1), hit = -1;
      if (ev.x >= 26 && ev.x < W - 36 && ev.y >= 64 && ev.y < 64 + vis * ROW)
        hit = scroll + (ev.y - 64) / ROW;
      for (int i = 0; i < 2; i++)
        if (ev.x >= bx[i] && ev.x < bx[i] + bw && ev.y >= by && ev.y < by + bh)
          hit = 1000 + i;
      if (btn == 64 || btn == 65) {
        scroll += btn == 64 ? -1 : 1;
        if (scroll > n - vis) scroll = n - vis;
        if (scroll < 0) scroll = 0;
      } else if (mv || btn) {
        dirty = hit != hover;
        hover = hit;
      } else if (!up) {
        pressed = hit;
        if (hit >= 0 && hit < n) {
          uint64_t now = aui__now_ms();
          if (hit == sel && now - last < 450)
            res = sel;
          sel = hit;
          last = now;
        }
      } else {
        if (hit == pressed && hit >= 1000)
          res = hit == 1001 ? sel : -1;
        pressed = -1;
      }
    }
  }
  sys_win_destroy(win);
  free(px);
  return res;
}

int main(void) {
  size_t cap = 65536, len = 0, n;
  char *b = malloc(cap + 1);
  while (b && (n = fread(b + len, 1, cap - len, stdin)) > 0) {
    len += n;
    if (len == cap) {
      if (cap >= 16u << 20)
        return 2;
      cap *= 2;
      b = realloc(b, cap + 1);
    }
  }
  if (!b || !len)
    return 2;
  b[len] = 0;

  const char *kind = "file", *text = "", *cancel = "";
  static const char *item[256];
  int nitem = 0;
  aui_fd_init(&rq);
  for (char *p = b; p < b + len; ) {
    char *next = p + strlen(p) + 1, *v = strchr(p, '=');
    if (v) {
      *v++ = 0;
      if (!strcmp(p, "kind")) kind = v;
      else if (!strcmp(p, "title")) rq.title = v;
      else if (!strcmp(p, "accept")) rq.accept = v;
      else if (!strcmp(p, "cancel")) cancel = v;
      else if (!strcmp(p, "text")) text = v;
      else if (!strcmp(p, "dir")) rq.start_dir = v;
      else if (!strcmp(p, "name")) rq.name = v;
      else if (!strcmp(p, "save")) rq.save = atoi(v);
      else if (!strcmp(p, "folder")) rq.folder = atoi(v);
      else if (!strcmp(p, "both")) rq.both = atoi(v);
      else if (!strcmp(p, "multi")) rq.multi = atoi(v);
      else if (!strcmp(p, "modal")) rq.modal = atoi(v);
      else if (!strcmp(p, "parent")) rq.parent = atoi(v);
      else if (!strcmp(p, "current")) rq.cur_filter = atoi(v);
      else if (!strcmp(p, "item") && nitem < 256) item[nitem++] = v;
      else if (!strcmp(p, "filter") && rq.nfilter < AUI_FD_MAXFILTER) {
        aui_fd_filter_t *f = &rq.filter[rq.nfilter++];
        f->name = v;
        f->globs = cut(v);
      } else if (!strcmp(p, "choice") && rq.nchoice < AUI_FD_MAXCHOICE) {
        aui_fd_choice_t *c = &rq.choice[rq.nchoice++];
        c->id = v;
        c->label = cut(v);
        snprintf(c->value, sizeof(c->value), "%s", cut(c->label));
      } else if (!strcmp(p, "opt") && rq.nchoice) {
        aui_fd_choice_t *c = &rq.choice[rq.nchoice - 1];
        if (c->nopt < AUI_FD_MAXOPT) {
          c->opt_id[c->nopt] = v;
          c->opt_label[c->nopt++] = cut(v);
        }
      }
    }
    p = next;
  }

  // La app no dijo sobre qué ventana sale (Qt en Wayland): la que está delante.
  if (rq.parent < 0)
    rq.parent = WIN_PARENT_FRONT;
  char num[16];
  if (!strcmp(kind, "ask")) {
    char btn[160];
    snprintf(btn, sizeof(btn), "%.70s|%.70s", cancel[0] ? cancel : "Cancelar",
             rq.accept && rq.accept[0] ? rq.accept : "Aceptar");
    aui_dlg_parent = rq.parent;
    return aui_dialog(AUI_QUESTION, rq.title ? rq.title : "AuroraOS", text, btn, 1, 0) != 1;
  }
  if (!strcmp(kind, "list")) {
    int i = nitem ? list_dialog(text, item, nitem) : -1;
    if (i < 0)
      return 1;
    snprintf(num, sizeof(num), "%d", i);
    put("item", num);
    return 0;
  }
  if (!aui_file_dialog_ex(&rq))
    return 1;
  for (int i = 0; i < rq.nout; i++)
    put("file", rq.out[i]);
  if (rq.nfilter) {
    snprintf(num, sizeof(num), "%d", rq.cur_filter);
    put("filter", num);
  }
  for (int i = 0; i < rq.nchoice; i++) {
    char v[512];
    snprintf(v, sizeof(v), "%s\x1f%s", rq.choice[i].id, rq.choice[i].value);
    put("choice", v);
  }
  return fflush(stdout) ? 2 : 0;
}
