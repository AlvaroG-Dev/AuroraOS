// Tiempo de CPU en /proc, times, getrusage y relojes: todos deben coincidir.
// Tambien pasa en Linux.   gcc -O2 -static -pthread -o cputime_test cputime_test.c
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int bad;
#define T(c, name)                                                             \
  do {                                                                         \
    if (!(c)) bad++;                                                           \
    printf("%s %s\n", (c) ? "ok   " : "FALLO", name);                          \
  } while (0)
static double ck(clockid_t c) {
  struct timespec t;
  clock_gettime(c, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}
static double pstat(const char *path) { // utime + stime en segundos
  char b[1024];
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  size_t n = fread(b, 1, sizeof b - 1, f);
  fclose(f);
  b[n] = 0;
  unsigned long u = 0, s = 0;
  char *p = strrchr(b, ')');
  if (p) sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &u, &s);
  return (double)(u + s) / (double)sysconf(_SC_CLK_TCK);
}
static double ru(int who) {
  struct rusage r;
  getrusage(who, &r);
  return r.ru_utime.tv_sec + r.ru_stime.tv_sec +
         (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
static void burn(double s) {
  double e = ck(CLOCK_THREAD_CPUTIME_ID) + s;
  while (ck(CLOCK_THREAD_CPUTIME_ID) < e)
    for (volatile int i = 0; i < 1000; i++) {}
}
static int near(double a, double b, double tol) { return a > b - tol && a < b + tol; }
static int tid2;
static volatile int fin;
static void *thr(void *a) {
  (void)a;
  tid2 = (int)syscall(SYS_gettid);
  burn(0.3);
  while (!fin) usleep(1000);
  return 0;
}
int main(void) {
  setvbuf(stdout, 0, _IONBF, 0);
  char p[64];
  burn(1.0);
  double c = ck(CLOCK_PROCESS_CPUTIME_ID);
  T(near(pstat("/proc/self/stat"), c, 0.06), "/proc/self/stat = reloj de CPU");
  T(near(ru(RUSAGE_SELF), c, 0.06), "getrusage = reloj de CPU");
  struct tms t;
  clock_t r0 = times(&t);
  T(near((double)(t.tms_utime + t.tms_stime) / 100, c, 0.06), "times = reloj de CPU");
  usleep(200000);
  T(near((double)(times(&t) - r0) / 100, 0.2, 0.1), "times() cuenta en centesimas");
  // Dormir a plazos de 1 ms no gasta CPU
  double c0 = ck(CLOCK_PROCESS_CPUTIME_ID), s0 = pstat("/proc/self/stat"), w0 = ck(CLOCK_MONOTONIC);
  while (ck(CLOCK_MONOTONIC) - w0 < 1.0) usleep(1000);
  double c1 = ck(CLOCK_PROCESS_CPUTIME_ID) - c0, s1 = pstat("/proc/self/stat") - s0;
  printf("  1 s despertando cada 1 ms: reloj %.3f s, /proc %.3f s\n", c1, s1);
  T(near(s1, c1, 0.05), "despertar con el tick no parece CPU");
  pthread_t th;
  pthread_create(&th, 0, thr, 0);
  usleep(100000);
  while (!tid2) usleep(1000);
  double b0 = ck(CLOCK_MONOTONIC);
  snprintf(p, sizeof p, "/proc/self/task/%d/stat", tid2);
  while (pstat(p) < 0.28 && ck(CLOCK_MONOTONIC) - b0 < 5) usleep(10000);
  T(near(pstat(p), 0.3, 0.06), "/proc/self/task/<tid>/stat es de ese hilo");
  fin = 1;
  pthread_join(th, 0);
  pid_t k = fork();
  if (!k) {
    burn(0.5);
    _exit(0);
  }
  struct rusage kr;
  wait4(k, 0, 0, &kr);
  double kt = kr.ru_utime.tv_sec + kr.ru_stime.tv_sec + (kr.ru_utime.tv_usec + kr.ru_stime.tv_usec) / 1e6;
  T(near(kt, 0.5, 0.06), "wait4 da la CPU del hijo");
  T(near(ru(RUSAGE_CHILDREN), kt, 0.03), "RUSAGE_CHILDREN");
  times(&t);
  T(near((double)(t.tms_cutime + t.tms_cstime) / 100, kt, 0.04), "times: hijos");
  FILE *f = fopen("/proc/stat", "r");
  unsigned long u = 0, ni, sy = 0, id = 0;
  if (f && fscanf(f, "cpu %lu %lu %lu %lu", &u, &ni, &sy, &id) != 4) u = id = 0;
  if (f) fclose(f);
  T(u + sy > 100 && id > 0, "/proc/stat cuenta CPU y ociosa");
  printf("cputime_test: %d fallos\n", bad);
  return bad != 0;
}
