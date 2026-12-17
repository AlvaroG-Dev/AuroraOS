// user/glibc/apps/sec_test/main.c
//
// Prueba de las defensas de seguridad (docs/Plan_Seguridad.md): aleatoriedad,
// ASLR (pila, mmap, brk, PIE, AT_RANDOM), personality(ADDR_NO_RANDOMIZE),
// vm.mmap_min_addr, kptr_restrict, dmesg_restrict y UMIP (si sec.umip=1).
// Uso: sec_test            -> corre todo y escribe "SEC-TEST: ..." al final
//      sec_test child      -> imprime direcciones (lo usa el propio test)

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static long getrandom(void *b, size_t n, unsigned f) { return syscall(SYS_getrandom, b, n, f); }
static int g_fail, g_pass;
#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if (cond) {                                                                \
      g_pass++;                                                                \
    } else {                                                                   \
      g_fail++;                                                                \
      printf("SEC-TEST FAIL (%s:%d): ", __FILE__, __LINE__);                   \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
    }                                                                          \
  } while (0)

static int child_main(void) {
  int local;
  void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const uint8_t *r = (const uint8_t *)getauxval(AT_RANDOM);
  unsigned long rl = 0;
  if (r)
    memcpy(&rl, r, 8);
  printf("%lx %lx %lx %lx %lx\n", (unsigned long)&local, (unsigned long)m,
         (unsigned long)sbrk(0), (unsigned long)&child_main, rl);
  return 0;
}

struct addrs {
  unsigned long stack, mmap, brk, text, rnd;
};

static int run_child(const char *self, struct addrs *a, unsigned long persona) {
  int p[2];
  if (pipe(p))
    return -1;
  pid_t pid = fork();
  if (pid == 0) {
    if (persona)
      personality(persona);
    dup2(p[1], 1);
    close(p[0]);
    close(p[1]);
    execl(self, self, "child", (char *)NULL);
    _exit(127);
  }
  close(p[1]);
  char buf[256] = {0};
  ssize_t n = read(p[0], buf, sizeof(buf) - 1);
  close(p[0]);
  int st = 0;
  waitpid(pid, &st, 0);
  if (n <= 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
    return -1;
  return sscanf(buf, "%lx %lx %lx %lx %lx", &a->stack, &a->mmap, &a->brk,
                &a->text, &a->rnd) == 5
             ? 0
             : -1;
}

static void test_random(void) {
  uint8_t a[32], b[32];
  CHECK(getrandom(a, 32, 0) == 32, "getrandom 32");
  CHECK(getrandom(b, 32, 0) == 32, "getrandom 32 (2)");
  CHECK(memcmp(a, b, 32) != 0, "dos lecturas iguales");
  static uint8_t big[65536];
  CHECK(getrandom(big, sizeof(big), 0) == (ssize_t)sizeof(big), "getrandom 64K");
  unsigned long ones = 0;
  for (size_t i = 0; i < sizeof(big); i++)
    for (uint8_t v = big[i]; v; v &= v - 1)
      ones++;
  unsigned long total = sizeof(big) * 8;
  CHECK(ones > total * 49 / 100 && ones < total * 51 / 100,
        "equilibrio de bits %lu/%lu", ones, total);
  // /dev/urandom
  uint8_t u1[32], u2[32];
  int fd = open("/dev/urandom", O_RDONLY);
  CHECK(fd >= 0, "abrir /dev/urandom");
  if (fd >= 0) {
    CHECK(read(fd, u1, 32) == 32 && read(fd, u2, 32) == 32, "leer urandom");
    CHECK(memcmp(u1, u2, 32) != 0, "urandom repite");
    close(fd);
  }
  // Sin patrones simples: ningun byte domina en 64K (esperado 256 +-).
  unsigned cnt[256] = {0};
  for (size_t i = 0; i < sizeof(big); i++)
    cnt[big[i]]++;
  unsigned mx = 0;
  for (int i = 0; i < 256; i++)
    if (cnt[i] > mx)
      mx = cnt[i];
  CHECK(mx < 400, "byte demasiado frecuente (%u)", mx);
}

static int aslr_mode(void) {
  FILE *f = fopen("/proc/sys/kernel/randomize_va_space", "r");
  int v = -1;
  if (f) {
    if (fscanf(f, "%d", &v) != 1)
      v = -1;
    fclose(f);
  }
  return v;
}

static void test_aslr(const char *self) {
  int mode = aslr_mode();
  printf("randomize_va_space=%d\n", mode);
  CHECK(mode >= 0, "no existe kernel.randomize_va_space");
  struct addrs x[4];
  int ok = 1;
  for (int i = 0; i < 4; i++)
    ok &= run_child(self, &x[i], 0) == 0;
  CHECK(ok, "no se pudo ejecutar el hijo");
  if (!ok)
    return;
  int ds = 0, dm = 0, db = 0, dt = 0, dr = 0;
  for (int i = 1; i < 4; i++) {
    ds += x[i].stack != x[0].stack;
    dm += x[i].mmap != x[0].mmap;
    db += x[i].brk != x[0].brk;
    dt += x[i].text != x[0].text;
    dr += x[i].rnd != x[0].rnd;
  }
  printf("hijo0: stack=%lx mmap=%lx brk=%lx text=%lx\n", x[0].stack, x[0].mmap,
         x[0].brk, x[0].text);
  if (mode != 0) {
    CHECK(ds >= 2, "pila no aleatoria (%d/3)", ds);
    CHECK(dm >= 2, "mmap no aleatorio (%d/3)", dm);
    CHECK(db >= 2, "brk no aleatorio (%d/3)", db);
    CHECK(dr == 3, "AT_RANDOM repetido (%d/3)", dr);
    printf("PIE/texto distinto en %d/3 (0 si el binario no es PIE)\n", dt);
    // Dentro de rangos validos de usuario y alineado.
    CHECK(x[0].stack < 0x800000000000UL && x[0].mmap < 0x800000000000UL,
          "direcciones fuera del espacio de usuario");
  } else {
    CHECK(ds == 0 && dm == 0 && db == 0, "con aslr=0 las direcciones deben repetirse");
    CHECK(dr == 3, "AT_RANDOM repetido (%d/3)", dr);
  }
  // personality(ADDR_NO_RANDOMIZE): direcciones identicas.
  struct addrs y[3];
  ok = 1;
  for (int i = 0; i < 3; i++)
    ok &= run_child(self, &y[i], ADDR_NO_RANDOMIZE) == 0;
  CHECK(ok, "hijo con ADDR_NO_RANDOMIZE");
  if (ok)
    CHECK(y[0].stack == y[1].stack && y[1].stack == y[2].stack &&
              y[0].mmap == y[1].mmap && y[1].mmap == y[2].mmap &&
              y[0].brk == y[1].brk && y[1].brk == y[2].brk,
          "ADDR_NO_RANDOMIZE no fija las direcciones");
}

static int mmap_min_addr(void) {
  FILE *f = fopen("/proc/sys/vm/mmap_min_addr", "r");
  int v = -1;
  if (f) {
    if (fscanf(f, "%d", &v) != 1)
      v = -1;
    fclose(f);
  }
  return v;
}

static void test_mmap_min(void) {
  CHECK(mmap_min_addr() == 65536, "vm.mmap_min_addr=%d", mmap_min_addr());
  pid_t pid = fork();
  if (pid == 0) {
    if (setuid(65534) != 0)
      _exit(10);
    void *p = mmap((void *)0x1000, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p != MAP_FAILED)
      _exit(11); // la pagina baja se mapeo: mal
    if (errno != EPERM && errno != EACCES)
      _exit(12);
    // Sin MAP_FIXED, una sugerencia baja se ignora y se da otra direccion.
    void *q = mmap((void *)0x1000, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (q == MAP_FAILED || (unsigned long)q < 0x10000)
      _exit(13);
    // Por encima del minimo, MAP_FIXED sigue funcionando.
    void *r = mmap((void *)0x20000000, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (r != (void *)0x20000000)
      _exit(14);
    _exit(0);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "mmap_min_addr como nobody: codigo %d",
        WIFEXITED(st) ? WEXITSTATUS(st) : -1);
  // root si puede (CAP_SYS_RAWIO): la pagina baja se mapea.
  void *p = mmap((void *)0x1000, 4096, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  CHECK(p == (void *)0x1000, "root deberia poder mapear la pagina baja");
  if (p != MAP_FAILED)
    munmap(p, 4096);
}

static int modules_have_addr(void) {
  FILE *f = fopen("/proc/modules", "r");
  if (!f)
    return -1;
  char line[512];
  int any = 0, nonzero = 0;
  while (fgets(line, sizeof(line), f)) {
    char *p = strstr(line, "0x");
    if (!p)
      continue;
    any++;
    if (strtoull(p, NULL, 16) != 0)
      nonzero++;
  }
  fclose(f);
  return any ? nonzero : -2; // -2: no hay modulos
}

static void test_kptr(void) {
  int as_root = modules_have_addr();
  if (as_root == -2) {
    printf("kptr_restrict: sin modulos cargados, se omite la comparacion\n");
    return;
  }
  CHECK(as_root > 0, "root deberia ver direcciones");
  pid_t pid = fork();
  if (pid == 0) {
    if (setuid(65534) != 0)
      _exit(10);
    int n = modules_have_addr();
    _exit(n == 0 ? 0 : 20 + (n > 0));
  }
  int st = 0;
  waitpid(pid, &st, 0);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
        "nobody ve direcciones del kernel en /proc/modules (codigo %d)",
        WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

static void write_sysctl(const char *path, const char *v) {
  int fd = open(path, O_WRONLY);
  if (fd >= 0) {
    if (write(fd, v, strlen(v)) < 0)
      perror("write sysctl");
    close(fd);
  }
}

static void test_dmesg(void) {
  char buf[64];
  write_sysctl("/proc/sys/kernel/dmesg_restrict", "1\n");
  pid_t pid = fork();
  if (pid == 0) {
    if (setuid(65534) != 0)
      _exit(10);
    long r = syscall(SYS_syslog, 3, buf, sizeof(buf));
    _exit(r < 0 && errno == EPERM ? 0 : 20);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "dmesg_restrict=1: nobody lee el log (%d)",
        WIFEXITED(st) ? WEXITSTATUS(st) : -1);
  long r = syscall(SYS_syslog, 3, buf, sizeof(buf));
  CHECK(r >= 0, "root debe poder leer el log con dmesg_restrict=1");
  write_sysctl("/proc/sys/kernel/dmesg_restrict", "0\n");
  pid = fork();
  if (pid == 0) {
    if (setuid(65534) != 0)
      _exit(10);
    long r2 = syscall(SYS_syslog, 3, buf, sizeof(buf));
    _exit(r2 >= 0 ? 0 : 20);
  }
  waitpid(pid, &st, 0);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "dmesg_restrict=0: nobody deberia leer (%d)",
        WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

static int copy_file(const char *src, const char *dst) {
  int a = open(src, O_RDONLY);
  if (a < 0)
    return -1;
  int b = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
  if (b < 0) {
    close(a);
    return -1;
  }
  char buf[8192];
  ssize_t n;
  int rc = 0;
  while ((n = read(a, buf, sizeof(buf))) > 0)
    if (write(b, buf, n) != n) {
      rc = -1;
      break;
    }
  close(a);
  close(b);
  return rc;
}

// Ejecuta `path euid` como nobody y devuelve el euid que ve el programa (-1 si falla).
static int euid_after_exec(const char *path) {
  int p[2];
  if (pipe(p))
    return -1;
  pid_t pid = fork();
  if (pid == 0) {
    if (setuid(65534) != 0)
      _exit(127);
    dup2(p[1], 1);
    execl(path, path, "euid", (char *)NULL);
    _exit(127);
  }
  close(p[1]);
  char buf[32] = {0};
  ssize_t n = read(p[0], buf, sizeof(buf) - 1);
  close(p[0]);
  int st = 0;
  waitpid(pid, &st, 0);
  return n > 0 ? atoi(buf) : -1;
}

static void test_mounts(const char *self) {
  // /tmp es nosuid: un binario setuid-root no eleva privilegios ahi.
  if (copy_file(self, "/tmp/sec_suid") == 0 && chmod("/tmp/sec_suid", 04755) == 0) {
    int e = euid_after_exec("/tmp/sec_suid");
    CHECK(e == 65534, "/tmp deberia ser nosuid (euid=%d)", e);
    unlink("/tmp/sec_suid");
  } else {
    CHECK(0, "no se pudo preparar /tmp/sec_suid");
  }
  // Control positivo: en un FS normal el setuid si funciona.
  const char *ctl = "/usr/bin/sec_suid_ctl";
  if (copy_file(self, ctl) == 0 && chmod(ctl, 04755) == 0) {
    int e = euid_after_exec(ctl);
    CHECK(e == 0, "control setuid en %s fallo (euid=%d)", ctl, e);
    unlink(ctl);
  } else {
    printf("mounts: sin control positivo (raiz de solo lectura)\n");
  }
  // nodev: un nodo de dispositivo en /tmp no se puede abrir.
  if (mknod("/tmp/sec_null", S_IFCHR | 0666, makedev(1, 3)) == 0) {
    int fd = open("/tmp/sec_null", O_RDWR);
    CHECK(fd < 0 && (errno == EACCES || errno == EPERM), "/tmp deberia ser nodev");
    if (fd >= 0)
      close(fd);
    unlink("/tmp/sec_null");
  } else {
    printf("mounts: mknod en /tmp no disponible (%s), se omite nodev\n",
           strerror(errno));
  }
}

static sigjmp_buf g_jmp;
static void on_sig(int s) { (void)s; siglongjmp(g_jmp, 1); }

static int cmdline_has(const char *tok) {
  char buf[512] = {0};
  FILE *f = fopen("/proc/cmdline", "r");
  if (!f)
    return 0;
  if (!fgets(buf, sizeof(buf), f))
    buf[0] = 0;
  fclose(f);
  return strstr(buf, tok) != NULL;
}

static void test_umip(void) {
  int want = cmdline_has("sec.umip=1");
  signal(SIGSEGV, on_sig);
  signal(SIGILL, on_sig);
  int faulted = 0;
  if (sigsetjmp(g_jmp, 1) == 0) {
    uint8_t gdt[10];
    __asm__ volatile("sgdt %0" : "=m"(gdt));
  } else {
    faulted = 1;
  }
  // En CPUs sin UMIP no hay fallo aunque se pida; solo se exige coherencia si
  // la CPU lo anuncia.
  int hw = 0;
  FILE *f = fopen("/proc/cpuinfo", "r");
  char line[1024];
  while (f && fgets(line, sizeof(line), f))
    if (strncmp(line, "flags", 5) == 0 && strstr(line, " umip")) {
      hw = 1;
      break;
    }
  if (f)
    fclose(f);
  printf("UMIP: hw(cpuinfo)=%d sec.umip=%d sgdt en ring3 %s\n", hw, want,
         faulted ? "FALLA" : "funciona");
  if (!want)
    CHECK(!faulted, "sgdt no deberia fallar sin sec.umip=1");
  else if (hw)
    CHECK(faulted, "sgdt deberia fallar con UMIP activo");
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "child") == 0)
    return child_main();
  if (argc > 1 && strcmp(argv[1], "euid") == 0) {
    printf("%d\n", (int)geteuid());
    return 0;
  }
  const char *self = argv[0][0] == '/' ? argv[0] : "/proc/self/exe";
  setvbuf(stdout, NULL, _IOLBF, 0);
  printf("SEC-TEST: inicio uid=%d\n", (int)getuid());
  test_random();
  test_aslr(self);
  test_mmap_min();
  test_kptr();
  test_dmesg();
  test_umip();
  test_mounts(self);
  printf("SEC-TEST: %d correctas, %d fallos\n", g_pass, g_fail);
  printf("SEC-TEST: %s\n", g_fail ? "FAIL" : "PASS");
  return g_fail ? 1 : 0;
}
