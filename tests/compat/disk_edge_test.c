// Ficheros y directorios: getdents, open, rutas con enlaces, ficheros dispersos,
// y dos pruebas al azar contra un modelo en memoria (datos de un fichero con
// read/write/truncate/mmap, y nombres de un directorio), con varios hilos y
// sync/fsync de fondo. Se pasa en /tmp y, si hay disco, en /mnt. Igual en Linux:
//   gcc -O2 -static -pthread disk_edge_test.c && ./a.out [dir]
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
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
#include <sys/wait.h>
#include <unistd.h>

static int nok, nbad;
static const char *fsn = "";
#define CHK(c, ...) do { if (c) nok++; else { int e_ = errno; if (nbad++ < 40) { \
  printf("DISK-EDGE FALLO %s linea %d: ", fsn, __LINE__); printf(__VA_ARGS__); \
  printf(" (errno %d)\n", e_); } } } while (0)
#define ERR(expr, e) CHK((errno = 0, (long)(expr) == -1 && errno == (e)), #expr " -> " #e)

struct ld64 { uint64_t ino; int64_t off; uint16_t rl; uint8_t ty; char nm[]; };
static long gd(int fd, void *b, size_t n) { return syscall(SYS_getdents64, fd, b, n); }
static void touch(const char *p) { int f = open(p, O_CREAT | O_WRONLY, 0644); CHK(f >= 0, "crear %s", p); close(f); }

static void dirs(void) {
  mkdir("d", 0755);
  char n[300];
  for (int i = 0; i < 700; i++) { snprintf(n, sizeof n, "d/fichero-con-nombre-%d", i); touch(n); }
  mkdir("d/sub", 0755); symlink("sub", "d/enl"); mkfifo("d/ff", 0644);
  for (size_t bs = 48; bs <= 65536; bs = bs * 3) {
    static char seen[700]; memset(seen, 0, sizeof seen);
    char *b = malloc(bs); int fd = open("d", O_RDONLY | O_DIRECTORY), dup_ = 0, ty = 0, tot = 0; long r;
    while ((r = gd(fd, b, bs)) > 0)
      for (long o = 0; o < r;) {
        struct ld64 *e = (void *)(b + o); int k;
        if (sscanf(e->nm, "fichero-con-nombre-%d", &k) == 1) { dup_ += seen[k]++; ty += e->ty == DT_REG; }
        if (!strcmp(e->nm, "sub")) CHK(e->ty == DT_DIR, "tipo dir");
        if (!strcmp(e->nm, "enl")) CHK(e->ty == DT_LNK, "tipo enlace");
        if (!strcmp(e->nm, "ff")) CHK(e->ty == DT_FIFO, "tipo fifo");
        tot++; o += e->rl;
      }
    CHK(r == 0 && !dup_ && ty == 700, "getdents bs=%zu r=%ld dup=%d reg=%d", bs, r, dup_, ty);
    CHK(gd(fd, b, bs) == 0, "getdents tras el final");
    close(fd); free(b);
  }
  int fd = open("d", O_RDONLY); char b[2048];
  ERR(gd(fd, b, 8), EINVAL);
  ERR(gd(fd, (void *)8, 1024), EFAULT);
  close(fd); fd = open("d/ff", O_RDONLY | O_NONBLOCK); ERR(gd(fd, b, 1024), ENOTDIR); close(fd);
  // telldir/seekdir/rewinddir
  DIR *D = opendir("d"); struct dirent *e; for (int i = 0; i < 300; i++) readdir(D);
  long pos = telldir(D); e = readdir(D); char sv[256]; strcpy(sv, e->d_name);
  for (int i = 0; i < 100; i++) readdir(D);
  seekdir(D, pos); e = readdir(D); CHK(e && !strcmp(e->d_name, sv), "seekdir");
  rewinddir(D); int c = 0; while (readdir(D)) c++; CHK(c == 705, "rewinddir: %d", c);
  // borrar mientras se recorre: cada nombre sale una sola vez y no queda ninguno
  rewinddir(D); c = 0;
  while ((e = readdir(D))) if (!strncmp(e->d_name, "fich", 4)) { c++; CHK(unlinkat(dirfd(D), e->d_name, 0) == 0, "unlink %s", e->d_name); }
  CHK(c == 700, "borrar recorriendo: %d", c); closedir(D);
  ERR(rmdir("d"), ENOTEMPTY); unlink("d/enl"); unlink("d/ff"); rmdir("d/sub"); CHK(rmdir("d") == 0, "rmdir d");
  // un directorio ya borrado, aun abierto
  mkdir("dd", 0755); fd = open("dd", O_RDONLY); rmdir("dd"); struct stat st;
  CHK(fstat(fd, &st) == 0, "fstat de dir borrado"); ERR(openat(fd, "x", O_CREAT | O_WRONLY, 0644), ENOENT); close(fd);
  // nombres largos
  memset(n, 'a', 255); n[255] = 0; touch(n); CHK(stat(n, &st) == 0, "nombre de 255");
  n[255] = 'a'; n[256] = 0; ERR(open(n, O_CREAT | O_WRONLY, 0644), ENAMETOOLONG); n[255] = 0; CHK(unlink(n) == 0, "borrar 255");
}

static void abrir(void) {
  struct stat st; char b[64] = {0}; umask(022);
  int f = open("m1", O_CREAT | O_WRONLY | O_EXCL, 0666); CHK(f >= 0, "O_EXCL"); fstat(f, &st);
  CHK((st.st_mode & 07777) == 0644, "umask: %o", st.st_mode & 07777); write(f, "hola", 4); close(f);
  ERR(open("m1", O_CREAT | O_EXCL | O_WRONLY, 0644), EEXIST);
  symlink("noexiste", "l1"); ERR(open("l1", O_CREAT | O_EXCL | O_WRONLY, 0644), EEXIST);
  ERR(open("l1", O_RDONLY), ENOENT); f = open("l1", O_CREAT | O_WRONLY, 0600); CHK(f >= 0 && stat("noexiste", &st) == 0, "crear por un enlace"); close(f);
  ERR(open("l1", O_RDONLY | O_NOFOLLOW), ELOOP);
  mkdir("dir", 0755); ERR(open("dir", O_WRONLY), EISDIR); ERR(open("dir", O_RDWR), EISDIR); ERR(open("dir", O_CREAT | O_RDONLY, 0644), EISDIR);
  ERR(open("m1", O_RDONLY | O_DIRECTORY), ENOTDIR); ERR(open("m1/x", O_RDONLY), ENOTDIR); ERR(stat("dir/no/hay", &st), ENOENT);
  ERR(open("dir/no/hay", O_CREAT | O_WRONLY, 0644), ENOENT);
  f = open("m1", O_RDWR | O_TRUNC); fstat(f, &st); CHK(st.st_size == 0, "O_TRUNC"); close(f);
  symlink("dir", "ld"); symlink("ld", "ld2"); touch("dir/f"); mkdir("dir/a", 0755); touch("dir/a/g");
  CHK(stat("ld2/a/g", &st) == 0, "enlace a enlace en medio"); CHK(stat("ld/../m1", &st) == 0, "enlace y ..");
  symlink("../ld/a", "dir/vuelta"); CHK(stat("ld2/vuelta/g", &st) == 0, "enlace relativo con ..");
  symlink("bucle2", "bucle1"); symlink("bucle1", "bucle2"); ERR(stat("bucle1", &st), ELOOP); ERR(stat("bucle1/x", &st), ELOOP);
  CHK(readlink("ld", b, sizeof b) == 3 && !memcmp(b, "dir", 3), "readlink"); ERR(readlink("m1", b, 9), EINVAL);
  char lg[200]; memset(lg, 'z', 180); lg[180] = 0; symlink(lg, "ll"); char o[256]; CHK(readlink("ll", o, 256) == 180 && !memcmp(o, lg, 180), "enlace largo");
  CHK(link("m1", "m2") == 0, "link"); stat("m2", &st); CHK(st.st_nlink == 2, "nlink"); ERR(link("m1", "m2"), EEXIST);
  CHK(rename("m2", "m1") == 0 && stat("m2", &st) == 0, "rename entre enlaces del mismo inodo: nada");
  unlink("m2"); touch("m3"); CHK(rename("m3", "m1") == 0, "rename encima"); ERR(stat("m3", &st), ENOENT);
  ERR(rename("dir", "dir/a/b"), EINVAL); ERR(rename("m1", "dir"), EISDIR); ERR(rename("dir", "m1"), ENOTDIR);
  mkdir("otro", 0755); CHK(rename("dir/a", "otro/a") == 0 && stat("otro/a/g", &st) == 0, "mover directorio");
  stat("dir", &st); CHK(st.st_nlink == 2, "nlink de dir tras mover: %d", (int)st.st_nlink); CHK(stat("otro/a/../a/g", &st) == 0, "..");
  // borrado pero abierto
  f = open("m1", O_RDWR); write(f, "datos", 5); unlink("m1"); CHK(pread(f, b, 5, 0) == 5 && !memcmp(b, "datos", 5), "leer borrado");
  fstat(f, &st); CHK(st.st_nlink == 0 && st.st_size == 5, "fstat borrado"); close(f);
  if (system("true") >= 0) {} // (sin shell no pasa nada)
  const char *rm[] = {"noexiste", "l1", "ld", "ld2", "dir/f", "dir/vuelta", "bucle1", "bucle2", "ll", "otro/a/g"};
  for (unsigned i = 0; i < 10; i++) CHK(unlink(rm[i]) == 0, "unlink %s", rm[i]);
  CHK(!rmdir("otro/a") && !rmdir("otro") && !rmdir("dir"), "limpiar");
}

static void datos(void) {
  struct stat st; char b[8192]; int f = open("s", O_CREAT | O_RDWR | O_TRUNC, 0644);
  pwrite(f, "fin", 3, 5 << 20); fstat(f, &st); CHK(st.st_size == (5 << 20) + 3, "disperso");
  CHK(st.st_blocks <= 64, "disperso ocupa poco: %ld", (long)st.st_blocks);
  memset(b, 1, 8192); CHK(pread(f, b, 8192, 1 << 20) == 8192, "leer hueco"); int z = 1; for (int i = 0; i < 8192; i++) z &= !b[i]; CHK(z, "hueco a cero");
  memset(b, 7, 8192); pwrite(f, b, 8192, 0); ftruncate(f, 100); ftruncate(f, 8192); pread(f, b, 8192, 0); z = 1; for (int i = 0; i < 8192; i++) z &= b[i] == (i < 100 ? 7 : 0); CHK(z, "encoger y crecer: ceros");
  CHK(pread(f, b, 10, 8192) == 0, "EOF"); CHK(pread(f, b, 100, 8190) == 2, "corta"); ERR(pread(f, b, 1, -1), EINVAL);
  close(f); f = open("s", O_WRONLY | O_APPEND); lseek(f, 0, SEEK_SET); write(f, "ab", 2); CHK(lseek(f, 0, SEEK_CUR) == 8194, "O_APPEND"); ERR(read(f, b, 1), EBADF); close(f);
  int a = open("s", O_RDONLY), o = open("s2", O_CREAT | O_RDWR | O_TRUNC, 0644); off_t off = 90; CHK(sendfile(o, a, &off, 100000) == 8104 && off == 8194, "sendfile"); CHK(lseek(a, 0, SEEK_CUR) == 0, "sendfile no mueve");
  char c[8192]; pread(o, c, 8104, 0); pread(a, b, 8104, 90); CHK(!memcmp(b, c, 8104), "sendfile datos");
  struct iovec v[3] = {{b, 1}, {b + 1, 0}, {b + 1, 5000}}; CHK(preadv(a, v, 3, 50) == 5001 && b[49] == 7 && b[50] == 0, "preadv"); close(a); close(o); unlink("s"); unlink("s2");
}

// --- modelo de datos
static unsigned rs; static unsigned rnd(void) { return rs = rs * 1103515245u + 12345u, (rs >> 8) & 0x7fffff; }
#define MX (600 * 1024)
static uint8_t *mod;
static atomic_int para;
static void *fondo(void *x) { int i = 0; (void)x; while (!para) { if (++i % 4) { int f = open("fsx", O_RDONLY); if (f >= 0) { fsync(f); close(f); } } else sync(); usleep(3000); } return 0; }
static void fsx(int n, unsigned seed) {
  rs = seed; mod = calloc(1, MX + 8192); uint8_t *b = malloc(MX + 8192); size_t sz = 0; int f = open("fsx", O_CREAT | O_RDWR | O_TRUNC, 0644), bad = 0; uint8_t *mp = MAP_FAILED;
  pthread_t t; para = 0; pthread_create(&t, 0, fondo, 0);
  for (int i = 0; i < n && !bad; i++) {
    size_t off = rnd() % MX, len = rnd() % (rnd() % 5 ? 9000 : 150000) + 1; if (off + len > MX) len = MX - off;
    switch (rnd() % 9) {
    case 0: case 1: case 2: for (size_t k = 0; k < len; k++) b[k] = rnd(); if (pwrite(f, b, len, off) != (ssize_t)len) { bad = 1; break; }
      memcpy(mod + off, b, len); if (off + len > sz) sz = off + len; break;
    case 3: case 4: { ssize_t w = off >= sz ? 0 : (off + len > sz ? sz - off : len), r = pread(f, b, len, off); if (r != w || memcmp(b, mod + off, w)) bad = 2; break; }
    case 5: if (rnd() % 3) break; if (ftruncate(f, off)) { bad = 3; break; } if (off < sz) memset(mod + off, 0, sz - off); sz = off; break;
    case 6: if (mp != MAP_FAILED) munmap(mp, MX); mp = mmap(0, MX, PROT_READ | (rnd() % 2 ? PROT_WRITE : 0), MAP_SHARED, f, 0); if (mp == MAP_FAILED) bad = 4; else if (rnd() % 2) mprotect(mp, MX, PROT_READ | PROT_WRITE); break;
    case 7: if (off + len > sz) break; { uint8_t *q = mmap(0, MX, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0); if (q == MAP_FAILED) { bad = 5; break; } if (rnd() % 2) (void)*(volatile uint8_t *)(q + off); for (size_t k = 0; k < len; k++) mod[off + k] = q[off + k] = rnd(); if (rnd() % 2) msync(q, MX, MS_SYNC); munmap(q, MX); } break;
    case 8: if (mp == MAP_FAILED || off >= sz) break; if (off + len > sz) len = sz - off; if (memcmp(mp + off, mod + off, len)) bad = 6; break;
    }
    if (bad) printf("DISK-EDGE %s fsx paso %d fallo %d off %zu len %zu sz %zu errno %d\n", fsn, i, bad, off, len, sz, errno);
  }
  para = 1; pthread_join(t, 0); struct stat st; fstat(f, &st); CHK(!bad && (size_t)st.st_size == sz, "fsx (%ld, %zu)", (long)st.st_size, sz);
  if (mp != MAP_FAILED) munmap(mp, MX); close(f); f = open("fsx", O_RDONLY); CHK(read(f, b, MX) == (ssize_t)sz && !memcmp(b, mod, sz), "fsx al reabrir"); close(f); unlink("fsx"); free(b); free(mod);
}

// --- modelo de nombres
static void nombres(int n, unsigned seed) {
  enum { N = 900 }; static short in[N]; memset(in, 0, sizeof in); rs = seed; mkdir("nm", 0755); chdir("nm"); char a[80], b[80]; int bad = 0;
#define NM(s, k) snprintf(s, 80, "%0*d", (k) % 40 + 1, k)
  for (int i = 0; i < n && !bad; i++) {
    int k = rnd() % N, j = rnd() % N; NM(a, k); NM(b, j); struct stat st;
    switch (rnd() % 7) {
    case 0: case 1: { int f = open(a, O_CREAT | O_EXCL | O_WRONLY, 0644); if ((f >= 0) != !in[k]) bad = 1; if (f >= 0) { write(f, a, k % 40 + 1); close(f); in[k] = k + 1; } break; }
    case 2: if ((unlink(a) == 0) != !!in[k]) bad = 2; in[k] = 0; break;
    case 3: if ((rename(a, b) == 0) != !!in[k]) bad = 3; if (in[k] && j != k) { in[j] = in[k]; in[k] = 0; } break;
    case 4: case 5: if ((stat(a, &st) == 0) != !!in[k]) bad = 4; else if (in[k] && st.st_size != (in[k] - 1) % 40 + 1) bad = 5; break;
    case 6: if (i % 64) break; { DIR *D = opendir("."); struct dirent *e; int c = 0, w = 0; while ((e = readdir(D))) if (e->d_name[0] != '.') { c++; int q = atoi(e->d_name); if (q < 0 || q >= N || !in[q]) bad = 6; } closedir(D); for (int q = 0; q < N; q++) w += !!in[q]; if (c != w) bad = 7; } break;
    }
    if (bad) printf("DISK-EDGE %s nombres paso %d fallo %d k %d j %d errno %d\n", fsn, i, bad, k, j, errno);
  }
  CHK(!bad, "nombres"); for (int q = 0; q < N; q++) if (in[q]) { NM(a, q); CHK(unlink(a) == 0, "borrar %s", a); } chdir(".."); CHK(rmdir("nm") == 0, "rmdir nm");
}

// Varios hilos: cada uno en sus ficheros, compartiendo directorio, y lectores.
static atomic_int merr;
static void *hilo(void *x) {
  long id = (long)x; char a[64], b[64], d[5000], r[5000]; struct stat st;
  for (int i = 0; i < 150; i++) {
    snprintf(a, 64, "mt/t%ld-%d", id, i % 7); snprintf(b, 64, "mt/r%ld-%d", id, i % 5); memset(d, id * 31 + i, sizeof d);
    int f = open(a, O_CREAT | O_RDWR | O_TRUNC, 0644); if (f < 0) { merr++; continue; }
    if (write(f, d, sizeof d) != sizeof d) merr++; if (i % 16 == 0) fsync(f);
    if (pread(f, r, sizeof r, 0) != sizeof r || memcmp(r, d, sizeof d)) merr++; close(f);
    if (rename(a, b)) merr++; if (stat(b, &st) || st.st_size != 5000) merr++; if (stat("mt/comun", &st)) merr++;
    f = open(b, O_RDONLY); if (read(f, r, sizeof r) != sizeof r || memcmp(r, d, sizeof d)) merr++; close(f); if (i % 3 == 0 && unlink(b)) merr++;
  }
  return 0;
}
static void hilos(void) {
  mkdir("mt", 0755); touch("mt/comun"); pthread_t t[6]; for (long i = 0; i < 6; i++) pthread_create(&t[i], 0, hilo, (void *)i); for (int i = 0; i < 6; i++) pthread_join(t[i], 0);
  CHK(merr == 0, "hilos: %d errores", (int)merr); DIR *D = opendir("mt"); struct dirent *e; while ((e = readdir(D))) if (e->d_name[0] != '.') unlinkat(dirfd(D), e->d_name, 0); closedir(D); CHK(rmdir("mt") == 0, "rmdir mt");
}

static void todo(const char *d) {
  char w[256]; snprintf(w, sizeof w, "%s/de.%d", d, getpid()); if (mkdir(w, 0755) || chdir(w)) return; fsn = d;
  dirs(); abrir(); datos(); fsx(1500, 1); fsx(1500, 77); nombres(12000, 5); merr = 0; hilos();
  chdir("/"); CHK(rmdir(w) == 0, "queda algo en %s", w); printf("DISK-EDGE %s hecho\n", d);
}
int main(int c, char **v) {
  setvbuf(stdout, 0, _IOLBF, 0); if (c > 1) todo(v[1]); else { todo("/tmp"); struct stat a, b; if (!stat("/", &a) && !stat("/mnt", &b) && a.st_dev != b.st_dev) todo("/mnt"); }
  printf("DISK-EDGE: %d bien, %d mal\n", nok, nbad); return nbad != 0;
}
