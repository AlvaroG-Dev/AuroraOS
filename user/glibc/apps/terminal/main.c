// user/glibc/apps/terminal/main.c
//
// Terminal 2D: matriz de celdas + parser ANSI completo + scrollback.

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
#include <errno.h>
#include <termios.h>
#include <time.h>

#undef puts
#undef printf

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_icons.h"
#include "terminal.c"

extern int access(const char *path, int mode); // sin <unistd.h> (choca con lib/)

extern void _exit(int status) __attribute__((noreturn));

// ---------------------------------------------------------------------------
// Geometría y estilo.
#define COLS 100
#define ROWS 30
#define PAD_X 12
#define PAD_Y 10
#define TERM_TITLEBAR_H AUI_TITLEBAR_H
#define CMD_CLEAR 1000

static int g_cell_w = 8;
static int g_cell_h = 20;
static int g_font_h = 14;

static uint32_t *g_pixels = NULL;
static int g_cw = 0;
static int g_ch = 0;
static int g_win = -1;
static int g_master = -1;
static int g_child = -1;

static terminal_t g_term;

// Input buffering.
static uint8_t g_in_buf[64];
static int g_in_len = 0;

// [FIX #10b] Fase del cursor animado (ms dentro de un ciclo de 2000 ms).
static uint64_t g_cursor_phase = 0;
static uint64_t g_cursor_last_ms = 0;

// Medir el parpadeo con tiempo monotónico real: poll() puede retornar
// inmediatamente cuando el PTY produce salida continuamente.
static uint64_t monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
  // Fallback si vDSO/syscall de reloj no está disponible.
  return g_cursor_last_ms + 16;
}

// ---------------------------------------------------------------------------
// [FIX #6] Decode de eventos MOUSE.
// Formato acordado con el compositor:
//   bits 0-7   : button (0=left, 1=middle, 2=right, 64=wheel_up, 65=wheel_down)
//   bit  8     : release (1 = soltar)
//   bit  9     : motion  (1 = movimiento con botón pulsado)
//   bits 16-18 : mods    (1=shift, 2=alt, 4=ctrl)
// ---------------------------------------------------------------------------
static inline int mouse_button(uint32_t d) { return (int)(d & 0xFF); }
static inline int mouse_pressed(uint32_t d) { return ((d >> 8) & 1) == 0; }
static inline int mouse_motion(uint32_t d) { return (int)((d >> 9) & 1); }
static inline int mouse_mods(uint32_t d) { return (int)((d >> 16) & 0x7); }

// ---------------------------------------------------------------------------
// Detección de PgUp/PgDn.
static int match_scroll(const uint8_t *b, int n, int *out_delta, int rows) {
  if (n == 4 && b[0] == 0x1b && b[1] == '[' && b[3] == '~') {
    if (b[2] == '5') {
      *out_delta = +(rows - 2);
      return 1;
    }
    if (b[2] == '6') {
      *out_delta = -(rows - 2);
      return 1;
    }
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Menú del botón derecho (copiar, pegar...).
static aui_menu_t g_menu;
static int g_menu_dirty;

static void repaint_all(void) {
  const uint32_t bg = 0xFF000000u | term_default_bg();
  for (int i = 0; i < g_cw * g_ch; i++)
    g_pixels[i] = bg;
  dirty_mark(&g_term, 0, 0);
  dirty_mark(&g_term, g_term.primary.cols - 1, g_term.primary.rows - 1);
  terminal_render(&g_term, g_pixels, g_cw, PAD_X, PAD_Y, g_cell_w, g_cell_h, font_system_mono());
  terminal_clear_dirty(&g_term);
  aui_canvas_t cv = {g_pixels, g_cw, g_ch};
  aui_menu_draw(&cv, &g_menu);
  sys_win_blit(g_win, 0, 0, g_cw, g_ch, 0, 0, g_cw, g_pixels);
  g_menu_dirty = 0;
}

static void flush_to_window(void) {
  if (g_menu_dirty || (g_menu.open && g_term.any_dirty)) {
    repaint_all();
    return;
  }
  if (!g_term.any_dirty)
    return;
  term_rect_t r = terminal_render(&g_term, g_pixels, g_cw, PAD_X, PAD_Y,
                                  g_cell_w, g_cell_h, font_system_mono());
  if (r.w <= 0 || r.h <= 0) {
    terminal_clear_dirty(&g_term);
    return;
  }
  sys_win_blit(g_win, r.x, r.y, r.w, r.h, r.x, r.y, g_cw, g_pixels);
  terminal_clear_dirty(&g_term);
}

// Lo que va a la shell. El master es no bloqueante: si el programa no lee (un
// pegado grande, p. ej.) lo que no cabe espera aquí y sale con POLLOUT, sin
// perder nada y sin congelar la ventana.
static uint8_t *g_out;
static size_t g_out_len, g_out_off, g_out_cap;

static void pty_flush(void) {
  // Pocos KB por vuelta del bucle: entre medias se lee el eco, que si no se
  // acumula en el núcleo hasta no caber.
  for (size_t sent = 0; g_out_off < g_out_len && sent < 8192;) {
    size_t c = g_out_len - g_out_off;
    ssize_t n = write(g_master, g_out + g_out_off, c < 2048 ? c : 2048);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno != EAGAIN)
      g_out_off = g_out_len; // la shell ya no está
    if (n <= 0)
      break;
    g_out_off += (size_t)n;
    sent += (size_t)n;
  }
  if (g_out_off == g_out_len)
    g_out_off = g_out_len = 0;
}

static void pty_send(const void *buf, size_t n) {
  if (g_master < 0 || !n)
    return;
  if (g_out_off) {
    memmove(g_out, g_out + g_out_off, g_out_len - g_out_off);
    g_out_len -= g_out_off;
    g_out_off = 0;
  }
  if (g_out_len + n > g_out_cap) {
    size_t cap = (g_out_len + n) * 2;
    uint8_t *p = realloc(g_out, cap);
    if (!p)
      return;
    g_out = p;
    g_out_cap = cap;
  }
  memcpy(g_out + g_out_len, buf, n);
  g_out_len += n;
  pty_flush();
}

static void flush_response(void) {
  if (g_term.response_len > 0 && g_master >= 0) {
    pty_send(g_term.response, g_term.response_len);
    g_term.response_len = 0;
  }
}

// ---------------------------------------------------------------------------
// [FIX #6] Convierte evento de ratón a celda del terminal y actúa.
// ---------------------------------------------------------------------------
static int g_sel_drag = 0;

static void term_copy_selection(void) {
  static char txt[256 * 1024];
  int n = terminal_sel_text(&g_term, txt, (int)sizeof(txt));
  if (n > 0)
    sys_clip_set(txt, n);
}

static void term_command(int cmd);

static void handle_mouse_event(const winsrv_event_t *ev) {
  int col = (ev->x - PAD_X) / g_cell_w;
  int row = (ev->y - PAD_Y) / g_cell_h;
  if (col < 0)
    col = 0;
  if (col >= g_term.primary.cols)
    col = g_term.primary.cols - 1;
  if (row < 0)
    row = 0;
  if (row >= g_term.primary.rows)
    row = g_term.primary.rows - 1;

  // Seleccion con el raton (boton izquierdo; con Shift tambien si la app
  // pidio mouse tracking).
  {
    int b = mouse_button(ev->data), pr = mouse_pressed(ev->data);
    int mo = mouse_motion(ev->data);
    int want = !g_term.mode_mouse || (mouse_mods(ev->data) & 1);
    if (want && b == 0) {
      if (pr && !mo) {
        g_sel_drag = 1;
        terminal_sel_clear(&g_term);
        g_term.sel_ax = g_term.sel_bx = col;
        g_term.sel_ay = g_term.sel_by = row;
        return;
      }
      if (g_sel_drag && pr && mo) {
        terminal_sel_set(&g_term, g_term.sel_ax, g_term.sel_ay, col, row);
        return;
      }
      if (g_sel_drag && !pr) {
        g_sel_drag = 0;
        if (g_term.sel_on) {
          term_copy_selection();
        }
        return;
      }
    }
  }

  int button = mouse_button(ev->data);
  int pressed = mouse_pressed(ev->data);
  int motion = mouse_motion(ev->data);
  int mods = mouse_mods(ev->data);

  // Wheel: si el shell no pidió mouse tracking, scrollear scrollback local.
  if ((button == 64 || button == 65) && !g_term.mode_mouse) {
    int lines = 3;
    terminal_scroll(&g_term, button == 64 ? +lines : -lines);
    return;
  }

  if (!g_term.mode_mouse) {
    if (button == 1 && pressed && !motion) // botón central: pegar
      term_command(MENU_CMD_PASTE);
    return;
  }

  // Wheel: pasar siempre al PTY (aunque sea release=1).
  // Motion sin botón: ignorar (no implementamos any-event tracking).
  if (motion && !pressed)
    return;

  terminal_mouse_event(&g_term, col, row, button, pressed, mods);
  flush_response();
}

// ---------------------------------------------------------------------------
// Procesa el input acumulado: scrollback, Home/End, o PTY.
// ---------------------------------------------------------------------------
// Teclas de flecha, Inicio y Fin en modo aplicación (DECCKM, lo piden vim, less,
// htop...): ESC O A en vez de ESC [ A.
static void send_keys(const uint8_t *buf, int n) {
  uint8_t out[sizeof(g_in_buf)];
  if (!g_term.mode_appcursor || n > (int)sizeof(out)) {
    pty_send(buf, (size_t)n);
    return;
  }
  for (int i = 0; i < n; i++) {
    out[i] = buf[i];
    if (i >= 1 && buf[i] == '[' && buf[i - 1] == 0x1b && i + 1 < n &&
        ((buf[i + 1] >= 'A' && buf[i + 1] <= 'D') || buf[i + 1] == 'H' || buf[i + 1] == 'F'))
      out[i] = 'O';
  }
  pty_send(out, (size_t)n);
}

static void process_input(const uint8_t *buf, int n) {
  // [FIX] En alternate screen no interceptamos NADA. PgUp/PgDn/Home/End
  // son para la app (top scrollea con ellos, vim los usa para moverse,
  // less también). Pasamos todo al PTY sin tocar el scrollback local.
  if (g_term.using_alternate) {
    if (g_master >= 0)
      send_keys(buf, n);
    return;
  }

  int delta = 0;
  if (match_scroll(buf, n, &delta, g_term.primary.rows)) {
    terminal_scroll(&g_term, delta);
    return;
  }

  if (n == 3 && buf[0] == 0x1b && buf[1] == '[') {
    if (buf[2] == 'H') {
      if (g_term.history_count > 0) {
        terminal_scroll(&g_term, g_term.history_count);
        return;
      }
    }
    if (buf[2] == 'F') {
      if (terminal_is_scrolled(&g_term)) {
        terminal_scroll_to_bottom(&g_term);
        return;
      }
    }
  }

  g_cursor_phase = 0;
  g_cursor_last_ms = monotonic_ms();

  if (g_master >= 0)
    send_keys(buf, n);
  terminal_scroll_to_bottom(&g_term);
}

// ---------------------------------------------------------------------------
static void enter_dead_mode(void) __attribute__((noreturn));

static void enter_dead_mode(void) {
  for (;;) {
    winsrv_event_t ev;
    if (sys_win_poll_event(g_win, &ev, 1) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) {
        sys_win_destroy(g_win);
        free(g_pixels);
        _exit(0);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// [FIX #3] Bracketed paste: Edición > Pegar de la barra de menús.
static void term_paste(char *text, size_t len) {
  if (!text || len == 0 || g_master < 0)
    return;
  // Como xterm: los saltos de línea son la tecla Intro. Sin ESC, para que lo
  // pegado no pueda cerrar el "bracketed paste" y ejecutarse solo.
  size_t k = 0;
  char prev = 0;
  for (size_t i = 0; i < len; i++) {
    char c = text[i];
    if (c != 0x1b && !(c == '\n' && prev == '\r'))
      text[k++] = c == '\n' ? '\r' : c;
    prev = c;
  }
  if (g_term.mode_bracketed_paste)
    pty_send("\033[200~", 6);
  pty_send(text, k);
  if (g_term.mode_bracketed_paste)
    pty_send("\033[201~", 6);
}

// Orden de la barra de menús o del menú del botón derecho.
static void term_command(int cmd) {
  if (cmd == MENU_CMD_COPY) {
    term_copy_selection();
  } else if (cmd == MENU_CMD_SELALL) {
    terminal_sel_set(&g_term, 0, 0, g_term.primary.cols - 1, g_term.primary.rows - 1);
  } else if (cmd == MENU_CMD_PASTE) {
    int n = sys_clip_get(NULL, 0);
    char *buf = n > 0 ? malloc((size_t)n) : NULL;
    if (buf) {
      int m = sys_clip_get(buf, n);
      if (m < n)
        n = m; // cambió entre las dos llamadas
      if (n > 0)
        term_paste(buf, (size_t)n);
      free(buf);
      terminal_scroll_to_bottom(&g_term);
    }
  } else if (cmd == CMD_CLEAR && g_master >= 0) {
    pty_send("\f", 1); // Ctrl+L: la shell limpia y repinta su línea
  }
}

// Devuelve 1 si el evento es del menú y no debe llegar al terminal.
static int menu_mouse(const winsrv_event_t *ev) {
  int b = mouse_button(ev->data), pr = mouse_pressed(ev->data), mo = mouse_motion(ev->data);
  if (g_menu.open) {
    int h = aui_menu_hit(&g_menu, ev->x, ev->y);
    if (mo) {
      g_menu_dirty |= h != g_menu.hover;
      g_menu.hover = h;
    } else if (pr) {
      g_menu.open = 0;
      g_menu_dirty = 1;
      if (h >= 0)
        term_command(g_menu.item[h].id);
    }
    return 1;
  }
  if (b != 2 || !pr || mo || (g_term.mode_mouse && !(mouse_mods(ev->data) & 1)))
    return 0;
  aui_canvas_t cv = {g_pixels, g_cw, g_ch};
  g_menu.n = 0;
  aui_menu_add(&g_menu, "sim-edit-copy", "Copiar", MENU_CMD_COPY, !g_term.sel_on);
  aui_menu_add(&g_menu, "sim-edit-paste", "Pegar", MENU_CMD_PASTE, sys_clip_get(NULL, 0) <= 0);
  aui_menu_add(&g_menu, "sim-edit-select-all", "Seleccionar todo", MENU_CMD_SELALL, 0);
  aui_menu_add(&g_menu, 0, "", 0, 0);
  aui_menu_add(&g_menu, "sim-edit-clear", "Limpiar pantalla", CMD_CLEAR, g_term.using_alternate);
  aui_menu_open(&g_menu, &cv, ev->x, ev->y);
  g_menu_dirty = 1;
  return 1;
}

// ---------------------------------------------------------------------------
// [U4] Búsqueda de subcadena (este programa no incluye <string.h> de libc).
static char *find_sub(char *hay, const char *needle) {
  for (; *hay; hay++) {
    const char *a = hay, *b = needle;
    while (*a && *b && *a == *b) {
      a++;
      b++;
    }
    if (!*b)
      return hay;
  }
  return (char *)0;
}

int main(int argc, char **argv) {
  // terminal -e ORDEN [ARGS...]: ejecuta ORDEN en lugar del shell (apps de
  // Linux con Terminal=true en su .desktop, p. ej. htop o vim).
  static char run_cmd[1024];
  if (argc > 2 && argv[1][0] == '-' && argv[1][1] == 'e' && !argv[1][2]) {
    size_t o = 0;
    for (int i = 2; i < argc; i++) {
      if (i > 2 && o + 1 < sizeof(run_cmd))
        run_cmd[o++] = ' ';
      // Una sola palabra es una orden del shell; varias son argumentos tal cual.
      int quote = argc > 3 && strpbrk(argv[i], " \t\n\"'\\$`&|;<>()*?[]#~!{}") != NULL;
      if (quote && o + 1 < sizeof(run_cmd))
        run_cmd[o++] = '\'';
      for (const char *c = argv[i]; *c && o + 5 < sizeof(run_cmd); c++) {
        if (quote && *c == '\'') {
          memcpy(run_cmd + o, "'\\''", 4);
          o += 4;
        } else
          run_cmd[o++] = *c;
      }
      if (quote && o + 1 < sizeof(run_cmd))
        run_cmd[o++] = '\'';
    }
    run_cmd[o] = 0;
  }

  const font_aa_t *font = font_system_mono();
  if (font) {
    g_font_h = font->height;
    g_cell_w = font->glyphs['M'].advance;
    if (g_cell_w <= 0)
      g_cell_w = 8;
    g_cell_h = g_font_h + 4;
  }

  int win_w = COLS * g_cell_w + 2 * PAD_X;
  int win_h = ROWS * g_cell_h + 2 * PAD_Y;

  int win = sys_win_create(80, 60, win_w, win_h + TERM_TITLEBAR_H, "Terminal");
  if (win < 0)
    return 1;
  /* Mismo icono que el lanzador (baldosa oscura) en los dos modos. */
  sys_win_set_icon(win, "/system/icons/app-terminal.bmp");
  sys_win_set_menu(win, MENU_CAP(MENU_CMD_PASTE) | MENU_CAP(MENU_CMD_COPY) |
                           MENU_CAP(MENU_CMD_SELALL));

  sys_win_set_min_size(win, 360, 200);
  sys_win_set_cursor(win, 7);
  g_win = win;
  g_cw = win_w;
  g_ch = win_h;

  g_pixels = (uint32_t *)malloc(g_cw * g_ch * sizeof(uint32_t));
  if (!g_pixels) {
    sys_win_destroy(win);
    return 1;
  }

  // Fondo inicial para el padding; el render dibuja también la celda y el
  // cursor antes del primer blit.
  const uint32_t k_bg = 0xFF000000u | term_default_bg();
  for (int i = 0; i < g_cw * g_ch; i++)
    g_pixels[i] = k_bg;

  if (terminal_init(&g_term, COLS, ROWS) != 0) {
    free(g_pixels);
    sys_win_destroy(win);
    return 1;
  }
  /* Tema actual antes del primer pintado: el margen (padding) se rellenaba
   * con el fondo oscuro aunque el sistema estuviera en modo claro. */
  terminal_set_theme(&g_term, (int)(sys_theme_get() & 1));
  {
    const uint32_t bg0 = 0xFF000000u | term_default_bg();
    for (int i = 0; i < g_cw * g_ch; i++)
      g_pixels[i] = bg0;
  }

  terminal_render(&g_term, g_pixels, g_cw, PAD_X, PAD_Y, g_cell_w, g_cell_h,
                  font_system_mono());
  sys_win_blit(win, 0, 0, g_cw, g_ch, 0, 0, g_cw, g_pixels);
  terminal_clear_dirty(&g_term);

  if (!environ || !environ[0]) {
    // Defaults de entorno. NO usamos `if (!environ)` porque terminal
    // llega con el entorno de init ya puesto (envc=8): el guard hacía
    // que estos setenv nunca corrieran. Con overwrite=0 solo se aplican
    // si la variable NO existe, así init sigue pudiendo sobreescribir
    // lo que quiera antes de que terminal arranque.
    setenv("PATH", "/usr/bin:/usr/sbin:/usr/local/bin:/bin:/sbin", 0);
    setenv("HOME", "/data", 0);
    setenv("USER", "root", 0);
    setenv("LOGNAME", "root", 0);
    setenv("SHELL", "/usr/bin/sh", 0);
    setenv("PWD", "/", 0);
    setenv("TMPDIR", "/tmp", 0);
    setenv("GIT_PAGER", "cat", 0);
    setenv("GIT_CONFIG_GLOBAL", "/dev/null", 0);
    setenv("GIT_CONFIG_SYSTEM", "/dev/null", 0);
  }

  // Lo que es este terminal, venga el entorno de donde venga: abierto desde el
  // Dock llegaba sin TERM y bash (modo "dumb") pasaba las líneas largas de lado,
  // con un '<' delante, en vez de seguir en la fila de abajo.
  setenv("TERM", "xterm-256color", 1);
  setenv("COLORTERM", "truecolor", 1);

  setenv("APPIMAGE_EXTRACT_AND_RUN", "1", 0); // tambien si lo abre el Dock

  int master = open("/dev/ptmx", O_RDWR | O_NONBLOCK);
  if (master < 0)
    enter_dead_mode();
  g_master = master;

  int pty_n = -1;
  if (ioctl(master, TIOCGPTN, &pty_n) < 0)
    enter_dead_mode();

  int unlock = 0;
  ioctl(master, TIOCSPTLCK, &unlock);

  char slave_path[32];
  snprintf(slave_path, sizeof(slave_path), "/dev/pts/%d", pty_n);
  int slave = open(slave_path, O_RDWR);
  if (slave < 0)
    enter_dead_mode();

  struct termios tio;
  if (tcgetattr(slave, &tio) == 0) {
    tio.c_iflag |= IUTF8; // borrar quita el carácter entero, también ñ o á
    tcsetattr(slave, TCSANOW, &tio);
  }

  struct winsize ws = {ROWS, COLS, 0, 0};
  ioctl(master, TIOCSWINSZ, &ws);

  // [U4] Login: aur.login=root (defecto, shell directo como root) |
  // auto:<usuario> (aurora-login -f usuario) | prompt (pide usuario y clave).
  char login_user[64] = "";
  int login_mode = 0; // 0 = root/sh, 1 = auto, 2 = prompt
  {
    char cl[1024];
    int cfd = open("/proc/cmdline", O_RDONLY);
    long cn = cfd >= 0 ? read(cfd, cl, sizeof(cl) - 1) : -1;
    if (cfd >= 0)
      close(cfd);
    if (cn > 0) {
      cl[cn] = '\0';
      char *lp = find_sub(cl, "aur.login=");
      if (lp) {
        lp += 10;
        size_t ll = 0;
        while (lp[ll] && lp[ll] != ' ' && lp[ll] != '\t' && lp[ll] != '\r' &&
               lp[ll] != '\n')
          ll++;
        if (ll >= 5 && !strncmp(lp, "auto:", 5) && ll - 5 < sizeof(login_user)) {
          memcpy(login_user, lp + 5, ll - 5);
          login_user[ll - 5] = '\0';
          login_mode = login_user[0] ? 1 : 0;
        } else if (ll == 6 && !strncmp(lp, "prompt", 6)) {
          login_mode = 2;
        }
      } else {
        // [U5b/U7.4] Sin aur.login: la sesion actual (/run/aurora-session, la
        // escribe init y cambia con aurora-switch) decide el usuario.
        int sfd = open("/run/aurora-session", O_RDONLY);
        if (sfd >= 0) {
          char sb[64];
          long sn = read(sfd, sb, sizeof(sb) - 1);
          close(sfd);
          if (sn > 0) {
            sb[sn] = '\0';
            long sl = 0;
            while (sb[sl] && sb[sl] != '\n' && sb[sl] != ' ')
              sl++;
            sb[sl] = '\0';
            int is_root = (sl == 4 && sb[0] == 'r' && sb[1] == 'o' && sb[2] == 'o' &&
                           sb[3] == 't');
            if (sl > 0 && !is_root && (unsigned long)sl < sizeof(login_user)) {
              memcpy(login_user, sb, (unsigned long)sl + 1);
              login_mode = 1;
            }
          }
        }
      }
    }
  }
  char *sh_argv[] = {"/usr/bin/sh", NULL};
  char *login_auto_argv[] = {"/usr/bin/aurora-login", "-f", login_user, NULL};
  char *login_prompt_argv[] = {"/usr/bin/aurora-login", NULL};
  char *run_argv[] = {"/usr/bin/sh", "-c", run_cmd, NULL};
  char **child_argv = sh_argv;
  if (login_mode && access("/usr/bin/aurora-login", 1) == 0)
    child_argv = login_mode == 1 ? login_auto_argv : login_prompt_argv;
  if (run_cmd[0])
    child_argv = run_argv;
  spawn_fds_t fds = {slave, slave, slave};
  int child_argc = (child_argv == login_auto_argv || child_argv == run_argv) ? 3 : 1;
  int child = spawn_args_fds(child_argv[0], child_argv, child_argc, &fds);
  close(slave);
  if (child < 0)
    enter_dead_mode();
  g_child = child;

  int child_pgid = child;
  ioctl(master, TIOCSPGRP, &child_pgid);
  g_cursor_last_ms = monotonic_ms();

  uint32_t theme_seen = sys_theme_get();
  terminal_set_theme(&g_term, (int)(theme_seen & 1));
  while (1) {
    // 0. Modo claro/oscuro: si cambió, reasigna colores y repinta todo.
    {
      uint32_t th = sys_theme_get();
      if (th != theme_seen) {
        theme_seen = th;
        terminal_set_theme(&g_term, (int)(th & 1));
        // Siempre todo: el número también cambia con el estilo del escritorio
        // aunque siga el mismo modo, y antes se borraba el texto sin repintarlo.
        repaint_all();
      }
    }
    // 1. Eventos de la ventana.
    winsrv_event_t ev;
    int events_processed = 0;
    while (events_processed < 64 && sys_win_poll_event(win, &ev, 0) > 0) {
      events_processed++;
      switch (ev.type) {
      case WINSRV_EV_TTY_INPUT:
        if (g_in_len < (int)sizeof(g_in_buf))
          g_in_buf[g_in_len++] = (uint8_t)ev.x;
        break;

      case WINSRV_EV_MOUSE:
        if (!menu_mouse(&ev))
          handle_mouse_event(&ev);
        break;

      case WINSRV_EV_MENU:
        term_command(ev.x);
        break;

      case WINSRV_EV_FOCUS:
        if (g_term.mode_focus_events && g_master >= 0) {
          const char seq[] = "\033[I";
          pty_send(seq, 3);
        }
        break;
      case WINSRV_EV_BLUR:
        if (g_term.mode_focus_events && g_master >= 0) {
          const char seq[] = "\033[O";
          pty_send(seq, 3);
        }
        break;

      case WINSRV_EV_RESIZE: {
        int new_cw = ev.x;
        int new_ch = ev.y;
        if (new_cw <= 2 * PAD_X || new_ch <= 2 * PAD_Y)
          break;

        int new_cols = (new_cw - 2 * PAD_X) / g_cell_w;
        int new_rows = (new_ch - 2 * PAD_Y) / g_cell_h;
        if (new_cols < 1)
          new_cols = 1;
        if (new_rows < 1)
          new_rows = 1;

        if (new_cols == g_term.primary.cols &&
            new_rows == g_term.primary.rows && new_cw == g_cw && new_ch == g_ch)
          break;

        uint32_t *new_pixels =
            (uint32_t *)malloc((size_t)new_cw * new_ch * sizeof(uint32_t));
        if (!new_pixels)
          break;

        const uint32_t k_bg = 0xFF000000u | term_default_bg();
        for (int i = 0; i < new_cw * new_ch; i++)
          new_pixels[i] = k_bg;

        free(g_pixels);
        g_pixels = new_pixels;
        g_cw = new_cw;
        g_ch = new_ch;
        g_menu.open = 0;

        // Siempre se repinta TODO: aunque no cambien las columnas ni las filas, el
        // buffer de píxeles es nuevo y está vacío.
        terminal_resize(&g_term, new_cols, new_rows);
        repaint_all();

        // Avisar al shell. ioctl(TIOCSWINSZ) ya envía SIGWINCH al
        // foreground pgroup del PTY; no hace falta el kill explícito.
        // Si lo dejábamos, el shell recibía SIGWINCH dos veces y podía
        // imprimir el prompt dos veces.
        struct winsize ws2 = {(unsigned short)new_rows,
                              (unsigned short)new_cols, 0, 0};
        ioctl(g_master, TIOCSWINSZ, &ws2);
        break;
      }

      case WINSRV_EV_CLOSE:
        if (g_child > 0)
          kill(g_child, SIGKILL);
        if (g_master >= 0)
          close(g_master);
        terminal_shutdown(&g_term);
        free(g_pixels);
        sys_win_destroy(win);
        _exit(0);

      default:
        break;
      }
    }

    // 2. Input acumulado.
    if (g_in_len > 0) {
      process_input(g_in_buf, g_in_len);
      g_in_len = 0;
    }

    // 3. Drenar el PTY.
    for (int pty_reads = 0; pty_reads < 32; pty_reads++) {
      struct pollfd pfd = {g_master, POLLIN, 0};
      int pr = poll(&pfd, 1, 0);
      if (pr <= 0 || !(pfd.revents & POLLIN))
        break;
      char buf[4096];  // salidas largas (apt, compilaciones) sin quedarse atras
      int64_t n = read(g_master, buf, sizeof(buf));
      if (n <= 0)
        break;
      if (g_term.sel_on)
        terminal_sel_clear(&g_term);
      terminal_feed(&g_term, (const uint8_t *)buf, (size_t)n);
      flush_response();
    }

    // 4. [FIX #10b] Animación del cursor.
    //
    // Patrón "hold + fade corto", como kitty/xterm/GNOME Terminal:
    //   - 450 ms opaco (alpha=255)
    //   -  80 ms fade out (255 -> 0)
    //   - 450 ms invisible (alpha=0)
    //   -  80 ms fade in (0 -> 255)
    // Ciclo total: 1060 ms. El cursor está visible ~53% del tiempo,
    // pero las transiciones son rápidas (5 frames cada una) y no se
    // percibe "flotando" como con una onda triangular lenta.
    uint64_t cursor_now = monotonic_ms();
    uint64_t elapsed_ms =
        (cursor_now >= g_cursor_last_ms) ? cursor_now - g_cursor_last_ms : 0;
    g_cursor_last_ms = cursor_now;
    g_cursor_phase = (g_cursor_phase + (elapsed_ms % 1060)) % 1060;

    uint8_t alpha;
    if (g_cursor_phase < 450) {
      alpha = 255;
    } else if (g_cursor_phase < 530) {
      alpha = (uint8_t)(255 - ((g_cursor_phase - 450) * 255) / 80);
    } else if (g_cursor_phase < 980) {
      alpha = 0;
    } else {
      alpha = (uint8_t)(((g_cursor_phase - 980) * 255) / 80);
    }
    terminal_set_cursor_alpha(&g_term, alpha);

    // 5. Render.
    flush_to_window();

    // 6. Reap child.
    if (g_child > 0) {
      int st = 0;
      if (waitpid(g_child, &st, WNOHANG) == g_child) {
        g_child = -1;
        if (run_cmd[0]) { // -e: la ventana queda abierta con lo que escribió
          static const char fin[] = "\r\n\033[2m[Proceso terminado]\033[0m";
          terminal_feed(&g_term, (const uint8_t *)fin, sizeof(fin) - 1);
        }
      }
    }

    // 7. Esperar 16 ms, o a que haya sitio para lo que falta por enviar.
    pty_flush();
    struct pollfd pfd = {g_master, POLLIN | (g_out_len ? POLLOUT : 0), 0};
    poll(&pfd, 1, 16);
  }
  return 0;
}