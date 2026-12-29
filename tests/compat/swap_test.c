// Mas memoria que RAM: llena, comprueba, vuelve a comprobar en otro orden, con
// fork y con varios hilos. Uso: swap_test [MiB]; sin argumento, 1,3 x la RAM libre.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>
static uint64_t *m;
static size_t np;
static _Atomic long malas;
static uint64_t v(size_t i, uint64_t k) { return (i * 2654435761u) ^ k ^ 0xABCDEF; }
static void *lee(void *a) {
  unsigned s = (uintptr_t)a;
  for (size_t k = 0; k < np / 4; k++) {
    size_t i = ((size_t)rand_r(&s) * 7919) % np;
    if (m[i * 512] != v(i, 0) || m[i * 512 + 511] != v(i, 1)) malas++;
  }
  return 0;
}
int main(int c, char **a) {
  setvbuf(stdout, 0, _IOLBF, 0);
  struct sysinfo si; sysinfo(&si);
  size_t mb = c > 1 ? strtoul(a[1], 0, 0) : (size_t)((double)si.freeram * si.mem_unit * 1.3 / 1048576);
  printf("SWAP-TEST libre=%lu MiB swap=%lu MiB uso=%zu MiB\n", si.freeram * si.mem_unit >> 20, si.totalswap * si.mem_unit >> 20, mb);
  np = mb << 8;
  m = mmap(0, np * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (m == MAP_FAILED) return 2;
  for (size_t i = 0; i < np; i++) { m[i * 512] = v(i, 0); m[i * 512 + 511] = v(i, 1); }
  puts("SWAP-TEST escrito");
  for (size_t i = 0; i < np; i++) if (m[i * 512] != v(i, 0) || m[i * 512 + 511] != v(i, 1)) malas++;
  printf("SWAP-TEST en orden: %ld malas\n", (long)malas);
  pid_t p = fork();
  if (!p) { // el hijo ve lo mismo y escribe lo suyo
    for (size_t i = 0; i < np; i += 97) { if (m[i * 512] != v(i, 0)) malas++; m[i * 512] = 1; }
    _exit(malas ? 1 : 0);
  }
  int st; waitpid(p, &st, 0);
  printf("SWAP-TEST hijo: %d\n", st);
  pthread_t t[4];
  for (int i = 0; i < 4; i++) pthread_create(&t[i], 0, lee, (void *)(uintptr_t)(i + 1));
  for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
  munmap(m, np * 4096);
  sysinfo(&si);
  printf("SWAP-TEST FIN: %ld malas, swap libre %lu de %lu MiB\n", (long)malas, si.freeswap * si.mem_unit >> 20, si.totalswap * si.mem_unit >> 20);
  return malas || st;
}
