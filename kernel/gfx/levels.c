// kernel/gfx/levels.c — recuerda volumen, silencio y brillo entre arranques.
//
// Solo se guarda lo que ha elegido el usuario (no lo que lee el hardware al
// arrancar) en /data/aurora-levels, un par de segundos despues del ultimo
// cambio. /data y los drivers de sonido y graficos llegan tarde y en cualquier
// orden: el valor restaurado espera en audio_ctl.c / backlight.c.
#include "../audio_ctl.h"
#include "../backlight.h"
#include "../heap.h"
#include "../kthread.h"
#include "../string.h"
#include "../vfs.h"
#include "../wait.h"
#include "compositor.h"

extern int snprintf(char *buf, size_t size, const char *fmt, ...);

#define LEVELS_FILE "/data/aurora-levels"

static bool never(void *a) {
  (void)a;
  return false;
}

/* Valor de "clave=N" en el texto, o -1. */
static int get_key(const char *t, size_t len, const char *key) {
  size_t kl = strlen(key);
  for (size_t i = 0; i + kl < len; i++) {
    if ((i && t[i - 1] != '\n') || strncmp(t + i, key, kl) || t[i + kl] != '=')
      continue;
    int v = -1;
    for (size_t j = i + kl + 1; j < len && t[j] >= '0' && t[j] <= '9' && v <= 1000; j++)
      v = (v < 0 ? 0 : v) * 10 + (t[j] - '0');
    return v <= 100 ? v : -1;
  }
  return -1;
}

static int load(void) {
  void *buf = NULL;
  size_t len = 0;
  if (vfs_read_all(LEVELS_FILE, &buf, &len) != 0 || !buf)
    return 0;
  ksnd_restore(get_key(buf, len, "volume"), get_key(buf, len, "mute"));
  kbl_restore(get_key(buf, len, "brightness"));
  kfree(buf);
  return 1;
}

static int levels_thread(void *arg) {
  (void)arg;
  static wait_queue_t wq;
  wait_queue_init(&wq);
  char saved[64] = "", prev[64] = "", now[64];
  int loaded = 0;
  for (int i = 0;; i++) {
    if (!loaded && i < 120)
      loaded = load();
    int v, m, b = kbl_wanted();
    ksnd_wanted(&v, &m);
    snprintf(now, sizeof(now), "volume=%d\nmute=%d\nbrightness=%d\n", v, m, b);
    if (loaded && !saved[0]) /* lo recien restaurado no hay que volver a escribirlo */
      strcpy(saved, now);
    if ((v >= 0 || m >= 0 || b >= 0) && strcmp(now, saved) && !strcmp(now, prev)) {
      compositor_setting_save(LEVELS_FILE, now);
      strcpy(saved, now);
    }
    strcpy(prev, now);
    wait_event_timeout(&wq, never, NULL, 1000);
  }
  return 0;
}

void levels_start(void) { kthread_run(levels_thread, NULL, "levels"); }
