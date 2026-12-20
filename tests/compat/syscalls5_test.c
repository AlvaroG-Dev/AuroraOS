// Zombis (SIGCHLD ignorado -> autoreap), nice real en el planificador.
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <signal.h>
#include <sched.h>
#include <time.h>
#include <dirent.h>
#include <sys/wait.h>
#include <sys/resource.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("  FALLO: " __VA_ARGS__); printf("\n"); bad++; } } while (0)

static int count_zombie_children(void) {
  DIR *d = opendir("/proc");
  struct dirent *e;
  int n = 0;
  pid_t me = getpid();
  while (d && (e = readdir(d))) {
    if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/%s/stat", e->d_name);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    if (fgets(buf, sizeof(buf), f)) {
      char *p = strrchr(buf, ')');
      char st; int ppid;
      if (p && sscanf(p + 2, "%c %d", &st, &ppid) == 2 && st == 'Z' && ppid == me) n++;
    }
    fclose(f);
  }
  if (d) closedir(d);
  return n;
}

static long spin_for(int secs) {
  struct timespec a, b;
  clock_gettime(CLOCK_MONOTONIC, &a);
  long loops = 0;
  do {
    for (int i = 0; i < 20000; i++) __asm__ volatile("" ::: "memory");
    loops++;
    clock_gettime(CLOCK_MONOTONIC, &b);
  } while (b.tv_sec - a.tv_sec < secs);
  return loops;
}

int main(void) {
  // --- 1. Con SIGCHLD ignorado los hijos no quedan zombis ---
  signal(SIGCHLD, SIG_IGN);
  for (int i = 0; i < 20; i++) {
    pid_t c = fork();
    if (c == 0) _exit(0);
  }
  {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do { usleep(200000); clock_gettime(CLOCK_MONOTONIC, &t1); } while (t1.tv_sec - t0.tv_sec < 3);
  }
  int z = count_zombie_children();
  CHECK(z == 0, "quedan %d zombis con SIGCHLD ignorado", z);
  errno = 0;
  pid_t wr = waitpid(-1, NULL, WNOHANG);
  CHECK(wr == -1 && errno == ECHILD, "waitpid debe dar ECHILD (devolvio %d, errno=%d)", (int)wr, errno);
  while (wr > 0) {
    char path[64], buf[256] = {0};
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)wr);
    FILE *f = fopen(path, "r");
    if (f) { if (!fgets(buf, sizeof(buf), f)) buf[0] = 0; fclose(f); }
    printf("  zombi residual pid=%d stat=%s\n", (int)wr, buf);
    wr = waitpid(-1, NULL, WNOHANG);
  }
  printf("autoreap OK (zombis=%d)\n", z);

  // --- 2. Con la accion por defecto, el zombi sigue hasta wait() ---
  signal(SIGCHLD, SIG_DFL);
  pid_t c = fork();
  if (c == 0) _exit(7);
  usleep(500000);
  int st = 0;
  CHECK(waitpid(c, &st, 0) == c && WEXITSTATUS(st) == 7, "waitpid");
  CHECK(count_zombie_children() == 0, "tras wait no quedan");
  printf("zombie normal OK\n");

  // --- 3. nice: dos hilos de CPU en la misma CPU, el de nice 19 recibe menos ---
  cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(0, &cs);
  int pa[2], pb[2];
  if (pipe(pa) || pipe(pb)) return 2;
  pid_t a = fork();
  if (a == 0) { sched_setaffinity(0, sizeof(cs), &cs); setpriority(PRIO_PROCESS, 0, 0);
    long l = spin_for(4); if (write(pa[1], &l, sizeof(l)) < 0) {} _exit(0); }
  pid_t b = fork();
  if (b == 0) { sched_setaffinity(0, sizeof(cs), &cs); setpriority(PRIO_PROCESS, 0, 19);
    long l = spin_for(4); if (write(pb[1], &l, sizeof(l)) < 0) {} _exit(0); }
  long la = 0, lb = 0;
  if (read(pa[0], &la, sizeof(la)) < 0) bad++;
  if (read(pb[0], &lb, sizeof(lb)) < 0) bad++;
  waitpid(a, 0, 0); waitpid(b, 0, 0);
  printf("nice 0: %ld vueltas, nice 19: %ld vueltas\n", la, lb);
  if (sysconf(_SC_NPROCESSORS_ONLN) == 1)
    CHECK(la > 0 && lb > 0 && la > lb * 2, "el de nice 0 deberia recibir >2x CPU");
  else
    printf("(con varias CPUs el reparto no se comprueba)\n");
  // permisos: bajar el nice sin capacidad no se comprueba aqui (el test corre como root)
  printf("SYSCALLS5-TEST: %s\n", bad ? "FAIL" : "OK");
  return bad != 0;
}
