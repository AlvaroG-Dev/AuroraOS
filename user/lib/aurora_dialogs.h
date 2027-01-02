// user/lib/aurora_dialogs.h — diálogos modales con entrada de teclado:
//   aui_prompt()       pide una línea de texto (nombre de carpeta, renombrar...)
//   aui_file_dialog()  Abrir / Guardar como (aurora_filedialog.h)
// Se incluye después de aurora_ui.h (usa su paleta, texto y ventana modal).
#pragma once
#include "aurora_icons.h"

static int aui_prompt_secret; // 1 = aui_prompt oculta lo que se escribe
static uint32_t aui_dlg_accent = 0xFF3B8FEA; // la app pone aquí su color propio

// ---- Iconos de fichero (los usan también Archivos y Notas) ----
static inline void aui_icon_folder(aui_canvas_t *c, int x, int y, uint32_t col) {
  aui_fill_round(c, x, y + 1, 9, 5, 2, col);
  aui_fill_round(c, x, y + 3, 18, 12, 3, col);
}
static inline void aui_icon_file(aui_canvas_t *c, int x, int y, uint32_t col, uint32_t bg) {
  aui_fill_round(c, x + 2, y, 13, 16, 3, col);
  aui_fill(c, x + 5, y + 6, 7, 1, bg);
  aui_fill(c, x + 5, y + 9, 7, 1, bg);
  aui_fill(c, x + 5, y + 12, 5, 1, bg);
}

// ---- Campo de texto de una línea ----
typedef struct {
  char *buf;
  int cap, len, sel_all;
} aui_field_t;

static inline void aui_field_key(aui_field_t *f, int c) {
  if (c == 1) { // Ctrl+A
    f->sel_all = f->len > 0;
    return;
  }
  if (c == 3 || c == 0x18) { // Ctrl+C, Ctrl+X: el campo entero (nunca una clave)
    if (f->len > 0 && !aui_prompt_secret) {
      sys_clip_set(f->buf, f->len);
      if (c == 0x18) {
        f->len = f->sel_all = 0;
        f->buf[0] = 0;
      }
    }
    return;
  }
  if (c == 0x16) { // Ctrl+V: solo caracteres enteros que quepan
    char t[1024];
    int n = aui_clip_line(t, (int)sizeof(t));
    if (n > 0 && f->sel_all)
      f->len = f->sel_all = 0;
    if (n > f->cap - 1 - f->len) {
      n = f->cap - 1 - f->len;
      while (n > 0 && ((unsigned char)t[n] & 0xC0) == 0x80)
        n--;
    }
    if (n > 0) {
      memcpy(f->buf + f->len, t, (size_t)n);
      f->len += n;
      f->buf[f->len] = 0;
    }
    return;
  }
  if (c == 0x7F || c == 8) { // retroceso: quita un carácter UTF-8 entero
    if (f->sel_all) {
      f->len = 0;
      f->sel_all = 0;
    } else {
      while (f->len > 0 && ((unsigned char)f->buf[f->len - 1] & 0xC0) == 0x80)
        f->len--;
      if (f->len > 0)
        f->len--;
    }
    f->buf[f->len] = 0;
  } else if (c >= 0x20 && c != 0x7F) {
    if (f->sel_all) {
      f->len = 0;
      f->sel_all = 0;
    }
    if (f->len < f->cap - 1) {
      f->buf[f->len++] = (char)c;
      f->buf[f->len] = 0;
    }
  }
}

static inline void aui_field_draw(aui_canvas_t *c, const aui_pal_t *P, int x, int y,
                                  int w, int h, aui_field_t *f, const font_aa_t *fr,
                                  int caret) {
  aui_fill_round(c, x, y, w, h, 8, aui_dlg_accent);
  aui_fill_round(c, x + 1, y + 1, w - 2, h - 2, 7, P->panel);
  // Se muestra el final del texto si no cabe.
  char dots[384];
  const char *s = f->buf;
  if (aui_prompt_secret) { // contraseñas: un punto por letra
    int n = 0;
    for (const char *q = f->buf; *q && n < 380; q++)
      if (((unsigned char)*q & 0xC0) != 0x80) {
        memcpy(dots + n, "\xE2\x80\xA2", 3);
        n += 3;
      }
    dots[n] = 0;
    s = dots;
  }
  while (*s && (ui_text_width(fr, s) > w - 20 || ((unsigned char)*s & 0xC0) == 0x80))
    s++;
  int ty = y + (h - fr->height) / 2 - aui_cap_shift(fr);
  int tw = ui_text_width(fr, s);
  if (f->sel_all && f->len)
    aui_fill_round(c, x + 9, y + 5, tw + 3, h - 10, 4, aui_mix(P->panel, aui_dlg_accent, 110));
  aui_text(c, x + 10, ty, s, P->text, fr);
  if (caret && !f->sel_all)
    aui_fill(c, x + 11 + tw, y + 7, 1, h - 14, P->text);
}

static inline uint64_t aui__now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

// Botón redondeado con el texto centrado.
static inline void aui_button(aui_canvas_t *c, const aui_pal_t *P, int x, int y, int w,
                              int h, const char *label, int primary, int hover,
                              int pressed, const font_aa_t *fr) {
  uint32_t bg = primary ? aui_dlg_accent : (pressed ? P->press : hover ? P->hover : P->field);
  if (primary && pressed)
    bg = (aui_dlg_accent & 0xFF000000) | ((aui_dlg_accent >> 1) & 0x7F7F7F);
  if (primary && hover && !pressed)
    bg = aui_mix(aui_dlg_accent, 0xFFFFFFFF, 28);
  aui_fill_round(c, x, y, w, h, 9, bg);
  aui_text_centered(c, x, y, w, h, label, primary ? 0xFFFFFFFF : P->text, fr);
}

// ---------------------------------------------------------------------------
// aui_prompt: devuelve 1 si el usuario acepta (out = texto), 0 si cancela.
// ---------------------------------------------------------------------------
static inline int aui_prompt(const char *heading, const char *label, const char *initial,
                             const char *ok_label, char *out, int cap) {
  const font_aa_t *fr = font_system_ui(), *fb = font_system_ui_bold();
  if (!fr || !fb || cap < 2)
    return 0;
  const int W = 440, ch = 196, H = ch + AUI_TITLEBAR_H;
  uint32_t *px = (uint32_t *)malloc((size_t)W * ch * 4);
  if (!px)
    return 0;
  int win = aui__create_fixed_window(W, H, heading);
  if (win < 0) {
    free(px);
    return 0;
  }
  aui_canvas_t cv = {px, W, ch};
  aui_field_t f = {out, cap, 0, 1};
  snprintf(out, (size_t)cap, "%s", initial ? initial : "");
  f.len = (int)strlen(out);
  f.sel_all = f.len > 0;
  int dirty = 1, result = 0, hover = -1, pressed = -1, esc_pending = 0;
  uint32_t theme_seen = sys_theme_get();
  uint64_t blink = aui__now_ms();
  int caret = 1;
  const int bw = 104, bh = 34, by = ch - 20 - bh;
  const int bx[2] = {W - 24 - 2 * bw - 10, W - 24 - bw};
  const char *labs[2] = {"Cancelar", ok_label ? ok_label : "Aceptar"};
  for (;;) {
    if (dirty) {
      const aui_pal_t *P = (theme_seen & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
      aui_fill(&cv, 0, 0, W, ch, P->bg);
      aui_text_bold(&cv, 24, 22, heading, P->text, fb);
      if (label && label[0])
        aui_text(&cv, 24, 22 + fb->height + 6, label, P->dim, fr);
      aui_field_draw(&cv, P, 24, 82, W - 48, 38, &f, fr, caret);
      for (int i = 0; i < 2; i++)
        aui_button(&cv, P, bx[i], by, bw, bh, labs[i], i == 1, hover == i, pressed == i, fr);
      sys_win_blit(win, 0, 0, W, ch, 0, 0, W, px);
      dirty = 0;
    }
    winsrv_event_t ev;
    if (sys_win_poll_event(win, &ev, 0) <= 0) {
      uint32_t th = sys_theme_get();
      if (th != theme_seen) {
        theme_seen = th;
        dirty = 1;
      }
      uint64_t now = aui__now_ms();
      if (now - blink > 500) {
        blink = now;
        caret = !caret;
        dirty = 1;
      }
      if (esc_pending == 1) { // Esc suelta: cancelar
        result = 0;
        break;
      }
      struct pollfd pfd = {-1, 0, 0};
      poll(&pfd, 1, 30);
      continue;
    }
    if (ev.type == WINSRV_EV_MENU && aui_menu_key(ev.x)) {
      ev.type = WINSRV_EV_TTY_INPUT;
      ev.x = aui_menu_key(ev.x);
    }
    if (ev.type == WINSRV_EV_CLOSE) {
      break;
    } else if (ev.type == WINSRV_EV_MOUSE) {
      int btn = (int)(ev.data & 0xFF), released = (ev.data >> 8) & 1;
      int motion = (int)((ev.data >> 9) & 1);
      int hit = -1;
      for (int i = 0; i < 2; i++)
        if (ev.x >= bx[i] && ev.x < bx[i] + bw && ev.y >= by && ev.y < by + bh)
          hit = i;
      if (motion || btn != 0) {
        if (hit != hover) {
          hover = hit;
          dirty = 1;
        }
        continue;
      }
      if (!released) {
        pressed = hit;
        dirty = 1;
      } else {
        if (hit >= 0 && hit == pressed) {
          result = hit == 1 && out[0];
          break;
        }
        pressed = -1;
        dirty = 1;
      }
    } else if (ev.type == WINSRV_EV_TTY_INPUT) {
      int c = ev.x;
      if (esc_pending) {
        if (esc_pending == 1 && (c == '[' || c == 'O')) { // flecha: se ignora
          esc_pending = 2;
          continue;
        }
        if (esc_pending == 2) {
          esc_pending = 0;
          continue;
        }
        result = 0;
        break;
      }
      if (c == 0x1B) {
        esc_pending = 1;
      } else if (c == '\r' || c == '\n') {
        result = out[0] != 0;
        break;
      } else {
        aui_field_key(&f, c);
        caret = 1;
        blink = aui__now_ms();
        dirty = 1;
      }
    } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
      pressed = -1;
      dirty = 1;
    }
  }
  sys_win_destroy(win);
  free(px);
  return result;
}

#include "aurora_filedialog.h"
