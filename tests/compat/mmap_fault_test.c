// Fallos de pagina de ficheros mapeados (MAP_PRIVATE, como ld.so y Wine):
// toca todas las paginas de cada fichero en orden inverso, dos pasadas, y
// mide el tiempo y los fallos de la cache de bloques. Uso: mmap_fault_test f...
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static long vm(const char *k) {
  FILE *f = fopen("/proc/vmstat", "r");
  char n[64];
  long v = -1, x;
  while (f && fscanf(f, "%63s %ld", n, &x) == 2)
    if (!strcmp(n, k))
      v = x;
  if (f)
    fclose(f);
  return v;
}
static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}
int main(int argc, char **argv) {
  for (int pass = 1; pass <= 2; pass++) {
    long m0 = vm("aurora_bcache_misses"), h0 = vm("aurora_bcache_hits");
    double t0 = now();
    long pages = 0, sum = 0;
    for (int i = 1; i < argc; i++) {
      int fd = open(argv[i], O_RDONLY);
      struct stat st;
      if (fd < 0 || fstat(fd, &st) < 0 || !st.st_size) {
        printf("MFT no abre %s\n", argv[i]);
        continue;
      }
      unsigned char *p = mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
      close(fd);
      if (p == MAP_FAILED)
        continue;
      long np = (st.st_size + 4095) / 4096;
      for (long k = np - 1; k >= 0; k -= 3) { // inverso y salteado
        sum += p[k * 4096];
        pages++;
      }
      munmap(p, st.st_size);
    }
    printf("MFT pasada %d: %ld paginas en %.2f s, bcache fallos %ld aciertos %ld (sum %ld)\n",
           pass, pages, now() - t0, vm("aurora_bcache_misses") - m0,
           vm("aurora_bcache_hits") - h0, sum & 1);
  }
  printf("MFT-DONE\n");
  return 0;
}
