// init minimo: ejecuta en orden los programas de /t y dice el resultado de cada
// uno. Lo arranca tests/perf/suite.sh. Con un disco ext2 lo monta en /mnt.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int cmp(const void *a, const void *b) {
  return strcmp(*(char **)a, *(char **)b);
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  mkdir("/mnt", 0755);
  static const char *devs[] = {"/dev/sdc", "/dev/sdb", "/dev/sda", "/dev/hdb", "/dev/hda",
                               "/dev/vda", "/dev/nvme0n1"};
  int ok = 0;
  for (unsigned i = 0; i < sizeof(devs) / sizeof(*devs) && !ok; i++)
    ok = mount(devs[i], "/mnt", "ext2", 0, "") == 0 &&
         printf("SUITE disco %s\n", devs[i]);
  for (unsigned i = 0; i < sizeof(devs) / sizeof(*devs); i++)
    if (swapon(devs[i], 0) == 0) {
      printf("SUITE swap %s\n", devs[i]);
      break;
    }
  char *names[64];
  int n = 0;
  DIR *d = opendir("/t");
  struct dirent *e;
  while (d && (e = readdir(d)) && n < 64)
    if (e->d_name[0] != '.')
      names[n++] = strdup(e->d_name);
  qsort(names, n, sizeof(*names), cmp);
  int bad = 0;
  for (int i = 0; i < n; i++) {
    char path[300];
    snprintf(path, sizeof(path), "/t/%s", names[i]);
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    pid_t p = fork();
    if (p == 0) {
      char *arg = getenv("SUITE_ARG");
      execl(path, names[i] + 3, arg, (char *)NULL);
      _exit(127);
    }
    int st = 0, r;
    for (;;) {
      int s1; // tambien los huerfanos, como cualquier init
      while ((r = waitpid(-1, &s1, WNOHANG)) > 0 && r != p)
        ;
      if (r == p)
        st = s1;
      clock_gettime(CLOCK_MONOTONIC, &b);
      if (r == p || b.tv_sec - a.tv_sec > 200)
        break;
      usleep(20000);
    }
    if (r != p) {
      kill(p, SIGKILL);
      waitpid(p, &st, 0);
      st = -1;
    }
    int rc = st == -1 ? 999 : WIFEXITED(st) ? WEXITSTATUS(st) : 200 + WTERMSIG(st);
    bad += rc != 0;
    printf("SUITE %-22s %s rc=%d %.1f s\n", names[i] + 3, rc ? "FALLO" : "ok", rc,
           (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9);
  }
  if (ok && umount("/mnt") != 0) {
    printf("SUITE umount /mnt FALLO %d\n", errno);
    bad++;
  }
  printf("SUITE-FIN %d fallidos de %d\n", bad, n);
  for (;;)
    pause();
}
