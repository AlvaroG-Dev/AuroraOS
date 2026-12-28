// tests/compat/time_wait_test.c
//
// Esperas y relojes como en Linux: usleep de menos de 1 ms, plazos de
// poll/select/epoll, mascaras de senales, timerfd, temporizadores POSIX, futex
// entre procesos, mutex robustos y futex_waitv. Todo tiene que pasar igual en
// Linux y en Aurora; tarda unos segundos.
//
//   gcc -O2 -static -pthread -o time_wait_test time_wait_test.c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_fail, g_checks;
#define CHECK(c, ...)                                                          \
  do {                                                                         \
    g_checks++;                                                                \
    if (!(c)) {                                                                \
      g_fail++;                                                                \
      printf("  FALLO %s:%d: ", __func__, __LINE__);                           \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
      fflush(stdout);                                                          \
    }                                                                          \
  } while (0)

static int64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000LL + t.tv_nsec;
}
static int64_t raw_ns(int clk) {
  struct timespec t = {0};
  syscall(SYS_clock_gettime, clk, &t);
  return t.tv_sec * 1000000000LL + t.tv_nsec;
}
static struct timespec ts_of(int64_t ns) {
  return (struct timespec){ns / 1000000000LL, ns % 1000000000LL};
}
static int cmp64(const void *a, const void *b) {
  int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
  return x < y ? -1 : x > y;
}

// ---- relojes ----
static void t_clocks(void) {
  int back = 0, step = 0, cross = 0;
  int64_t a = now_ns(), t0 = a;
  int n = 0;
  while (a - t0 < 20000000) {
    int64_t b = now_ns();
    back += b < a;
    step += b != a;
    a = b;
    if (++n % 64 == 0) { // vDSO y syscall, el mismo reloj
      int64_t s = raw_ns(CLOCK_MONOTONIC), c = now_ns();
      cross += s < b || c < s;
      a = c;
    }
  }
  CHECK(back == 0, "CLOCK_MONOTONIC retrocede %d veces", back);
  CHECK(cross == 0, "vDSO y syscall se cruzan %d veces", cross);
  CHECK(step > n / 4, "el reloj avanza a saltos: %d cambios en %d", step, n);
  struct timespec r;
  clock_getres(CLOCK_MONOTONIC, &r);
  CHECK(r.tv_sec == 0 && r.tv_nsec == 1, "getres %ld ns", r.tv_nsec);
  struct timeval tv;
  gettimeofday(&tv, NULL);
  int64_t real = raw_ns(CLOCK_REALTIME);
  int64_t d = real - (tv.tv_sec * 1000000000LL + tv.tv_usec * 1000LL);
  CHECK(d >= 0 && d < 100000000, "gettimeofday difiere %ld us", (long)(d / 1000));

  struct timespec c0, c1;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
  usleep(20000);
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
  int64_t idle = (c1.tv_sec - c0.tv_sec) * 1000000000LL + c1.tv_nsec - c0.tv_nsec;
  CHECK(idle < 10000000, "dormir 20 ms cuenta %ld us de CPU", (long)(idle / 1000));
  t0 = now_ns();
  while (now_ns() - t0 < 20000000)
    ;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
  int64_t busy = (c0.tv_sec - c1.tv_sec) * 1000000000LL + c0.tv_nsec - c1.tv_nsec;
  CHECK(busy > 2000000, "20 ms de calculo cuentan %ld us", (long)(busy / 1000));
  clockid_t cid;
  CHECK(pthread_getcpuclockid(pthread_self(), &cid) == 0 &&
            clock_gettime(cid, &c1) == 0 && c1.tv_sec < 100,
        "pthread_getcpuclockid");
}

// ---- sleep ----
static volatile sig_atomic_t g_sig;
static void on_sig(int s) { g_sig = s; }
static void set_handler(int s) {
  struct sigaction sa = {.sa_handler = on_sig};
  sigaction(s, &sa, NULL);
}

static void t_sleep(void) {
  static const int us[] = {50, 100, 500, 1500};
  for (int k = 0; k < 4; k++) {
    int64_t v[50];
    int early = 0;
    for (int i = 0; i < 50; i++) {
      int64_t t0 = now_ns();
      usleep(us[k]);
      v[i] = now_ns() - t0;
      early += v[i] < us[k] * 1000LL;
    }
    qsort(v, 50, sizeof(v[0]), cmp64);
    printf("  usleep(%4d): min %ld us, mediana %ld us, max %ld us\n", us[k],
           (long)(v[0] / 1000), (long)(v[25] / 1000), (long)(v[49] / 1000));
    CHECK(early == 0, "usleep(%d) vuelve antes %d veces", us[k], early);
    CHECK(v[25] < us[k] * 1000LL + 900000, "usleep(%d): mediana %ld us", us[k],
          (long)(v[25] / 1000));
  }
  // Periodo exacto con plazo absoluto: el error no se acumula.
  int64_t next = now_ns(), t0 = next;
  for (int i = 0; i < 200; i++) {
    next += 250000;
    struct timespec t = ts_of(next);
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
  }
  int64_t d = now_ns() - t0;
  CHECK(d >= 50000000 && d < 60000000, "200 x 250 us: %ld us", (long)(d / 1000));

  // Interrumpido: EINTR y lo que faltaba.
  set_handler(SIGALRM);
  struct itimerval it = {.it_value = {0, 5000}};
  setitimer(ITIMER_REAL, &it, NULL);
  struct timespec req = ts_of(200000000), rem = {9, 9};
  t0 = now_ns();
  int r = nanosleep(&req, &rem);
  int e = errno;
  d = now_ns() - t0;
  int64_t left = rem.tv_sec * 1000000000LL + rem.tv_nsec;
  CHECK(r == -1 && e == EINTR && g_sig == SIGALRM, "nanosleep r=%d errno=%d", r, e);
  CHECK(d + left > 195000000 && d + left < 205000000,
        "dormido %ld us + resto %ld us", (long)(d / 1000), (long)(left / 1000));
}

// ---- poll / select ----
static void t_poll(void) {
  int p[2];
  if (pipe(p))
    return;
  struct pollfd pf[2] = {{p[0], POLLIN, 0}, {-1, POLLIN, 0}};
  int64_t t0 = now_ns();
  int r = poll(pf, 2, 3);
  int64_t d = now_ns() - t0;
  CHECK(r == 0 && d >= 3000000 && d < 30000000, "poll 3 ms: r=%d %ld us", r,
        (long)(d / 1000));
  struct timespec ts = {0, 200000};
  int64_t v[20];
  for (int i = 0; i < 20; i++) {
    t0 = now_ns();
    r = ppoll(pf, 1, &ts, NULL);
    v[i] = now_ns() - t0;
    CHECK(r == 0 && v[i] >= 200000, "ppoll 200 us: r=%d %ld ns", r, (long)v[i]);
  }
  qsort(v, 20, sizeof(v[0]), cmp64);
  CHECK(v[10] < 1100000, "ppoll 200 us: mediana %ld us", (long)(v[10] / 1000));
  CHECK(write(p[1], "x", 1) == 1 && poll(pf, 2, -1) == 1 && pf[0].revents == POLLIN,
        "poll listo revents=%x", pf[0].revents);
  struct pollfd bad = {1000, POLLIN, 0};
  CHECK(poll(&bad, 1, 0) == 1 && bad.revents == POLLNVAL, "poll fd cerrado %x",
        bad.revents);
  fd_set fs;
  FD_ZERO(&fs);
  int shut = dup(p[0]);
  close(shut);
  FD_SET(shut, &fs);
  CHECK(select(shut + 1, &fs, NULL, NULL, &(struct timeval){0, 0}) == -1 &&
            errno == EBADF, "select fd cerrado");
  FD_ZERO(&fs);
  FD_SET(p[0], &fs);
  struct timeval tv = {5, 0};
  r = select(p[0] + 1, &fs, NULL, NULL, &tv);
  CHECK(r == 1 && tv.tv_sec == 4, "select r=%d resto %ld.%06ld", r, tv.tv_sec,
        tv.tv_usec);
  char c;
  CHECK(read(p[0], &c, 1) == 1, "read");
  FD_ZERO(&fs);
  FD_SET(p[0], &fs);
  tv = (struct timeval){0, 700};
  t0 = now_ns();
  r = select(p[0] + 1, &fs, NULL, NULL, &tv);
  d = now_ns() - t0;
  CHECK(r == 0 && d >= 700000 && tv.tv_usec == 0, "select 700 us: r=%d %ld us", r,
        (long)(d / 1000));
  close(p[0]);
  close(p[1]);
}

// La senal esta bloqueada fuera y solo la deja pasar la mascara temporal.
enum { M_PPOLL, M_PSELECT, M_EPOLL, M_N };
static int masked_wait(int kind, const sigset_t *set, int fd, int64_t ns) {
  struct timespec ts = ts_of(ns);
  if (kind == M_PPOLL) {
    struct pollfd p = {fd, POLLIN, 0};
    return ppoll(&p, 1, &ts, set);
  }
  if (kind == M_PSELECT) {
    fd_set f;
    FD_ZERO(&f);
    FD_SET(fd, &f);
    return pselect(fd + 1, &f, NULL, NULL, &ts, set);
  }
  int ep = epoll_create1(0);
  struct epoll_event ev = {.events = EPOLLIN};
  epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
  int r = epoll_pwait(ep, &ev, 1, (int)(ns / 1000000), set), e = errno;
  close(ep);
  errno = e;
  return r;
}

static void t_sigmask(void) {
  static const char *nm[] = {"ppoll", "pselect", "epoll_pwait"};
  sigset_t block, old, none, now;
  set_handler(SIGUSR1);
  sigemptyset(&none);
  sigemptyset(&block);
  sigaddset(&block, SIGUSR1);
  sigprocmask(SIG_BLOCK, &block, &old);
  int fd = eventfd(0, EFD_NONBLOCK);
  for (int k = 0; k < M_N; k++) {
    g_sig = 0;
    raise(SIGUSR1);
    CHECK(g_sig == 0, "la senal bloqueada se entrego");
    int64_t t0 = now_ns();
    int r = masked_wait(k, &none, fd, 500000000), e = errno;
    CHECK(r == -1 && e == EINTR && g_sig == SIGUSR1, "%s: r=%d errno=%d sig=%d",
          nm[k], r, e, (int)g_sig);
    CHECK(now_ns() - t0 < 200000000, "%s no desperto con la senal", nm[k]);
    sigprocmask(SIG_SETMASK, NULL, &now);
    CHECK(sigismember(&now, SIGUSR1) == 1, "%s no restaura la mascara", nm[k]);
    // Al reves: la mascara temporal la bloquea; no interrumpe, y luego sigue.
    sigprocmask(SIG_UNBLOCK, &block, NULL);
    g_sig = 0;
    pid_t pid = fork();
    if (pid == 0) {
      usleep(10000);
      kill(getppid(), SIGUSR1);
      _exit(0);
    }
    r = masked_wait(k, &block, fd, 40000000);
    CHECK(r == 0 && g_sig == SIGUSR1, "%s con la senal bloqueada: r=%d sig=%d",
          nm[k], r, (int)g_sig);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
      ;
    sigprocmask(SIG_BLOCK, &block, NULL);
  }
  close(fd);
  sigprocmask(SIG_SETMASK, &old, NULL);
}

// ---- epoll ----
static void *wr_later(void *a) {
  usleep(5000);
  uint64_t one = 1;
  if (write(*(int *)a, &one, 8) != 8)
    puts("  write eventfd");
  return NULL;
}

static void t_epoll(void) {
  int ep = epoll_create1(0), p[2];
  struct epoll_event ev = {.events = EPOLLIN, .data.u64 = 7}, out[4];
  if (pipe(p))
    return;
  epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
  CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) == -1 && errno == EEXIST, "EEXIST");
  // Cerrar un fd lo quita de epoll y cierra el fichero de verdad.
  close(p[0]);
  signal(SIGPIPE, SIG_IGN);
  CHECK(write(p[1], "x", 1) == -1 && errno == EPIPE, "el pipe sigue abierto");
  CHECK(epoll_wait(ep, out, 4, 0) == 0, "epoll avisa de un fd cerrado");
  close(p[1]);
  int e1 = eventfd(0, 0);
  CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, e1, &ev) == 0, "ADD tras reutilizar el fd: %d",
        errno);
  CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, 999, NULL) == -1 && errno == EBADF, "DEL EBADF");

  // Anidado: poll sobre un epoll que contiene otro.
  int top = epoll_create1(0);
  ev.data.u64 = 8;
  CHECK(epoll_ctl(top, EPOLL_CTL_ADD, ep, &ev) == 0, "epoll en epoll");
  CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, top, &ev) == -1 && errno == ELOOP, "ciclo: %d",
        errno);
  pthread_t th;
  pthread_create(&th, NULL, wr_later, &e1);
  struct pollfd pf = {top, POLLIN, 0};
  int64_t t0 = now_ns();
  int r = poll(&pf, 1, 2000);
  int64_t d = now_ns() - t0;
  CHECK(r == 1 && d >= 4000000 && d < 60000000, "poll sobre epoll anidado: r=%d %ld us",
        r, (long)(d / 1000));
  pthread_join(th, NULL);

  // Reparto: con un hueco, dos fds listos salen por turnos.
  int e2 = eventfd(1, 0), seen = 0;
  ev.data.u64 = 9;
  epoll_ctl(ep, EPOLL_CTL_ADD, e2, &ev);
  for (int i = 0; i < 4; i++)
    if (epoll_wait(ep, out, 1, 0) == 1)
      seen |= out[0].data.u64 == 9 ? 2 : 1;
  CHECK(seen == 3, "un fd listo tapa al otro (%d)", seen);
  close(top);
  close(ep);
  close(e1);
  close(e2);
  ep = epoll_create1(0);
  t0 = now_ns();
  struct timespec ts = {0, 300000};
  r = (int)syscall(441, ep, out, 1, &ts, NULL, 8); // epoll_pwait2
  d = now_ns() - t0;
  if (!(r == -1 && errno == ENOSYS))
    CHECK(r == 0 && d >= 300000, "epoll_pwait2: r=%d %ld ns", r, (long)d);
  close(ep);
}

// ---- timerfd / temporizadores ----
static void t_timers(void) {
  int fd = timerfd_create(CLOCK_MONOTONIC, 0);
  struct itimerspec its = {.it_value = {0, 300000}}, cur;
  uint64_t n = 0;
  int64_t t0 = now_ns();
  timerfd_settime(fd, 0, &its, NULL);
  CHECK(read(fd, &n, 8) == 8 && n == 1, "timerfd n=%lu", (unsigned long)n);
  CHECK(now_ns() - t0 >= 300000, "timerfd se adelanta");
  its = (struct itimerspec){{0, 500000}, {0, 500000}};
  t0 = now_ns();
  timerfd_settime(fd, 0, &its, NULL);
  uint64_t tot = 0;
  while (tot < 40 && read(fd, &n, 8) == 8)
    tot += n;
  int64_t d = now_ns() - t0;
  CHECK(d >= (int64_t)tot * 500000 && d < (int64_t)(tot + 20) * 500000,
        "timerfd periodico: %lu en %ld us", (unsigned long)tot, (long)(d / 1000));
  // Un periodo de 1 ns no puede ahogar la maquina; cuenta los que pasan.
  its = (struct itimerspec){{0, 1}, {0, 1}};
  timerfd_settime(fd, 0, &its, NULL);
  usleep(2000);
  CHECK(read(fd, &n, 8) == 8 && n >= 1000000, "periodo de 1 ns: %lu",
        (unsigned long)n);
  timerfd_gettime(fd, &cur);
  CHECK(cur.it_interval.tv_nsec == 1, "gettime intervalo %ld",
        cur.it_interval.tv_nsec);
  // Absoluto de hora de pared.
  int fr = timerfd_create(CLOCK_REALTIME, 0);
  struct timespec rt;
  clock_gettime(CLOCK_REALTIME, &rt);
  int64_t at = rt.tv_sec * 1000000000LL + rt.tv_nsec + 2000000;
  its = (struct itimerspec){{0, 0}, ts_of(at)};
  timerfd_settime(fr, TFD_TIMER_ABSTIME, &its, NULL);
  CHECK(read(fr, &n, 8) == 8 && n == 1, "timerfd realtime");
  clock_gettime(CLOCK_REALTIME, &rt);
  d = rt.tv_sec * 1000000000LL + rt.tv_nsec - at;
  CHECK(d >= 0 && d < 50000000, "timerfd realtime: %ld us", (long)(d / 1000));
  close(fr);
  close(fd);

  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGRTMIN);
  pthread_sigmask(SIG_BLOCK, &s, NULL);
  timer_t tm;
  struct sigevent se = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGRTMIN};
  CHECK(timer_create(CLOCK_MONOTONIC, &se, &tm) == 0, "timer_create");
  its = (struct itimerspec){{0, 0}, {0, 400000}};
  t0 = now_ns();
  timer_settime(tm, 0, &its, NULL);
  siginfo_t si;
  struct timespec to = {1, 0};
  int r = sigtimedwait(&s, &si, &to);
  d = now_ns() - t0;
  CHECK(r == SIGRTMIN && d >= 400000 && d < 50000000, "timer POSIX: r=%d %ld us", r,
        (long)(d / 1000));
  timer_delete(tm);
  to = (struct timespec){0, 300000};
  t0 = now_ns();
  r = sigtimedwait(&s, &si, &to);
  d = now_ns() - t0;
  CHECK(r == -1 && errno == EAGAIN && d >= 300000, "sigtimedwait: r=%d %ld us", r,
        (long)(d / 1000));
  pthread_sigmask(SIG_UNBLOCK, &s, NULL);
}

// ---- futex entre procesos, robustos, waitv ----
struct shared {
  pthread_mutex_t m;
  pthread_cond_t c;
  pthread_mutex_t rob;
  sem_t sem;
  int turn, n;
  uint32_t word;
};

static void t_shared(void) {
  struct shared *sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  pthread_mutexattr_t ma;
  pthread_condattr_t ca;
  pthread_mutexattr_init(&ma);
  pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
  pthread_condattr_init(&ca);
  pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED);
  pthread_mutex_init(&sh->m, &ma);
  pthread_cond_init(&sh->c, &ca);
  pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST);
  pthread_mutex_init(&sh->rob, &ma);
  sem_init(&sh->sem, 1, 0);

  int64_t t0 = now_ns();
  pid_t pid = fork();
  int me = pid == 0;
  for (int i = 0; i < 500; i++) {
    pthread_mutex_lock(&sh->m);
    while (sh->turn != me)
      pthread_cond_wait(&sh->c, &sh->m);
    sh->turn = !me;
    sh->n++;
    pthread_cond_signal(&sh->c);
    pthread_mutex_unlock(&sh->m);
  }
  if (me) {
    sem_post(&sh->sem);
    // Muere con el mutex cogido y el padre ya esperandolo.
    pthread_mutex_lock(&sh->rob);
    sem_post(&sh->sem);
    usleep(20000);
    _exit(0);
  }
  struct timespec to;
  clock_gettime(CLOCK_REALTIME, &to);
  to.tv_sec += 5;
  CHECK(sem_timedwait(&sh->sem, &to) == 0, "semaforo entre procesos");
  CHECK(sh->n == 1000, "cond entre procesos: %d", sh->n);
  printf("  500 idas y vueltas entre procesos: %ld us\n",
         (long)((now_ns() - t0) / 1000));
  CHECK(sem_timedwait(&sh->sem, &to) == 0, "semaforo 2");
  int r = pthread_mutex_timedlock(&sh->rob, &to);
  CHECK(r == EOWNERDEAD, "mutex robusto: %d", r);
  if (r == EOWNERDEAD) {
    pthread_mutex_consistent(&sh->rob);
    pthread_mutex_unlock(&sh->rob);
    CHECK(pthread_mutex_lock(&sh->rob) == 0, "robusto recuperado");
    pthread_mutex_unlock(&sh->rob);
  }
  waitpid(pid, NULL, 0);
  munmap(sh, sizeof(*sh));
}

// fork deja en el hijo su propio tid (CLONE_CHILD_SETTID) y en el padre, el
// mismo (CLONE_PARENT_SETTID).
static void t_fork_tid(void) {
  volatile pid_t child = 0, parent = 0;
  long pid = syscall(SYS_clone,
                     CLONE_CHILD_SETTID | CLONE_PARENT_SETTID | SIGCHLD, 0,
                     &parent, &child, 0);
  if (pid == 0)
    _exit(child == getpid() && child == syscall(SYS_gettid) ? 0 : 1);
  int st = -1;
  while (waitpid((pid_t)pid, &st, 0) < 0 && errno == EINTR)
    ;
  CHECK(pid > 0 && st == 0, "CHILD_SETTID: estado %d", st);
  CHECK(parent == pid && child == 0, "PARENT_SETTID: %d frente a %ld", parent, pid);
}

static uint32_t g_w[3];
static void *waker(void *a) {
  usleep(5000);
  g_w[2] = 1;
  syscall(SYS_futex, &g_w[2], FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
  return a;
}

static void t_futex(void) {
  struct futex_waitv {
    uint64_t val, uaddr;
    uint32_t flags, rsv;
  } w[3];
  for (int i = 0; i < 3; i++)
    w[i] = (struct futex_waitv){0, (uintptr_t)&g_w[i], 2 | FUTEX_PRIVATE_FLAG, 0};
  struct timespec to = ts_of(now_ns() + 1500000);
  int64_t t0 = now_ns();
  long r = syscall(449, w, 3, 0, &to, CLOCK_MONOTONIC);
  if (r == -1 && errno == ENOSYS) {
    puts("  futex_waitv no esta en este kernel");
  } else {
    CHECK(r == -1 && errno == ETIMEDOUT && now_ns() - t0 >= 1400000,
          "waitv plazo: r=%ld errno=%d", r, errno);
    pthread_t th;
    pthread_create(&th, NULL, waker, NULL);
    to = ts_of(now_ns() + 2000000000LL);
    r = syscall(449, w, 3, 0, &to, CLOCK_MONOTONIC);
    CHECK(r == 2, "waitv: r=%ld errno=%d", r, errno);
    pthread_join(th, NULL);
    r = syscall(449, w, 3, 0, &to, CLOCK_MONOTONIC);
    CHECK(r == -1 && errno == EAGAIN, "waitv valor: r=%ld errno=%d", r, errno);
  }
  uint32_t a = 0, b = 5;
  r = syscall(SYS_futex, &a, FUTEX_WAKE_OP_PRIVATE, 1, (void *)1L, &b,
              FUTEX_OP(FUTEX_OP_ADD, 3, FUTEX_OP_CMP_EQ, 5));
  CHECK(r == 0 && b == 8, "WAKE_OP r=%ld b=%u", r, b);
  int64_t v[20];
  for (int i = 0; i < 20; i++) {
    struct timespec rel = {0, 150000};
    t0 = now_ns();
    r = syscall(SYS_futex, &a, FUTEX_WAIT_PRIVATE, 0, &rel, NULL, 0);
    v[i] = now_ns() - t0;
    CHECK(r == -1 && errno == ETIMEDOUT && v[i] >= 150000,
          "futex 150 us: r=%ld errno=%d %ld ns", r, errno, (long)v[i]);
  }
  qsort(v, 20, sizeof(v[0]), cmp64);
  CHECK(v[10] < 1050000, "futex 150 us: mediana %ld us", (long)(v[10] / 1000));
}

static void *die_locked(void *m) {
  pthread_mutex_lock(m);
  return NULL;
}

static void t_robust_thread(void) {
  static pthread_mutex_t m;
  pthread_mutexattr_t ma;
  pthread_mutexattr_init(&ma);
  pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST);
  pthread_mutex_init(&m, &ma);
  pthread_t th;
  pthread_create(&th, NULL, die_locked, &m);
  pthread_join(th, NULL);
  struct timespec to;
  clock_gettime(CLOCK_REALTIME, &to);
  to.tv_sec += 2;
  int r = pthread_mutex_timedlock(&m, &to);
  CHECK(r == EOWNERDEAD, "robusto entre hilos: %d", r);
}

int main(void) {
  static const struct {
    const char *n;
    void (*f)(void);
  } t[] = {{"relojes", t_clocks},     {"sleep", t_sleep},
           {"poll/select", t_poll},   {"mascaras", t_sigmask},
           {"epoll", t_epoll},        {"temporizadores", t_timers},
           {"entre procesos", t_shared}, {"futex", t_futex},
           {"mutex robusto", t_robust_thread},
           {"tid en fork", t_fork_tid}};
  for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
    int f = g_fail;
    int64_t t0 = now_ns();
    printf("[%s]\n", t[i].n);
    fflush(stdout);
    t[i].f();
    printf("[%s] %s (%ld ms)\n", t[i].n, g_fail == f ? "ok" : "FALLO",
           (long)((now_ns() - t0) / 1000000));
    fflush(stdout);
  }
  printf("RESULTADO time_wait: %d comprobaciones, %d fallos\n", g_checks, g_fail);
  return g_fail != 0;
}
