// fsync de un fichero reescrito en su sitio: no escribe los datos pendientes de los
// otros 199, y sync(2) los escribe todos (aurora_bcache_dirty de /proc/vmstat).
//   DISK=ext4 tests/perf/suite.sh fsync_over
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

static long dirty(void) {
  char l[128];
  long v = -1;
  FILE *f = fopen("/proc/vmstat", "r");
  while (f && fgets(l, sizeof(l), f))
    sscanf(l, "aurora_bcache_dirty %ld", &v);
  if (f)
    fclose(f);
  return v;
}
int main(void) {
  static char b[4096];
  int fd[200], bad = 0;
  mount("proc", "/proc", "proc", 0, NULL);
  for (int pass = 0; pass < 2; pass++) {
    memset(b, 'a' + pass, sizeof(b));
    for (int i = 0; i < 200; i++) {
      char p[64];
      snprintf(p, sizeof(p), "/mnt/ov%d", i);
      if (!pass)
        fd[i] = open(p, O_CREAT | O_RDWR, 0644);
      if (pwrite(fd[i], b, sizeof(b), 0) != sizeof(b))
        bad++;
    }
    if (!pass)
      sync();
  }
  long d0 = dirty();
  bad += fsync(fd[7]) != 0;
  long d1 = dirty();
  sync();
  long d2 = dirty();
  printf("SUITE fsync_over: sucios %ld, tras fsync %ld, tras sync %ld\n", d0, d1, d2);
  // 200 ficheros en 64 listas: el fsync escribe ~4 y los metadatos, no los demas.
  if (d0 >= 0 && (d1 < 150 || d2 > 20))
    bad++;
  printf("SUITE fsync_over: %s\n", bad ? "FALLO" : "ok");
  return bad != 0;
}
