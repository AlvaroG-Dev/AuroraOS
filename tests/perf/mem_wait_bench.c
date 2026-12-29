// tests/perf/mem_wait_bench.c
//
// Mide las syscalls de memoria y de espera (ns por operacion) y comprueba que
// una espera ociosa no gasta CPU. Vale como /usr/bin/init de un initrd minimo
// (tests/perf/run.sh) o como programa normal, tambien en Linux.
//   gcc -O2 -static -pthread -o mem_wait_bench mem_wait_bench.c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define MB (1UL << 20)
#define GB (1UL << 30)

static uint64_t now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000ull + t.tv_nsec;
}
static uint64_t cpu_ns(clockid_t c) {
  struct timespec t;
  clock_gettime(c, &t);
  return t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void say(const char *n, uint64_t ns, uint64_t ops) {
  char b[128];
  int l = snprintf(b, sizeof b, "BENCH %-26s %10llu ns\n", n,
                   (unsigned long long)(ops ? ns / ops : ns));
  if (write(1, b, l) < 0) {}
}
// Mejor de 3 vueltas: el resto es ruido del anfitrion.
#define RUN(name, ops, ...)                                                    \
  do {                                                                         \
    uint64_t best = ~0ull;                                                     \
    for (int _r = 0; _r < 3; _r++) {                                           \
      uint64_t _t = now();                                                     \
      __VA_ARGS__;                                                                  \
      _t = now() - _t;                                                         \
      if (_t < best)                                                           \
        best = _t;                                                             \
    }                                                                          \
    say(name, best, ops);                                                      \
  } while (0)

static void *anon(size_t n, int prot) {
  void *p = mmap(0, n, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) {
    printf("BENCH-ERR mmap %zu errno=%d\n", n, errno);
    exit(1);
  }
  return p;
}
static void touch(char *p, size_t n) {
  for (size_t i = 0; i < n; i += PG)
    p[i] = 1;
}
static long fut(void *a, int op, int v, void *t, void *a2, int v3) {
  return syscall(SYS_futex, a, op | FUTEX_PRIVATE_FLAG, v, t, a2, v3);
}

static void memory(void) {
  RUN("getppid", 20000, for (int i = 0; i < 20000; i++) syscall(SYS_getppid));
  RUN("mmap+munmap 4K", 3000, for (int i = 0; i < 3000; i++) munmap(anon(PG, 3), PG));
  RUN("mmap+tocar+munmap 4K", 3000, for (int i = 0; i < 3000; i++) {
    char *p = anon(PG, 3);
    p[0] = 1;
    munmap(p, PG);
  });
  {
    uint64_t f = ~0ull, u = ~0ull;
    for (int r = 0; r < 3; r++) {
      char *p = anon(32 * MB, 3);
      uint64_t t = now();
      touch(p, 32 * MB);
      uint64_t t2 = now();
      munmap(p, 32 * MB);
      uint64_t t3 = now();
      if (t2 - t < f) f = t2 - t;
      if (t3 - t2 < u) u = t3 - t2;
    }
    say("fallo anonimo (por pag)", f, 8192);
    say("munmap 32M (por pag)", u, 8192);
  }
  RUN("reserva 8G + munmap", 1, munmap(anon(8 * GB, PROT_NONE), 8 * GB));
  {
    char *p = anon(8 * GB, PROT_NONE);
    RUN("mprotect 1G vacio x2", 1, mprotect(p + GB, GB, 3); mprotect(p + GB, GB, 0));
    munmap(p, 8 * GB);
  }
  {
    char *p = anon(4 * MB, 3);
    touch(p, 4 * MB);
    RUN("mprotect 1 pag x2", 2000, for (int i = 0; i < 2000; i++) {
      mprotect(p + 5 * PG, PG, 1);
      mprotect(p + 5 * PG, PG, 3);
    });
    RUN("mprotect 1024 pag x2", 20, for (int i = 0; i < 20; i++) {
      mprotect(p, 4 * MB, 1);
      mprotect(p, 4 * MB, 3);
    });
    RUN("DONTNEED 256 + refallo", 10, for (int i = 0; i < 10; i++) {
      madvise(p, MB, MADV_DONTNEED);
      touch(p, MB);
    });
    munmap(p, 4 * MB);
  }
  {
    char *p = anon(4 * MB, 3);
    touch(p, 4 * MB);
    RUN("mremap mover 4M", 10, for (int i = 0; i < 5; i++) {
      char *wall = mmap(p + 4 * MB, PG, 0, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
      char *q = mremap(p, 4 * MB, 5 * MB, MREMAP_MAYMOVE);
      munmap(wall, PG);
      if (q == MAP_FAILED) { printf("BENCH-ERR mremap\n"); break; }
      munmap(q + 4 * MB, MB);
      p = q;
    });
    munmap(p, 4 * MB);
  }
  RUN("brk +1M tocar -1M", 10, for (int i = 0; i < 10; i++) {
    char *p = sbrk(MB);
    touch(p, MB);
    if (sbrk(-(long)MB) == (void *)-1) {}
  });
  {
    // 4000 VMAs (como Wine, V8 o el compositor): permisos alternos.
    enum { N = 4000 };
    char *p = anon(2 * N * PG, 3);
    uint64_t t = now();
    for (int i = 0; i < N; i++)
      mprotect(p + 2 * i * PG, PG, 1);
    say("partir en 4000 VMAs", now() - t, N);
    RUN("mmap+munmap (4000 VMAs)", 1000, for (int i = 0; i < 1000; i++) munmap(anon(PG, 3), PG));
    unsigned x = 1;
    t = now();
    for (int i = 0; i < 3000; i++) {
      x = x * 1103515245 + 12345;
      p[((x >> 8) % N * 2 + 1) * PG] = 1;
    }
    say("fallo al azar (4000 VMAs)", now() - t, 3000);
    t = now();
    munmap(p, 2 * N * PG);
    say("munmap de 4000 VMAs", now() - t, N);
  }
  {
    char *p = anon(32 * MB, 3);
    touch(p, 32 * MB);
    uint64_t best = ~0ull, cow = ~0ull;
    for (int r = 0; r < 3; r++) {
      int pfd[2];
      if (pipe(pfd)) {}
      uint64_t t = now();
      pid_t k = fork();
      if (!k) {
        uint64_t c = now();
        touch(p, 8 * MB);
        c = now() - c;
        if (write(pfd[1], &c, 8) < 0) {}
        _exit(0);
      }
      uint64_t c = 0;
      if (read(pfd[0], &c, 8) < 0) {}
      waitpid(k, 0, 0);
      t = now() - t;
      close(pfd[0]);
      close(pfd[1]);
      if (t - c < best) best = t - c;
      if (c < cow) cow = c;
    }
    say("fork+exit+wait con 32M", best, 1);
    say("fallo COW (por pag)", cow, 2048);
    munmap(p, 32 * MB);
  }
  {
    // Memoria fragmentada: huecos sueltos al principio de la RAM.
    char *p = anon(128 * MB, 3), *q = anon(128 * MB, 3);
    touch(p, 128 * MB);
    for (size_t i = 0; i < 4 * MB; i += 2 * PG)
      madvise(p + i, PG, MADV_DONTNEED);
    uint64_t t = now();
    touch(q, 8 * MB);
    say("fallo con RAM fragmentada", now() - t, 2048);
    RUN("DONTNEED+tocar 1 pag", 1000, for (int i = 0; i < 1000; i++) {
      madvise(p + 64 * PG, PG, MADV_DONTNEED);
      p[64 * PG] = 1;
    });
    munmap(p, 128 * MB);
    munmap(q, 128 * MB);
  }
}

// ------------------------------------------------------------- esperas
static int fa, fb;
static volatile int stop;
#define ROUNDS 2000
static void *fut_pong(void *a) {
  (void)a;
  for (int i = 0; i < ROUNDS; i++) {
    while (__atomic_load_n(&fa, __ATOMIC_ACQUIRE) == 0)
      fut(&fa, FUTEX_WAIT, 0, 0, 0, 0);
    __atomic_store_n(&fa, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&fb, 1, __ATOMIC_RELEASE);
    fut(&fb, FUTEX_WAKE, 1, 0, 0, 0);
  }
  return 0;
}
static void futex_pingpong(const char *n) {
  pthread_t t;
  fa = fb = 0;
  pthread_create(&t, 0, fut_pong, 0);
  uint64_t s = now();
  for (int i = 0; i < ROUNDS; i++) {
    __atomic_store_n(&fa, 1, __ATOMIC_RELEASE);
    fut(&fa, FUTEX_WAKE, 1, 0, 0, 0);
    while (__atomic_load_n(&fb, __ATOMIC_ACQUIRE) == 0)
      fut(&fb, FUTEX_WAIT, 0, 0, 0, 0);
    __atomic_store_n(&fb, 0, __ATOMIC_RELEASE);
  }
  say(n, now() - s, ROUNDS);
  pthread_join(t, 0);
}
static int pa[2], pb[2];
static struct pollfd pfds[128];
static int fill[64][2];
static void *pipe_pong(void *a) {
  char c;
  (void)a;
  for (int i = 0; i < ROUNDS; i++) {
    if (read(pa[0], &c, 1) != 1 || write(pb[1], &c, 1) != 1)
      break;
  }
  return 0;
}
static void poll_pingpong(const char *n, int extra, int ep) {
  pthread_t t;
  char c = 0;
  int e = -1;
  if (pipe(pa) || pipe(pb)) return;
  for (int i = 0; i < extra; i++) {
    pfds[i].fd = fill[i][0];
    pfds[i].events = POLLIN;
  }
  pfds[extra].fd = pb[0];
  pfds[extra].events = POLLIN;
  if (ep) {
    e = epoll_create1(0);
    for (int i = 0; i <= extra; i++) {
      struct epoll_event v = {.events = EPOLLIN, .data.fd = pfds[i].fd};
      epoll_ctl(e, EPOLL_CTL_ADD, pfds[i].fd, &v);
    }
  }
  pthread_create(&t, 0, pipe_pong, 0);
  uint64_t s = now();
  for (int i = 0; i < ROUNDS; i++) {
    if (write(pa[1], &c, 1) < 0) {}
    if (ep) {
      struct epoll_event v[4];
      epoll_wait(e, v, 4, -1);
    } else {
      poll(pfds, extra + 1, -1);
    }
    if (read(pb[0], &c, 1) < 0) {}
  }
  say(n, now() - s, ROUNDS);
  pthread_join(t, 0);
  close(pa[0]); close(pa[1]); close(pb[0]); close(pb[1]);
  if (e >= 0) close(e);
}
static int park;
static void *parked(void *a) {
  while (!__atomic_load_n(&park, __ATOMIC_ACQUIRE))
    fut(&park, FUTEX_WAIT, 0, 0, 0, 0);
  return a;
}
static void *fault_thr(void *a) {
  for (int r = 0; r < 4; r++) {
    char *p = anon(4 * MB, 3);
    touch(p, 4 * MB);
    munmap(p, 4 * MB);
  }
  return a;
}
static void *spin_thr(void *a) {
  while (!stop) {}
  return a;
}
static void idle_fd(const char *n, int fd, short ev) {
  // 200 ms de poll() ocioso: la CPU del hilo tiene que ser casi cero.
  struct pollfd p = {fd, ev, 0};
  uint64_t c = cpu_ns(CLOCK_THREAD_CPUTIME_ID), t = now();
  int r = poll(&p, 1, 200);
  char b[128];
  c = cpu_ns(CLOCK_THREAD_CPUTIME_ID) - c;
  int l = snprintf(b, sizeof b, "IDLE  %-26s r=%d rev=%x cpu=%llu us de %llu%s\n", n, r,
                   p.revents, (unsigned long long)c / 1000,
                   (unsigned long long)(now() - t) / 1000, c > 40000000 ? "  GIRA" : "");
  if (write(1, b, l) < 0) {}
}

static void waits(void) {
  int w = 0;
  RUN("futex wake sin nadie", 10000, for (int i = 0; i < 10000; i++) fut(&w, FUTEX_WAKE, 1, 0, 0, 0));
  RUN("futex wait EAGAIN", 10000, for (int i = 0; i < 10000; i++) fut(&w, FUTEX_WAIT, 1, 0, 0, 0));
  RUN("sched_yield", 5000, for (int i = 0; i < 5000; i++) sched_yield());
  for (int i = 0; i < 64; i++)
    if (pipe(fill[i])) {}
  for (int i = 0; i < 64; i++) {
    pfds[i].fd = fill[i][0];
    pfds[i].events = POLLIN;
  }
  RUN("poll 1 fd plazo 0", 5000, for (int i = 0; i < 5000; i++) poll(pfds, 1, 0));
  RUN("poll 64 fds plazo 0", 1000, for (int i = 0; i < 1000; i++) poll(pfds, 64, 0));
  {
    fd_set s;
    RUN("select 64 fds plazo 0", 1000, for (int i = 0; i < 1000; i++) {
      struct timeval z = {0, 0};
      FD_ZERO(&s);
      for (int k = 0; k < 64; k++) FD_SET(fill[k][0], &s);
      select(fill[63][0] + 1, &s, 0, 0, &z);
    });
  }
  int e = epoll_create1(0), ev = eventfd(1, EFD_NONBLOCK);
  struct epoll_event v = {.events = EPOLLIN};
  for (int i = 0; i < 64; i++)
    epoll_ctl(e, EPOLL_CTL_ADD, fill[i][0], &v);
  struct epoll_event out[8];
  RUN("epoll_wait 64 ociosos", 3000, for (int i = 0; i < 3000; i++) epoll_wait(e, out, 8, 0));
  epoll_ctl(e, EPOLL_CTL_ADD, ev, &v);
  RUN("epoll_wait 64+1 listo", 3000, for (int i = 0; i < 3000; i++) epoll_wait(e, out, 8, 0));
  {
    static char b[65536];
    int q[2];
    if (pipe(q)) {}
    RUN("pipe escribir+leer 1 B", 5000, for (int i = 0; i < 5000; i++)
      if (write(q[1], b, 1) != read(q[0], b, 1)) {});
    RUN("pipe escribir+leer 4 KB", 5000, for (int i = 0; i < 5000; i++)
      if (write(q[1], b, 4096) != read(q[0], b, 4096)) {});
    int z = open("/dev/null", O_WRONLY);
    RUN("write 1 B a /dev/null", 5000, for (int i = 0; i < 5000; i++)
      if (write(z, b, 1)) {});
    RUN("eventfd escribir+leer", 5000, for (int i = 0; i < 5000; i++) {
      uint64_t u = 1;
      if (write(ev, &u, 8) != read(ev, &u, 8)) {}
    });
  }
  futex_pingpong("futex ida y vuelta");
  poll_pingpong("poll ida y vuelta", 0, 0);
  poll_pingpong("poll 64 ida y vuelta", 64, 0);
  poll_pingpong("epoll 64 ida y vuelta", 64, 1);
  {
    struct timespec z = {0, 50000};
    uint64_t t = now();
    for (int i = 0; i < 200; i++) nanosleep(&z, 0);
    say("nanosleep 50us real", now() - t, 200);
  }
  // Con muchos hilos dormidos (VS Code + Firefox rondan los 600).
  enum { P = 500 };
  static pthread_t th[P];
  pthread_attr_t at;
  pthread_attr_init(&at);
  pthread_attr_setstacksize(&at, 65536);
  uint64_t t = now();
  int np = 0;
  for (; np < P; np++)
    if (pthread_create(&th[np], &at, parked, 0)) break;
  say("crear hilo", now() - t, np ? np : 1);
  usleep(300000);
  futex_pingpong("futex i/v (500 dormidos)");
  poll_pingpong("poll i/v (500 dormidos)", 0, 0);
  RUN("yield (500 dormidos)", 3000, for (int i = 0; i < 3000; i++) sched_yield());
  RUN("munmap 1p (501 hilos)", 300, for (int i = 0; i < 300; i++) {
    char *p = anon(PG, 3);
    p[0] = 1;
    munmap(p, PG);
  });
  t = now();
  park = 1;
  fut(&park, FUTEX_WAKE, 100000, 0, 0, 0);
  for (int i = 0; i < np; i++) pthread_join(th[i], 0);
  say("despertar y unir 500", now() - t, 1);

  pthread_t f[4];
  t = now();
  for (int i = 0; i < 4; i++) pthread_create(&f[i], 0, fault_thr, 0);
  for (int i = 0; i < 4; i++) pthread_join(f[i], 0);
  say("4 hilos fallando (por pag)", now() - t, 4 * 4 * 1024);

  // Otro hilo del proceso calculando sin parar: cada munmap avisa a su CPU.
  stop = 0;
  pthread_create(&f[0], 0, spin_thr, 0);
  RUN("mmap+tocar+munmap 2 hilos", 500, for (int i = 0; i < 500; i++) {
    char *p = anon(PG, 3);
    p[0] = 1;
    munmap(p, PG);
  });
  stop = 1;
  pthread_join(f[0], 0);
}

static void idles(void) {
  int p[2], s[2], q[2];
  if (pipe(p) || pipe(q) || socketpair(AF_UNIX, SOCK_STREAM, 0, s)) return;
  idle_fd("pipe lectura", p[0], POLLIN);
  idle_fd("socketpair", s[0], POLLIN);
  idle_fd("eventfd", eventfd(0, 0), POLLIN);
  int e = epoll_create1(0);
  struct epoll_event v = {.events = EPOLLIN};
  epoll_ctl(e, EPOLL_CTL_ADD, p[0], &v);
  idle_fd("epoll", e, POLLIN);
  idle_fd("inotify", inotify_init1(0), POLLIN);
  int tf = timerfd_create(CLOCK_MONOTONIC, 0);
  idle_fd("timerfd parado", tf, POLLIN);
  struct itimerspec it = {{0, 0}, {10, 0}};
  timerfd_settime(tf, 0, &it, 0);
  idle_fd("timerfd armado", tf, POLLIN);
  sigset_t m;
  sigemptyset(&m);
  sigaddset(&m, SIGUSR1);
  sigprocmask(SIG_BLOCK, &m, 0);
  idle_fd("signalfd", signalfd(-1, &m, 0), POLLIN);
  idle_fd("udp", socket(AF_INET, SOCK_DGRAM, 0), POLLIN);
  idle_fd("tcp sin conectar", socket(AF_INET, SOCK_STREAM, 0), POLLIN);
  idle_fd("netlink uevent", socket(AF_NETLINK, SOCK_RAW, 15), POLLIN);
  idle_fd("pidfd", syscall(SYS_pidfd_open, getpid(), 0), POLLIN);
  // Cola de lectura vacia, pero el otro extremo la vacia/llena sin parar.
  idle_fd("solo errores", p[0], 0);
  raise(SIGUSR1); // pendiente y bloqueada
  idle_fd("pipe con senal bloqueada", q[0], POLLIN);
  signal(SIGCHLD, SIG_DFL);
  kill(getpid(), SIGCHLD);
  idle_fd("pipe con SIGCHLD", q[0], POLLIN);
}

static void prof(void) {
  int f = open("/proc/aurora-prof", O_RDONLY);
  static char b[40000];
  int n;
  if (f < 0) return;
  while ((n = read(f, b, sizeof b)) > 0)
    if (write(1, b, n) < 0) {}
  close(f);
}

#ifndef BENCH_DEF
#define BENCH_DEF "mwi"
#endif
int main(int c, char **a) {
  const char *m = c > 1 ? a[1] : BENCH_DEF;
  setvbuf(stdout, 0, _IONBF, 0);
  // Las pruebas internas del kernel siguen unos segundos en segundo plano.
  if (getpid() == 1) sleep(5);
  if (strchr(m, 'm')) memory();
  if (strchr(m, 'w')) waits();
  if (strchr(m, 'i')) idles();
  if (strchr(m, 'p')) prof();
  if (write(1, "BENCH-FIN\n", 10) < 0) {}
  if (getpid() == 1)
    for (;;) pause();
  return 0;
}
