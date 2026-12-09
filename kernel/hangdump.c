// kernel/hangdump.c - ver hangdump.h
#include "hangdump.h"
#include "cmdline.h"
#include "flight.h"
#include "klog.h"
#include "nmi_wd.h"
#include "cpu.h"
#include <stdint.h>

extern uint32_t compositor_kms_flips(void);
extern void sched_hang_dump(void);
extern void boot_console_panic_screen(void);
extern uint64_t klog_get_tsc_freq(void);

static int g_state; // 0 sin mirar, 1 activo, -1 desactivado
static uint32_t g_last_flips;
static uint64_t g_last_change;
static int g_dumps;

void hangdump_tick(void) {
  if (smp_processor_id() != 0 || g_state < 0)
    return;
  if (g_state == 0) {
    char v[8];
    g_state = (cmdline_get("aur.hangdump", v, sizeof(v)) && v[0] == '1') ? 1 : -1;
    if (g_state < 0)
      return;
  }
  uint32_t f = compositor_kms_flips();
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t now = ((uint64_t)hi << 32) | lo;
  uint64_t hz = klog_get_tsc_freq();
  if (!hz)
    return;
  if (f != g_last_flips || g_last_change == 0) {
    g_last_flips = f;
    g_last_change = now;
    return;
  }
  if (f == 0 || g_dumps >= 4 || now - g_last_change < 6 * hz)
    return;
  g_dumps++;
  g_last_change = now; // proximo volcado, 6 s despues si sigue parado
  boot_console_panic_screen();
  LOG_PANIC("=== [HANGDUMP #%d] el compositor no presenta desde hace 6 s (flips=%u) ===",
            g_dumps, (unsigned)f);
  sched_hang_dump();
  nmi_wd_dump();
  flight_dump(24);
  LOG_PANIC("=== [HANGDUMP] fin ===");
}
