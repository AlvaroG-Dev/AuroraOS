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
// Con BURST (y el kernel con ext2.burst=1): 2600 directorios cambian a la vez, mucho
// mas de lo que cabe en una transaccion, con lo de la vuelta anterior aun solo en el
// log. Si `vuelta` dice i, todos tienen el fichero de la vuelta i (o i+1).
#define NDIR 2600
static int rafaga(void) {
  char a[64], b[64];
  mkdir("raf", 0755);
  for (int d = 0; d < NDIR; d++) {
    snprintf(a, 64, "raf/%04d", d); if (mkdir(a, 0755)) mal("mkdir");
    snprintf(a, 64, "raf/%04d/v0", d); int f = open(a, O_CREAT | O_WRONLY, 0644); if (f < 0) mal("v0"); close(f);
  }
  int v = open("vuelta", O_CREAT | O_RDWR, 0644);
  for (unsigned i = 0; i < 24; i++) {
    // Las vueltas impares tocan menos: dejan el log a medias para la siguiente.
    int n = i % 2 ? NDIR : 700;
    for (int d = 0; i && d < NDIR; d++) {
      if (d == n && fsync(v)) mal("fsync medio");
      snprintf(a, 64, "raf/%04d/v%u", d, i - 1); snprintf(b, 64, "raf/%04d/v%u", d, i);
      if (rename(a, b)) mal("rename raf");
    }
    char r[16]; snprintf(r, 16, "%010u", i);
    // La promesa se escribe cuando el primer fsync ya ha vuelto.
    if (fchmod(v, 0600 + i % 2) || fsync(v) || pwrite(v, r, 10, 0) != 10 || fsync(v)) mal("vuelta");
  }
  printf("CRASH-LOAD hecho\n");
  return 0;
}
// Con GRANDE (disco de 16 GiB): ficheros de 6 GiB con huecos, que tocan casi todos los
// grupos; acortarlos y borrarlos va por pasos (ext2_trunc_steps). Y escrituras de 64 MiB.
static int grandes(void) {
  static char b[64 << 20];
  for (int v = 0; v < 3; v++) {
    int f = open("grande", O_CREAT | O_RDWR, 0644);
    if (f < 0) mal("grande");
    for (off_t o = 0; o < 6LL << 30; o += 3 << 20) if (pwrite(f, b, 4096, o) != 4096) mal("hueco");
    if (pwrite(f, b, sizeof b, 6LL << 30) != sizeof b || fsync(f)) mal("64M");
    if (ftruncate(f, 2500000000LL) || fsync(f)) mal("acortar");
    if (v == 1) unlink("grande"); // borrado abierto: huerfano
    close(f);
    if (v != 1) unlink("grande");
    f = open("fin", O_CREAT | O_RDWR, 0644); if (fsync(f)) mal("fin"); close(f);
  }
  printf("CRASH-LOAD hecho\n");
  return 0;
}
// Con LLENO: disco casi lleno; borrar y volver a escribir enseguida lo mismo tiene que
// caber (lo recien borrado se recupera antes de empezar la operacion), y crear hasta que
// no quepa nada no deja nada a medias.
static int lleno(void) {
  static char b[8 << 20];
  char a[64];
  int n = 0, f;
  for (;; n++) {
    snprintf(a, 64, "ll%d", n);
    if ((f = open(a, O_CREAT | O_WRONLY, 0644)) < 0) break;
    ssize_t r = write(f, b, sizeof b); close(f);
    if (r != sizeof b) { unlink(a); break; }
  }
  if (n < 4) mal("llenar");
  for (int v = 0; v < 40; v++) {
    snprintf(a, 64, "ll%d", v % n);
    if (unlink(a)) mal("unlink");
    if ((f = open(a, O_CREAT | O_WRONLY, 0644)) < 0) mal("open");
    memset(b, v, sizeof b);
    if (write(f, b, sizeof b) != sizeof b) mal("reescribir");
    if (v % 8 == 0 && fsync(f)) mal("fsync");
    close(f);
  }
  for (int i = 0; i < 6000; i++) { // sin sitio: fallan o no, pero enteras
    snprintf(a, 64, "x%d", i);
    if (i % 3 == 0) mkdir(a, 0755);
    else if ((f = open(a, O_CREAT | O_WRONLY, 0644)) >= 0) { write(f, b, 9000); close(f); }
  }
  f = open("ll0", O_WRONLY); fsync(f); close(f);
  printf("CRASH-LOAD hecho\n");
  return 0;
}
int main(void) {
  setvbuf(stdout, 0, _IOLBF, 0);
  if (chdir("/mnt")) return 1;
#ifdef GRANDE
  return grandes();
#endif
#ifdef LLENO
  return lleno();
#endif
#ifdef BURST
  return rafaga();
#endif
  pthread_t t[4];
  pthread_create(&t[0], 0, orden, 0); pthread_create(&t[1], 0, guarda, 0);
  pthread_create(&t[2], 0, azar, (void *)1); pthread_create(&t[3], 0, azar, (void *)2);
  sleep(12); fin = 1;
  for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
  printf("CRASH-LOAD hecho\n");
  return 0;
}
