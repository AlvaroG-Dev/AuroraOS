// Sockets TCP sin bloquear por el lazo local: connect con EINPROGRESS, SO_ERROR,
// POLLOUT, senales en accept/recv. Tambien pasa en Linux.
//   gcc -O2 -static -pthread -o net_async_test net_async_test.c
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static int bad, all;
#define T(c, name)                                                             \
  do {                                                                         \
    all++;                                                                     \
    if (!(c)) {                                                                \
      bad++;                                                                   \
      printf("FALLO %s (linea %d, errno %d)\n", name, __LINE__, errno);        \
    }                                                                          \
  } while (0)
static double now(clockid_t c) {
  struct timespec t;
  clock_gettime(c, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}
static int pl(int fd, int ev, int to) {
  struct pollfd p = {fd, (short)ev, 0};
  int r = poll(&p, 1, to);
  return r < 0 ? -1 : p.revents;
}
static int soerr(int fd) {
  int e = -1;
  socklen_t l = sizeof e;
  getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l);
  return e;
}
static struct sockaddr_in at(int port) {
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return a;
}
static int listener(int port, int fl) {
  int s = socket(AF_INET, SOCK_STREAM | fl, 0), one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a = at(port);
  T(bind(s, (void *)&a, sizeof a) == 0 && listen(s, 16) == 0, "listen");
  return s;
}
static void nada(int s) { (void)s; }
static pthread_t mainthr;
static void *golpe(void *a) {
  (void)a;
  usleep(100000);
  pthread_kill(mainthr, SIGUSR1);
  return 0;
}
#define N (3 << 20)
static char tx[65536], rx[65536];
static void *sumidero(void *a) {
  int s = *(int *)a;
  long n = 0, r;
  int ok = 1;
  usleep(200000); // que se llene
  while ((r = read(s, rx, sizeof rx)) > 0) {
    for (long i = 0; i < r; i++) ok &= rx[i] == (char)((n + i) % 251);
    n += r;
  }
  return (void *)(long)(ok && n == N);
}
int main(void) {
  setvbuf(stdout, 0, _IONBF, 0);
  alarm(60);
  signal(SIGPIPE, SIG_IGN);
  mainthr = pthread_self();
  struct sockaddr_in a = at(7401);
  int l = listener(7401, SOCK_NONBLOCK);
  T(accept(l, 0, 0) == -1 && errno == EAGAIN, "accept EAGAIN");
  T(pl(l, POLLIN | POLLOUT, 0) == 0, "oyente sin nadie");
  int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
  T(pl(s, POLLIN | POLLOUT, 0) == (POLLOUT | POLLHUP), "sin conectar: OUT|HUP");
  double t0 = now(CLOCK_MONOTONIC);
  int r = connect(s, (void *)&a, sizeof a);
  T(r == 0 || errno == EINPROGRESS, "connect EINPROGRESS");
  T(now(CLOCK_MONOTONIC) - t0 < 0.05, "connect no espera");
  T(pl(s, POLLOUT, 3000) == POLLOUT && soerr(s) == 0, "POLLOUT al conectar");
  int c2 = connect(s, (void *)&a, sizeof a);
  T(c2 == 0 || errno == EISCONN, "connect otra vez");
  T(connect(s, (void *)&a, sizeof a) == -1 && errno == EISCONN, "EISCONN");
  T(pl(l, POLLIN, 3000) == POLLIN, "oyente avisa");
  int c = accept4(l, 0, 0, SOCK_NONBLOCK);
  T(c >= 0, "accept4");
  T(read(c, rx, 10) == -1 && errno == EAGAIN, "accept4 SOCK_NONBLOCK");
  T(read(s, rx, 10) == -1 && errno == EAGAIN, "recv EAGAIN");
  int ty = 0;
  socklen_t tl = sizeof ty;
  getsockopt(s, SOL_SOCKET, SO_TYPE, &ty, &tl);
  T(ty == SOCK_STREAM, "SO_TYPE");
  T(write(s, "hola", 4) == 4 && pl(c, POLLIN, 3000) == POLLIN && read(c, rx, 10) == 4, "datos");

  // Escribir sin bloquear hasta llenar, seguir con epoll
  for (int i = 0; i < (int)sizeof tx; i++) tx[i] = (char)i;
  fcntl(c, F_SETFL, 0);
  pthread_t th;
  pthread_create(&th, 0, sumidero, &c);
  int ep = epoll_create1(0), llenos = 0;
  struct epoll_event ev = {EPOLLOUT, {0}};
  epoll_ctl(ep, EPOLL_CTL_ADD, s, &ev);
  long n = 0;
  double peor = 0;
  while (n < N) {
    long k = N - n < 30000 ? N - n : 30000;
    for (long i = 0; i < k; i++) tx[i] = (char)((n + i) % 251);
    double w0 = now(CLOCK_MONOTONIC);
    long w = write(s, tx, (size_t)k);
    double d = now(CLOCK_MONOTONIC) - w0;
    if (d > peor) peor = d;
    if (w > 0) {
      n += w;
    } else {
      if (errno != EAGAIN) break;
      llenos++;
      T(epoll_wait(ep, &ev, 1, 5000) == 1, "EPOLLOUT vuelve");
    }
  }
  close(s);
  void *okp = 0;
  pthread_join(th, &okp);
  printf("  %ld bytes, %d veces lleno, write mas largo %.1f ms\n", n, llenos, peor * 1e3);
  T(n == N && okp, "3 MB enteros y en orden");
  T(peor < 0.15, "write no bloqueante no espera al que lee");
  close(c);

  // Puerto cerrado
  a = at(7402);
  s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
  r = connect(s, (void *)&a, sizeof a);
  if (r == -1 && errno == EINPROGRESS) {
    r = pl(s, POLLOUT, 3000);
    T((r & (POLLOUT | POLLERR | POLLHUP)) == (POLLOUT | POLLERR | POLLHUP), "rechazada: ERR|HUP");
    T(soerr(s) == ECONNREFUSED && soerr(s) == 0, "SO_ERROR una vez");
  } else {
    T(r == -1 && errno == ECONNREFUSED, "rechazada");
  }
  close(s);
  s = socket(AF_INET, SOCK_STREAM, 0);
  T(connect(s, (void *)&a, sizeof a) == -1 && errno == ECONNREFUSED, "bloqueante rechazada");
  a = at(7401);
  close(s);
  s = socket(AF_INET, SOCK_STREAM, 0);
  T(connect(s, (void *)&a, sizeof a) == 0, "bloqueante conecta");

  // Senales: cortan la espera, y esperar no gasta CPU
  struct sigaction sa = {.sa_handler = nada};
  sigaction(SIGUSR1, &sa, 0);
  int l2 = listener(7403, 0);
  double c0 = now(CLOCK_PROCESS_CPUTIME_ID);
  pthread_create(&th, 0, golpe, 0);
  T(accept(l2, 0, 0) == -1 && errno == EINTR, "accept EINTR");
  pthread_join(th, 0);
  pthread_create(&th, 0, golpe, 0);
  T(recv(s, rx, 10, 0) == -1 && errno == EINTR, "recv EINTR");
  pthread_join(th, 0);
  int u = socket(AF_INET, SOCK_DGRAM, 0);
  a = at(7404);
  T(bind(u, (void *)&a, sizeof a) == 0, "bind udp");
  pthread_create(&th, 0, golpe, 0);
  T(recv(u, rx, 10, 0) == -1 && errno == EINTR, "recv UDP EINTR");
  pthread_join(th, 0);
  T(now(CLOCK_PROCESS_CPUTIME_ID) - c0 < 0.05, "esperar no gasta CPU");
  printf("net_async_test: %d comprobaciones, %d fallos\n", all, bad);
  return bad != 0;
}
