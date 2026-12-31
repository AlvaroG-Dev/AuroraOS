// Un disco duro (tests/perf/suite.sh con IOPS=150): cuanto se para un programa que
// ya tiene todo en memoria mientras otro busca archivos en frio, y cuantas
// escrituras cuesta crear y borrar ficheros pequenos.
//   TREE=1 IOPS=150 DISK=ext4 JSIZE=16 tests/perf/suite.sh tests/perf/hdd_bench.c
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile int stop;
static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static void *cold(void *a) {
  double t0 = now();
  int n = 0;
  struct stat st;
  char p[128];
  for (int d = 0; d < 40; d++)
    for (int f = 0; f < 60; f++) {
      snprintf(p, sizeof(p), "/mnt/arbol/d%02d/fichero-%03d.txt", d, (f * 37) % 60);
      n += stat(p, &st) == 0;
    }
  printf("SUITE hdd: 2400 stat en frio %.0f ms (%d bien)\n", now() - t0, n);
  stop = 1;
  return NULL;
}
static unsigned long wr_ios(void) {
  char l[256];
  unsigned long w = 0, best = 0;
  FILE *f = fopen("/proc/diskstats", "r");
  while (f && fgets(l, sizeof(l), f)) {
    char nm[32];
    if (sscanf(l, "%*d %*d %31s %*u %*u %*u %*u %lu", nm, &w) == 2 && w > best)
      best = w;
  }
  if (f)
    fclose(f);
  return best;
}
int main(void) {
  struct stat st;
  setvbuf(stdout, NULL, _IONBF, 0);
  mkdir("/mnt/caliente", 0755);
  close(open("/mnt/caliente/a", O_CREAT | O_RDWR, 0644));
  stat("/mnt/caliente/a", &st);
  pthread_t t;
  pthread_create(&t, NULL, cold, NULL);
  double mx = 0;
  int n = 0, slow = 0;
  while (!stop) {
    double a = now();
    stat("/mnt/caliente/a", &st);
    a = now() - a;
    n++;
    slow += a > 5;
    if (a > mx)
      mx = a;
    usleep(1000);
  }
  pthread_join(t, NULL);
  printf("SUITE hdd: stat de algo ya en memoria: %d, %d de mas de 5 ms, peor %.1f ms\n",
         n, slow, mx);
  unsigned long w0 = wr_ios();
  double t0 = now();
  int ops = 0;
  while (now() - t0 < 25000) {
    char p[96];
    for (int i = 0; i < 10; i++, ops++) {
      snprintf(p, sizeof(p), "/mnt/arbol/d%02d/tmp-%d", (ops * 7) % 40, ops);
      int fd = open(p, O_CREAT | O_RDWR, 0644);
      write(fd, p, sizeof(p));
      close(fd);
      if (ops % 2)
        unlink(p);
    }
    usleep(100000);
  }
  printf("SUITE hdd: %d ficheros pequenos en 25 s, %lu escrituras al disco\n", ops,
         wr_ios() - w0);
  return 0;
}
