// tests/compat/pty_paste_test.c — escribir en el master de un pty más de lo que
// el programa lee (pegar un texto largo en un terminal) no pierde nada.
//   gcc -O2 -static -pthread -o pty_paste_test tests/compat/pty_paste_test.c
// Pasa igual en Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int all, bad;
#define CHECK(c, ...) do { all++; if (!(c)) { bad++; printf("FALLO %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)
#define N 300000
static unsigned char src[N], dst[N + 16];
static int m, s;

static void open_pty(int raw, int flags) {
  int un = 0;
  char name[64];
  m = open("/dev/ptmx", O_RDWR | O_NOCTTY | flags);
  ioctl(m, TIOCSPTLCK, &un);
  int n = 0;
  ioctl(m, TIOCGPTN, &n);
  snprintf(name, sizeof(name), "/dev/pts/%d", n);
  s = open(name, O_RDWR | O_NOCTTY);
  struct termios t;
  tcgetattr(s, &t);
  if (raw)
    cfmakeraw(&t);
  t.c_lflag &= ~ECHO;
  t.c_iflag &= ~IXON;
  tcsetattr(s, TCSANOW, &t);
}
static void *reader(void *arg) {
  size_t want = (size_t)arg, got = 0;
  while (got < want) {
    ssize_t r = read(s, dst + got, want - got > 777 ? 777 : want - got);
    if (r <= 0)
      break;
    got += (size_t)r;
    if ((got / 777) % 16 == 0)
      usleep(1000);
  }
  return (void *)got;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  signal(SIGALRM, SIG_DFL);
  alarm(60);
  for (int i = 0; i < N; i++)
    src[i] = i % 61 == 60 ? '\n' : (unsigned char)('0' + i % 61);
  pthread_t th;
  void *got;

  // 1. crudo y no bloqueante: write parcial, EAGAIN, POLLOUT solo con sitio
  open_pty(1, O_NONBLOCK);
  size_t off = 0;
  ssize_t r;
  while ((r = write(m, src + off, N - off)) > 0)
    off += (size_t)r;
  CHECK(r < 0 && errno == EAGAIN, "lleno: r=%zd errno=%d", r, errno);
  CHECK(off >= 1024 && off < N, "cupieron %zu", off);
  struct pollfd p = {m, POLLOUT, 0};
  pthread_create(&th, NULL, reader, (void *)(size_t)N);
  int waits = 0;
  while (off < N) {
    p.revents = 0;
    if (poll(&p, 1, 5000) != 1) {
      CHECK(0, "sin POLLOUT en %zu", off);
      break;
    }
    waits++;
    while (off < N && (r = write(m, src + off, N - off)) > 0)
      off += (size_t)r;
  }
  pthread_join(th, &got);
  CHECK((size_t)got == N && !memcmp(src, dst, N), "crudo no bloqueante: %zu de %d", (size_t)got, N);
  CHECK(waits > 1, "esperas %d", waits);
  close(s);
  close(m);

  // 2. crudo y bloqueante
  open_pty(1, 0);
  memset(dst, 0, sizeof(dst));
  pthread_create(&th, NULL, reader, (void *)(size_t)N);
  for (off = 0; off < N && (r = write(m, src + off, N - off)) > 0;)
    off += (size_t)r;
  pthread_join(th, &got);
  CHECK((size_t)got == N && !memcmp(src, dst, N), "crudo bloqueante: %zu de %d", (size_t)got, N);
  close(s);
  close(m);

  // 3. por líneas
  open_pty(0, 0);
  memset(dst, 0, sizeof(dst));
  size_t L = N / 61 * 61; // acaba en '\n'
  pthread_create(&th, NULL, reader, (void *)L);
  for (off = 0; off < L && (r = write(m, src + off, L - off)) > 0;)
    off += (size_t)r;
  pthread_join(th, &got);
  CHECK((size_t)got == L && !memcmp(src, dst, L), "por lineas: %zu de %zu", (size_t)got, L);
  close(s);
  close(m);

  printf("pty_paste_test: %d comprobaciones, %d fallos\n", all, bad);
  return bad != 0;
}
