// Varios ficheros que crecen a la vez (como ostree al instalar un Flatpak) no
// deben quedar entrelazados a trozos; y las reservas que eso necesita no
// pueden quitar sitio: el disco se tiene que poder llenar igual.
// Con el disco de suite.sh (DISK=1 o ext4) en /mnt. Los tramos se miran luego
// en el host: debugfs -R "filefrag -v /f0" $WORK/ext2.img
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

static int g_fail;
static void check(const char *what, int ok) {
  printf("FRAG %s %s\n", ok ? "ok  " : "FALLO", what);
  g_fail += !ok;
}

int main(void) {
  enum { N = 8, CH = 16384, TOTAL = 256 };
  static char buf[CH];
  memset(buf, 'f', sizeof(buf));
  int fd[N];
  char p[64];
  for (int i = 0; i < N; i++) {
    snprintf(p, sizeof(p), "/mnt/f%d", i);
    fd[i] = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  }
  for (int k = 0; k < TOTAL; k++)
    for (int i = 0; i < N; i++)
      if (write(fd[i], buf, CH) != CH) {
        check("escribir", 0);
        return 1;
      }
  for (int i = 0; i < N; i++)
    close(fd[i]);
  sync();
  // Llenar el disco con muchos ficheros abiertos a la vez (todos con reserva).
  struct statvfs v;
  statvfs("/mnt", &v);
  unsigned long antes = v.f_bfree;
  int big[N];
  for (int i = 0; i < N; i++) {
    snprintf(p, sizeof(p), "/mnt/g%d", i);
    big[i] = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  }
  unsigned long escritos = 0;
  int llenos = 0, err = 0;
  char viva[N] = {0};
  while (llenos < N)
    for (int i = 0; i < N; i++) {
      if (viva[i])
        continue;
      ssize_t w = write(big[i], buf, 4096);
      if (w == 4096)
        escritos++;
      else {
        err = errno;
        viva[i] = 1;
        llenos++;
      }
    }
  statvfs("/mnt", &v);
  printf("FRAG habia %lu libres, escritos %lu, quedan %lu\n", antes, escritos,
         (unsigned long)v.f_bfree);
  check("se llena del todo (ENOSPC solo sin bloques)",
        err == ENOSPC && v.f_bfree < 64 && escritos + antes / 50 + 64 >= antes);
  for (int i = 0; i < N; i++) {
    close(big[i]);
    snprintf(p, sizeof(p), "/mnt/g%d", i);
    unlink(p);
  }
  sync();
  statvfs("/mnt", &v);
  check("al borrar vuelve el sitio", v.f_bfree + 64 >= antes);
  printf("FRAG-TEST: %d fallos\n", g_fail);
  return g_fail != 0;
}
