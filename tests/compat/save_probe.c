// Simula el "guardar" de un editor Electron sobre el FS de la raiz y /data:
// escritura, fsync, rename atomico, fallocate, truncate, utimensat, chmod,
// pwrite, mmap escrito, flock, copy_file_range, statx.
#define _GNU_SOURCE
#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

static int fails;
#define CK(c, m) do { if (!(c)) { printf("FALLO: %s (errno=%d %s)\n", m, errno, strerror(errno)); fails++; } } while (0)

static void run(const char *dir) {
  char a[256], b[256], t[256];
  snprintf(a, sizeof a, "%s/save_a.txt", dir);
  snprintf(b, sizeof b, "%s/save_b.txt", dir);
  snprintf(t, sizeof t, "%s/save_a.txt.tmp", dir);
  printf("--- %s\n", dir);
  static char buf[200000];
  memset(buf, 'x', sizeof buf);
  for (int it = 0; it < 5; it++) {
    int fd = open(a, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CK(fd >= 0, "open a");
    CK(write(fd, buf, sizeof buf) == (ssize_t)sizeof buf, "write a");
    CK(fsync(fd) == 0, "fsync");
    CK(fdatasync(fd) == 0, "fdatasync");
    struct timespec ts[2] = {{0, 0}, {0, 0}};
    clock_gettime(CLOCK_REALTIME, &ts[0]); ts[1] = ts[0];
    CK(futimens(fd, ts) == 0, "futimens");
    CK(fchmod(fd, 0600) == 0, "fchmod");
    CK(flock(fd, LOCK_EX) == 0, "flock");
    CK(ftruncate(fd, 150000) == 0, "ftruncate");
    CK(posix_fallocate(fd, 0, 300000) == 0, "fallocate");
    CK(pwrite(fd, "HOLA", 4, 1000) == 4, "pwrite");
    struct iovec iv[2] = {{"ab", 2}, {"cd", 2}};
    CK(pwritev(fd, iv, 2, 5000) == 4, "pwritev");
    struct stat st;
    CK(fstat(fd, &st) == 0 && st.st_size == 300000, "fstat size");
    void *m = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CK(m != MAP_FAILED, "mmap shared");
    if (m != MAP_FAILED) { ((char *)m)[10] = 'Z'; CK(msync(m, 8192, MS_SYNC) == 0, "msync"); munmap(m, 8192); }
    close(fd);
    // guardado atomico: tmp + rename sobre el existente
    int f2 = open(t, O_WRONLY | O_CREAT | O_EXCL, 0644);
    CK(f2 >= 0, "open tmp");
    CK(write(f2, buf, 100000) == 100000, "write tmp");
    CK(fsync(f2) == 0, "fsync tmp");
    close(f2);
    CK(rename(t, b) == 0, "rename");
    int src = open(b, O_RDONLY), dst = open(a, O_WRONLY | O_TRUNC);
    off_t o1 = 0, o2 = 0;
    ssize_t cf = copy_file_range(src, &o1, dst, &o2, 50000, 0);
    CK(cf == 50000 || (cf < 0 && (errno == ENOSYS || errno == EXDEV || errno == EOPNOTSUPP)), "copy_file_range");
    close(src); close(dst);
    // lectura y verificacion
    fd = open(b, O_RDONLY);
    char r[16];
    CK(pread(fd, r, 4, 0) == 4 && memcmp(r, "xxxx", 4) == 0, "pread b");
    close(fd);
    struct statx sx;
    CK(syscall(SYS_statx, AT_FDCWD, b, 0, 0x7ff, &sx) == 0, "statx");
    CK(unlink(a) == 0 && unlink(b) == 0, "unlink");
  }
  int dfd = open(dir, O_RDONLY | O_DIRECTORY);
  CK(dfd >= 0 && fsync(dfd) == 0, "fsync dir");
  if (dfd >= 0) close(dfd);
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) run(argv[i]);
  if (argc < 2) { run("/tmp"); run("/root"); run("/data"); }
  printf("SAVE-PROBE: %s\n", fails ? "FALLOS" : "OK");
  return fails != 0;
}
