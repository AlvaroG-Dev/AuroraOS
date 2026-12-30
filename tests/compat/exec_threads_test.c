// execve desde un proceso con hilos (como `flatpak run` -> bwrap).
// gcc -O1 -o exec_threads_test exec_threads_test.c -lpthread
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void *spin(void *a) {
  for (;;)
    if (a)
      pause();
    else
      sched_yield();
  return NULL;
}

static void *do_exec(void *a) {
  (void)a;
  char pid[16];
  snprintf(pid, sizeof pid, "%d", getpid());
  execl("/proc/self/exe", "x", "fin", pid, (char *)NULL);
  perror("execl");
  _exit(1);
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "fin")) {
    int tasks = 0;
    FILE *f = fopen("/proc/self/status", "r");
    char l[128];
    while (f && fgets(l, sizeof l, f))
      sscanf(l, "Threads: %d", &tasks);
    int ok = atoi(argv[2]) == getpid() &&
             syscall(SYS_gettid) == getpid() && tasks == 1;
    if (!ok)
      printf("pid=%d tid=%ld hilos=%d\n", getpid(), syscall(SYS_gettid), tasks);
    return !ok;
  }
  int fallos = 0;
  for (int i = 0; i < 40; i++) {
    int from_thread = i & 1; // alterna: exec desde main o desde otro hilo
    pid_t c = fork();
    if (c == 0) {
      pthread_t t[5];
      for (int k = 0; k < 4; k++)
        pthread_create(&t[k], NULL, spin, (k & 1) ? (void *)1 : NULL);
      if (from_thread) {
        pthread_create(&t[4], NULL, do_exec, NULL);
        for (;;)
          pause();
      }
      do_exec(NULL);
    }
    int st = 0;
    if (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st)) {
      printf("FALLO iter %d (%s) estado=0x%x\n", i,
             from_thread ? "hilo" : "main", st);
      fallos++;
    }
  }
  printf("exec_threads_test: %d fallos\n", fallos);
  return fallos != 0;
}
