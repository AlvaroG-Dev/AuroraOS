// Fuga de memoria al mapear un fichero y salir: MemFree/Cached antes y despues.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

static long kv(const char *key) {
  FILE *f = fopen("/proc/meminfo", "r");
  char line[128];
  long v = -1;
  size_t kl = strlen(key);
  while (f && fgets(line, sizeof(line), f))
    if (!strncmp(line, key, kl)) { v = atol(line + kl + 1); break; }
  if (f) fclose(f);
  return v;
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "/lib/x86_64-linux-gnu/libLLVM.so.20.1";
  if (access(path, R_OK)) path = "/usr/lib/x86_64-linux-gnu/libLLVM.so.20.1";
  if (access(path, R_OK)) path = "/usr/bin/python3";
  printf("fichero: %s\n", path);
  int prot = PROT_READ | PROT_EXEC;
  long f0 = kv("MemFree"), m0 = kv("MappedFileCache"), c0 = kv("Cached");
  printf("antes: MemFree=%ld kB Cached=%ld kB MappedFileCache=%ld kB\n", f0, c0, m0);
  for (int it = 0; it < 3; it++) {
    pid_t c = fork();
    if (c == 0) {
      int fd = open(path, O_RDONLY);
      struct stat st;
      if (fd < 0 || fstat(fd, &st)) _exit(2);
      unsigned char *p = mmap(0, st.st_size, prot, MAP_PRIVATE, fd, 0);
      if (p == MAP_FAILED) _exit(3);
      unsigned long sum = 0;
      for (off_t o = 0; o < st.st_size; o += 4096) sum += p[o];
      long fm = kv("MemFree");
      printf("  hijo (it %d): mapeado %ld kB, suma=%lu, MemFree=%ld kB\n", it, (long)(st.st_size / 1024), sum, fm);
      _exit(0);
    }
    waitpid(c, 0, 0);
    usleep(500000);
    printf("  tras salir (it %d): MemFree=%ld kB MappedFileCache=%ld kB\n", it, kv("MemFree"), kv("MappedFileCache"));
  }
  long f1 = kv("MemFree"), m1 = kv("MappedFileCache");
  printf("despues: MemFree=%ld kB (delta %ld kB) MappedFileCache=%ld kB (delta %ld kB)\n", f1, f1 - f0, m1, m1 - m0);
  printf("LEAK-PROBE: done\n");
  return 0;
}
