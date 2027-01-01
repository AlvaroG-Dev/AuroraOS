// Sockets AF_UNIX: flujos largos, varios lectores y escritores, fds, EPOLLOUT por
// flanco, plazos y cierre en medio. Pasa igual en Linux:
// gcc -static -O2 -pthread unix_sock_test.c && ./a.out
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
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
    snprintf(b_, sizeof b_, "UNIX %s %s (errno %d)\n", ok_ ? "ok" : "FALLO",   \
             name, ok_ ? 0 : e_);                                              \
    if (ok_) g_pass++; else g_fail++;                                          \
    out(b_);                                                                   \
  } while (0)

static long now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
#define BIG (3 << 20)
static unsigned char *g_src;
static int sv[2];
static void nb(int fd, int on) {
  fcntl(fd, F_SETFL, on ? O_NONBLOCK : 0);
}
static void *wr_big(void *a) {
  ssize_t r = write(sv[0], g_src, BIG);
  *(ssize_t *)a = r;
  return NULL;
}
static void *wr_iov(void *a) {
  struct iovec v[5] = {{g_src, 10}, {g_src + 10, 0}, {g_src + 10, 100000},
                       {g_src + 100010, 1}, {g_src + 100011, 400000}};
  *(ssize_t *)a = writev(sv[0], v, 5);
  return NULL;
}
static void *closer(void *a) {
  usleep(50000);
  close(*(int *)a);
  return NULL;
}
static void *late(void *a) {
  usleep(40000);
  (void)!write(sv[0], g_src + 5000, 5000);
  return a;
}
// varios escritores de mensajes, varios lectores
static int g_pairs[2];
static long g_sum_w, g_sum_r, g_cnt_r;
static void *mw(void *a) {
  for (int i = 1; i <= 2000; i++) {
    int m[4] = {(int)(long)a, i, i * 3, 77};
    if (send(g_pairs[0], m, sizeof m, 0) != sizeof m)
      return (void *)1;
    __atomic_fetch_add(&g_sum_w, i, __ATOMIC_RELAXED);
  }
  return NULL;
}
static void *mr(void *a) {
  int m[8];
  ssize_t n;
  while ((n = recv(g_pairs[1], m, sizeof m, 0)) > 0) {
    if (n != 16 || m[2] != m[1] * 3 || m[3] != 77)
      return (void *)1;
    __atomic_fetch_add(&g_sum_r, m[1], __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_cnt_r, 1, __ATOMIC_RELAXED);
  }
  return a;
}
static struct sockaddr_un addr_of(const char *n, socklen_t *l) {
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  strcpy(a.sun_path + 1, n);
  *l = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(n);
  return a;
}
static void *dg_send(void *a) {
  socklen_t l;
  struct sockaddr_un d = addr_of("aurora-dg", &l);
  int s = socket(AF_UNIX, SOCK_DGRAM, 0);
  for (int i = 0; i < 600; i++)
    if (sendto(s, &i, 4, 0, (void *)&d, l) != 4) {
      close(s);
      return (void *)1;
    }
  close(s);
  return a;
}
static void *conn_many(void *a) {
  socklen_t l;
  struct sockaddr_un d = addr_of("aurora-st", &l);
  for (int i = 0; i < 20; i++) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    char c = 'x';
    if (connect(s, (void *)&d, l) || write(s, &c, 1) != 1 || read(s, &c, 1) != 1 ||
        c != 'y')
      return (void *)1;
    close(s);
  }
  return a;
}

int main(void) {
  g_kmsg = open("/dev/kmsg", O_WRONLY);
  signal(SIGPIPE, SIG_IGN);
  g_src = malloc(BIG);
  unsigned char *dst = malloc(BIG);
  for (int i = 0; i < BIG; i++)
    g_src[i] = (unsigned char)(i * 7 + (i >> 9));
  pthread_t t, th[8];
  ssize_t w = 0;
  char b[4096];

  // 1. Un write bloqueante lo escribe todo.
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  pthread_create(&t, NULL, wr_big, &w);
  size_t got = 0;
  for (size_t step = 1; got < BIG; step = step * 3 % 70001 + 1) {
    size_t n = BIG - got < step ? BIG - got : step;
    ssize_t r = read(sv[1], dst + got, n);
    if (r <= 0)
      break;
    got += (size_t)r;
  }
  pthread_join(t, NULL);
  CHECK(w == BIG && got == BIG && !memcmp(dst, g_src, BIG), "write de 3 MB entero y en orden");

  // 2. writev y MSG_WAITALL; recvmsg con varios trozos.
  pthread_create(&t, NULL, wr_iov, &w);
  memset(dst, 0, BIG);
  struct iovec v[3] = {{dst, 7}, {dst + 7, 300000}, {dst + 300007, 200004}};
  struct msghdr mh = {.msg_iov = v, .msg_iovlen = 3};
  ssize_t r = recvmsg(sv[1], &mh, MSG_WAITALL);
  pthread_join(t, NULL);
  CHECK(w == 500011 && r == 500011 && !memcmp(dst, g_src, 500011), "writev + recvmsg(WAITALL)");

  // 3. MSG_PEEK por varios envios, sin consumir.
  (void)!write(sv[0], "abc", 3);
  (void)!write(sv[0], "defg", 4);
  r = recv(sv[1], b, 6, MSG_PEEK);
  int q = 0;
  ioctl(sv[1], FIONREAD, &q);
  CHECK(r == 6 && !memcmp(b, "abcdef", 6) && q == 7, "MSG_PEEK cruza envios");
  r = read(sv[1], b, 100);
  CHECK(r == 7 && !memcmp(b, "abcdefg", 7), "y los datos siguen ahi");
  CHECK(read(sv[1], b, 0) == 0, "read de 0 bytes no espera");
  CHECK(recv(sv[1], b, 0, MSG_DONTWAIT) < 0 && errno == EAGAIN, "recv de 0 bytes si");

  // 4. EPOLLOUT por flanco: avisa al vaciarse.
  nb(sv[0], 1);
  size_t full = 0;
  while ((r = write(sv[0], g_src + full, 10000)) > 0)
    full += (size_t)r;
  CHECK(r < 0 && errno == EAGAIN && full > 100000, "lleno = EAGAIN");
  int ep = epoll_create1(0);
  struct epoll_event ev = {.events = EPOLLOUT | EPOLLET};
  epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev);
  CHECK(epoll_wait(ep, &ev, 1, 0) == 0, "lleno: sin EPOLLOUT");
  got = 0;
  nb(sv[1], 1);
  while ((r = read(sv[1], dst + got, 9000)) > 0)
    got += (size_t)r;
  CHECK(got == full && !memcmp(dst, g_src, full), "se lee lo que entro");
  CHECK(epoll_wait(ep, &ev, 1, 1000) == 1 && (ev.events & EPOLLOUT), "vacio: EPOLLOUT por flanco");
  CHECK(epoll_wait(ep, &ev, 1, 0) == 0, "una sola vez");
  close(ep);
  nb(sv[0], 0);
  nb(sv[1], 0);

  // 5. Plazos.
  struct timeval tv = {0, 60000};
  setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  long t0 = now_ms();
  r = read(sv[1], b, 1);
  CHECK(r < 0 && errno == EAGAIN && now_ms() - t0 >= 50, "SO_RCVTIMEO");
  tv.tv_usec = 0;
  setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

  // 6. El lector espera mientras el escritor escribe desde otro hilo por el mismo fd.
  pthread_create(&t, NULL, late, NULL);
  r = recv(sv[1], dst, 5000, 0);
  pthread_join(t, NULL);
  CHECK(r == 5000 && !memcmp(dst, g_src + 5000, 5000), "lector bloqueado");

  // 7. Puntero malo: EFAULT y el socket sigue sano.
  CHECK(write(sv[0], (void *)8, 10) < 0 && errno == EFAULT, "write EFAULT");
  (void)!write(sv[0], "hola", 4);
  CHECK(read(sv[1], (void *)8, 4) < 0 && errno == EFAULT, "read EFAULT");
  CHECK(read(sv[1], b, 9) == 4 && !memcmp(b, "hola", 4), "el dato no se pierde");

  // 8. fds con los datos; la lectura se corta en ellos.
  {
    int p[2];
    (void)!pipe(p);
    char cb[CMSG_SPACE(8)] = {0};
    struct iovec io = {"FD", 2};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = cb,
                       .msg_controllen = CMSG_SPACE(4)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(4);
    memcpy(CMSG_DATA(c), &p[1], 4);
    sendmsg(sv[0], &m, 0);
    (void)!write(sv[0], "resto", 5);
    close(p[1]);
    char cb2[CMSG_SPACE(64)];
    struct iovec i2 = {b, 100};
    struct msghdr m2 = {.msg_iov = &i2, .msg_iovlen = 1, .msg_control = cb2,
                        .msg_controllen = sizeof cb2};
    r = recvmsg(sv[1], &m2, 0);
    c = CMSG_FIRSTHDR(&m2);
    int nfd = -1;
    if (c && c->cmsg_type == SCM_RIGHTS)
      memcpy(&nfd, CMSG_DATA(c), 4);
    char x = 0;
    (void)!write(nfd, "Z", 1);
    (void)!read(p[0], &x, 1);
    CHECK(r == 2 && nfd >= 0 && x == 'Z', "SCM_RIGHTS corta la lectura");
    close(nfd);
    CHECK(read(p[0], &x, 1) == 0, "sin referencias perdidas al fd");
    close(p[0]);
    CHECK(read(sv[1], b, 100) == 5, "lo de detras sigue");
  }

  // 9. Cierre del par con alguien escribiendo o leyendo.
  pthread_create(&t, NULL, closer, &sv[1]);
  w = write(sv[0], g_src, BIG);
  pthread_join(t, NULL);
  CHECK(w > 0 && w < BIG, "cerrar en medio de un write: parcial");
  CHECK(write(sv[0], "x", 1) < 0 && errno == EPIPE, "y luego EPIPE");
  close(sv[0]);
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  pthread_create(&t, NULL, closer, &sv[0]);
  r = read(sv[1], b, 1);
  pthread_join(t, NULL);
  struct pollfd pf = {sv[1], POLLIN | POLLOUT, 0};
  poll(&pf, 1, 0);
  CHECK(r == 0 && (pf.revents & POLLHUP), "cerrar con un lector esperando: fin y POLLHUP");
  close(sv[1]);

  // 10. Medio cierre: EOF sin POLLHUP, y se puede seguir contestando.
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  (void)!write(sv[0], "pet", 3);
  shutdown(sv[0], SHUT_WR);
  CHECK(read(sv[1], b, 10) == 3 && read(sv[1], b, 10) == 0, "shutdown(WR): datos y EOF");
  pf = (struct pollfd){sv[1], POLLIN | POLLOUT | POLLRDHUP, 0};
  poll(&pf, 1, 0);
  CHECK((pf.revents & (POLLIN | POLLOUT | POLLRDHUP | POLLHUP)) == (POLLIN | POLLOUT | POLLRDHUP),
        "medio cierre: RDHUP sin HUP");
  CHECK(write(sv[1], "resp", 4) == 4 && read(sv[0], b, 10) == 4, "y se contesta");
  close(sv[0]);
  close(sv[1]);

  // 11. SEQPACKET: 4 escritores, 4 lectores.
  socketpair(AF_UNIX, SOCK_SEQPACKET, 0, g_pairs);
  void *rv;
  int bad = 0;
  for (long i = 0; i < 4; i++) {
    pthread_create(&th[i], NULL, mw, (void *)i);
    pthread_create(&th[i + 4], NULL, mr, NULL);
  }
  for (int i = 0; i < 4; i++) {
    pthread_join(th[i], &rv);
    bad |= rv != NULL;
  }
  shutdown(g_pairs[0], SHUT_WR);
  for (int i = 4; i < 8; i++) {
    pthread_join(th[i], &rv);
    bad |= rv != NULL;
  }
  CHECK(!bad && g_sum_r == g_sum_w && g_cnt_r == 8000, "SEQPACKET 4x4: todo llega una vez");
  close(g_pairs[0]);
  socketpair(AF_UNIX, SOCK_SEQPACKET, 0, g_pairs);
  (void)!write(g_pairs[0], g_src, 5000);
  (void)!write(g_pairs[0], "sig", 3);
  CHECK(recv(g_pairs[1], b, 100, MSG_TRUNC) == 5000 && read(g_pairs[1], b, 100) == 3, "paquete truncado");
  close(g_pairs[0]);
  close(g_pairs[1]);

  // 12. Datagramas por nombre: quien envia espera sitio.
  socklen_t l;
  struct sockaddr_un a = addr_of("aurora-dg", &l);
  int d = socket(AF_UNIX, SOCK_DGRAM, 0);
  CHECK(bind(d, (void *)&a, l) == 0, "bind abstracto");
  for (int i = 0; i < 4; i++)
    pthread_create(&th[i], NULL, dg_send, NULL);
  usleep(50000);
  long sum = 0;
  int cnt = 0, m;
  for (; cnt < 2400 && recv(d, &m, 4, 0) == 4; cnt++)
    sum += m;
  for (int i = 0; i < 4; i++) {
    pthread_join(th[i], &rv);
    bad |= rv != NULL;
  }
  CHECK(!bad && cnt == 2400 && sum == 4L * 599 * 600 / 2, "4 emisores de datagramas");
  int s2 = socket(AF_UNIX, SOCK_DGRAM, 0);
  CHECK(connect(s2, (void *)&a, l) == 0 && write(s2, "q", 1) == 1, "DGRAM conectado a un nombre");
  close(d);
  CHECK(write(s2, "q", 1) < 0 && errno == ECONNREFUSED, "destino cerrado = ECONNREFUSED");
  close(s2);

  // 13. Muchas conexiones con un backlog pequeño.
  a = addr_of("aurora-st", &l);
  int ls = socket(AF_UNIX, SOCK_STREAM, 0);
  bind(ls, (void *)&a, l);
  listen(ls, 2);
  for (int i = 0; i < 8; i++)
    pthread_create(&th[i], NULL, conn_many, NULL);
  for (int i = 0; i < 160; i++) {
    int c = accept(ls, NULL, NULL);
    char x = 0;
    if (c < 0 || read(c, &x, 1) != 1 || x != 'x' || write(c, "y", 1) != 1)
      bad = 1;
    close(c);
  }
  for (int i = 0; i < 8; i++) {
    pthread_join(th[i], &rv);
    bad |= rv != NULL;
  }
  CHECK(!bad, "160 conexiones con backlog 2");
  int c1 = socket(AF_UNIX, SOCK_STREAM, 0);
  connect(c1, (void *)&a, l);
  close(ls);
  r = read(c1, b, 1);
  CHECK(r == 0 || (r < 0 && errno == ECONNRESET), "cerrar el que escucha corta lo no aceptado");
  close(c1);

  // 14. Cerrar, leer y escribir a la vez desde varios hilos.
  for (int i = 0; i < 300; i++) {
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pid_t p = 0;
    if (i % 100 == 0 && (p = fork()) == 0)
      _exit(0);
    int f = sv[1];
    pthread_create(&t, NULL, wr_big, &w);
    for (int k = 0; k < i % 5; k++)
      (void)!read(f, dst, 20000);
    close(f);
    pthread_join(t, NULL);
    close(sv[0]);
    if (p > 0)
      waitpid(p, NULL, 0);
  }
  CHECK(1, "300 cierres en medio de un envio");

  snprintf(b, sizeof b, "UNIX-TEST: %d ok, %d fallos\n", g_pass, g_fail);
  out(b);
  return g_fail != 0;
}
