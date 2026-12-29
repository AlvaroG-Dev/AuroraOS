// kernel/audio_ctl.c — registro de mezcladores de sonido. Ver audio_ctl.h.
#include "audio_ctl.h"
#include "klog.h"
#include "kthread.h"
#include "mutex.h"
#include "spinlock.h"
#include "string.h"
#include "gfx/compositor.h"
#include "wait.h"

#define KSND_MAX 4

typedef struct {
  int used;
  char name[32];
  ksnd_mixer_ops_t ops;
  void *ctx;
  int vol, mute; // ultimo valor conocido
} ksnd_t;

static ksnd_t g_mx[KSND_MAX];
static spinlock_t g_lock;
static wait_queue_t g_wq;
static mutex_t g_apply;
static volatile uint32_t g_gen;
static int g_inited;
static volatile int g_pending_vol = -1, g_pending_mute = -1;
static volatile int g_want_vol = -1, g_want_mute = -1; // lo que ha elegido el usuario

static void init_once(void) {
  if (g_inited)
    return;
  g_inited = 1;
  spin_init(&g_lock);
  wait_queue_init(&g_wq);
  mutex_init(&g_apply);
}

static bool has_work(void *a) {
  (void)a;
  return g_pending_vol >= 0 || g_pending_mute >= 0;
}

static int active(void) {
  for (int i = 0; i < KSND_MAX; i++)
    if (g_mx[i].used)
      return i;
  return -1;
}

static int worker(void *arg) {
  (void)arg;
  for (;;) {
    wait_event(&g_wq, has_work, NULL);
    int v = g_pending_vol, m = g_pending_mute;
    g_pending_vol = g_pending_mute = -1;
    for (int i = 0; i < KSND_MAX; i++) {
      ksnd_t *x = &g_mx[i];
      mutex_lock(&g_apply);
      if (!x->used) { // con el mutex: ksnd_unregister lo espera antes de liberar ctx
        mutex_unlock(&g_apply);
        continue;
      }
      if (v >= 0 && x->ops.set_volume && x->ops.set_volume(x->ctx, v) == 0 &&
          g_pending_vol < 0) // si ya se pidio otro valor, la barra muestra ese
        x->vol = v;
      if (m >= 0 && x->ops.set_mute && x->ops.set_mute(x->ctx, m) == 0 &&
          g_pending_mute < 0)
        x->mute = m;
      mutex_unlock(&g_apply);
    }
    g_gen++;
    compositor_notify_clock_tick(); // teclas de volumen con el panel abierto
  }
  return 0;
}

static int g_worker_started;

int ksnd_register(const char *name, const ksnd_mixer_ops_t *ops, void *ctx) {
  init_once();
  if (!name || !ops)
    return -22;
  unsigned long fl = spin_lock_irqsave(&g_lock);
  int id = -1;
  for (int i = 0; i < KSND_MAX; i++)
    if (!g_mx[i].used) {
      id = i;
      break;
    }
  if (id < 0) {
    spin_unlock_irqrestore(&g_lock, fl);
    return -12;
  }
  ksnd_t *x = &g_mx[id];
  memset(x, 0, sizeof(*x));
  strncpy(x->name, name, sizeof(x->name) - 1);
  x->ops = *ops;
  x->ctx = ctx;
  x->vol = -1;
  x->mute = -1;
  x->used = 1;
  int start = !g_worker_started;
  g_worker_started = 1;
  spin_unlock_irqrestore(&g_lock, fl);
  if (ops->get_volume)
    x->vol = ops->get_volume(ctx);
  if (ops->get_mute)
    x->mute = ops->get_mute(ctx);
  if (g_want_vol >= 0 && x->vol >= 0)
    g_pending_vol = x->vol = g_want_vol;
  if (g_want_mute >= 0 && x->mute >= 0)
    g_pending_mute = x->mute = g_want_mute;
  if (start)
    kthread_run(worker, NULL, "ksnd");
  else
    wake_up_all(&g_wq);
  g_gen++;
  LOG_INFO("[audio] mezclador %s (vol %d, mute %d)", name, x->vol, x->mute);
  return id;
}

void ksnd_unregister(int id) {
  if (id < 0 || id >= KSND_MAX)
    return;
  unsigned long fl = spin_lock_irqsave(&g_lock);
  g_mx[id].used = 0;
  spin_unlock_irqrestore(&g_lock, fl);
  mutex_lock(&g_apply); // espera a que acabe una escritura en curso
  mutex_unlock(&g_apply);
  g_gen++;
}

int ksnd_present(void) { return active() >= 0; }
uint32_t ksnd_generation(void) { return g_gen; }

int ksnd_get_volume(void) {
  int i = active();
  return i < 0 ? -1 : g_mx[i].vol;
}
int ksnd_get_mute(void) {
  int i = active();
  return i < 0 ? -1 : g_mx[i].mute;
}

int ksnd_set_volume(int pct) {
  int i = active();
  if (i < 0)
    return -19;
  if (pct < 0)
    pct = 0;
  if (pct > 100)
    pct = 100;
  g_mx[i].vol = g_want_vol = pct; // la barra se mueve al instante
  g_pending_vol = pct;
  g_gen++;
  wake_up_all(&g_wq);
  return 0;
}

int ksnd_set_mute(int mute) {
  int i = active();
  if (i < 0)
    return -19;
  g_mx[i].mute = mute ? 1 : 0;
  g_pending_mute = g_want_mute = g_mx[i].mute;
  g_gen++;
  wake_up_all(&g_wq);
  return 0;
}

const char *ksnd_name(void) {
  int i = active();
  return i < 0 ? "" : g_mx[i].name;
}

void ksnd_wanted(int *vol, int *mute) {
  *vol = g_want_vol;
  *mute = g_want_mute;
}

void ksnd_restore(int vol, int mute) {
  if (vol >= 0 && g_want_vol < 0 && ksnd_set_volume(vol))
    g_want_vol = vol; // sin tarjeta aun: se aplica al registrarla
  if (mute >= 0 && g_want_mute < 0 && ksnd_set_mute(mute))
    g_want_mute = mute ? 1 : 0;
}
