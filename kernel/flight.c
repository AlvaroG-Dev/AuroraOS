// kernel/flight.c - ver flight.h
#include "flight.h"
#include "cpu.h"
#include "cmdline.h"
#include "klog.h"
#include "string.h"
#include "process.h"

#define FLIGHT_N 256 // potencia de 2

struct flight_ev {
  uint64_t tsc;
  uint64_t a, b, c;
  const char *tag;
  int32_t pid;
  int32_t cpu;
};

static struct flight_ev g_ring[FLIGHT_N];
static volatile uint64_t g_head;
static uint8_t g_gpu_pid[8192];

static inline uint64_t rd_tsc(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}

void flight_mark_gpu_pid(int pid) {
  if (pid > 0 && pid < (int)sizeof(g_gpu_pid))
    g_gpu_pid[pid] = 1;
}

int flight_is_gpu_pid(int pid) {
  return pid > 0 && pid < (int)sizeof(g_gpu_pid) && g_gpu_pid[pid];
}

// aur.flight=1: ademas de guardarlos en el anillo, cada evento sale por el log
// (que se vuelca a /data cada 100 ms). Sirve cuando el sistema se congela sin
// llegar a hacer panic: los ultimos eventos quedan en aurora.log.
static int flight_log_mode(void) {
  static int mode = -1;
  if (mode < 0) {
    char v[8];
    mode = cmdline_get("aur.flight", v, sizeof(v)) && v[0] == '1';
  }
  return mode;
}

void flight_rec(const char *tag, uint64_t a, uint64_t b, uint64_t c) {
  if (flight_log_mode()) {
    static uint32_t nmap;
    int quiet = !strcmp(tag, "devmap") && (__atomic_fetch_add(&nmap, 1, __ATOMIC_RELAXED) & 31);
    if (!quiet) {
      process_t *lp = process_current();
      LOG_INFO("[FLIGHT] cpu%d pid%d %s %lx %lx %lx", smp_processor_id(),
               lp ? (int)lp->pid : -1, tag, (unsigned long)a, (unsigned long)b,
               (unsigned long)c);
    }
  }
  uint64_t i = __atomic_fetch_add(&g_head, 1, __ATOMIC_RELAXED);
  struct flight_ev *e = &g_ring[i & (FLIGHT_N - 1)];
  process_t *p = process_current();
  e->tsc = rd_tsc();
  e->a = a;
  e->b = b;
  e->c = c;
  e->pid = p ? (int32_t)p->pid : -1;
  e->cpu = smp_processor_id();
  __atomic_store_n(&e->tag, tag, __ATOMIC_RELEASE);
}

void flight_dump(int n) {
  uint64_t head = __atomic_load_n(&g_head, __ATOMIC_RELAXED);
  uint64_t have = head < FLIGHT_N ? head : FLIGHT_N;
  if (n <= 0 || (uint64_t)n > have)
    n = (int)have;
  uint64_t hz = klog_get_tsc_freq();
  uint64_t last = head ? g_ring[(head - 1) & (FLIGHT_N - 1)].tsc : 0;
  LOG_PANIC("--- registrador de vuelo: ultimos %d de %lu eventos (ms antes del ultimo) ---",
            n, (unsigned long)head);
  for (int k = n; k >= 1; k--) {
    struct flight_ev *e = &g_ring[(head - (uint64_t)k) & (FLIGHT_N - 1)];
    if (!e->tag)
      continue;
    uint64_t us = hz ? (last - e->tsc) / (hz / 1000000) : 0;
    LOG_PANIC("-%lu.%03lums cpu%d pid%d %s %lx %lx %lx", (unsigned long)(us / 1000),
              (unsigned long)(us % 1000), (int)e->cpu, (int)e->pid, e->tag,
              (unsigned long)e->a, (unsigned long)e->b, (unsigned long)e->c);
  }
}
