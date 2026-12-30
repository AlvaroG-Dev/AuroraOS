// Carga para run_crash_log.sh: operaciones al azar en /mnt mas dos promesas que
// deben cumplirse se corte cuando se corte (crash_log_check.py las comprueba):
//   - ord/a y ord/b: `a` recibe el registro i y fsync; luego `b` recibe i y fsync.
//     Si b dice i, a tiene al menos i.
//   - guarda: se escribe guarda.tmp, fsync y rename. Siempre esta entero.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static atomic_int fin;
static void mal(const char *q) { printf("CRASH-LOAD FALLO %s errno %d\n", q, errno); }
static void *orden(void *x) {
  (void)x;
  mkdir("ord", 0755);
  int a = open("ord/a", O_CREAT | O_RDWR | O_APPEND, 0644), b = open("ord/b", O_CREAT | O_RDWR, 0644);
  if (a < 0 || b < 0) mal("ord");
  for (unsigned i = 1; !fin; i++) {
    char r[300]; memset(r, 'a' + i % 26, sizeof r); snprintf(r, 12, "%010u", i);
    if (write(a, r, sizeof r) != sizeof r || fsync(a)) mal("a");
    if (pwrite(b, r, 10, 0) != 10 || (i % 2 ? fsync(b) : fdatasync(b))) mal("b");
  }
  return 0;
}
static void *guarda(void *x) {
  (void)x;
  static char b[70000];
  for (unsigned i = 1; !fin; i++) {
    size_t n = 5000 + i * 7919 % 60000;
    memset(b, 'A' + i % 26, n); snprintf(b, 24, "%010u %010zu", i, n); b[21] = '\n';
    int f = open("guarda.tmp", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (f < 0 || write(f, b, n) != (ssize_t)n || fsync(f)) mal("guarda");
    close(f);
    if (rename("guarda.tmp", "guarda")) mal("rename");
  }
  return 0;
}
static void *azar(void *x) {
  unsigned s = 100 + (unsigned)(long)x;
  char d[16], a[64], c[64];
  static char big[200000];
  snprintf(d, 16, "az%ld", (long)x); mkdir(d, 0755);
  while (!fin) {
    int i = rand_r(&s) % 300, j = rand_r(&s) % 300;
    snprintf(a, 64, "%s/%0*d", d, i % 40 + 1, i); snprintf(c, 64, "%s/%0*d", d, j % 40 + 1, j);
    int f;
    switch (rand_r(&s) % 12) {
    case 0: case 1: case 2: case 3:
      if ((f = open(a, O_CREAT | O_WRONLY | (rand_r(&s) % 2 ? O_TRUNC : 0), 0644)) >= 0) {
        size_t n = rand_r(&s) % (rand_r(&s) % 6 ? 6000 : 200000);
        if (pwrite(f, big, n, rand_r(&s) % 3 ? 0 : rand_r(&s) % 500000) != (ssize_t)n) mal("pwrite");
        if (rand_r(&s) % 40 == 0) fsync(f);
        close(f);
      }
      break;
    case 4: case 5: unlink(a); break;
    case 6: rename(a, c); break;
    case 7: truncate(a, rand_r(&s) % 100000); break;
    case 8: link(a, c); break;
    case 9: snprintf(c, 64, "%s/dir%d", d, j % 20); if (mkdir(c, 0755)) rmdir(c); break;
    case 10: symlink(rand_r(&s) % 2 ? "corto" : "un/destino/bastante/largo/que/no/cabe/en/el/inodo/de/ninguna/manera/porque/pasa/de/sesenta", a); break;
    case 11:
      if ((f = open(a, O_RDWR)) >= 0) {
        struct stat st;
        if (!fstat(f, &st) && S_ISREG(st.st_mode) && st.st_size) {
          char *m = mmap(0, st.st_size, 3, MAP_SHARED, f, 0);
          if (m != MAP_FAILED) { m[rand_r(&s) % st.st_size] = 'm'; munmap(m, st.st_size); }
        }
        close(f);
      }
      break;
    }
  }
  return 0;
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0);
  if (chdir("/mnt")) return 1;
  pthread_t t[4];
  pthread_create(&t[0], 0, orden, 0); pthread_create(&t[1], 0, guarda, 0);
  pthread_create(&t[2], 0, azar, (void *)1); pthread_create(&t[3], 0, azar, (void *)2);
  sleep(12); fin = 1;
  for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
  printf("CRASH-LOAD hecho\n");
  return 0;
}
