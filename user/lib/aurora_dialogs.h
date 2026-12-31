// user/lib/aurora_dialogs.h — diálogos modales con entrada de teclado:
//   aui_prompt()       pide una línea de texto (nombre de carpeta, renombrar...)
//   aui_file_dialog()  Abrir / Guardar como, con navegación por carpetas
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

// ---------------------------------------------------------------------------
// aui_file_dialog: Abrir (save=0) o Guardar como (save=1).
// `start_dir` es la carpeta inicial, `name` el nombre propuesto. En `out` queda
// la ruta completa elegida. Devuelve 1 si hay elección, 0 si se cancela.
// ---------------------------------------------------------------------------
#define AUI_FD_MAX 1024

typedef struct {
  char name[96];
  int is_dir;
  long size;
} aui_fd_ent_t;

struct aui_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

static aui_fd_ent_t aui_fd_ents[AUI_FD_MAX];
static int aui_fd_n;

static inline int aui__fd_cmp(const void *pa, const void *pb) {
  const aui_fd_ent_t *a = pa, *b = pb;
  if (a->is_dir != b->is_dir)
    return b->is_dir - a->is_dir;
  const char *x = a->name, *y = b->name;
  for (;; x++, y++) {
    int cx = (unsigned char)*x, cy = (unsigned char)*y;
    if (cx >= 'A' && cx <= 'Z') cx += 32;
    if (cy >= 'A' && cy <= 'Z') cy += 32;
    if (cx != cy || !cx)
      return cx - cy;
  }
}

static inline void aui__join(char *out, size_t cap, const char *dir, const char *name) {
  if (!strcmp(dir, "/"))
    snprintf(out, cap, "/%s", name);
  else
    snprintf(out, cap, "%s/%s", dir, name);
}

static inline int aui__fd_load(const char *dir) {
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)dir,
                        (uint64_t)(O_RDONLY | 0x10000), 0, 0);
  if (fd < 0)
    return -1;
  static char buf[8192];
  aui_fd_n = 0;
  for (;;) {
    long n = syscall(SYS_GETDENTS64, (uint64_t)fd, (uint64_t)buf, sizeof(buf), 0, 0);
    if (n <= 0)
      break;
    for (long off = 0; off < n;) {
      struct aui_dirent64 *d = (struct aui_dirent64 *)(buf + off);
      off += d->d_reclen;
      if (d->d_name[0] == '.' || aui_fd_n >= AUI_FD_MAX)
        continue;
      aui_fd_ent_t *e = &aui_fd_ents[aui_fd_n++];
      snprintf(e->name, sizeof(e->name), "%s", d->d_name);
      e->is_dir = d->d_type == 4;
      e->size = -1;
      char full[512];
      aui__join(full, sizeof(full), dir, d->d_name);
      stat_t st;
      if (syscall(SYS_FSTATAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)full, (uint64_t)&st, 0, 0) == 0) {
        e->is_dir = (st.st_mode & 0170000) == 0040000;
        e->size = (long)st.st_size;
      }
    }
  }
  close(fd);
  qsort(aui_fd_ents, (size_t)aui_fd_n, sizeof(aui_fd_ent_t), aui__fd_cmp);
  return 0;
}

static inline void aui__fmt_size(long sz, char *o, int cap) {
  if (sz < 0) snprintf(o, (size_t)cap, "-");
  else if (sz < 1024) snprintf(o, (size_t)cap, "%ld B", sz);
  else if (sz < 1024 * 1024) snprintf(o, (size_t)cap, "%ld KB", sz / 1024);
  else snprintf(o, (size_t)cap, "%ld MB", sz / (1024 * 1024));
}

static inline int aui_file_dialog(int save, const char *title, const char *start_dir,
                                  const char *name, char *out, int cap) {
  const font_aa_t *fr = font_system_ui();
  if (!fr || cap < 8)
    return 0;
  const int W = 740, ch = 500, H = ch + AUI_TITLEBAR_H;
  const int SIDE = 176; // sitios habituales
  const int ROW = 32, LIST_Y = 64, LIST_X = SIDE + 16, LIST_W = W - LIST_X - 16;
  const int LIST_H = ROW * 9 + 8;
  const int vis = 9;
  uint32_t *px = (uint32_t *)malloc((size_t)W * ch * 4);
  if (!px)
    return 0;
  int win = aui__create_fixed_window(W, H, title ? title : (save ? "Guardar como" : "Abrir"));
  if (win < 0) {
    free(px);
    return 0;
  }
  aui_canvas_t cv = {px, W, ch};
  static char plp[8][256];
  static const char *pll[8], *pli[8];
  int npl = 0;
  {
    const char *home = getenv("HOME");
    if (!home || !home[0])
      home = "/";
    static const char *const cand[][3] = {
        {"", "Inicio", "sim-user-home"},           {"/Escritorio", "Escritorio", "sim-video-display"},
        {"/Documentos", "Documentos", "sim-folder"}, {"/Descargas", "Descargas", "sim-folder-download"},
        {"/Imágenes", "Imágenes", "sim-image-x-generic"}, {"/Imagenes", "Imágenes", "sim-image-x-generic"}};
    for (unsigned i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
      stat_t st;
      snprintf(plp[npl], sizeof(plp[0]), "%s%s", !strcmp(home, "/") && cand[i][0][0] ? "" : home, cand[i][0]);
      if (syscall(SYS_FSTATAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)plp[npl], (uint64_t)&st, 0, 0) != 0)
        continue;
      pll[npl] = cand[i][1];
      pli[npl++] = cand[i][2];
    }
    snprintf(plp[npl], sizeof(plp[0]), "/media");
    pll[npl] = "Unidades USB";
    pli[npl++] = "sim-drive-removable-media";
    snprintf(plp[npl], sizeof(plp[0]), "/");
    pll[npl] = "Equipo";
    pli[npl++] = "sim-computer";
  }
  char dir[512];
  snprintf(dir, sizeof(dir), "%s", start_dir && start_dir[0] ? start_dir : "/");
  if (aui__fd_load(dir) != 0) {
    snprintf(dir, sizeof(dir), "/");
    aui__fd_load(dir);
  }
  char nm[256];
  snprintf(nm, sizeof(nm), "%s", name ? name : "");
  aui_field_t f = {nm, (int)sizeof(nm), (int)strlen(nm), 0};
  f.sel_all = f.len > 0 && save;
  int sel = -1, scroll = 0, dirty = 1, result = 0, hover = -1, pressed = -1;
  int esc_pending = 0, caret = 1;
  uint64_t blink = aui__now_ms(), last_click = 0;
  int last_row = -1;
  uint32_t theme_seen = sys_theme_get();
  const int bw = 112, bh = 36, by = ch - 18 - bh;
  const int bx[2] = {W - 16 - 2 * bw - 10, W - 16 - bw};
  const char *labs[2] = {"Cancelar", save ? "Guardar" : "Abrir"};
  const int up_x = LIST_X, up_y = 14, up_s = 34;
  static char new_dir[512];

  for (;;) {
    if (dirty) {
      const aui_pal_t *P = (theme_seen & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
      aui_fill(&cv, 0, 0, W, ch, P->bg);
      aui_fill(&cv, 0, 0, SIDE, ch, P->panel);
      for (int i = 0; i < npl; i++) {
        int on = !strcmp(plp[i], dir), y = 14 + i * 36;
        if (on || hover == 300 + i)
          aui_fill_round(&cv, 10, y, SIDE - 20, 34, 9, on ? aui_mix(P->panel, aui_dlg_accent, 70) : P->hover);
        aic_draw(&cv, pli[i], 20, y + 9, 16, on ? aui_dlg_accent : P->dim);
        aui_text_box(&cv, 46, y, SIDE - 62, 34, pll[i], P->text, fr, 0);
      }
      // Barra superior: subir + ruta.
      aui_fill_round(&cv, up_x, up_y, up_s, up_s, 9, hover == 100 ? P->hover : P->field);
      aic_draw(&cv, "sim-go-up", up_x + (up_s - 18) / 2, up_y + (up_s - 18) / 2, 18, P->text);
      aui_fill_round(&cv, up_x + up_s + 8, up_y, LIST_W - up_s - 8, up_s, 9, P->field);
      {
        const char *s = dir;
        while (*s && ui_text_width(fr, s) > LIST_W - up_s - 8 - 24) { // se quita por carpetas enteras
          const char *n = strchr(s + 1, '/');
          if (!n)
            break;
          s = n;
        }
        aui_text_box(&cv, up_x + up_s + 20, up_y, LIST_W - up_s - 32, up_s, s, P->text, fr, 0);
      }
      // Lista.
      aui_fill_round(&cv, LIST_X, LIST_Y, LIST_W, LIST_H, 10, P->panel);
      for (int i = 0; i < vis; i++) {
        int idx = scroll + i;
        if (idx >= aui_fd_n)
          break;
        aui_fd_ent_t *e = &aui_fd_ents[idx];
        int ry = LIST_Y + 4 + i * ROW;
        int on = idx == sel;
        if (on)
          aui_fill_round(&cv, LIST_X + 6, ry + 1, LIST_W - 22, ROW - 2, 8,
                         aui_mix(P->panel, aui_dlg_accent, 90));
        else if (hover == 1000 + idx)
          aui_fill_round(&cv, LIST_X + 6, ry + 1, LIST_W - 22, ROW - 2, 8, P->hover);
        if (e->is_dir)
          aic_draw(&cv, "folder", LIST_X + 14, ry + (ROW - 20) / 2, 20, 0);
        else
          aic_draw(&cv, "file", LIST_X + 14, ry + (ROW - 20) / 2, 20, 0);
        aui_text_box(&cv, LIST_X + 46, ry, LIST_W - 160, ROW, e->name, P->text, fr, 0);
        if (!e->is_dir) {
          char sz[24];
          aui__fmt_size(e->size, sz, sizeof(sz));
          aui_text_box(&cv, LIST_X + LIST_W - 110, ry, 86, ROW, sz, P->dim, fr, 1);
        }
      }
      aui_scrollbar(&cv, LIST_X + LIST_W - 10, LIST_Y + 6, LIST_H - 12, aui_fd_n, vis, scroll, aui_mix(P->line, P->dim, 90));
      if (aui_fd_n == 0)
        aui_text_centered(&cv, LIST_X, LIST_Y, LIST_W, LIST_H, "Carpeta vacía", P->dim, fr);
      // Nombre.
      int ny = LIST_Y + LIST_H + 14;
      aui_text_box(&cv, LIST_X, ny, 70, 38, "Nombre", P->dim, fr, 0);
      aui_field_draw(&cv, P, LIST_X + 74, ny, LIST_W - 74, 38, &f, fr, caret);
      for (int i = 0; i < 2; i++)
        aui_button(&cv, P, bx[i], by, bw, bh, labs[i], i == 1, hover == 200 + i,
                   pressed == 200 + i, fr);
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
      if (esc_pending == 1) {
        result = 0;
        break;
      }
      struct pollfd pfd = {-1, 0, 0};
      poll(&pfd, 1, 30);
      continue;
    }

    int accept = 0, go_up = 0, enter_dir = -1;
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
      if (ev.x >= up_x && ev.x < up_x + up_s && ev.y >= up_y && ev.y < up_y + up_s)
        hit = 100;
      if (ev.x < SIDE && ev.y >= 14 && (ev.y - 14) / 36 < npl)
        hit = 300 + (ev.y - 14) / 36;
      if (ev.x >= LIST_X && ev.y >= LIST_Y && ev.y < LIST_Y + LIST_H)
        hit = -1;
      for (int i = 0; i < 2; i++)
        if (ev.x >= bx[i] && ev.x < bx[i] + bw && ev.y >= by && ev.y < by + bh)
          hit = 200 + i;
      int row = -1;
      if (ev.x >= LIST_X && ev.x < LIST_X + LIST_W && ev.y >= LIST_Y && ev.y < LIST_Y + LIST_H) {
        row = scroll + (ev.y - LIST_Y - 4) / ROW;
        if (row >= aui_fd_n || row >= scroll + vis)
          row = -1;
        else
          hit = 1000 + row;
      }
      if (btn == 64 || btn == 65) { // rueda
        scroll += btn == 64 ? -3 : 3;
        if (scroll > aui_fd_n - vis) scroll = aui_fd_n - vis;
        if (scroll < 0) scroll = 0;
        dirty = 1;
        continue;
      }
      if (motion || btn != 0) {
        if (hit != hover) {
          hover = hit;
          dirty = 1;
        }
        continue;
      }
      if (!released) {
        pressed = hit;
        if (row >= 0) {
          uint64_t now = aui__now_ms();
          int dbl = row == last_row && now - last_click < 450;
          last_row = row;
          last_click = now;
          sel = row;
          if (!aui_fd_ents[row].is_dir) {
            snprintf(nm, sizeof(nm), "%s", aui_fd_ents[row].name);
            f.len = (int)strlen(nm);
            f.sel_all = 0;
          }
          if (dbl) {
            if (aui_fd_ents[row].is_dir)
              enter_dir = row;
            else
              accept = 1;
          }
        }
        dirty = 1;
      } else {
        if (hit == 100 && pressed == 100)
          go_up = 1;
        else if (hit >= 300 && hit == pressed) {
          if (aui__fd_load(plp[hit - 300]) == 0) {
            snprintf(dir, sizeof(dir), "%s", plp[hit - 300]);
            sel = -1;
            scroll = 0;
          } else
            aui__fd_load(dir);
        } else if (hit == 200 && pressed == 200)
          break;
        else if (hit == 201 && pressed == 201)
          accept = 1;
        pressed = -1;
        dirty = 1;
      }
    } else if (ev.type == WINSRV_EV_TTY_INPUT) {
      int c = ev.x;
      if (esc_pending) {
        if (esc_pending == 1 && (c == '[' || c == 'O')) {
          esc_pending = 2;
          continue;
        }
        if (esc_pending == 2) {
          esc_pending = 0;
          if (c == 'A' && sel > 0) sel--;
          else if (c == 'B' && sel < aui_fd_n - 1) sel++;
          if (sel >= 0) {
            if (sel < scroll) scroll = sel;
            if (sel >= scroll + vis) scroll = sel - vis + 1;
            if (!aui_fd_ents[sel].is_dir) {
              snprintf(nm, sizeof(nm), "%s", aui_fd_ents[sel].name);
              f.len = (int)strlen(nm);
              f.sel_all = 0;
            }
          }
          dirty = 1;
          continue;
        }
        result = 0; // Esc suelta seguida de otra tecla
        break;
      }
      if (c == 0x1B) {
        esc_pending = 1;
      } else if (c == '\r' || c == '\n') {
        if (nm[0] == 0 && sel >= 0 && aui_fd_ents[sel].is_dir)
          enter_dir = sel;
        else
          accept = 1;
      } else if ((c == 8 || c == 0x7F) && nm[0] == 0) {
        go_up = 1;
      } else {
        aui_field_key(&f, c);
        sel = -1;
        // Teclear selecciona la primera coincidencia.
        if (!save && nm[0])
          for (int i = 0; i < aui_fd_n; i++)
            if (!strncmp(aui_fd_ents[i].name, nm, (size_t)f.len)) {
              sel = i;
              if (i < scroll || i >= scroll + vis)
                scroll = i;
              break;
            }
        caret = 1;
        blink = aui__now_ms();
        dirty = 1;
      }
    } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
      pressed = -1;
      dirty = 1;
    }

    if (go_up && strcmp(dir, "/")) {
      char *sl = strrchr(dir, '/');
      if (sl == dir)
        dir[1] = 0;
      else if (sl)
        *sl = 0;
      aui__fd_load(dir);
      sel = -1;
      scroll = 0;
      dirty = 1;
    }
    if (enter_dir >= 0) {
      aui__join(new_dir, sizeof(new_dir), dir, aui_fd_ents[enter_dir].name);
      if (aui__fd_load(new_dir) == 0) {
        snprintf(dir, sizeof(dir), "%s", new_dir);
        sel = -1;
        scroll = 0;
        if (!save) {
          nm[0] = 0;
          f.len = 0;
        }
      }
      dirty = 1;
    }
    if (accept) {
      if (nm[0] == 0) {
        dirty = 1;
        continue;
      }
      char full[768];
      if (nm[0] == '/')
        snprintf(full, sizeof(full), "%s", nm);
      else
        aui__join(full, sizeof(full), dir, nm);
      stat_t st;
      int ex = syscall(SYS_FSTATAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)full, (uint64_t)&st, 0, 0) == 0;
      if (ex && (st.st_mode & 0170000) == 0040000) { // es una carpeta: entrar
        if (aui__fd_load(full) == 0) {
          snprintf(dir, sizeof(dir), "%s", full);
          nm[0] = 0;
          f.len = 0;
          sel = -1;
          scroll = 0;
        }
        dirty = 1;
        continue;
      }
      if (!save && !ex) {
        aui_error("No se encuentra el archivo", "Elige un archivo de la lista.");
        dirty = 1;
        continue;
      }
      if (save && ex &&
          !aui_confirm_warning("¿Reemplazar el archivo?",
                               "Ya existe un archivo con ese nombre. Si lo reemplazas, se perderá su contenido.",
                               "Reemplazar")) {
        dirty = 1;
        continue;
      }
      snprintf(out, (size_t)cap, "%s", full);
      result = 1;
      break;
    }
  }
  sys_win_destroy(win);
  free(px);
  return result;
}
