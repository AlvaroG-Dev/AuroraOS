// Prueba de futex (orden FIFO, bitset, CMP_REQUEUE) y sleeps cortos.
// gcc -O2 -pthread futex_sync_test.c -o futex_sync_test   (ejecutar en Aurora)
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int fx(uint32_t *a, int op, uint32_t v, const void *t, uint32_t *a2,
              uint32_t v3) {
  return syscall(SYS_futex, a, op, v, t, a2, v3);
}
static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("FALLO: %s\n", m); fails++; } else printf("ok: %s\n", m); } while (0)

static uint32_t word, word2;
static volatile int order[8], norder, started;
static void *waiter(void *arg) {
  int id = (int)(long)arg;
  __atomic_add_fetch(&started, 1, __ATOMIC_SEQ_CST);
  fx(&word, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0);
  order[__atomic_fetch_add(&norder, 1, __ATOMIC_SEQ_CST)] = id;
  return 0;
}
static uint64_t now_us(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000ull + t.tv_nsec / 1000;
}
int main(void) {
  // 1. sleeps cortos no pueden dormir menos de lo pedido
  uint64_t t0 = now_us(); usleep(500); uint64_t d = now_us() - t0;
  CHECK(d >= 450, "usleep(500) duerme >= ~500us");
  struct timespec ts = {0, 300000}; t0 = now_us(); nanosleep(&ts, 0);
  CHECK(now_us() - t0 >= 250, "nanosleep(300us) duerme");

  // 2. FIFO: se despierta primero al que espera desde hace mas
  pthread_t th[3];
  for (long i = 0; i < 3; i++) {
    pthread_create(&th[i], 0, waiter, (void *)(i + 1));
    while (started < i + 1) usleep(1000);
    usleep(20000);
  }
  for (int i = 0; i < 3; i++) { fx(&word, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); usleep(20000); }
  for (int i = 0; i < 3; i++) pthread_join(th[i], 0);
  CHECK(order[0] == 1 && order[1] == 2 && order[2] == 3, "FUTEX_WAKE despierta en orden FIFO");

  // 3. bitset: un WAKE_BITSET con mascara distinta no despierta
  norder = 0; started = 0;
  pthread_create(&th[0], 0, waiter, (void *)1);  // espera con bitset ANY (WAIT normal)
  while (started < 1) usleep(1000); usleep(20000);
  int n = fx(&word, FUTEX_WAKE_BITSET_PRIVATE, 1, 0, 0, 0x0); // 0 => EINVAL
  CHECK(n < 0, "WAKE_BITSET con mascara 0 -> error");
  fx(&word, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0); pthread_join(th[0], 0);

  // 4. CMP_REQUEUE mueve esperadores a word2 sin despertarlos
  norder = 0; started = 0;
  for (long i = 0; i < 3; i++) { pthread_create(&th[i], 0, waiter, (void *)(i + 1)); }
  while (started < 3) usleep(1000); usleep(50000);
  n = fx(&word, FUTEX_CMP_REQUEUE_PRIVATE, 1, (void *)2L, &word2, 0);
  usleep(50000);
  CHECK(n == 3, "CMP_REQUEUE devuelve despertados+movidos = 3");
  CHECK(norder == 1, "solo 1 despierta tras CMP_REQUEUE (sin estampida)");
  n = fx(&word2, FUTEX_WAKE_PRIVATE, 10, 0, 0, 0);
  CHECK(n == 2, "los 2 movidos se despiertan por word2");
  for (int i = 0; i < 3; i++) pthread_join(th[i], 0);
  printf(fails ? "RESULTADO: %d fallos\n" : "RESULTADO: todo ok\n", fails);
  return fails != 0;
}
