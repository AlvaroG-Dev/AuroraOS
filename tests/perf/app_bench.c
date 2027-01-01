// tests/perf/app_bench.c
//
// Mide lo que mas hacen las aplicaciones y no cubren mem_wait_bench.c ni
// disk_bench.c: lanzar programas, ficheros ya en memoria, mapas de fichero,
// sockets (Unix y TCP local), senales y /proc. ns por operacion.
//   PROG=tests/perf/app_bench.c ICOUNT=1 SMP=1 tests/perf/run.sh
// Compilado igual corre en Linux, tambien como init, para comparar.
//   BENCH=lfmsxpP  partes: lanzar, ficheros, mapas, sockets, senales/otros, /proc, perfil
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define MB (1UL << 20)

static uint64_t now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void say(const char *n, uint64_t ns, uint64_t ops) {
  char b[128];
  int l = snprintf(b, sizeof b, "BENCH %-28s %10llu ns\n", n,
                   (unsigned long long)(ns / ops));
  if (write(1, b, l) < 0) {}
}
#define CK(x)                                                                  \
  do {                                                                         \
    if (!(x)) {                                                                \
      printf("BENCH-ERR %s errno=%d\n", #x, errno);                            \
      return;                                                                  \
    }                                                                          \
  } while (0)
#define RUN(name, n, ...)                                                      \
  do {                                                                         \
    uint64_t best = ~0ull;                                                     \
    for (int _r = 0; _r < 3; _r++) {                                           \
      uint64_t _t = now();                                                     \
      for (int i = 0; i < (n); i++) {                                          \
        __VA_ARGS__;                                                           \
      }                                                                        \
      _t = now() - _t;                                                         \
      if (_t < best)                                                           \
        best = _t;                                                             \
    }                                                                          \
    say(name, best, n);                                                        \
  } while (0)

extern char **environ;
static char buf[MB] __attribute__((aligned(4096)));

static void launch(void) {
  char *av[] = {"/usr/bin/init", "NADA", 0};
  RUN("fork+exit+wait", 30, pid_t k = fork(); if (!k) _exit(0); waitpid(k, 0, 0));
  RUN("fork+exec+wait", 30, pid_t k = fork();
      if (!k) { execv(av[0], av); _exit(1); } waitpid(k, 0, 0));
  RUN("posix_spawn+wait", 30, pid_t k; posix_spawn(&k, av[0], 0, 0, av, environ);
      waitpid(k, 0, 0));
  // Un proceso grande (navegador, VS Code) que lanza otros.
  char *p = mmap(0, 64 * MB, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CK(p != MAP_FAILED);
  for (size_t i = 0; i < 64 * MB; i += PG) p[i] = 1;
  for (int i = 0; i < 200; i++) if (dup(0) < 0) {}
  RUN("spawn con 64M y 200 fds", 30, pid_t k; posix_spawn(&k, av[0], 0, 0, av, environ);
      waitpid(k, 0, 0));
  RUN("fork+exec con 64M", 10, pid_t k = fork();
      if (!k) { execv(av[0], av); _exit(1); } waitpid(k, 0, 0));
  munmap(p, 64 * MB);
  syscall(SYS_close_range, 3, ~0u, 0);
}

static void files(const char *dir) {
  char f[64], g[64], n[64];
  struct stat st;
  snprintf(f, 64, "%s/a/b/c/dato", dir);
  snprintf(g, 64, "%s/a", dir); mkdir(g, 0755);
  snprintf(g, 64, "%s/a/b", dir); mkdir(g, 0755);
  snprintf(g, 64, "%s/a/b/c", dir); mkdir(g, 0755);
  snprintf(n, 64, "%s/a/b/c/noesta", dir);
  int fd = open(f, O_RDWR | O_CREAT | O_TRUNC, 0644);
  CK(fd >= 0);
  memset(buf, 7, MB);
  RUN("escribir 1M", 8, pwrite(fd, buf, MB, 0));
  RUN("leer 1M", 8, pread(fd, buf, MB, 0));
  RUN("leer 4K", 2000, pread(fd, buf, PG, (i & 255) * PG));
  RUN("leer 1 B", 2000, pread(fd, buf, 1, i));
  RUN("escribir 4K", 2000, pwrite(fd, buf, PG, (i & 255) * PG));
  RUN("escribir 16 B", 2000, pwrite(fd, buf, 16, i * 16));
  struct iovec v[8];
  for (int i = 0; i < 8; i++) v[i] = (struct iovec){buf + i * 64, 64};
  RUN("writev 8x64", 2000, pwritev(fd, v, 8, 0));
  RUN("lseek", 5000, lseek(fd, i, SEEK_SET));
  RUN("fstat", 5000, fstat(fd, &st));
  RUN("stat (4 niveles)", 3000, stat(f, &st));
  RUN("stat que no existe", 3000, stat(n, &st));
  RUN("access", 3000, access(f, R_OK));
  RUN("open+close", 2000, close(open(f, O_RDONLY)));
  RUN("crear+borrar", 300, close(open(n, O_CREAT | O_WRONLY, 0644)); unlink(n));
  RUN("rename", 300, rename(f, n); rename(n, f));
  RUN("dup+close", 5000, close(dup(fd)));
  RUN("fcntl GETFL", 5000, fcntl(fd, F_GETFL));
  int d = open("/dev/null", O_WRONLY), pp[2];
  (void)d;
  CK(!pipe(pp));
  RUN("sendfile 64K a tuberia", 200, off_t o = 0; sendfile(pp[1], fd, &o, 65536);
      if (read(pp[0], buf, 65536)) {});
  close(pp[0]); close(pp[1]); close(d);
  for (int i = 0; i < 200; i++) {
    snprintf(g, 64, "%s/a/b/f%d", dir, i);
    close(open(g, O_CREAT | O_WRONLY, 0644));
  }
  snprintf(g, 64, "%s/a/b", dir);
  RUN("listar 200 (getdents)", 30, DIR *q = opendir(g); while (readdir(q)) {} closedir(q));
  close(fd);
}

static void maps(const char *dir) {
  char f[64];
  snprintf(f, 64, "%s/mapa", dir);
  int fd = open(f, O_RDWR | O_CREAT | O_TRUNC, 0644);
  CK(fd >= 0);
  for (int i = 0; i < 8; i++) CK(write(fd, buf, MB) == (long)MB);
  volatile char s = 0;
  // Como el cargador dinamico con una biblioteca de 8 MB ya leida.
  RUN("mapa privado: leer (pag)", 1, char *p = mmap(0, 8 * MB, 1, MAP_PRIVATE, fd, 0);
      for (size_t k = 0; k < 8 * MB; k += PG) s += p[k]; munmap(p, 8 * MB));
  RUN("mapa privado: escribir 1M", 1, char *p = mmap(0, MB, 3, MAP_PRIVATE, fd, 0);
      for (size_t k = 0; k < MB; k += PG) p[k] = 1; munmap(p, MB));
  RUN("mapa compart.: leer 8M", 1, char *p = mmap(0, 8 * MB, 1, MAP_SHARED, fd, 0);
      for (size_t k = 0; k < 8 * MB; k += PG) s += p[k]; munmap(p, 8 * MB));
  RUN("mapa compart.: escribir 8M", 1, char *p = mmap(0, 8 * MB, 3, MAP_SHARED, fd, 0);
      for (size_t k = 0; k < 8 * MB; k += PG) p[k] = 1; munmap(p, 8 * MB));
  RUN("mmap+munmap de fichero", 1000, munmap(mmap(0, PG, 1, MAP_PRIVATE, fd, 0), PG));
  close(fd);
  // Buffer de ventana de Wayland.
  RUN("memfd 8M crear y pintar", 1, int m = memfd_create("v", 0); if (ftruncate(m, 8 * MB)) {}
      char *p = mmap(0, 8 * MB, 3, MAP_SHARED, m, 0);
      for (size_t k = 0; k < 8 * MB; k += PG) p[k] = 1; munmap(p, 8 * MB); close(m));
}

static int sp[2], snd, rcv;
#define RT 1000
static void *echo(void *a) {
  (void)a;
  static char b[65536];
  for (;;) {
    ssize_t r = read(sp[1], b, sizeof b);
    if (r <= 0 || write(sp[1], b, r) != r) return 0;
  }
}
static void *sink(void *a) {
  size_t left = (size_t)a;
  static char b[65536];
  while (left) {
    ssize_t r = read(rcv, b, sizeof b);
    if (r <= 0) return 0;
    left -= r;
  }
  return 0;
}
static void pingpong(const char *n) {
  pthread_t t;
  pthread_create(&t, 0, echo, 0);
  RUN(n, RT, if (write(sp[0], buf, 64) != 64 || read(sp[0], buf, 64) != 64) {});
  shutdown(sp[0], SHUT_WR);
  pthread_join(t, 0);
}
static void thru(const char *n, size_t chunk) {
  uint64_t best = ~0ull;
  for (int r = 0; r < 3; r++) {
    pthread_t t;
    uint64_t s = now();
    pthread_create(&t, 0, sink, (void *)(8 * MB));
    for (size_t d = 0; d < 8 * MB;) {
      size_t c = 8 * MB - d < chunk ? 8 * MB - d : chunk; // ni un byte de mas
      ssize_t w = write(snd, buf, c);
      if (w <= 0) { printf("BENCH-ERR %s errno=%d\n", n, errno); return; }
      d += w;
    }
    pthread_join(t, 0);
    s = now() - s;
    if (s < best) best = s;
  }
  say(n, best, 8);
}
static int tcp_pair(int v[2]) {
  int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t n = sizeof a;
  if (bind(l, (void *)&a, n) || listen(l, 4) || getsockname(l, (void *)&a, &n)) return -1;
  v[0] = socket(AF_INET, SOCK_STREAM, 0);
  if (connect(v[0], (void *)&a, n)) return -1;
  v[1] = accept(l, 0, 0);
  setsockopt(v[0], IPPROTO_TCP, TCP_NODELAY, &one, 4);
  setsockopt(v[1], IPPROTO_TCP, TCP_NODELAY, &one, 4);
  close(l);
  return v[1] < 0;
}
static void sockets(void) {
  int pp[2];
  CK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sp));
  RUN("unix escribir+leer 64 B", 3000, if (write(sp[0], buf, 64) != read(sp[1], buf, 64)) {});
  RUN("unix escribir+leer 4K", 3000, if (write(sp[0], buf, PG) != read(sp[1], buf, PG)) {});
  {
    // Un mensaje de Wayland con descriptor.
    char cb[CMSG_SPACE(4)], c;
    RUN("unix pasar un fd", 1000, struct iovec io = {&c, 1}; memset(cb, 0, sizeof cb);
        struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
        struct cmsghdr *h = CMSG_FIRSTHDR(&m); h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(4); memcpy(CMSG_DATA(h), &sp[0], 4);
        sendmsg(sp[0], &m, 0); m.msg_controllen = sizeof cb; recvmsg(sp[1], &m, 0);
        h = CMSG_FIRSTHDR(&m); if (h) { int q; memcpy(&q, CMSG_DATA(h), 4); close(q); });
  }
  snd = sp[0]; rcv = sp[1];
  thru("unix 64K (por MB)", 65536);
  thru("unix 1K (por MB)", 1024);
  pingpong("unix ida y vuelta");
  close(sp[0]); close(sp[1]);
  RUN("socketpair+close", 1000, socketpair(AF_UNIX, SOCK_STREAM, 0, pp); close(pp[0]); close(pp[1]));
  CK(!pipe(pp));
  snd = pp[1]; rcv = pp[0];
  thru("pipe 64K (por MB)", 65536);
  close(pp[0]); close(pp[1]);
  CK(!tcp_pair(sp));
  snd = sp[0]; rcv = sp[1];
  thru("tcp local 64K (por MB)", 65536);
  thru("tcp local 1K (por MB)", 1024);
  pingpong("tcp local ida y vuelta");
  close(sp[0]); close(sp[1]);
  RUN("tcp local abrir+cerrar", 50, if (!tcp_pair(pp)) { close(pp[0]); close(pp[1]); });
}

static volatile int got;
static void on(int s) { (void)s; got++; }
static void *nil(void *a) { return a; }
static void others(void) {
  struct timespec t;
  struct sigaction sa = {.sa_handler = on};
  sigset_t m;
  sigaction(SIGUSR1, &sa, 0);
  RUN("clock_gettime", 20000, clock_gettime(CLOCK_MONOTONIC, &t));
  RUN("clock_gettime COARSE", 20000, clock_gettime(CLOCK_MONOTONIC_COARSE, &t));
  RUN("gettid", 20000, syscall(SYS_gettid));
  RUN("senal propia con gestor", 2000, raise(SIGUSR1));
  sigemptyset(&m);
  RUN("sigprocmask", 5000, sigprocmask(SIG_BLOCK, &m, 0));
  RUN("crear+unir hilo", 200, pthread_t h; pthread_create(&h, 0, nil, 0); pthread_join(h, 0));
  RUN("getrandom 32", 2000, if (getrandom(buf, 32, 0)) {});
  RUN("getrandom 64K", 20, if (getrandom(buf, 65536, 0)) {});
  int z = open("/dev/zero", O_RDONLY);
  RUN("leer 1M de /dev/zero", 10, if (read(z, buf, MB)) {});
  int e = epoll_create1(0), pp[2];
  CK(!pipe(pp));
  struct epoll_event v = {.events = EPOLLIN};
  RUN("epoll_ctl ADD+DEL", 2000, epoll_ctl(e, EPOLL_CTL_ADD, pp[0], &v); epoll_ctl(e, EPOLL_CTL_DEL, pp[0], 0));
  int tf = timerfd_create(CLOCK_MONOTONIC, 0);
  struct itimerspec it = {{0, 0}, {10, 0}};
  RUN("timerfd_settime", 3000, timerfd_settime(tf, 0, &it, 0));
  close(z); close(e); close(pp[0]); close(pp[1]); close(tf);
}
static void slurp(const char *f) {
  int d = open(f, O_RDONLY);
  while (read(d, buf, sizeof buf) > 0) {}
  close(d);
}
static void procs(void) {
  mkdir("/proc", 0755);
  mount("proc", "/proc", "proc", 0, 0);
  RUN("/proc/self/stat", 200, slurp("/proc/self/stat"));
  RUN("/proc/self/status", 200, slurp("/proc/self/status"));
  RUN("/proc/self/maps", 200, slurp("/proc/self/maps"));
  RUN("/proc/meminfo", 200, slurp("/proc/meminfo"));
  RUN("/proc/stat", 200, slurp("/proc/stat"));
  RUN("readlink /proc/self/exe", 500, if (readlink("/proc/self/exe", buf, 100)) {});
  RUN("listar /proc/self/fd", 100, DIR *q = opendir("/proc/self/fd"); while (q && readdir(q)) {} if (q) closedir(q));
  RUN("listar /proc", 50, DIR *q = opendir("/proc"); while (q && readdir(q)) {} if (q) closedir(q));
}

#ifndef BENCH_DEF
#define BENCH_DEF "lfmsxp"
#endif
int main(int c, char **a) {
  if (c > 1 && !strcmp(a[1], "NADA")) _exit(0);
  const char *m = c > 1 ? a[1] : BENCH_DEF;
  setvbuf(stdout, 0, _IONBF, 0);
  signal(SIGPIPE, SIG_IGN);
  if (getpid() == 1) {
    if (open("/dev/null", O_RDWR) < 0) { // Linux sin devtmpfs
      mkdir("/dev", 0755);
      mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
      int k = open("/dev/console", O_RDWR);
      dup2(k, 0); dup2(k, 1); dup2(k, 2);
    }
    mount("tmpfs", "/tmp", "tmpfs", 0, 0);
    struct ifreq ifr = {.ifr_name = "lo", .ifr_flags = IFF_UP | IFF_RUNNING};
    int ls = socket(AF_INET, SOCK_DGRAM, 0);
    ioctl(ls, SIOCSIFFLAGS, &ifr); // Linux arranca con lo apagado
    close(ls);
    sleep(5);
  }
  if (strchr(m, 'x')) others();
  if (strchr(m, 'l')) launch();
  if (strchr(m, 'f')) files("/tmp");
  if (strchr(m, 'm')) maps("/tmp");
  if (strchr(m, 's')) sockets();
  if (strchr(m, 'p')) procs();
  if (strchr(m, 'P')) { // perfil del kernel
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    int d = open("/proc/aurora-prof", O_RDONLY), n;
    while ((n = read(d, buf, sizeof buf)) > 0) if (write(1, buf, n) < 0) {}
  }
  if (write(1, "BENCH-FIN\n", 10) < 0) {}
  if (getpid() == 1)
    for (;;) pause();
  return 0;
}
