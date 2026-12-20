// AIO (io_setup/submit/getevents/destroy), process_vm_readv/writev, nice.
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("  FALLO: " __VA_ARGS__); printf("\n"); bad++; } } while (0)

struct iocb { uint64_t data; uint32_t key, rwf; uint16_t op; int16_t prio; uint32_t fd;
  uint64_t buf, nbytes; int64_t off; uint64_t r2; uint32_t flags, resfd; };
struct ioev { uint64_t data, obj; int64_t res, res2; };

int main(void) {
  // --- AIO ---
  uint64_t ctx = 0;
  CHECK(syscall(206, 32, &ctx) == 0 && ctx, "io_setup errno=%d", errno);
  int fd = open("/tmp/aio_test.bin", O_RDWR | O_CREAT | O_TRUNC, 0600);
  CHECK(fd >= 0, "open tmp");
  char w[512], r[512];
  memset(w, 0x5A, sizeof(w)); memset(r, 0, sizeof(r));
  struct iocb cw = { .data = 111, .op = 1, .fd = fd, .buf = (uint64_t)w, .nbytes = sizeof(w), .off = 0 };
  struct iocb *pw[1] = { &cw };
  CHECK(syscall(209, ctx, 1, pw) == 1, "io_submit pwrite errno=%d", errno);
  struct ioev ev[4];
  long n = syscall(208, ctx, 1, 4, ev, NULL);
  CHECK(n == 1 && ev[0].data == 111 && ev[0].res == 512, "getevents pwrite n=%ld res=%ld", n, n > 0 ? (long)ev[0].res : -1);
  struct iocb cr = { .data = 222, .op = 0, .fd = fd, .buf = (uint64_t)r, .nbytes = sizeof(r), .off = 0 };
  struct iocb *pr[1] = { &cr };
  CHECK(syscall(209, ctx, 1, pr) == 1, "io_submit pread");
  n = syscall(208, ctx, 1, 4, ev, NULL);
  CHECK(n == 1 && ev[0].data == 222 && ev[0].res == 512 && !memcmp(w, r, 512), "pread n=%ld", n);
  CHECK(syscall(208, ctx, 0, 4, ev, NULL) == 0, "getevents vacio");
  CHECK(syscall(207, ctx) == 0, "io_destroy");
  CHECK(syscall(207, ctx) == -1 && errno == EINVAL, "io_destroy doble");
  close(fd); unlink("/tmp/aio_test.bin");
  printf("aio OK\n");

  // --- process_vm_readv/writev sobre el propio proceso y sobre un hijo ---
  char *pg = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memset(pg, 0, 4096); strcpy(pg, "hola-aurora");
  char out[32] = {0};
  struct iovec l = { out, 12 }, rm = { pg, 12 };
  long k = syscall(310, getpid(), &l, 1, &rm, 1, 0);
  CHECK(k == 12 && !strcmp(out, "hola-aurora"), "process_vm_readv self k=%ld errno=%d", k, errno);
  struct iovec l2 = { "XYZ", 3 }, rm2 = { pg + 5, 3 };
  k = syscall(311, getpid(), &l2, 1, &rm2, 1, 0);
  CHECK(k == 3 && !strncmp(pg, "hola-XYZora", 11), "process_vm_writev self k=%ld pg=%s", k, pg);
  int p[2], q[2]; if (pipe(p) || pipe(q)) return 2;
  pid_t c = fork();
  if (c == 0) {
    strcpy(pg, "hijo-datos"); // escritura privada tras el fork (COW resuelto)
    if (write(p[1], "x", 1) != 1) _exit(1);
    char bb; if (read(q[0], &bb, 1) != 1) _exit(1); // espera al padre
    _exit(0);
  }
  char b; if (read(p[0], &b, 1) != 1) bad++;
  char out2[16] = {0};
  struct iovec l3 = { out2, 10 }, rm3 = { pg, 10 };
  k = syscall(310, c, &l3, 1, &rm3, 1, 0);
  CHECK(k == 10 && !strcmp(out2, "hijo-datos"), "readv hijo k=%ld out=%s", k, out2);
  CHECK(!strncmp(pg, "hola-XYZora", 11), "el padre no debe cambiar");
  if (write(q[1], "x", 1) != 1) bad++; waitpid(c, 0, 0);
  CHECK(syscall(310, 999999, &l3, 1, &rm3, 1, 0) == -1 && errno == ESRCH, "ESRCH");
  printf("process_vm OK\n");

  // --- nice ---
  errno = 0;
  CHECK(getpriority(PRIO_PROCESS, 0) == 0, "nice inicial");  // glibc devuelve 20-prio => 0
  CHECK(setpriority(PRIO_PROCESS, 0, 5) == 0, "setpriority");
  CHECK(getpriority(PRIO_PROCESS, 0) == 5, "getpriority=%d", getpriority(PRIO_PROCESS, 0));
  setpriority(PRIO_PROCESS, 0, 0);

  printf("SYSCALLS4-TEST: %s\n", bad ? "FAIL" : "OK");
  return bad != 0;
}
