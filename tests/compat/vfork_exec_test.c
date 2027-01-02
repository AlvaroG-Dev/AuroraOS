// vfork/posix_spawn con memoria compartida de verdad y exec con argumentos grandes.
// Pasa igual en Linux: gcc -static -O2 -pthread vfork_exec_test.c && ./a.out
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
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
    int ok_ = !!(c);                                                           \
    char b_[200];                                                              \
    snprintf(b_, sizeof b_, "VFORK %s %s\n", ok_ ? "ok" : "FALLO", name);      \
    if (ok_) g_pass++; else g_fail++;                                          \
    out(b_);                                                                   \
  } while (0)

static const char *self;
extern char **environ;
static long now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static int st_of(pid_t p) {
  int st = -1;
  while (waitpid(p, &st, 0) < 0 && errno == EINTR)
    ;
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
}
static pid_t spawn(const char *path, const char *a1, const char *a2) {
  char *av[] = {(char *)self, (char *)a1, (char *)a2, NULL};
  pid_t p = -1;
  int rc = posix_spawn(&p, path, NULL, NULL, av, environ);
  return rc ? -rc : p;
}

// --- hilos que no paran mientras otro hace vfork ---
static volatile int g_stop;
static volatile long g_sum[4];
static void *churn(void *a) {
  long i = (long)a;
  while (!g_stop) {
    char *m = mmap(NULL, 256 << 10, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int k = 0; k < 64; k++)
      m[k * 4096] = (char)(i + k);
    int ok = 1;
    for (int k = 0; k < 64; k++)
      ok &= m[k * 4096] == (char)(i + k);
    munmap(m, 256 << 10);
    if (!ok)
      g_sum[i] = -1000000;
    g_sum[i]++;
  }
  return NULL;
}
static int g_spawn_bad;
static void *spawner(void *a) {
  char n[8];
  for (int k = 0; k < (long)a; k++) {
    snprintf(n, sizeof n, "%d", k & 63);
    pid_t p = spawn(self, "exit", n);
    if (p < 0 || st_of(p) != (k & 63))
      __atomic_fetch_add(&g_spawn_bad, 1, __ATOMIC_RELAXED);
  }
  return NULL;
}
static void *exec_thread(void *a) {
  (void)a;
  usleep(30000);
  execl(self, self, "exit", "9", NULL);
  return NULL;
}
static void *vfork_slow(void *a) {
  (void)a;
  pid_t p = vfork();
  if (p == 0) {
    usleep(150000);
    _exit(0);
  }
  return NULL;
}

int main(int argc, char **argv) {
  if (argc >= 3 && !strcmp(argv[1], "exit"))
    return atoi(argv[2]);
  if (argc >= 2 && !strcmp(argv[1], "sum")) { // suma de argumentos y entorno
    size_t n = 0;
    for (int i = 2; i < argc; i++)
      n += strlen(argv[i]);
    for (char **e = environ; *e; e++)
      n += strlen(*e);
    return n == (size_t)atol(getenv("N") ? getenv("N") : "0") ? 7 : 8;
  }
  g_kmsg = open("/dev/kmsg", O_WRONLY);
  self = argv[0] && argv[0][0] == '/' ? argv[0] : "/proc/self/exe";
  if (access(self, X_OK))
    self = "/proc/self/exe";

  // 1. El hijo escribe en la memoria del padre.
  volatile int v = 1;
  int *heap = malloc(4096 * 64);
  memset(heap, 0, 4096 * 64);
  long t0 = now_ms();
  pid_t p = vfork();
  if (p == 0) {
    v = 2;
    heap[1000] = 77;
    usleep(60000);
    _exit(5);
  }
  CHECK(v == 2 && heap[1000] == 77, "vfork comparte la memoria");
  CHECK(now_ms() - t0 >= 50, "vfork: el padre espera al _exit");
  CHECK(st_of(p) == 5, "vfork: codigo de salida");

  // 2. Lo que mapea el hijo queda en el padre; brk tambien.
  void *volatile map = NULL;
  void *b0 = sbrk(0);
  p = vfork();
  if (p == 0) {
    map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ((char *)map)[4096] = 9;
    sbrk(8192);
    _exit(0);
  }
  CHECK(map && ((char *)map)[4096] == 9, "mmap del hijo visible en el padre");
  CHECK((char *)sbrk(0) - (char *)b0 == 8192, "brk del hijo visible en el padre");
  st_of(p);

  // 3. posix_spawn: el fallo del exec llega al que llama.
  CHECK(spawn("/no/existe", "x", NULL) == -ENOENT, "posix_spawn de algo que no existe = ENOENT");
  CHECK(spawn("/proc", "x", NULL) == -EACCES, "posix_spawn de un directorio = EACCES");
  p = spawn(self, "exit", "33");
  CHECK(p > 0 && st_of(p) == 33, "posix_spawn normal");

  // 4. fds y señales separados.
  int fd = open("/dev/null", O_RDONLY);
  p = vfork();
  if (p == 0) {
    close(fd);
    signal(SIGUSR1, SIG_IGN);
    _exit(0);
  }
  st_of(p);
  CHECK(fcntl(fd, F_GETFD) >= 0, "close del hijo no cierra el del padre");
  CHECK(signal(SIGUSR1, SIG_DFL) == SIG_DFL, "señales del hijo aparte");

  // 5. El hijo muere de una señal antes del exec.
  p = vfork();
  if (p == 0) {
    raise(SIGKILL);
    _exit(0);
  }
  CHECK(st_of(p) == 1000 + SIGKILL, "hijo de vfork muerto por señal");

  // 6. fork desde un hijo de vfork: copia, no comparte.
  v = 10;
  p = vfork();
  if (p == 0) {
    pid_t q = fork();
    if (q == 0) {
      v = 99;
      _exit(3);
    }
    int st;
    waitpid(q, &st, 0);
    _exit(WEXITSTATUS(st));
  }
  CHECK(st_of(p) == 3 && v == 10, "fork dentro de vfork");

  // 7. SIGKILL al padre mientras espera: muere ya, y el hijo sigue con su memoria.
  int pp[2];
  (void)!pipe(pp);
  p = fork();
  if (p == 0) {
    char *m = malloc(1 << 20);
    memset(m, 6, 1 << 20);
    pid_t q = vfork();
    if (q == 0) {
      usleep(200000);
      int s = 0;
      for (int i = 0; i < 1 << 20; i += 4096)
        s += m[i];
      m[5] = 1;
      (void)!write(pp[1], &s, sizeof s);
      _exit(0);
    }
    _exit(0);
  }
  close(pp[1]);
  usleep(60000);
  kill(p, SIGKILL);
  CHECK(st_of(p) == 1000 + SIGKILL, "padre muerto en vfork");
  int s = 0;
  CHECK(read(pp[0], &s, sizeof s) == sizeof s && s == 6 * 256, "el hijo conserva la memoria del padre muerto");
  close(pp[0]);

  // 8. exec de un proceso con otro hilo en vfork.
  p = fork();
  if (p == 0) {
    pthread_t a, b;
    pthread_create(&a, NULL, vfork_slow, NULL);
    pthread_create(&b, NULL, exec_thread, NULL);
    pause();
  }
  CHECK(st_of(p) == 9, "exec con un vfork de otro hilo en marcha");

  // 9. Muchos a la vez, con otros hilos cambiando la memoria.
  pthread_t th[8];
  for (long i = 0; i < 4; i++)
    pthread_create(&th[i], NULL, churn, (void *)i);
  for (int i = 4; i < 8; i++)
    pthread_create(&th[i], NULL, spawner, (void *)60L);
  for (int i = 4; i < 8; i++)
    pthread_join(th[i], NULL);
  g_stop = 1;
  int okc = 1;
  for (int i = 0; i < 4; i++) {
    pthread_join(th[i], NULL);
    okc &= g_sum[i] > 0;
  }
  CHECK(g_spawn_bad == 0, "240 posix_spawn desde 4 hilos");
  CHECK(okc, "los demas hilos no se estropean");

  // 10. Argumentos y entorno de mas de 16 KiB.
  {
    enum { NA = 40, L = 1000 };
    static char a[NA][L + 1], e[NA][L + 1], nn[32];
    char *av[NA + 3] = {(char *)self, "sum"}, *ev[NA + 2];
    size_t tot = 0;
    for (int i = 0; i < NA; i++) {
      memset(a[i], 'a', L);
      memset(e[i], 'E', L);
      e[i][1] = '=';
      av[i + 2] = a[i];
      ev[i] = e[i];
      tot += 2 * L;
    }
    av[NA + 2] = NULL;
    for (int k = 0; k < 2; k++) // N=... cuenta tambien
      snprintf(nn, sizeof nn, "N=%zu", tot + strlen(nn));
    ev[NA] = nn;
    ev[NA + 1] = NULL;
    p = fork();
    if (p == 0) {
      execve(self, av, ev);
      _exit(1);
    }
    CHECK(st_of(p) == 7, "exec con 80 KB de argumentos y entorno");
  }

  // 11. Un exec que falla no cambia /proc/self/exe.
  char l1[256] = "", l2[256] = "";
  (void)!readlink("/proc/self/exe", l1, 255);
  char *bad[] = {"/dev/null", NULL};
  execve("/dev/null", bad, environ);
  (void)!readlink("/proc/self/exe", l2, 255);
  CHECK(l1[0] && !strcmp(l1, l2), "exec fallido no cambia /proc/self/exe");

  // 12. maps: ruta y desplazamiento del ejecutable.
  {
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    int exe = 0, stack = 0, off = 0;
    while (f && fgets(line, sizeof line, f)) {
      unsigned long s0, e0, o;
      char perm[8];
      if (sscanf(line, "%lx-%lx %7s %lx", &s0, &e0, perm, &o) != 4)
        continue;
      if ((unsigned long)&main >= s0 && (unsigned long)&main < e0)
        exe = strstr(line, l1) != NULL && perm[2] == 'x', off = o != 0;
      stack |= strstr(line, "[stack]") != NULL;
    }
    if (f)
      fclose(f);
    CHECK(exe && off && stack, "maps con ruta y desplazamiento");
  }

  // Muere el padre con el hijo de vfork vivo: recogerlo no espera al hijo, que sigue
  // con esa memoria hasta que acaba.
  {
    int pp[2];
    char c = 0;
    (void)!pipe(pp);
    pid_t par = fork();
    if (par == 0) {
      volatile int *m = heap;
      if (vfork() == 0) {
        m[5] = 41;
        usleep(1500000);
        (void)!write(pp[1], m[5] == 41 ? "k" : "x", 1);
        _exit(0);
      }
      _exit(9);
    }
    close(pp[1]);
    usleep(200000);
    kill(par, SIGKILL);
    long t1 = now_ms();
    CHECK(st_of(par) == 1000 + SIGKILL && now_ms() - t1 < 800,
          "recoger al padre muerto no espera al hijo de vfork");
    CHECK(read(pp[0], &c, 1) == 1 && c == 'k', "y el hijo sigue con su memoria");
    close(pp[0]);
  }

  char b[100];
  snprintf(b, sizeof b, "VFORK-TEST: %d ok, %d fallos\n", g_pass, g_fail);
  out(b);
  return g_fail != 0;
}
