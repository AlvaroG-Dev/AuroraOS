// Lo que deja un proceso al salir:
//   1. una tarea nueva no hereda la clase de E/S "idle" de otra ya muerta;
//   2. un zombi sin recoger no retiene su memoria (como exit_mm de Linux);
//   3. wait4 sigue dando ru_maxrss;
//   4. hilos, memfd, espacios de PID y SIGKILL no pierden paginas.
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define OK(c, ...) do { int ok_ = (c); printf("%s: ", ok_ ? "ok" : "FALLO"); printf(__VA_ARGS__); puts(""); bad += !ok_; } while (0)

static long mem_free_kb(void) {
  char b[4096];
  long v = -1;
  FILE *f = fopen("/proc/meminfo", "r");
  while (f && fgets(b, sizeof(b), f))
    if (sscanf(b, "MemFree: %ld", &v) == 1)
      break;
  if (f)
    fclose(f);
  return v;
}
static void *toucher(void *a) {
  char *p = mmap(0, 4 << 20, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memset(p, 1, 4 << 20);
  for (;;)
    a ? pause() : sched_yield();
}
static void touch(size_t n) {
  memset(mmap(0, n, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), 1, n);
}
static void round_of(int k) {
  pid_t p = fork();
  if (p == 0) {
    if (k % 3 == 2 && unshare(CLONE_NEWUSER | CLONE_NEWPID) == 0 && fork() == 0) {
      for (int i = 0; i < 3; i++)
        if (fork() == 0) { // huerfanos: mueren con el init del espacio
          touch(2 << 20);
          for (;;) pause();
        }
      usleep(20000);
      _exit(0);
    }
    pthread_t t;
    for (long i = 0; i < 6; i++)
      pthread_create(&t, 0, toucher, (void *)(i & 1));
    int m = memfd_create("x", 0);
    ftruncate(m, 8 << 20);
    memset(mmap(0, 8 << 20, 3, MAP_SHARED, m, 0), 2, 8 << 20);
    usleep(30000);
    if (k & 1)
      exit(0);
    for (;;) pause();
  }
  usleep(60000);
  kill(p, SIGKILL);
  waitpid(p, 0, 0);
}

int main(void) {
  mount("proc", "/proc", "proc", 0, 0);
  int n = 0, cls = 0;
  for (int i = 0; i < 60; i++) {
    pid_t p = fork();
    if (p == 0) {
      syscall(SYS_ioprio_set, 1, 0, 3 << 13);
      _exit(0);
    }
    waitpid(p, 0, 0);
    usleep(2000);
    if ((p = fork()) == 0)
      _exit(syscall(SYS_ioprio_get, 1, 0) >> 13 == 3);
    waitpid(p, &cls, 0);
    n += WEXITSTATUS(cls);
  }
  OK(n == 0, "procesos nuevos con E/S idle sin pedirla: %d de 60", n);

  long a = mem_free_kb();
  pid_t p = fork();
  if (p == 0) {
    touch(200 << 20);
    _exit(0);
  }
  char st = 0;
  for (int i = 0; i < 500 && st != 'Z'; i++) {
    char b[64];
    usleep(10000);
    snprintf(b, sizeof(b), "/proc/%d/stat", p);
    FILE *f = fopen(b, "r");
    if (!f || fscanf(f, "%*d (%*[^)]) %c", &st) != 1)
      st = 0;
    if (f)
      fclose(f);
  }
  OK(st == 'Z', "el hijo es un zombi sin recoger");
  long z = mem_free_kb();
  OK(a - z < 20000, "memoria que retiene un zombi de 200 MiB: %ld KiB", a - z);
  struct rusage ru;
  OK(wait4(p, 0, 0, &ru) == p, "wait4 lo recoge");
  OK(ru.ru_maxrss > 200000, "ru_maxrss del hijo: %ld KiB", ru.ru_maxrss);

  static const char *nom[] = {"SIGKILL con hilos", "exit con hilos", "espacio de PID"};
  for (int t = 0; t < 3; t++) {
    for (int k = 0; k < 8; k++)
      round_of(t);
    usleep(700000);
    a = mem_free_kb();
    for (int k = 0; k < 40; k++)
      round_of(t);
    usleep(700000);
    z = mem_free_kb();
    OK(a - z < 2000, "memoria perdida en 40 rondas de %s: %ld KiB", nom[t], a - z);
  }
  return bad != 0;
}
