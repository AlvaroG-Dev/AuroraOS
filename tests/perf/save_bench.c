// Cuanto tarda guardar un fichero como VS Code (open O_TRUNC, write, fdatasync,
// close), con el disco en reposo y mientras otro programa escribe sin sincronizar.
//   IOPS=150 DISK=ext4 JSIZE=16 tests/perf/suite.sh tests/perf/save_bench.c
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile int stop, mode;
static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
// 1: una descarga (fichero nuevo, 64 KiB cada 20 ms). 2: muchos ficheros pequenos
// (cache de un navegador). 3: reescribe a saltos un fichero que ya existia.
static void *noise(void *a) {
  static char b[65536];
  memset(b, 7, sizeof(b));
  int big = -1, old = -1;
  for (int i = 0; !stop; i++) {
    char p[64];
    if (mode == 1) {
      if (big < 0)
        big = open("/mnt/descarga", O_CREAT | O_WRONLY | O_TRUNC, 0644);
      write(big, b, sizeof(b));
      usleep(20000);
    } else if (mode == 2) {
      snprintf(p, sizeof(p), "/mnt/cache/%d", i % 400);
      int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
      write(fd, b, 9000);
      close(fd);
      usleep(10000);
    } else if (mode == 3) {
      if (old < 0)
        old = open("/mnt/datos.bin", O_WRONLY);
      pwrite(old, b, 4096, (long)(i * 7919 % 1400) * 4096);
      usleep(5000);
    } else
      usleep(5000);
  }
  return NULL;
}
static int cmp(const void *a, const void *b) {
  double d = *(double *)a - *(double *)b;
  return d < 0 ? -1 : d > 0;
}
static void run(const char *nm, int m) {
  enum { N = 15 };
  double op[N], sy[N], tot[N], mo = 0;
  char buf[6000];
  mode = m;
  sleep(3);
  for (int i = 0; i < N; i++) {
    memset(buf, 'a' + i, sizeof(buf));
    double t0 = now();
    int fd = open("/mnt/proj/a.c", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    write(fd, buf, sizeof(buf) - i);
    double t1 = now();
    if (fdatasync(fd) != 0)
      printf("SUITE save: FALLO fdatasync\n");
    double t2 = now();
    close(fd);
    op[i] = t1 - t0, sy[i] = t2 - t1, tot[i] = now() - t0;
    if (op[i] > mo)
      mo = op[i];
    usleep(350000);
  }
  qsort(tot, N, sizeof(double), cmp);
  qsort(sy, N, sizeof(double), cmp);
  printf("SUITE save %-10s mediana %.0f ms, peor %.0f ms (open+write peor %.0f, fdatasync mediana %.0f)\n",
         nm, tot[N / 2], tot[N - 1], mo, sy[N / 2]);
}
int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  mkdir("/mnt/proj", 0755);
  mkdir("/mnt/cache", 0755);
  pthread_t t;
  pthread_create(&t, NULL, noise, NULL);
  run("reposo", 0);
  run("descarga", 1);
  run("cache", 2);
  run("reescribe", 3);
  stop = 1;
  pthread_join(t, NULL);
  return 0;
}
