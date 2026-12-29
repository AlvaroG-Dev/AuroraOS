// Carga de esperas y despertares sin plazo: si se pierde un aviso, un par de
// hilos se queda parado para siempre y el vigilante lo dice. Tambien vale en
// Linux: gcc -O2 -static -pthread wait_stress_test.c; ./a.out [segundos]
#define _GNU_SOURCE
#include <errno.h>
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
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAXW 128
static struct {
  char name[24];
  volatile uint64_t n;
  uint64_t last;
  int still;
  pthread_t th;
} g_w[MAXW];
static int g_nw;
static volatile int g_stop;

static void add(const char *name, void *(*fn)(void *), int arg) {
  int i = g_nw++;
  snprintf(g_w[i].name, sizeof(g_w[i].name), "%s", name);
  pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setstacksize(&a, 128 * 1024);
  if (pthread_create(&g_w[i].th, &a, fn, (void *)(intptr_t)(i | arg << 16)))
    perror("pthread_create"), exit(1);
}
#define ID ((int)(intptr_t)a & 0xffff)
#define ARG ((int)((intptr_t)a >> 16))

// Espera sin plazo a que `fd` tenga datos, de cuatro maneras.
static void wait_fd(int how, int fd, int ep) {
  if (how == 0) {
    struct pollfd p = {fd, POLLIN, 0};
    while (poll(&p, 1, -1) < 1)
      ;
  } else if (how == 1) {
    struct epoll_event ev;
    while (epoll_wait(ep, &ev, 1, -1) < 1)
      ;
  } else if (how == 2) {
    fd_set s;
    do {
      FD_ZERO(&s);
      FD_SET(fd, &s);
    } while (select(fd + 1, &s, NULL, NULL, NULL) < 1);
  }
}

// Ping-pong: ARG = tipo de fd * 4 + forma de esperar; bit 8 = lado B.
static int g_fd[MAXW][4];
static void *pong(void *a) {
  int arg = ARG, side = arg >> 15 & 1, k = arg & 0x7f, how = k & 3;
  int rd = g_fd[k][side ? 0 : 2], wr = g_fd[k][side ? 3 : 1];
  int ep = epoll_create1(0);
  struct epoll_event ev = {.events = EPOLLIN};
  epoll_ctl(ep, EPOLL_CTL_ADD, rd, &ev);
  uint64_t v = 1;
  if (!side && write(wr, &v, 8) != 8)
    perror("write");
  for (;;) {
    wait_fd(how, rd, ep);
    if (read(rd, &v, 8) != 8) {
      if (errno == EINTR)
        continue;
      perror("read");
      return NULL;
    }
    g_w[ID].n++;
    v = 1;
    while (write(wr, &v, 8) != 8 && errno == EINTR)
      ;
  }
}

// Mutex y cond muy disputados.
static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_c = PTHREAD_COND_INITIALIZER;
static int g_turn;
#define RING 8
static void *ring(void *a) {
  int me = ARG;
  for (;;) {
    pthread_mutex_lock(&g_m);
    while (g_turn != me)
      pthread_cond_wait(&g_c, &g_m);
    g_turn = (me + 1) % RING;
    pthread_cond_broadcast(&g_c);
    pthread_mutex_unlock(&g_m);
    g_w[ID].n++;
  }
}

static pthread_mutex_t g_mm[2] = {PTHREAD_MUTEX_INITIALIZER,
                                  PTHREAD_MUTEX_INITIALIZER};
static volatile uint64_t g_sum[2];
static void *mtx(void *a) {
  for (unsigned i = 0;; i++) {
    int k = i & 1;
    pthread_mutex_lock(&g_mm[k]);
    for (int j = 0; j < 50; j++)
      g_sum[k]++;
    pthread_mutex_unlock(&g_mm[k]);
    g_w[ID].n++;
  }
}

static void *naps(void *a) {
  for (unsigned i = ARG;; i += 37) {
    struct timespec ts = {0, (i % 1500) * 1000};
    nanosleep(&ts, NULL);
    g_w[ID].n++;
  }
}

static void *tmr(void *a) {
  int fd = timerfd_create(CLOCK_MONOTONIC, 0), ep = epoll_create1(0);
  struct epoll_event ev = {.events = EPOLLIN};
  epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
  for (unsigned i = 0;; i++) {
    struct itimerspec it = {{0, (i & 1) ? 300000 : 0}, {0, 200000 + i % 9 * 1000}};
    timerfd_settime(fd, 0, &it, NULL);
    uint64_t v;
    if (epoll_wait(ep, &ev, 1, -1) == 1 && read(fd, &v, 8) == 8)
      g_w[ID].n++;
  }
}

static void on_sig(int s) { (void)s; }
static void *sig(void *a) {
  for (unsigned i = 0;; i++) {
    pthread_kill(g_w[i % 24].th, SIGUSR1);
    usleep(300);
    g_w[ID].n++;
  }
}

static void *forks(void *a) {
  for (;;) {
    int p[2];
    if (pipe(p))
      continue;
    pid_t pid = fork();
    if (pid == 0) {
      usleep(100);
      _exit(write(p[1], "x", 1) == 1 ? 7 : 1);
    }
    char c;
    while (read(p[0], &c, 1) < 0 && errno == EINTR)
      ;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
      ;
    if (WEXITSTATUS(st) != 7)
      printf("  fork: estado %x\n", st);
    close(p[0]);
    close(p[1]);
    g_w[ID].n++;
  }
}

// mmap/munmap: fallos de pagina y avisos de TLB a la vez que lo demas.
static void *maps(void *a) {
  for (;;) {
    char *p = mmap(NULL, 1 << 18, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 1 << 18; i += 4096)
      p[i] = 1;
    munmap(p, 1 << 18);
    g_w[ID].n++;
  }
}

static void *burn(void *a) {
  for (;;) {
    for (volatile int i = 0; i < 2000000; i++)
      ;
    g_w[ID].n++;
  }
}

int main(int argc, char **argv) {
  int secs = argc > 1 ? atoi(argv[1]) : 45, bad = 0;
  setvbuf(stdout, NULL, _IONBF, 0);
  struct sigaction sa = {.sa_handler = on_sig};
  sigaction(SIGUSR1, &sa, NULL);
  signal(SIGPIPE, SIG_IGN);

  static const char *how[] = {"poll", "epoll", "select", "read"};
  static const char *what[] = {"pipe", "eventfd", "socket"};
  for (int k = 0; k < 12; k++) {
    int *f = g_fd[k]; // A lee f[2] y escribe f[1]; B lee f[0] y escribe f[3]
    if (k / 4 == 0) {
      if (pipe(f) || pipe(f + 2))
        return perror("pipe"), 1;
    } else if (k / 4 == 1) {
      f[0] = f[1] = eventfd(0, 0);
      f[2] = f[3] = eventfd(0, 0);
    } else {
      int s[2];
      if (socketpair(AF_UNIX, SOCK_STREAM, 0, s))
        return perror("socketpair"), 1;
      f[1] = f[2] = s[0];
      f[0] = f[3] = s[1];
    }
    char nm[24];
    snprintf(nm, sizeof(nm), "%s/%s", what[k / 4], how[k & 3]);
    add(nm, pong, k);
    add(nm, pong, k | 0x8000);
  }
  for (int i = 0; i < RING; i++)
    add("cond", ring, i);
  for (int i = 0; i < 6; i++)
    add("mutex", mtx, i);
  for (int i = 0; i < 8; i++)
    add("nanosleep", naps, i * 100);
  for (int i = 0; i < 3; i++)
    add("timerfd", tmr, i);
  add("senales", sig, 0);
  for (int i = 0; i < 2; i++)
    add("fork", forks, i);
  for (int i = 0; i < 2; i++)
    add("mmap", maps, i);
  for (int i = 0; i < 2; i++)
    add("cpu", burn, i);

  for (int s = 0; s < secs; s++) {
    sleep(1);
    for (int i = 0; i < g_nw; i++) {
      uint64_t n = g_w[i].n;
      g_w[i].still = n == g_w[i].last ? g_w[i].still + 1 : 0;
      g_w[i].last = n;
      if (g_w[i].still == 8) {
        printf("  PARADO %s (hilo %d) tras %lu vueltas, segundo %d\n",
               g_w[i].name, i, (unsigned long)n, s);
        bad++;
      }
    }
  }
  for (int i = 0; i < g_nw; i++)
    if (i == 0 || strcmp(g_w[i].name, g_w[i - 1].name))
      printf("  %-16s %lu\n", g_w[i].name, (unsigned long)g_w[i].n);
  printf("RESULTADO wait_stress: %d parados de %d\n", bad, g_nw);
  fflush(stdout);
  _exit(bad != 0);
}
