// pkey_*, io_uring y Landlock: existen y responden como un Linux sin PKU y con
// io_uring y Landlock desactivados (los usan V8, libuv y Chromium).
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <unistd.h>

static int bad;
static void chk(const char *n, long r, long want, int e) {
  int ok = r == want && (want != -1 || errno == e);
  printf("SUITE gaps: %s %s (r=%ld errno=%d)\n", n, ok ? "ok" : "FALLO", r, errno);
  bad += !ok;
}
int main(void) {
  char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  p[0] = 1;
  chk("pkey_alloc", syscall(330, 0, 0), -1, ENOSPC);
  chk("pkey_alloc flags", syscall(330, 1, 0), -1, EINVAL);
  chk("pkey_free", syscall(331, 1), -1, EINVAL);
  chk("pkey_mprotect -1", syscall(329, p, 4096, PROT_READ, -1), 0, 0);
  chk("pkey_mprotect 1", syscall(329, p, 4096, PROT_READ, 1), -1, EINVAL);
  int fd[2];
  pipe(fd);
  chk("solo lectura", read(fd[0], p, 0) + p[0], 1, 0);
  write(fd[1], "x", 1);
  chk("no escribible", read(fd[0], p, 1), -1, EFAULT);
  char params[120] = {0};
  chk("io_uring_setup", syscall(425, 8, params), -1, EPERM);
  chk("landlock", syscall(444, NULL, 0, 1), -1, EOPNOTSUPP);
  mount("proc", "/proc", "proc", 0, NULL);
  FILE *f = fopen("/proc/sys/kernel/io_uring_disabled", "r");
  int v = -1;
  if (f)
    fscanf(f, "%d", &v);
  chk("io_uring_disabled", v, 2, 0);
  return bad != 0;
}
