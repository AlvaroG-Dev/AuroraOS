// Tuberias, poll, select y epoll: casos limite y carreras. Tambien pasa en Linux.
//   gcc -O2 -static -pthread -o poll_pipe_test poll_pipe_test.c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BADP ((void *)(uintptr_t)badp)
static volatile long badp = 8;
static int bad, all;
#define T(c, name)                                                             \
  do {                                                                         \
    all++;                                                                     \
    if (!(c)) {                                                                \
      bad++;                                                                   \
      printf("FALLO %s (linea %d, errno %d)\n", name, __LINE__, errno);        \
    }                                                                          \
  } while (0)

static double ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static int pl(int fd, int ev, int to) {
  struct pollfd p = {fd, (short)ev, 0};
  int r = poll(&p, 1, to);
  return r < 0 ? -1 : p.revents;
}
static void *late_write(void *a) {
  usleep(30000);
  if (write(*(int *)a, "x", 1) != 1) bad++;
  return 0;
}
static void *late_close(void *a) {
  usleep(30000);
  close(*(int *)a);
  return 0;
}
static void *late_drain(void *a) {
  static char b[65536];
  usleep(30000);
  if (read(*(int *)a, b, 5000) <= 0) bad++;
  return 0;
}

static void pipes(void) {
  int p[2];
  static char big[200000], out[200000];
  for (unsigned i = 0; i < sizeof big; i++) big[i] = (char)(i * 7 + i / 251);
  T(pipe(p) == 0, "pipe");
  T(pl(p[0], POLLIN, 0) == 0, "vacio: sin POLLIN");
  T(pl(p[1], POLLOUT, 0) == POLLOUT, "vacio: POLLOUT");
  T(write(p[1], "hola", 4) == 4 && pl(p[0], POLLIN, 0) == POLLIN, "POLLIN");
  T(read(p[0], out, 100) == 4 && !memcmp(out, "hola", 4), "lectura corta");
  T(write(p[1], big, 0) == 0, "write 0");
  T(lseek(p[0], 0, SEEK_CUR) == -1 && errno == ESPIPE, "lseek ESPIPE");
  T(pread(p[0], out, 1, 0) == -1 && errno == ESPIPE, "pread ESPIPE");
  T(pwrite(p[1], big, 1, 0) == -1 && errno == ESPIPE, "pwrite ESPIPE");
  T(read(p[1], out, 1) == -1 && errno == EBADF, "leer del extremo de escritura");
  T(write(p[0], out, 1) == -1 && errno == EBADF, "escribir en el de lectura");
  T(write(p[1], BADP, 10) == -1 && errno == EFAULT, "write EFAULT");
  T(pl(p[0], POLLIN, 0) == 0, "EFAULT no deja datos");
  T(write(p[1], "abcd", 4) == 4 && read(p[0], BADP, 4) == -1 && errno == EFAULT,
    "read EFAULT");
  T(read(p[0], out, 4) == 4 && !memcmp(out, "abcd", 4), "EFAULT no pierde datos");

  // No bloqueante y atomicidad
  fcntl(p[1], F_SETFL, O_NONBLOCK);
  fcntl(p[0], F_SETFL, O_NONBLOCK);
  T(read(p[0], out, 1) == -1 && errno == EAGAIN, "read EAGAIN");
  long tot = 0, r;
  while ((r = write(p[1], big + tot, 1000)) == 1000) tot += r;
  T(r == -1 && errno == EAGAIN && tot >= 4000, "escritura pequena no se parte");
  T(pl(p[1], POLLOUT, 0) == 0, "lleno: sin POLLOUT");
  long got = 0;
  while ((r = read(p[0], out + got, 777)) > 0) got += r;
  T(got == tot && !memcmp(out, big, tot), "datos intactos tras llenar");
  r = write(p[1], big, sizeof big);
  T(r >= 4096 && r < (long)sizeof big, "grande no bloqueante: parcial");
  got = 0;
  long w = r;
  while ((r = read(p[0], out + got, 5000)) > 0) got += r;
  T(got == w && !memcmp(out, big, w), "datos intactos parcial");

  // readv/writev
  struct iovec iv[3] = {{"uno", 3}, {"dos", 3}, {"tres", 4}};
  T(writev(p[1], iv, 3) == 10, "writev");
  char a1[4], a2[20];
  struct iovec rv[2] = {{a1, 4}, {a2, 20}};
  T(readv(p[0], rv, 2) == 10 && !memcmp(a1, "unod", 4) && !memcmp(a2, "ostres", 6), "readv");
  fcntl(p[0], F_SETFL, 0);
  T(write(p[1], "1234", 4) == 4 && readv(p[0], rv, 2) == 4, "readv no se bloquea a medias");
  fcntl(p[1], F_SETFL, 0);

  // Transferencia grande con otro hilo de ejecucion
  pid_t c = fork();
  if (!c) {
    close(p[0]);
    for (int i = 0; i < 20; i++)
      if (write(p[1], big, sizeof big) != sizeof big) _exit(1);
    _exit(0);
  }
  long sum = 0;
  int okd = 1;
  while (sum < 20L * (long)sizeof big) {
    r = read(p[0], out, 1 + (size_t)(sum * 31 % 70000));
    if (r <= 0) break;
    for (long i = 0; i < r; i++) okd &= out[i] == big[(sum + i) % (long)sizeof big];
    sum += r;
  }
  int st = 0;
  waitpid(c, &st, 0);
  T(sum == 20L * (long)sizeof big && okd && st == 0, "4 MB por la tuberia, en orden");

  // Espera de espacio: el que escribe 4096 no debe despertar con menos
  fcntl(p[1], F_SETFL, O_NONBLOCK);
  while (write(p[1], big, 4096) > 0) {}
  fcntl(p[1], F_SETFL, 0);
  pthread_t t;
  pthread_create(&t, 0, late_drain, &p[0]);
  double t0 = ms();
  T(write(p[1], big, 4096) == 4096 && ms() - t0 > 20, "write espera hueco");
  pthread_join(t, 0);
  fcntl(p[0], F_SETFL, O_NONBLOCK);
  while (read(p[0], out, sizeof out) > 0) {}
  fcntl(p[0], F_SETFL, 0);

  // Cierres
  T(write(p[1], "z", 1) == 1, "write");
  int dupw = dup(p[1]);
  close(p[1]);
  T(pl(p[0], POLLIN, 0) == POLLIN, "queda un dup: sin HUP");
  close(dupw);
  T(pl(p[0], POLLIN, 0) == (POLLIN | POLLHUP), "datos y HUP");
  T(read(p[0], out, 10) == 1 && read(p[0], out, 10) == 0, "datos y luego EOF");
  T(pl(p[0], POLLIN, 0) == POLLHUP, "solo HUP");
  fd_set rs;
  FD_ZERO(&rs);
  FD_SET(p[0], &rs);
  T(select(p[0] + 1, &rs, 0, 0, 0) == 1 && FD_ISSET(p[0], &rs), "select ve el EOF");
  close(p[0]);
  T(pipe(p) == 0, "pipe");
  signal(SIGPIPE, SIG_IGN);
  close(p[0]);
  T(write(p[1], "a", 1) == -1 && errno == EPIPE, "EPIPE");
  T(pl(p[1], POLLOUT, 0) == (POLLOUT | POLLERR), "sin lectores: OUT|ERR");
  T(pl(p[1], 0, -1) == POLLERR, "ERR sin pedirlo");
  close(p[1]);

  // Bloqueado en read y el otro extremo se cierra
  T(pipe(p) == 0, "pipe");
  pthread_create(&t, 0, late_close, &p[1]);
  T(read(p[0], out, 1) == 0, "read despierta al cerrar");
  pthread_join(t, 0);
  close(p[0]);
}

#define NP 200
static void polls(void) {
  static int p[NP][2];
  static struct pollfd f[NP + 2];
  pthread_t t;
  for (int i = 0; i < NP; i++) {
    if (pipe(p[i])) { T(0, "pipe"); return; }
    f[i].fd = p[i][0];
    f[i].events = POLLIN;
  }
  T(poll(f, NP, 0) == 0, "poll 200 vacios");
  for (int k = 0; k < NP; k += 37) {
    pthread_create(&t, 0, late_write, &p[k][1]);
    double t0 = ms();
    int r = poll(f, NP, 5000), n = 0;
    double d = ms() - t0;
    for (int i = 0; i < NP; i++) n += f[i].revents != 0;
    T(r == 1 && n == 1 && f[k].revents == POLLIN && d < 2000, "poll 200: solo el avisado");
    pthread_join(t, 0);
    char c;
    T(read(p[k][0], &c, 1) == 1, "read");
  }
  f[NP] = (struct pollfd){-1, POLLIN, 77};
  f[NP + 1] = (struct pollfd){999, POLLIN, 0};
  T(poll(f, NP + 2, -1) == 1 && f[NP].revents == 0 && f[NP + 1].revents == POLLNVAL,
    "fd negativo y NVAL");
  double t0 = ms();
  T(poll(f, NP, 50) == 0 && ms() - t0 >= 49, "plazo");
  T(poll(0, 0, 10) == 0, "poll sin fds");

  // select: solo se tocan los bytes de nfds
  long pg = 4096;
  char *m = mmap(0, 2 * pg, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  munmap(m + pg, pg);
  uint64_t *s = (uint64_t *)(m + pg - 8);
  *s = 1ull << p[0][0];
  struct timeval tv = {0, 0};
  T(syscall(SYS_select, p[0][0] + 1, s, 0, 0, &tv) == 0 && *s == 0, "select con fd_set de 8 bytes");
  uint64_t set[16];
  memset(set, 0xff, sizeof set);
  set[0] = 1ull << p[0][1];
  T(syscall(SYS_select, p[0][1] + 1, 0, set, 0, &tv) == 1 && set[1] == ~0ull, "select no pisa el resto");
  fd_set r, w;
  FD_ZERO(&r);
  FD_ZERO(&w);
  for (int i = 0; i < NP; i++) FD_SET(p[i][0], &r);
  FD_SET(p[3][1], &w);
  int mx = p[NP - 1][1] + 1;
  T(select(mx, &r, &w, 0, 0) == 1 && FD_ISSET(p[3][1], &w) && !FD_ISSET(p[0][0], &r),
    "select escritura entre 200");
  FD_ZERO(&r);
  for (int i = 0; i < NP; i++) FD_SET(p[i][0], &r);
  pthread_create(&t, 0, late_write, &p[150][1]);
  T(select(mx, &r, 0, 0, 0) == 1 && FD_ISSET(p[150][0], &r), "select 200 espera");
  pthread_join(t, 0);
  FD_ZERO(&r);
  FD_SET(mx + 5, &r);
  T(select(mx + 6, &r, 0, 0, 0) == -1 && errno == EBADF, "select EBADF");

  // epoll sobre los mismos (150 tiene un byte)
  int ep = epoll_create1(0);
  struct epoll_event ev, out[NP];
  for (int i = 0; i < NP; i++) {
    ev.events = EPOLLIN;
    ev.data.u32 = (uint32_t)i;
    T(epoll_ctl(ep, EPOLL_CTL_ADD, p[i][0], &ev) == 0, "ADD");
  }
  for (int k = 0; k < 5; k++)
    T(epoll_wait(ep, out, NP, -1) == 1 && out[0].data.u32 == 150, "epoll por nivel repite");
  char c;
  T(read(p[150][0], &c, 1) == 1 && epoll_wait(ep, out, NP, 0) == 0, "epoll vacio");
  for (int k = 0; k < NP; k += 41) {
    pthread_create(&t, 0, late_write, &p[k][1]);
    T(epoll_wait(ep, out, NP, 5000) == 1 && out[0].data.u32 == (uint32_t)k, "epoll espera");
    pthread_join(t, 0);
    T(read(p[k][0], &c, 1) == 1, "read");
  }
  T(write(p[7][1], "q", 1) == 1, "write");
  T(epoll_wait(ep, out, NP, 0) == 1, "epoll 0");
  ev.events = 0;
  T(epoll_ctl(ep, EPOLL_CTL_MOD, p[7][0], &ev) == 0 && epoll_wait(ep, out, NP, 0) == 0, "MOD a nada");
  ev.events = EPOLLIN;
  ev.data.u32 = 7;
  T(epoll_ctl(ep, EPOLL_CTL_MOD, p[7][0], &ev) == 0 && epoll_wait(ep, out, NP, 0) == 1, "MOD rearma");
  ev.events = EPOLLIN | EPOLLET;
  T(epoll_ctl(ep, EPOLL_CTL_MOD, p[7][0], &ev) == 0 && epoll_wait(ep, out, NP, 0) == 1 &&
        epoll_wait(ep, out, NP, 0) == 0, "ET una vez");
  T(write(p[7][1], "q", 1) == 1 && epoll_wait(ep, out, NP, 0) == 1, "ET otra escritura");
  // epoll dentro de poll y de epoll
  int ep2 = epoll_create1(0);
  ev.events = EPOLLIN;
  T(epoll_ctl(ep2, EPOLL_CTL_ADD, ep, &ev) == 0 && epoll_wait(ep2, out, 4, 0) == 0, "anidado vacio");
  pthread_create(&t, 0, late_write, &p[9][1]);
  T(epoll_wait(ep2, out, 4, 5000) == 1, "anidado despierta");
  pthread_join(t, 0);
  T(pl(ep, POLLIN, 0) == POLLIN, "poll de epoll");
  close(ep2);
  close(ep);
  for (int i = 0; i < NP; i++) close(p[i][0]), close(p[i][1]);
}

// Carrera de avisos perdidos: dos procesos se pasan un byte por colas distintas.
static void pingpong(int mode, const char *name) {
  int a[2], b[2], n = 3000;
  char c = 0;
  if (pipe(a) || pipe(b)) return;
  pid_t k = fork();
  int in = k ? b[0] : a[0], out = k ? a[1] : b[1];
  int ep = epoll_create1(0);
  struct epoll_event ev = {EPOLLIN, {0}};
  epoll_ctl(ep, EPOLL_CTL_ADD, in, &ev);
  double t0 = ms(), worst = 0;
  for (int i = 0; i < n; i++) {
    double s = ms();
    if (k && write(out, &c, 1) != 1) break;
    if (mode == 0) pl(in, POLLIN, -1);
    if (mode == 1) epoll_wait(ep, &ev, 1, -1);
    if (mode == 2) {
      fd_set r;
      FD_ZERO(&r);
      FD_SET(in, &r);
      select(in + 1, &r, 0, 0, 0);
    }
    if (read(in, &c, 1) != 1) break;
    if (!k && write(out, &c, 1) != 1) break;
    if (ms() - s > worst) worst = ms() - s;
  }
  if (!k) _exit(0);
  waitpid(k, 0, 0);
  T(worst < 500, name); // 1 s: la red de seguridad tapando un aviso perdido
  printf("  %s: %.1f us por vuelta, peor %.2f ms\n", name, (ms() - t0) * 1e3 / n, worst);
  close(a[0]); close(a[1]); close(b[0]); close(b[1]); close(ep);
}

// Varios escritores y lectores: ni un byte de mas ni de menos, y bloques enteros.
static int mp[2];
static long recs;
static void *mw(void *a) {
  char b[100];
  memset(b, (int)(long)a, sizeof b);
  for (int i = 0; i < 3000; i++)
    if (write(mp[1], b, sizeof b) != sizeof b) __atomic_add_fetch(&bad, 1, 5);
  return 0;
}
static void *mr(void *a) {
  char b[100];
  (void)a;
  for (;;) {
    long r = read(mp[0], b, sizeof b);
    if (r <= 0) return 0;
    int ok = r == sizeof b;
    for (long i = 1; i < r; i++) ok &= b[i] == b[0];
    if (!ok) __atomic_add_fetch(&bad, 1, 5);
    __atomic_add_fetch(&recs, 1, 5);
  }
}
static void many(void) {
  pthread_t w[4], r[4];
  if (pipe(mp)) return;
  for (long i = 0; i < 4; i++) pthread_create(&w[i], 0, mw, (void *)(i + 1)), pthread_create(&r[i], 0, mr, 0);
  for (int i = 0; i < 4; i++) pthread_join(w[i], 0);
  close(mp[1]);
  for (int i = 0; i < 4; i++) pthread_join(r[i], 0);
  close(mp[0]);
  T(recs == 12000, "4 escritores y 4 lectores, bloques enteros");
}

int main(void) {
  setvbuf(stdout, 0, _IONBF, 0);
  alarm(120);
  pipes();
  polls();
  pingpong(0, "ida y vuelta con poll");
  pingpong(1, "ida y vuelta con epoll");
  pingpong(2, "ida y vuelta con select");
  many();
  printf("poll_pipe_test: %d comprobaciones, %d fallos\n", all, bad);
  return bad != 0;
}
