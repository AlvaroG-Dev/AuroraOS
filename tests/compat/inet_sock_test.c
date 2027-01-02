// TCP y UDP por 127.0.0.1: read() que no espera de mas, flujos largos, lector lento,
// shutdown, RST, plazos, datagramas grandes. Pasa igual en Linux:
// gcc -static -O2 -pthread inet_sock_test.c && ./a.out
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static int g_pass, g_fail, g_kmsg = -1;
static void out(const char *s) {
  (void)!write(1, s, strlen(s));
  if (g_kmsg >= 0)
    (void)!write(g_kmsg, s, strlen(s));
}
#define CHECK(c, name)                                                         \
  do {                                                                         \
    int ok_ = !!(c), e_ = errno;                                               \
    char b_[200];                                                              \
    snprintf(b_, sizeof b_, "INET %s %s (errno %d)\n", ok_ ? "ok" : "FALLO",   \
             name, ok_ ? 0 : e_);                                              \
    if (ok_) g_pass++; else g_fail++;                                          \
    out(b_);                                                                   \
  } while (0)

static long now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
#define BIG (6 << 20)
static unsigned char *g_src, *g_dst;
static int sv[2];

static int tcp_pair(int v[2]) {
  int l = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET,
                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t n = sizeof a;
  if (bind(l, (void *)&a, n) || listen(l, 4) || getsockname(l, (void *)&a, &n))
    return -1;
  v[0] = socket(AF_INET, SOCK_STREAM, 0);
  if (connect(v[0], (void *)&a, n))
    return -1;
  v[1] = accept(l, 0, 0);
  close(l);
  return v[1] < 0 ? -1 : 0;
}
static void *wr_big(void *a) {
  *(ssize_t *)a = write(sv[0], g_src, BIG);
  return NULL;
}
static void *wr_small(void *a) {
  size_t d = 0;
  for (int i = 0; d < BIG / 8; i++) {
    size_t n = (size_t)(i * 37 % 300 + 1);
    if (n > BIG / 8 - d)
      n = BIG / 8 - d;
    if (write(sv[0], g_src + d, n) != (ssize_t)n)
      break;
    d += n;
  }
  *(ssize_t *)a = (ssize_t)d;
  return NULL;
}
static void *reader(void *a) {
  char b[8];
  *(ssize_t *)a = read(sv[1], b, 8);
  return NULL;
}
static size_t rd_all(int fd, size_t want, size_t step) {
  size_t got = 0;
  while (got < want) {
    size_t n = want - got < step ? want - got : step;
    ssize_t r = read(fd, g_dst + got, n);
    if (r <= 0)
      break;
    got += (size_t)r;
  }
  return got;
}
static struct sockaddr_in udp_bind(int s) {
  struct sockaddr_in a = {.sin_family = AF_INET,
                          .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t n = sizeof a;
  bind(s, (void *)&a, n);
  getsockname(s, (void *)&a, &n);
  return a;
}

int main(void) {
  g_kmsg = open("/dev/kmsg", O_WRONLY);
  signal(SIGPIPE, SIG_IGN);
  if (getenv("ESPERA") == NULL && access("/proc/aurora-prof", F_OK) == 0)
    sleep(5); // la bateria del kernel vacia las conexiones TCP
  g_src = malloc(BIG);
  g_dst = malloc(BIG);
  for (int i = 0; i < BIG; i++)
    g_src[i] = (unsigned char)(i * 7 + (i >> 9));
  pthread_t t;
  ssize_t w = 0, r;
  char b[4096];
  struct timeval tv = {0, 300000}, tv0 = {0, 0};

  CHECK(tcp_pair(sv) == 0, "conexion");
  // 1. read() devuelve lo que hay, sin esperar a llenar el buffer.
  setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  (void)!write(sv[0], g_src, 8192);
  usleep(20000);
  long t0 = now_ms();
  r = read(sv[1], g_dst, 65536);
  CHECK(r == 8192 && now_ms() - t0 < 200, "read de 8192 justos no espera mas");
  (void)!write(sv[0], g_src, 100);
  usleep(20000);
  struct iovec v[2] = {{g_dst, 100}, {g_dst + 100, 100}};
  t0 = now_ms();
  r = readv(sv[1], v, 2);
  CHECK(r == 100 && now_ms() - t0 < 200, "readv tampoco");
  t0 = now_ms();
  r = read(sv[1], b, 1);
  CHECK(r < 0 && errno == EAGAIN && now_ms() - t0 >= 250, "SO_RCVTIMEO da EAGAIN");
  setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof tv0);
  CHECK(recv(sv[1], b, 10, MSG_DONTWAIT) < 0 && errno == EAGAIN, "MSG_DONTWAIT");

  // 2. Flujos largos.
  pthread_create(&t, NULL, wr_big, &w);
  size_t got = rd_all(sv[1], BIG, 65536);
  pthread_join(t, NULL);
  CHECK(w == BIG && got == BIG && !memcmp(g_src, g_dst, BIG), "6 MB enteros y en orden");
  pthread_create(&t, NULL, wr_small, &w);
  got = rd_all(sv[1], BIG / 8, 5000);
  pthread_join(t, NULL);
  CHECK(w == BIG / 8 && got == BIG / 8 && !memcmp(g_src, g_dst, BIG / 8),
        "envios de 1 a 300 bytes");

  // 3. El lector se para mas de lo que tardaba en cortarse, y luego sigue.
  pthread_create(&t, NULL, wr_big, &w);
  sleep(8);
  got = rd_all(sv[1], BIG, 40000);
  pthread_join(t, NULL);
  CHECK(w == BIG && got == BIG && !memcmp(g_src, g_dst, BIG), "lector parado 8 s");

  // 4. PEEK y WAITALL.
  (void)!write(sv[0], "abc", 3);
  (void)!write(sv[0], "defg", 4);
  usleep(20000);
  CHECK(recv(sv[1], b, 6, MSG_PEEK) == 6 && !memcmp(b, "abcdef", 6), "MSG_PEEK");
  CHECK(recv(sv[1], b, 7, MSG_WAITALL) == 7 && !memcmp(b, "abcdefg", 7), "MSG_WAITALL");

  // 5. No bloqueante: lleno, EAGAIN y POLLOUT al vaciarse.
  fcntl(sv[0], F_SETFL, O_NONBLOCK);
  size_t full = 0;
  for (int i = 0; i < 20000 && (r = write(sv[0], g_src + full, 1000)) > 0; i++)
    full = (full + (size_t)r) % (BIG - 1000);
  struct pollfd pf = {sv[0], POLLOUT, 0};
  CHECK(r < 0 && errno == EAGAIN, "lleno: EAGAIN");
  fcntl(sv[1], F_SETFL, O_NONBLOCK);
  for (int q = 0; q < 50; q++) {
    while (read(sv[1], g_dst, 65536) > 0)
      ;
    usleep(2000);
  }
  CHECK(poll(&pf, 1, 1000) == 1 && (pf.revents & POLLOUT), "vacio: POLLOUT");
  fcntl(sv[0], F_SETFL, 0);
  fcntl(sv[1], F_SETFL, 0);

  // 6. Puntero malo.
  CHECK(write(sv[0], (void *)8, 10) < 0 && errno == EFAULT, "write EFAULT");

  // 7. shutdown: el otro lado ve el final y puede contestar.
  (void)!write(sv[0], "pet", 3);
  CHECK(shutdown(sv[0], SHUT_WR) == 0, "shutdown(WR)");
  r = recv(sv[1], b, 10, MSG_WAITALL);
  ssize_t r2 = read(sv[1], b, 10);
  CHECK(r == 3 && r2 == 0, "datos y EOF");
  CHECK(write(sv[1], g_src, 100000) == 100000, "contestar tras el EOF");
  CHECK(rd_all(sv[0], 100000, 30000) == 100000 && !memcmp(g_src, g_dst, 100000),
        "y se recibe");
  CHECK(write(sv[0], "x", 1) < 0 && errno == EPIPE, "escribir tras shutdown: EPIPE");
  close(sv[1]);
  pf = (struct pollfd){sv[0], POLLIN, 0};
  CHECK(poll(&pf, 1, 1000) == 1 && (pf.revents & POLLHUP) && read(sv[0], b, 9) == 0,
        "los dos lados cerrados: POLLHUP");
  close(sv[0]);

  // 8. Cerrar sin leer corta al otro lado.
  tcp_pair(sv);
  pthread_create(&t, NULL, reader, &w);
  usleep(20000);
  shutdown(sv[1], SHUT_RD);
  pthread_join(t, NULL);
  CHECK(w == 0, "shutdown(RD) despierta al lector");
  close(sv[1]);
  usleep(20000);
  for (int i = 0; i < 20 && (r = write(sv[0], g_src, 1000)) > 0; i++)
    usleep(5000);
  CHECK(r < 0 && (errno == EPIPE || errno == ECONNRESET), "escribir a un cerrado");
  close(sv[0]);

  // 9. UDP.
  int a = socket(AF_INET, SOCK_DGRAM, 0), c = socket(AF_INET, SOCK_DGRAM, 0),
      d = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in aa = udp_bind(a), ca = udp_bind(c), da = udp_bind(d), from;
  socklen_t fl = sizeof from;
  CHECK(sendto(c, "uno", 3, 0, (void *)&aa, sizeof aa) == 3 &&
            sendto(d, "dos!", 4, 0, (void *)&aa, sizeof aa) == 4, "sendto");
  r = recvfrom(a, b, 100, 0, (void *)&from, &fl);
  CHECK(r == 3 && from.sin_port == ca.sin_port, "cada datagrama con su remitente (1)");
  r = recvfrom(a, b, 100, 0, (void *)&from, &fl);
  CHECK(r == 4 && from.sin_port == da.sin_port, "cada datagrama con su remitente (2)");
  CHECK(connect(c, (void *)&aa, sizeof aa) == 0 && write(c, g_src, 9000) == 9000,
        "write de 9000 bytes en UDP");
  r = recv(a, g_dst, 20000, 0);
  CHECK(r == 9000 && !memcmp(g_src, g_dst, 9000), "llega en un datagrama");
  CHECK(send(c, g_src, 65507, 0) == 65507 && recv(a, g_dst, 70000, 0) == 65507,
        "el mayor datagrama");
  CHECK(send(c, g_src, 65508, 0) < 0 && errno == EMSGSIZE, "uno mas: EMSGSIZE");
  (void)!write(c, "abcdef", 6);
  CHECK(recv(a, b, 2, MSG_PEEK | MSG_TRUNC) == 6 && recv(a, b, 2, MSG_TRUNC) == 6,
        "MSG_TRUNC");
  sendto(d, "intruso", 7, 0, (void *)&ca, sizeof ca);
  CHECK(recv(c, b, 100, MSG_DONTWAIT) < 0 && errno == EAGAIN,
        "conectado: solo lo de su par");
  struct iovec dv[2] = {{"ab", 2}, {"cd", 2}};
  CHECK(writev(c, dv, 2) == 4 && read(a, b, 100) == 4 && !memcmp(b, "abcd", 4),
        "writev = un datagrama");
  CHECK(write(c, b, 0) == 0 && recv(a, b, 100, MSG_DONTWAIT) == 0, "datagrama vacio");

  snprintf(b, sizeof b, "INET-TEST: %d ok, %d fallos\n", g_pass, g_fail);
  out(b);
  return g_fail != 0;
}
