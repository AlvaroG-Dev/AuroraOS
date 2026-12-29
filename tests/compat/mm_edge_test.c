// Casos limite de mmap/munmap/mprotect/mremap/madvise/brk/fork. Pasa igual en
// Linux: gcc -O2 -static -pthread mm_edge_test.c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_READ 22
#define MADV_POPULATE_WRITE 23
#endif

#define P 4096ul
static int nok, nbad;
#define CHK(c, m) do { if (c) nok++; else { nbad++; \
  printf("MM-EDGE FALLO linea %d: %s (errno %d)\n", __LINE__, m, errno); } } while (0)

static __thread sigjmp_buf jb;
static __thread volatile int got, code;
static void onsig(int s, siginfo_t *i, void *u) {
  (void)u; got = s; code = i->si_code; siglongjmp(jb, 1);
}
static int rd(volatile char *p) { got = 0; if (!sigsetjmp(jb, 1)) (void)*p; return got; }
static int wr(volatile char *p) { got = 0; if (!sigsetjmp(jb, 1)) *p = 1; return got; }
static char *anon(size_t n, int prot, int fl) {
  return mmap(0, n, prot, MAP_PRIVATE | MAP_ANONYMOUS | fl, -1, 0);
}
#define RW (PROT_READ | PROT_WRITE)
static int incore(char *p) { unsigned char v = 0; return mincore(p, P, &v) == 0 ? v & 1 : -1; }

static void basicos(void) {
  char *a = anon(64 * P, RW, 0);
  int z = 1;
  for (int i = 0; i < 64; i++) { z &= a[i * P + 7] == 0; a[i * P] = i + 1; }
  CHK(z, "anonima a cero");
  CHK(mprotect(a + 10 * P, P, PROT_NONE) == 0, "PROT_NONE");
  CHK(rd(a + 10 * P) == SIGSEGV && code == SEGV_ACCERR, "leer PROT_NONE: ACCERR");
  CHK(wr(a + 10 * P) == SIGSEGV, "escribir PROT_NONE");
  int fd[2]; pipe(fd);
  char *g = anon(P, PROT_NONE, 0);
  CHK(write(fd[1], g, 1) == -1 && errno == EFAULT, "syscall sobre PROT_NONE");
  CHK(a[9 * P] == 10 && a[11 * P] == 12, "vecinas intactas");
  CHK(mprotect(a + 10 * P, P, PROT_READ) == 0 && a[10 * P] == 11, "contenido conservado");
  CHK(wr(a + 10 * P) == SIGSEGV, "solo lectura");
  CHK(mprotect(a + 10 * P, P, RW) == 0 && wr(a + 10 * P) == 0, "vuelta a RW");
  CHK(munmap(a + 20 * P, 4 * P) == 0, "hueco");
  CHK(rd(a + 21 * P) == SIGSEGV && code == SEGV_MAPERR, "hueco: MAPERR");
  CHK(mprotect(a + 18 * P, 8 * P, PROT_READ) == -1 && errno == ENOMEM, "mprotect con hueco");
  CHK(munmap(a + 20 * P, 4 * P) == 0, "munmap de un hueco");
  CHK(munmap(a + 1, P) == -1 && errno == EINVAL, "munmap desalineado");
  CHK(munmap(a, 0) == -1 && errno == EINVAL, "munmap de 0");
  char *h = mmap(a + 20 * P, P, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  CHK(h == a + 20 * P && h[0] == 0, "NOREPLACE en hueco");
  h = mmap(a, P, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  CHK(h == MAP_FAILED && errno == EEXIST, "NOREPLACE ocupado");
  h = mmap(a, 2 * P, RW, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  CHK(h == a && a[0] == 0 && a[P] == 0 && a[2 * P] == 3, "MAP_FIXED pisa");
  CHK(mmap(0, 0, RW, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == EINVAL, "mmap 0");
  CHK(mmap(a, P, RW, MAP_PRIVATE | MAP_FIXED, 9999, 0) == MAP_FAILED && errno == EBADF &&
          rd(a) == 0, "MAP_FIXED fallido no desmapea");
  munmap(a, 64 * P);
  a = anon(32 * P, RW, MAP_POPULATE);
  CHK(incore(a) == 1 && incore(a + 31 * P) == 1 && a[31 * P] == 0, "MAP_POPULATE");
  munmap(a, 32 * P);
  a = anon(P * 1024, PROT_NONE, MAP_NORESERVE);
  CHK(mprotect(a + 5 * P, 3 * P, RW) == 0 && wr(a + 6 * P) == 0 && wr(a + 8 * P) == SIGSEGV, "commit parcial");
  munmap(a, P * 1024);
}

static void remap(void) {
  char *a = anon(600 * P, RW, 0);
  for (int i = 0; i < 600; i++) *(int *)(a + i * P) = i;
  char *g = anon(P, PROT_NONE, 0); (void)g;
  char *b = mremap(a, 600 * P, 1400 * P, MREMAP_MAYMOVE);
  int ok = b != MAP_FAILED;
  for (int i = 0; ok && i < 600; i++) ok = *(int *)(b + i * P) == i;
  for (int i = 600; ok && i < 1400; i++) ok = b[i * P] == 0;
  CHK(ok, "mremap crece y mueve");
  if (b != a) CHK(rd(a) == SIGSEGV, "origen libre");
  char *c = mremap(b, 1400 * P, 100 * P, 0);
  CHK(c == b && *(int *)(b + 99 * P) == 99 && rd(b + 100 * P) == SIGSEGV, "mremap encoge");
  char *t = anon(300 * P, RW, 0); memset(t, 7, 300 * P);
  c = mremap(b, 100 * P, 200 * P, MREMAP_MAYMOVE | MREMAP_FIXED, t + 3 * P);
  ok = c == t + 3 * P;
  for (int i = 0; ok && i < 100; i++) ok = *(int *)(c + i * P) == i;
  CHK(ok && c[150 * P] == 0 && t[2 * P] == 7 && t[203 * P] == 7, "MREMAP_FIXED");
  CHK(mremap(c, 100 * P, 100 * P, MREMAP_MAYMOVE | MREMAP_FIXED, c + 50 * P) == MAP_FAILED &&
          errno == EINVAL, "FIXED solapado");
  char *d = mremap(c, 100 * P, 100 * P, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
  if (d != MAP_FAILED)
    CHK(d != c && *(int *)(d + 5 * P) == 5 && rd(c + 5 * P) == 0 && c[5 * P] == 0, "DONTUNMAP");
  // crece en el sitio si lo siguiente esta libre
  char *r = anon(20 * P, RW, 0); r[0] = 42; munmap(r + 5 * P, 15 * P);
  CHK(mremap(r, 5 * P, 12 * P, 0) == r && r[0] == 42 && r[11 * P] == 0, "crece en su sitio");
  CHK(mremap(r, 5 * P, 12 * P, 0) == MAP_FAILED && errno == ENOMEM, "sin sitio y sin MAYMOVE");
  // 2 MiB exactos a otra zona alineada: se mueve la tabla entera
  char *z = anon(8 << 20, PROT_NONE, 0);
  char *s = (char *)(((uintptr_t)z + (2 << 20) - 1) & ~((2ul << 20) - 1));
  mprotect(s, 2 << 20, RW);
  for (int i = 0; i < 512; i++) *(int *)(s + i * P) = ~i;
  c = mremap(s, 2 << 20, 2 << 20, MREMAP_MAYMOVE | MREMAP_FIXED, s + (4 << 20));
  ok = c == s + (4 << 20);
  for (int i = 0; ok && i < 512; i++) ok = *(int *)(c + i * P) == ~i;
  CHK(ok && rd(s) == SIGSEGV, "mover 2 MiB");
}

static void advise(void) {
  char *a = anon(512 * P, RW, 0); memset(a, 5, 512 * P);
  CHK(madvise(a + P, 300 * P, MADV_DONTNEED) == 0 && a[0] == 5 && a[P] == 0 && a[300 * P] == 0 &&
          a[301 * P] == 5, "DONTNEED");
  CHK(madvise(a, P, 9999) == -1 && errno == EINVAL, "consejo invalido");
  CHK(madvise(a + 1, P, MADV_DONTNEED) == -1 && errno == EINVAL, "desalineado");
  char *b = anon(16 * P, RW, 0);
  if (madvise(b, 16 * P, MADV_POPULATE_WRITE) == 0) CHK(incore(b + 15 * P) == 1, "POPULATE_WRITE");
  else CHK(errno == EINVAL, "POPULATE_WRITE no soportado");
  char *o = sbrk(0);
  char *q = sbrk(40 * P);
  CHK(q != (void *)-1, "brk crece");
  char *h = (char *)(((uintptr_t)q + P - 1) & ~(P - 1));
  memset(h, 9, 30 * P);
  CHK(madvise(h + P, 4 * P, MADV_DONTNEED) == 0 && h[P] == 0 && h[0] == 9 && h[5 * P] == 9, "DONTNEED en brk");
  CHK(sbrk(-40 * (long)P) != (void *)-1 && sbrk(0) == o, "brk encoge");
  CHK(rd(h + 20 * P) == SIGSEGV, "tras encoger brk");
  sbrk(40 * P); CHK(h[3 * P] == 0 && h[20 * P] == 0, "brk de nuevo a cero"); sbrk(-40 * (long)P);
}

static void ficheros(const char *dir) {
  char path[200]; snprintf(path, sizeof path, "%s/mm-edge.bin", dir);
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) { printf("MM-EDGE sin %s\n", dir); return; }
  printf("MM-EDGE ficheros en %s\n", dir);
  char buf[P];
  for (int i = 0; i < 100; i++) { memset(buf, i + 1, P); write(fd, buf, P); }
  write(fd, "fin", 3);
  char *p = mmap(0, 110 * P, RW, MAP_PRIVATE, fd, 0);
  int ok = p != MAP_FAILED;
  for (int i = 99; ok && i >= 0; i--) ok = p[i * P + 5] == (char)(i + 1);
  CHK(ok, "privado de fichero");
  CHK(p[100 * P] == 'f' && p[100 * P + 3] == 0, "cola a cero");
  CHK(rd(p + 102 * P) == SIGBUS, "pasado el final: SIGBUS");
  p[3 * P] = 77; pread(fd, buf, 1, 3 * P);
  CHK(buf[0] == 4, "escritura privada no llega al fichero");
  char *s = mmap(0, 100 * P, RW, MAP_SHARED, fd, 0);
  if (s != MAP_FAILED) {
    s[50 * P] = 99; msync(s, 100 * P, MS_SYNC); pread(fd, buf, 1, 50 * P);
    CHK(buf[0] == 99, "compartida llega al fichero");
    buf[0] = 33; pwrite(fd, buf, 1, 60 * P); CHK(s[60 * P] == 33, "pwrite visible en la compartida");
    pid_t c = fork();
    if (!c) { s[70 * P] = 44; _exit(0); }
    waitpid(c, 0, 0); CHK(s[70 * P] == 44, "compartida tras fork");
    CHK(mprotect(s, 100 * P, PROT_READ) == 0 && wr(s) == SIGSEGV, "compartida a solo lectura");
    CHK(s[1 * P] == 2, "y se sigue leyendo");
    munmap(s, 100 * P);
  }
  CHK(p[3 * P] == 77, "la privada se conserva");
  char *q = mmap(0, 8 * P, PROT_READ, MAP_PRIVATE, fd, 40 * P);
  CHK(q[0] == 41 && q[7 * P] == 48, "desplazamiento");
  munmap(q, 2 * P); CHK(q[2 * P] == 43, "recortado por delante");
  close(fd); unlink(path);
  CHK(q[5 * P] == 46 && p[30 * P] == 31, "tras close y unlink");
  munmap(p, 110 * P);
}

static void forks(void) {
  char *a = anon(300 * P, RW, 0);
  char *s = mmap(0, 8 * P, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  for (int i = 0; i < 300; i++) a[i * P] = i;
  pid_t c = fork();
  if (!c) {
    int ok = 1;
    for (int i = 0; i < 300; i++) { ok &= a[i * P] == (char)i; a[i * P] = 100; }
    pid_t n = fork();
    if (!n) { int o2 = 1; for (int i = 0; i < 300; i++) o2 &= a[i * P] == 100; s[P] = o2; _exit(0); }
    waitpid(n, 0, 0);
    s[0] = ok; _exit(0);
  }
  for (int i = 0; i < 300; i += 2) a[i * P + 1] = 9;
  waitpid(c, 0, 0);
  int ok = 1;
  for (int i = 0; i < 300; i++) ok &= a[i * P] == (char)i && a[i * P + 1] == (i % 2 ? 0 : 9);
  CHK(ok && s[0] == 1 && s[1 * P] == 1, "COW entre tres procesos");
  // solo lectura en el padre, escribible en el hijo tras mprotect
  mprotect(a, 300 * P, PROT_READ);
  c = fork();
  if (!c) { mprotect(a, 300 * P, RW); a[0] = 55; _exit(a[P] == 1 ? 0 : 1); }
  int st; waitpid(c, &st, 0);
  CHK(st == 0 && a[0] == 0, "mprotect tras fork no rompe el COW");
  // PROT_NONE + fork + vuelta
  mprotect(a, 300 * P, PROT_NONE);
  c = fork();
  if (!c) { mprotect(a, 300 * P, RW); a[7 * P] = 1; _exit(a[8 * P] == 8 ? 0 : 1); }
  waitpid(c, &st, 0); mprotect(a, 300 * P, RW);
  CHK(st == 0 && a[7 * P] == 7, "PROT_NONE y fork");
  munmap(a, 300 * P);
}

// Hilos: uno desmapea y otros leen; nadie puede ver paginas de otro.
static _Atomic int stop, errores;
static void *mezcla(void *arg) {
  unsigned id = (unsigned)(uintptr_t)arg, seed = id * 77;
  while (!atomic_load(&stop)) {
    size_t n = 1 + rand_r(&seed) % 40;
    unsigned *p = (unsigned *)anon(n * P, RW, 0);
    if (p == MAP_FAILED) { errores++; break; }
    for (size_t i = 0; i < n; i++) { if (p[i * 1024]) errores++; p[i * 1024] = id << 16 | i; }
    size_t k = rand_r(&seed) % n;
    if (rand_r(&seed) % 3 == 0) {
      mprotect((char *)p + k * P, P, PROT_READ);
      if (p[k * 1024] != (id << 16 | k)) errores++;
      mprotect((char *)p + k * P, P, RW); // mremap exige una sola zona
    } else if (rand_r(&seed) % 3 == 0) {
      madvise((char *)p + k * P, P, MADV_DONTNEED);
      if (p[k * 1024]) errores++;
      p[k * 1024] = id << 16 | k;
    }
    unsigned *q = mremap(p, n * P, (n + 8) * P, MREMAP_MAYMOVE);
    if (q == MAP_FAILED) { errores++; break; }
    for (size_t i = 0; i < n; i++) if (q[i * 1024] != (id << 16 | i)) errores++;
    munmap(q, (n + 8) * P);
  }
  return 0;
}
static void *forker(void *arg) {
  char *a = arg;
  while (!atomic_load(&stop)) {
    pid_t c = fork();
    if (!c) { for (int i = 0; i < 64; i++) if (a[i * P] != (char)(i + 1)) _exit(1); _exit(0); }
    int st = 1; waitpid(c, &st, 0); if (st) errores++;
  }
  return 0;
}
static void hilos(void) {
  char *a = anon(64 * P, RW, 0);
  for (int i = 0; i < 64; i++) a[i * P] = i + 1;
  pthread_t t[6];
  for (int i = 0; i < 5; i++) pthread_create(&t[i], 0, mezcla, (void *)(uintptr_t)(i + 1));
  pthread_create(&t[5], 0, forker, a);
  sleep(6); stop = 1;
  for (int i = 0; i < 6; i++) pthread_join(t[i], 0);
  CHK(errores == 0, "hilos mezclando mmap/mremap/mprotect/fork");
  printf("MM-EDGE errores de hilos: %d\n", (int)errores);
}

int main(int argc, char **argv) {
  setvbuf(stdout, 0, _IOLBF, 0);
  struct sigaction sa = {.sa_sigaction = onsig, .sa_flags = SA_SIGINFO | SA_NODEFER};
  sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
  basicos(); remap(); advise(); ficheros("/tmp"); ficheros(argc > 1 ? argv[1] : "/mnt"); forks(); hilos();
  printf("MM-EDGE: %d ok, %d FALLOS\n", nok, nbad);
  return nbad != 0;
}
