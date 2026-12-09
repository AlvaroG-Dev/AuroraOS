// getdents (78 antiguo), sched_getattr/sched_setattr, get_robust_list.
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <sys/syscall.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("  FALLO: " __VA_ARGS__); printf("\n"); bad++; } } while (0)

struct old_dirent { unsigned long d_ino; unsigned long d_off; unsigned short d_reclen; char d_name[]; };

int main(void) {
  int fd = open("/etc", O_RDONLY | O_DIRECTORY);
  CHECK(fd >= 0, "open /etc");
  char buf[2048];
  long n = syscall(78, fd, buf, sizeof(buf));
  CHECK(n > 0, "getdents n=%ld errno=%d", n, errno);
  int cnt = 0, hasdot = 0;
  for (long p = 0; p < n;) {
    struct old_dirent *d = (struct old_dirent *)(buf + p);
    CHECK(d->d_reclen >= 20 && p + d->d_reclen <= n, "reclen %d", d->d_reclen);
    if (!strcmp(d->d_name, ".")) hasdot = 1;
    CHECK(strlen(d->d_name) > 0, "nombre vacio");
    CHECK((unsigned char)buf[p + d->d_reclen - 1] <= 14, "d_type invalido");
    cnt++;
    p += d->d_reclen;
  }
  printf("getdents: %d entradas, '.'=%d\n", cnt, hasdot);
  CHECK(cnt > 1 && hasdot, "entradas");
  close(fd);

  uint8_t attr[56];
  memset(attr, 0xAA, sizeof(attr));
  long r = syscall(315, 0, attr, sizeof(attr), 0);
  CHECK(r == 0, "sched_getattr r=%ld errno=%d", r, errno);
  CHECK(*(uint32_t *)attr == 56 && *(uint32_t *)(attr + 4) == 0, "sched_getattr contenido");
  uint8_t set[56] = {0};
  *(uint32_t *)set = 56;
  CHECK(syscall(314, 0, set, 0) == 0, "sched_setattr OTHER");
  *(uint32_t *)(set + 4) = 99; // politica desconocida
  CHECK(syscall(314, 0, set, 0) == -1 && errno == EINVAL, "sched_setattr invalida");

  void *head = (void *)1; size_t len = 0;
  r = syscall(274, 0, &head, &len);
  CHECK(r == 0 && len == 24, "get_robust_list r=%ld len=%zu", r, len);

  printf("SYSCALLS3-TEST: %s\n", bad ? "FAIL" : "OK");
  return bad != 0;
}
