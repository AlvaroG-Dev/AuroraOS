// Ventanas de Aurora en memoria para probar en el host una app nativa: lo incluye la
// copia de user/syscall.h que prepara selector_host.py. Las órdenes llegan por el
// FIFO de SEL_CTL y siempre van a la ventana de arriba:
//   click X Y [ctrl|shift]   move X Y   wheel X Y 64|65   text TECLAS   shot FICHERO
#pragma once
#include <stdio.h>
#undef WINMOCK_MAX
#define WINMOCK_MAX 16
static struct { int on, w, h, nq, parent; uint32_t *px; winsrv_event_t q[512]; } wm_win[WINMOCK_MAX];
static int wm_top = -1;
static void wm_push(uint32_t type, int x, int y, uint32_t data) {
  if (wm_top >= 0 && wm_win[wm_top].nq < 512)
    wm_win[wm_top].q[wm_win[wm_top].nq++] = (winsrv_event_t){type, x, y, data};
}
static void wm_log(const char *s) {
  const char *p = getenv("SEL_LOG");
  FILE *f = p ? fopen(p, "a") : NULL;
  if (f) { fprintf(f, "%s\n", s); fclose(f); }
}
static void wm_cmd(char *l) {
  int x, y, b; char m[16] = "", t[400];
  if (sscanf(l, "click %d %d %15s", &x, &y, m) >= 2) {
    uint32_t k = m[0] == 'c' ? 1u << 10 : m[0] == 's' ? 1u << 11 : 0;
    wm_push(WINSRV_EV_MOUSE, x, y, 1u << 9);
    wm_push(WINSRV_EV_MOUSE, x, y, k);
    wm_push(WINSRV_EV_MOUSE, x, y, k | 1u << 8);
  } else if (sscanf(l, "move %d %d", &x, &y) == 2) wm_push(WINSRV_EV_MOUSE, x, y, 1u << 9);
  else if (sscanf(l, "wheel %d %d %d", &x, &y, &b) == 3) wm_push(WINSRV_EV_MOUSE, x, y, (uint32_t)b);
  else if (!strncmp(l, "text ", 5)) for (char *c = l + 5; *c; c++) wm_push(WINSRV_EV_TTY_INPUT, *c == '~' ? 13 : (unsigned char)*c, 0, 0);
  else if (!strncmp(l, "shot ", 5) && wm_top >= 0) {
    snprintf(t, sizeof(t), "%s.part", l + 5);
    FILE *f = fopen(t, "w");
    fprintf(f, "P6 %d %d 255\n", wm_win[wm_top].w, wm_win[wm_top].h);
    for (int i = 0; i < wm_win[wm_top].w * wm_win[wm_top].h; i++) {
      uint32_t p = wm_win[wm_top].px[i];
      fputc(p >> 16 & 255, f); fputc(p >> 8 & 255, f); fputc(p & 255, f);
    }
    fclose(f);
    syscall(82, (uint64_t)t, (uint64_t)(l + 5), 0, 0, 0);
  }
}
static __attribute__((noinline, unused)) long wm_syscall(uint64_t n, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) {
  static int fd = -2; static char buf[4096]; static int len; char t[200];
  (void)b; (void)e;
  if (fd == -2) {
    const char *p = getenv("SEL_CTL");
    fd = p ? (int)syscall(2, (uint64_t)p, 2 | 0x800, 0, 0, 0) : -1;
  }
  switch (n) {
  case ASYS_SCREEN_SIZE: {
    const char *s = getenv("SEL_SCREEN"); int w = 1366, h = 768;
    if (s) sscanf(s, "%dx%d", &w, &h);
    return w << 16 | h; }
  case ASYS_THEME_GET: return getenv("SEL_LIGHT") ? 1 : 0;
  case ASYS_WIN_CREATE: case ASYS_WIN_CREATE_EX:
    for (int i = 0; i < WINMOCK_MAX; i++)
      if (!wm_win[i].on) {
        wm_win[i].on = 1; wm_win[i].w = (int)c; wm_win[i].h = (int)d - 38; wm_win[i].nq = 0;
        wm_win[i].px = calloc((size_t)(c * d), 4); wm_top = i;
        snprintf(t, sizeof(t), "win %d %dx%d %s", i, (int)c, (int)d, n == ASYS_WIN_CREATE_EX ? (char *)(e + 4) : "");
        wm_log(t);
        return i;
      }
    return -1;
  case ASYS_WIN_DESTROY:
    wm_win[a].on = 0; free(wm_win[a].px); wm_top = -1;
    for (int i = 0; i < WINMOCK_MAX; i++) if (wm_win[i].on) wm_top = i;
    return 0;
  case ASYS_WIN_SET_STATE:
    if (b >> 27 & 1) { snprintf(t, sizeof(t), "parent %d %d modal %d", (int)a, (int)(b & 255), (int)(b >> 8 & 1)); wm_log(t); }
    return 0;
  case ASYS_WIN_BLIT: {
    winsrv_blit_args_t *g = (winsrv_blit_args_t *)a;
    for (int y = 0; y < (int)g->h; y++)
      for (int x = 0; x < (int)g->w; x++)
        if (g->y + y < wm_win[g->win_id].h && g->x + x < wm_win[g->win_id].w)
          wm_win[g->win_id].px[(g->y + y) * wm_win[g->win_id].w + g->x + x] = g->pixels[(g->src_y + y) * g->src_stride + g->src_x + x];
    return 0; }
  case ASYS_WIN_POLL_EVENT: {
    long r = fd >= 0 && !wm_win[a].nq ? syscall(0, (uint64_t)fd, (uint64_t)(buf + len), sizeof(buf) - 1 - (size_t)len, 0, 0) : 0;
    if (r > 0) len += (int)r;
    buf[len] = 0;
    char *nl;
    if (!wm_win[a].nq && (nl = strchr(buf, '\n'))) { // una orden cada vez: puede abrir otra ventana
      *nl = 0; wm_cmd(buf); len -= (int)(nl + 1 - buf); memmove(buf, nl + 1, (size_t)len + 1);
    }
    if (!wm_win[a].nq) return 0;
    *(winsrv_event_t *)b = wm_win[a].q[0];
    memmove(wm_win[a].q, wm_win[a].q + 1, (size_t)--wm_win[a].nq * sizeof(winsrv_event_t));
    return 1; }
  }
  return 0;
}
