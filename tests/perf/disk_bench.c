// tests/perf/disk_bench.c
//
// Mide las syscalls de ficheros (ns por operacion) en tarfs (/), tmpfs (/tmp) y
// ext4 (/mnt, disco de run.sh con DISK=1). Vale como init o en Linux:
//   gcc -O2 -static -pthread -o disk_bench disk_bench.c && ./disk_bench [dir]
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
static uint64_t now(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000ull + t.tv_nsec;
}
#ifndef BENCH_DEF
#define BENCH_DEF "tpme"
#endif
static char fsn[8]; static int errs;
static void say(const char *n, uint64_t ns, uint64_t ops) {
  char b[128];
  int l = snprintf(b, sizeof b, "BENCH %-5s %-24s %10llu ns%s\n", fsn, n, (unsigned long long)(ns / (ops ? ops : 1)), errs ? " ERR" : "");
  errs = 0;
  if (write(1, b, l) < 0) {}
}
#define RUN(name, ops, ...) do { uint64_t best = ~0ull; for (int _r = 0; _r < 3; _r++) { \
  uint64_t _t = now(); __VA_ARGS__; _t = now() - _t; if (_t < best) best = _t; } say(name, best, ops); } while (0)
#define ONCE(name, ops, ...) do { uint64_t _t = now(); __VA_ARGS__; say(name, now() - _t, ops); } while (0)
#define OK(x) do { if ((x) < 0) errs++; } while (0)
static char buf[1 << 20] __attribute__((aligned(4096)));
static char P[8][256];
static char *pf(int k, const char *base, const char *f, int i) { snprintf(P[k], 256, "%s/%s%d", base, f, i); return P[k]; }
static uint64_t cuenta(const char *d) {
  int fd = open(d, O_RDONLY | O_DIRECTORY); long n, c = 0;
  if (fd < 0) { errs++; return 1; }
  while ((n = syscall(SYS_getdents64, fd, buf, 32768)) > 0)
    for (long o = 0; o < n; o += *(uint16_t *)(buf + o + 16)) c++;
  close(fd); return c ? c : 1;
}
struct par { const char *p; int op; };
static void *hilo(void *a) {
  struct par *x = a; struct stat st; char b[4096];
  int fd = open(x->p, O_RDONLY);
  for (int i = 0; i < 1000; i++)
    if (x->op) { if (pread(fd, b, 4096, (off_t)(i % 256) * 4096) < 0) errs++; } else OK(stat(x->p, &st));
  close(fd); return 0;
}
static void paralelo(const char *n, const char *p, int op) {
  RUN(n, 4000, { pthread_t t[4]; struct par x = {p, op};
    for (int i = 0; i < 4; i++) pthread_create(&t[i], 0, hilo, &x);
    for (int i = 0; i < 4; i++) pthread_join(t[i], 0); });
}
static void lectura(const char *peq, const char *dir, const char *nada, int n) {
  struct stat st; struct statx sx; int fd;
  RUN("stat", n, for (int i = 0; i < n; i++) OK(stat(peq, &st)));
  RUN("stat no existe", n, for (int i = 0; i < n; i++) if (!stat(nada, &st)) errs++);
  RUN("statx", n, for (int i = 0; i < n; i++) OK(statx(AT_FDCWD, peq, 0, STATX_ALL, &sx)));
  RUN("access", n, for (int i = 0; i < n; i++) OK(access(peq, R_OK)));
  RUN("open+close", n, for (int i = 0; i < n; i++) { fd = open(peq, O_RDONLY); OK(fd); close(fd); });
  RUN("open dir+close", n, for (int i = 0; i < n; i++) { fd = open(dir, O_RDONLY | O_DIRECTORY); OK(fd); close(fd); });
  fd = open(peq, O_RDONLY); OK(fd);
  RUN("fstat", n, for (int i = 0; i < n; i++) OK(fstat(fd, &st)));
  RUN("lseek", n, for (int i = 0; i < n; i++) OK(lseek(fd, 0, SEEK_SET)));
  RUN("pread 1 B", n, for (int i = 0; i < n; i++) OK(pread(fd, buf, 1, 0)));
  close(fd);
  int d = open(dir, O_RDONLY | O_DIRECTORY); const char *b = strrchr(peq, '/') + 1; OK(d);
  RUN("fstatat(dirfd)", n, for (int i = 0; i < n; i++) OK(fstatat(d, b, &st, 0)));
  close(d);
}
static void escritura(const char *base) {
  struct stat st; char dir[128], big[128], lnk[128], tx[160]; int fd;
  snprintf(dir, sizeof dir, "%s/muchos", base); OK(mkdir(dir, 0755));
  ONCE("crear (de 3000)", 3000, for (int i = 0; i < 3000; i++) { fd = open(pf(0, dir, "fichero-numero-", i), O_CREAT | O_RDWR, 0644); OK(fd); close(fd); });
  { uint64_t c = 0; RUN("getdents (3000), entrada", c, c = cuenta(dir)); if (c != 3002 && c != 3000) printf("CUENTA %lu\n", c); }
  RUN("ls -l (3000), entrada", 3000, { cuenta(dir); for (int i = 0; i < 3000; i++) OK(lstat(pf(0, dir, "fichero-numero-", i), &st)); });
  lectura(pf(1, dir, "fichero-numero-", 1500), dir, pf(2, dir, "no-esta-", 1), 1000);
  ONCE("rename (3000)", 500, for (int i = 0; i < 500; i++) OK(rename(pf(0, dir, "fichero-numero-", i), pf(1, dir, "otro-", i))));
  ONCE("rename encima", 500, for (int i = 0; i < 500; i++) OK(rename(pf(0, dir, "otro-", i), pf(1, dir, "fichero-numero-", i + 500))));
  ONCE("unlink (2500)", 2500, for (int i = 500; i < 3000; i++) OK(unlink(pf(0, dir, "fichero-numero-", i))));
  RUN("mkdir+rmdir", 200, for (int i = 0; i < 200; i++) { OK(mkdir(pf(0, dir, "d", i), 0755)); OK(rmdir(P[0])); });
  // ruta honda y enlace en medio
  snprintf(big, sizeof big, "%s/a", base); mkdir(big, 0755);
  for (int i = 0; i < 6; i++) { strcat(big, "/bbbb"); mkdir(big, 0755); }
  strcat(big, "/fin"); close(open(big, O_CREAT | O_RDWR, 0644));
  RUN("stat 9 niveles", 1000, for (int i = 0; i < 1000; i++) OK(stat(big, &st)));
  snprintf(lnk, sizeof lnk, "%s/enlace", base); OK(symlink("a/bbbb/bbbb", lnk));
  RUN("readlink", 1000, for (int i = 0; i < 1000; i++) OK(readlink(lnk, tx, sizeof tx)));
  snprintf(tx, sizeof tx, "%s/bbbb/bbbb/bbbb/bbbb/fin", lnk);
  RUN("stat por enlace en medio", 300, for (int i = 0; i < 300; i++) OK(stat(tx, &st)));
  // datos
  snprintf(big, sizeof big, "%s/grande", base); fd = open(big, O_CREAT | O_RDWR | O_TRUNC, 0644); OK(fd);
  memset(buf, 7, sizeof buf);
  ONCE("write 4K al final", 2048, for (int i = 0; i < 2048; i++) OK(write(fd, buf, 4096)));
  RUN("pwrite 4K encima", 1024, for (int i = 0; i < 1024; i++) OK(pwrite(fd, buf, 4096, (off_t)i * 4096)));
  RUN("write 1M encima", 8, { lseek(fd, 0, 0); for (int i = 0; i < 8; i++) OK(write(fd, buf, 1 << 20)); });
  RUN("read 4K seguido", 2048, { lseek(fd, 0, 0); for (int i = 0; i < 2048; i++) OK(read(fd, buf, 4096)); });
  RUN("pread 4K al azar", 2048, for (int i = 0; i < 2048; i++) OK(pread(fd, buf, 4096, (off_t)(i * 7919 % 2048) * 4096)));
  RUN("read 1M", 8, { lseek(fd, 0, 0); for (int i = 0; i < 8; i++) OK(read(fd, buf, 1 << 20)); });
  RUN("pwrite 1 B", 1000, for (int i = 0; i < 1000; i++) OK(pwrite(fd, buf, 1, i)));
  { struct iovec v[8]; for (int i = 0; i < 8; i++) v[i] = (struct iovec){buf + i * 512, 512};
    RUN("preadv 8x512", 500, for (int i = 0; i < 500; i++) OK(preadv(fd, v, 8, 4096L * i)));
    RUN("pwritev 8x512", 500, for (int i = 0; i < 500; i++) OK(pwritev(fd, v, 8, 4096L * i))); }
  RUN("mmap+tocar 8M (pag)", 2048, { char *m = mmap(0, 8 << 20, PROT_READ, MAP_SHARED, fd, 0); if (m == MAP_FAILED) errs++; else { for (int i = 0; i < 2048; i++) (void)*(volatile char *)(m + i * 4096); munmap(m, 8 << 20); } });
  { int o = open(pf(3, base, "copia", 0), O_CREAT | O_RDWR | O_TRUNC, 0644); OK(o); off_t z = 0;
    ONCE("sendfile 8M (por 4K)", 2048, { long q = 8 << 20; while (q > 0) { long r = sendfile(o, fd, &z, q); if (r <= 0) { errs++; break; } q -= r; } }); 
    off64_t a = 0, b = 0;
    ONCE("copy_file_range (por 4K)", 2048, { long q = 8 << 20; while (q > 0) { long r = copy_file_range(fd, &a, o, &b, q, 0); if (r <= 0) { errs++; break; } q -= r; } });
    close(o); unlink(P[3]); }
  ONCE("write 4K+fsync", 50, for (int i = 0; i < 50; i++) { OK(pwrite(fd, buf, 4096, i * 4096)); OK(fsync(fd)); });
  RUN("fsync sin cambios", 200, for (int i = 0; i < 200; i++) OK(fsync(fd)));
  RUN("ftruncate +-4K", 200, for (int i = 0; i < 200; i++) { OK(ftruncate(fd, (8 << 20) + 4096)); OK(ftruncate(fd, 8 << 20)); });
  paralelo("4 hilos stat", big, 0);
  paralelo("4 hilos pread 4K", big, 1);
  ONCE("ftruncate 8M a 0", 1, OK(ftruncate(fd, 0)));
  close(fd);
  { // guardar un fichero pequeno, como un editor o git
    char t1[160], t2[160]; snprintf(t1, 160, "%s/x.tmp", base); snprintf(t2, 160, "%s/x", base);
    RUN("guardar (tmp+rename)", 200, for (int i = 0; i < 200; i++) { int f = open(t1, O_CREAT | O_WRONLY | O_TRUNC, 0644); OK(f); OK(write(f, buf, 3000)); close(f); OK(rename(t1, t2)); }); }
  RUN("sync", 1, sync());
}
int main(int c, char **v) {
  if (getpid() == 1) {
    sleep(5);
    mkdir("/mnt", 0755); mkdir("/tmp", 0777); mkdir("/proc", 0755);
    if (mount("tmpfs", "/tmp", "tmpfs", 0, 0)) printf("tmpfs: %s\n", strerror(errno));
    int k = 0;
    for (const char *t[] = {"ext4", "ext2", 0}; t[k]; k++)
      if (!mount("/dev/sdb", "/mnt", t[k], 0, 0)) break;
    if (k == 2) printf("BENCH sin disco: %s\n", strerror(errno));
    if (strchr(BENCH_DEF, 't')) { strcpy(fsn, "tar"); lectura("/d/f500", "/d", "/d/nada", 1000);
     uint64_t n = 0; RUN("getdents (1000), entrada", n, n = cuenta("/d")); }
    if (strchr(BENCH_DEF, 'p')) { strcpy(fsn, "proc"); lectura("/proc/self/stat", "/proc/self", "/proc/self/nada", 200);
     uint64_t n = 0; RUN("getdents /proc, entrada", n, n = cuenta("/proc")); }
    strcpy(fsn, "tmp"); if (strchr(BENCH_DEF, 'm')) escritura("/tmp");
    strcpy(fsn, "ext4"); if (k < 2 && strchr(BENCH_DEF, 'e')) escritura("/mnt");
  } else { strcpy(fsn, "host"); escritura(c > 1 ? v[1] : "/tmp/db"); }
  sync();
  if (write(1, "BENCH-FIN\n", 10) < 0) {}
  if (getpid() == 1) for (;;) pause();
  return 0;
}
