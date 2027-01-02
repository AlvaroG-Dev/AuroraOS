// kcmp(KCMP_FILE): dup y fork comparten el fichero abierto; otro open() no.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_fail;
static void check(const char *what, int ok) {
  printf("KCMP %s %s\n", ok ? "ok  " : "FALLO", what);
  g_fail += !ok;
}
static long cmp(pid_t a, pid_t b, int x, int y) {
  return syscall(SYS_kcmp, a, b, 0 /* KCMP_FILE */, x, y);
}

int main(void) {
  pid_t me = getpid();
  int a = open("/dev/null", O_RDONLY), d = dup(a);
  int o = open("/dev/null", O_RDONLY);
  check("un dup es el mismo fichero", cmp(me, me, a, d) == 0);
  long r = cmp(me, me, a, o), s = cmp(me, me, o, a);
  check("otro open es distinto y el orden es coherente",
        (r == 1 && s == 2) || (r == 2 && s == 1));
  check("un fd cerrado da EBADF", cmp(me, me, a, 900) == -1 && errno == EBADF);
  pid_t pid = fork();
  if (pid == 0) {
    pause();
    _exit(0);
  }
  check("el hijo de fork comparte el fichero", cmp(me, pid, a, a) == 0);
  kill(pid, 9);
  waitpid(pid, NULL, 0);
  printf("KCMP-TEST: %d fallos\n", g_fail);
  return g_fail != 0;
}
