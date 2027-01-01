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
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/auxv.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/shm.h>
#include <sched.h>
#include <grp.h>
#include <ucontext.h>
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


// ---------------------------------------------------------------------------
// Cortafuegos con estado (S6). Se prueba con un ping (ICMP echo) al gateway de
// QEMU (10.0.2.2): la respuesta solo entra si el conntrack la reconoce.
// ---------------------------------------------------------------------------
static int fw_write(const char *cmd) {
  int fd = open("/proc/net/firewall", O_WRONLY);
  if (fd < 0)
    return -errno;
  ssize_t w = write(fd, cmd, strlen(cmd));
  int e = errno;
  close(fd);
  return w < 0 ? -e : 0;
}

static int fw_read(char *buf, size_t cap) {
  int fd = open("/proc/net/firewall", O_RDONLY);
  if (fd < 0)
    return -1;
  size_t n = 0;
  for (;;) {
    ssize_t r = read(fd, buf + n, cap - 1 - n);
    if (r <= 0)
      break;
    n += (size_t)r;
  }
  close(fd);
  buf[n] = 0;
  return (int)n;
}

// 1 si llega la respuesta, 0 si no, -1 si no hay red.
static int fw_ping(int secs) {
  int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
  if (s < 0)
    return -1;
  struct sockaddr_in a = {.sin_family = AF_INET};
  inet_pton(AF_INET, "10.0.2.2", &a.sin_addr);
  uint8_t pkt[16] = {8, 0, 0, 0, 0x12, 0x34, 0, 1, 'a', 'u', 'r', 'o', 'r', 'a', 0, 0};
  int res = -1;
  for (int i = 0; i < secs; i++) {
    if (sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&a, sizeof(a)) < 0) {
      if (errno == ENETUNREACH || errno == EADDRNOTAVAIL || errno == ENETDOWN) {
        sleep(1);
        continue;
      }
      res = 0; // EPERM: lo descarto la cadena OUT
      continue;
    }
    res = 0;
    struct pollfd pf = {.fd = s, .events = POLLIN};
    if (poll(&pf, 1, 1000) > 0) {
      uint8_t rb[64];
      if (recv(s, rb, sizeof(rb), 0) > 0) {
        res = 1;
        break;
      }
    }
  }
  close(s);
  return res;
}

static void test_firewall(void) {
  char buf[16384];
  if (fw_read(buf, sizeof(buf)) < 0) {
    printf("FW: /proc/net/firewall no existe (sec.fw=0): se omite\n");
    return;
  }
  // 1) Esperar a que haya red (DHCP del driver e1000e).
  int up = -1;
  for (int t = 0; t < 6 && up != 1; t++) {
    up = fw_ping(1);
    if (up == 1)
      break;
    sleep(1);
  }
  if (up != 1) {
    printf("FW: sin red en la maquina de pruebas: se omite la parte con trafico\n");
  }
  CHECK(fw_write("flush\npolicy in accept\npolicy out accept\nenable") == 0, "reiniciar reglas");
  if (up == 1) {
    CHECK(fw_ping(3) == 1, "sin reglas, el ping debe responder");
    // Politica DROP sin reglas: la respuesta del ping ya no entra.
    CHECK(fw_write("policy in drop") == 0, "policy in drop");
    int r = fw_ping(3);
    CHECK(r == 0, "con policy in drop y sin reglas, la respuesta debe descartarse (r=%d)", r);
    // Con la regla de estado, la respuesta de nuestra consulta entra.
    CHECK(fw_write("add in accept state established,related") == 0, "regla established");
    CHECK(fw_ping(3) == 1, "con 'established', la respuesta del ping entra");
    // El ping de fuera seguiria sin entrar (no hay regla NEW). Contadores > 0.
    fw_read(buf, sizeof(buf));
    char *l = strstr(buf, "add in accept state established,related # pkts=");
    CHECK(l && atol(l + strlen("add in accept state established,related # pkts=")) > 0,
          "el contador de la regla sube");
    // Cadena OUT: bloquear ICMP de salida.
    CHECK(fw_write("add out drop proto icmp") == 0, "regla out drop icmp");
    CHECK(fw_ping(2) == 0, "con out drop icmp, el ping no sale");
    CHECK(fw_write("flush out") == 0, "flush out");
    CHECK(fw_ping(3) == 1, "tras borrar la regla out, vuelve a salir");
    // disable abre todo aunque haya policy drop.
    CHECK(fw_write("flush in\npolicy in drop\ndisable") == 0, "disable");
    CHECK(fw_ping(3) == 1, "con el cortafuegos apagado, todo pasa");
  }
  // 2) Reglas por defecto y aurora-fw (CLI).
  CHECK(fw_write("enable\ndefault") == 0, "default");
  fw_read(buf, sizeof(buf));
  CHECK(strstr(buf, "policy in accept") != NULL, "default deja policy in accept");
  CHECK(strstr(buf, "add in drop proto tcp dport 445 state new") != NULL, "default bloquea SMB entrante");
  CHECK(strstr(buf, "add in accept state established,related") != NULL, "default tiene established");
  if (up == 1)
    CHECK(fw_ping(3) == 1, "con las reglas por defecto, el ping de salida responde");
  CHECK(system("/usr/bin/aurora-fw allow 8080/tcp") == 0, "aurora-fw allow");
  fw_read(buf, sizeof(buf));
  CHECK(strstr(buf, "add in accept proto tcp dport 8080 state new") != NULL, "regla allow en el kernel");
  CHECK(system("/usr/bin/aurora-fw deny 23") == 0, "aurora-fw deny");
  fw_read(buf, sizeof(buf));
  CHECK(strstr(buf, "add in drop proto tcp dport 23") != NULL, "regla deny en el kernel");
  CHECK(system("/usr/bin/aurora-fw list > /tmp/fw-list.txt") == 0, "aurora-fw list");
  CHECK(system("/usr/bin/aurora-fw add in accept proto icmp dport 5 2>/dev/null") != 0, "sintaxis invalida rechazada");
  // Solo root toca las reglas.
  pid_t pid = fork();
  if (pid == 0) {
    if (setuid(65534) != 0)
      _exit(2);
    {
      int r = fw_write("disable");
      _exit(r == -EPERM || r == -EACCES ? 0 : 1);
    }
  }
  int st = 0;
  waitpid(pid, &st, 0);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "un usuario normal no puede cambiar el cortafuegos (st=%d)", st);
  fw_read(buf, sizeof(buf));
  CHECK(strncmp(buf, "enable", 6) == 0, "el cortafuegos sigue encendido tras el intento de un usuario normal");
  CHECK(fw_write("flush\npolicy in accept\npolicy out accept") == 0, "dejar sin reglas");
  printf("FW: ping=%s\n", up == 1 ? "probado" : "omitido");
}


// ---------------------------------------------------------------------------
// seccomp (S7): filtros BPF, modo estricto, TRAP/SIGSYS, herencia.
// ---------------------------------------------------------------------------
struct sfilt { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct sfprog { uint16_t len; struct sfilt *filter; };
#define S_LD_ABS 0x20 /* BPF_LD|BPF_W|BPF_ABS */
#define S_JEQ_K 0x15
#define S_RET_K 0x06
#define S_RET_ALLOW 0x7fff0000u
#define S_RET_ERRNO(e) (0x00050000u | (e))
#define S_RET_TRAP 0x00030000u
#define S_RET_KILL 0x80000000u
#define S_ARCH_OFF 4
#define S_NR_OFF 0
#define X86_64_ARCH 0xC000003Eu
#define SYS_getppid_n 110

static int sec_filter(uint32_t nr, uint32_t action) {
  struct sfilt f[] = {
      {S_LD_ABS, 0, 0, S_NR_OFF},
      {S_JEQ_K, 0, 1, nr},
      {S_RET_K, 0, 0, action},
      {S_RET_K, 0, 0, S_RET_ALLOW},
  };
  struct sfprog prog = {4, f};
  return (int)syscall(317, 1, 0, &prog);
}

static volatile int g_sigsys_hit, g_sigsys_code, g_sigsys_nr, g_sigsys_arch, g_sigsys_errno;
static volatile unsigned long g_sigsys_rax, g_sigsys_rip, g_sigsys_addr;
static void sigsys_handler(int sig, siginfo_t *si, void *ucv) {
  (void)sig;
  ucontext_t *uc = ucv;
  g_sigsys_hit++;
  g_sigsys_code = si->si_code;
  int *w = (int *)si;
  g_sigsys_nr = w[6];   // _syscall (offset 0x18)
  g_sigsys_arch = w[7]; // _arch (0x1c)
  g_sigsys_errno = si->si_errno;
  g_sigsys_addr = *(unsigned long *)((char *)si + 0x10);
  g_sigsys_rip = (unsigned long)uc->uc_mcontext.gregs[REG_RIP];
  g_sigsys_rax = (unsigned long)uc->uc_mcontext.gregs[REG_RAX];
  uc->uc_mcontext.gregs[REG_RAX] = 42; // el manejador emula la syscall
}

static int wait_child(pid_t pid, int *sig) {
  int st = 0;
  waitpid(pid, &st, 0);
  if (WIFSIGNALED(st)) {
    *sig = WTERMSIG(st);
    return -1;
  }
  *sig = 0;
  return WIFEXITED(st) ? WEXITSTATUS(st) : -2;
}

static void test_seccomp(const char *self) {
  char buf[8192];
  // 1) ERRNO: getppid devuelve -EPERM, getpid sigue funcionando.
  pid_t pid = fork();
  if (pid == 0) {
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    if (sec_filter(SYS_getppid_n, S_RET_ERRNO(EPERM)) != 0)
      _exit(10);
    errno = 0;
    long r = syscall(SYS_getppid);
    if (r != -1 || errno != EPERM)
      _exit(11);
    if (getpid() <= 0)
      _exit(12);
    // /proc/self/status lo refleja
    FILE *f = fopen("/proc/self/status", "r");
    int ok = 0;
    while (f && fgets(buf, sizeof(buf), f))
      if (!strncmp(buf, "Seccomp:\t2", 10))
        ok = 1;
    if (f)
      fclose(f);
    _exit(ok ? 0 : 13);
  }
  int sg, rc = wait_child(pid, &sg);
  CHECK(rc == 0, "seccomp ERRNO (rc=%d sig=%d)", rc, sg);

  // 2) Sin no_new_privs y sin CAP_SYS_ADMIN (uid 65534): EACCES.
  pid = fork();
  if (pid == 0) {
    if (setuid(65534) != 0)
      _exit(20);
    int r = sec_filter(SYS_getppid_n, S_RET_ERRNO(EPERM));
    _exit(r == -1 && errno == EACCES ? 0 : 21);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "filtro sin no_new_privs debe dar EACCES (rc=%d)", rc);

  // 3) KILL: el proceso muere con SIGSYS.
  pid = fork();
  if (pid == 0) {
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    sec_filter(SYS_getppid_n, S_RET_KILL);
    syscall(SYS_getppid);
    _exit(0);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == -1 && sg == SIGSYS, "KILL debe matar con SIGSYS (rc=%d sig=%d)", rc, sg);

  // 4) TRAP: manejador de SIGSYS que emula la syscall (como Chrome).
  pid = fork();
  if (pid == 0) {
    struct sigaction sa = {0};
    sa.sa_sigaction = sigsys_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSYS, &sa, NULL);
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    sec_filter(SYS_getppid_n, S_RET_TRAP | 7);
    long r = syscall(SYS_getppid);
    if (r != 42)
      _exit(30);
    if (g_sigsys_hit != 1 || g_sigsys_code != 1 || g_sigsys_nr != SYS_getppid_n ||
        (uint32_t)g_sigsys_arch != X86_64_ARCH)
      _exit(31);
    // Chromium (Trap::SigSys) exige estas tres igualdades.
    if (g_sigsys_errno != 7 || g_sigsys_addr != g_sigsys_rip ||
        g_sigsys_rax != (unsigned long)SYS_getppid_n)
      _exit(32);
    _exit(0);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "TRAP/SIGSYS con si_code/nr/arch (rc=%d sig=%d)", rc, sg);

  // 5) TRAP sin manejador: muere con SIGSYS (como Linux).
  pid = fork();
  if (pid == 0) {
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    sec_filter(SYS_getppid_n, S_RET_TRAP);
    syscall(SYS_getppid);
    _exit(0);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == -1 && sg == SIGSYS, "TRAP sin manejador mata (rc=%d sig=%d)", rc, sg);

  // 6) Varios filtros: gana el mas restrictivo, y se hereda por fork y execve.
  pid = fork();
  if (pid == 0) {
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    sec_filter(SYS_getppid_n, S_RET_ERRNO(EACCES));
    sec_filter(SYS_getppid_n, S_RET_ERRNO(EPERM)); // mas reciente, mismo nivel
    sec_filter(SYS_getppid_n, S_RET_ALLOW);        // ALLOW no levanta la restriccion
    errno = 0;
    if (syscall(SYS_getppid) != -1 || (errno != EPERM && errno != EACCES))
      _exit(40);
    pid_t c = fork(); // heredado
    if (c == 0) {
      errno = 0;
      _exit(syscall(SYS_getppid) == -1 ? 0 : 41);
    }
    int s2, r2 = wait_child(c, &s2);
    if (r2 != 0)
      _exit(42);
    execl(self, self, "seccomp-exec", (char *)NULL); // sobrevive a execve
    _exit(43);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "filtros apilados, herencia por fork y execve (rc=%d sig=%d)", rc, sg);

  // 7) Modo estricto: write funciona, getpid mata con SIGSYS.
  pid = fork();
  if (pid == 0) {
    if (prctl(PR_SET_SECCOMP, 1) != 0)
      _exit(50);
    if (write(1, "", 0) != 0)
      _exit(51);
    syscall(SYS_getpid);
    _exit(0);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == -1 && sg == SIGSYS, "modo estricto (rc=%d sig=%d)", rc, sg);

  // 8) Programas invalidos: salto hacia atras / carga no alineada / sin RET final.
  pid = fork();
  if (pid == 0) {
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    struct sfilt bad1[] = {{S_LD_ABS, 0, 0, 2}, {S_RET_K, 0, 0, S_RET_ALLOW}}; // offset no alineado
    struct sfilt bad2[] = {{S_LD_ABS, 0, 0, 0}};                              // no acaba en RET
    struct sfilt bad3[] = {{S_JEQ_K, 5, 0, 1}, {S_RET_K, 0, 0, S_RET_ALLOW}}; // salto fuera
    struct sfilt bad4[] = {{S_LD_ABS, 0, 0, 64}, {S_RET_K, 0, 0, S_RET_ALLOW}}; // fuera de seccomp_data
    struct sfprog p1 = {2, bad1}, p2 = {1, bad2}, p3 = {2, bad3}, p4 = {2, bad4}, p0 = {0, bad1};
    int ok = 1;
    ok &= syscall(317, 1, 0, &p1) == -1 && errno == EINVAL;
    ok &= syscall(317, 1, 0, &p2) == -1 && errno == EINVAL;
    ok &= syscall(317, 1, 0, &p3) == -1 && errno == EINVAL;
    ok &= syscall(317, 1, 0, &p4) == -1 && errno == EINVAL;
    ok &= syscall(317, 1, 0, &p0) == -1 && errno == EINVAL;
    ok &= syscall(317, 1, 0, NULL) == -1 && errno == EFAULT;
    ok &= syscall(317, 99, 0, NULL) == -1 && errno == EINVAL;
    uint32_t act = S_RET_ALLOW;
    ok &= syscall(317, 2, 0, &act) == 0;
    act = 0x12340000u;
    ok &= syscall(317, 2, 0, &act) == -1;
    _exit(ok ? 0 : 60);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "filtros invalidos rechazados (rc=%d)", rc);

  // 9) Un filtro del estilo de los navegadores: lista blanca + comprobacion de arch.
  pid = fork();
  if (pid == 0) {
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    static const uint32_t allow[] = {SYS_read, SYS_write, SYS_exit_group, SYS_rt_sigreturn,
                                     SYS_getpid, SYS_mmap, SYS_munmap, SYS_brk, SYS_close,
                                     SYS_fstat, SYS_futex, SYS_clock_gettime, SYS_getuid,
                                     SYS_rt_sigaction, SYS_rt_sigprocmask, SYS_exit};
    struct sfilt f[64];
    int n = 0;
    f[n++] = (struct sfilt){S_LD_ABS, 0, 0, S_ARCH_OFF};
    f[n++] = (struct sfilt){S_JEQ_K, 1, 0, X86_64_ARCH};
    f[n++] = (struct sfilt){S_RET_K, 0, 0, S_RET_KILL};
    f[n++] = (struct sfilt){S_LD_ABS, 0, 0, S_NR_OFF};
    for (unsigned i = 0; i < sizeof(allow) / sizeof(allow[0]); i++) {
      f[n++] = (struct sfilt){S_JEQ_K, (uint8_t)(sizeof(allow) / sizeof(allow[0]) - i), 0, allow[i]};
    }
    f[n++] = (struct sfilt){S_RET_K, 0, 0, S_RET_ERRNO(ENOSYS)};
    f[n++] = (struct sfilt){S_RET_K, 0, 0, S_RET_ALLOW};
    struct sfprog p = {(uint16_t)n, f};
    if (syscall(317, 1, 0, &p) != 0)
      _exit(70);
    if (getpid() <= 0)
      _exit(71);
    errno = 0;
    if (syscall(SYS_getppid) != -1 || errno != ENOSYS)
      _exit(72);
    errno = 0;
    if (open("/etc/passwd", O_RDONLY) != -1) // openat no esta en la lista
      _exit(73);
    _exit(errno == ENOSYS ? 0 : 74);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "filtro tipo navegador (lista blanca) (rc=%d sig=%d)", rc, sg);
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


// ---------------------------------------------------------------------------
// [S7] Espacios de usuario, chroot y demas aislamiento (lo que usan Chromium,
// Electron/VS Code y Firefox para su sandbox).
// ---------------------------------------------------------------------------
#ifndef CLONE_NEWUSER
#define CLONE_NEWUSER 0x10000000
#endif
#ifndef CLONE_NEWPID
#define CLONE_NEWPID 0x20000000
#endif
#ifndef CLONE_NEWNET
#define CLONE_NEWNET 0x40000000
#endif
#ifndef CLONE_NEWUTS
#define CLONE_NEWUTS 0x04000000
#endif
#ifndef CLONE_NEWIPC
#define CLONE_NEWIPC 0x08000000
#endif
#ifndef CLONE_NEWNS
#define CLONE_NEWNS 0x00020000
#endif
#ifndef CLONE_NEWCGROUP
#define CLONE_NEWCGROUP 0x02000000
#endif

static int wr(const char *path, const char *s) {
  int fd = open(path, O_WRONLY);
  if (fd < 0)
    return -1;
  ssize_t n = write(fd, s, strlen(s));
  int e = errno;
  close(fd);
  if (n != (ssize_t)strlen(s)) {
    errno = e;
    return -1;
  }
  return 0;
}

static int self_map(uid_t id) {
  char b[64];
  snprintf(b, sizeof(b), "0 %u 1\n", (unsigned)id);
  if (wr("/proc/self/setgroups", "deny\n") != 0)
    return -1;
  if (wr("/proc/self/gid_map", b) != 0)
    return -2;
  if (wr("/proc/self/uid_map", b) != 0)
    return -3;
  return 0;
}

// Como Chromium: el mismo id dentro y fuera ("1000 1000 1"), sin ser root en el espacio.
static int ident_map(uid_t id) {
  char b[64];
  snprintf(b, sizeof(b), "%u %u 1\n", (unsigned)id, (unsigned)id);
  if (wr("/proc/self/setgroups", "deny\n") != 0)
    return -1;
  if (wr("/proc/self/gid_map", b) != 0)
    return -2;
  if (wr("/proc/self/uid_map", b) != 0)
    return -3;
  return 0;
}

static void test_userns(const char *self) {
  (void)self;
  int sg, rc;
  pid_t pid;

  // 1) Sin privilegios: userns + auto-mapeo -> root dentro, nada fuera.
  pid = fork();
  if (pid == 0) {
    if (setgid(1000) != 0 || setuid(1000) != 0)
      _exit(10);
    if (unshare(CLONE_NEWUSER) != 0)
      _exit(11);
    if (getuid() != 65534)
      _exit(12); // sin mapa: uid de desbordamiento
    int m = self_map(1000);
    if (m != 0)
      _exit(13 + (-m) * 10);
    if (getuid() != 0 || geteuid() != 0 || getgid() != 0)
      _exit(14);
    if (wr("/proc/self/uid_map", "0 1000 1\n") == 0)
      _exit(15); // segunda escritura prohibida
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    int caps = 0;
    while (f && fgets(line, sizeof(line), f))
      if (!strncmp(line, "CapEff:", 7) && strstr(line, "ffff"))
        caps = 1;
    if (f)
      fclose(f);
    if (!caps)
      _exit(16);
    if (sethostname("x", 1) == 0 || errno != EPERM)
      _exit(17);
    struct stat st;
    if (stat("/etc", &st) != 0 || st.st_uid != 65534)
      _exit(18); // dueno root del host: sin mapa
    if (setgroups(0, NULL) == 0 || errno != EPERM)
      _exit(19);
    _exit(0);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "userns sin privilegios: auto-mapa y caps acotadas (rc=%d sig=%d)", rc, sg);

  // 2) El mapa solo puede ser el propio uid.
  pid = fork();
  if (pid == 0) {
    if (setgid(1000) != 0 || setuid(1000) != 0)
      _exit(10);
    if (unshare(CLONE_NEWUSER) != 0)
      _exit(11);
    wr("/proc/self/setgroups", "deny\n");
    if (wr("/proc/self/uid_map", "0 0 1\n") == 0)
      _exit(12);
    if (wr("/proc/self/uid_map", "0 1000 2\n") == 0)
      _exit(13);
    _exit(0);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "userns: mapeo ajeno rechazado (rc=%d)", rc);

  // 3) Chromium: clone(NEWUSER|NEWPID|NEWNET) + chroot("/proc/self/fdinfo").
  pid = fork();
  if (pid == 0) {
    if (setgid(1000) != 0 || setuid(1000) != 0)
      _exit(10);
    if (chroot("/tmp") == 0 || errno != EPERM)
      _exit(11);
    long c = syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | SIGCHLD,
                     0, 0, 0, 0);
    if (c < 0)
      _exit(12);
    if (c == 0) {
      if (self_map(1000) != 0)
        _exit(20);
      if (chroot("/proc/self/fdinfo") != 0)
        _exit(21);
      if (chdir("/") != 0)
        _exit(22);
      char cw[64];
      if (!getcwd(cw, sizeof(cw)) || strcmp(cw, "/") != 0)
        _exit(23);
      if (open("/etc/passwd", O_RDONLY) >= 0 || errno != ENOENT)
        _exit(24);
      if (open("/../../etc/passwd", O_RDONLY) >= 0)
        _exit(25);
      if (socket(AF_INET, SOCK_STREAM, 0) >= 0 || errno != EAFNOSUPPORT)
        _exit(26);
      int sv[2];
      if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
        _exit(27);
      _exit(0);
    }
    int st = 0;
    waitpid((pid_t)c, &st, 0);
    _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 99);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "sandbox estilo Chromium (clone NEWUSER|NEWPID|NEWNET + chroot) rc=%d sig=%d", rc, sg);

  // 3b) Chromium (ChrootToSafeEmptyDir): un hijo con CLONE_FS hace chroot("/proc/self/fdinfo/")
  // y chdir("/"); el PADRE debe quedar enjaulado (comparten raiz y cwd). Antes el clone se
  // emulaba con un fork y el padre seguia viendo todo el sistema: el zygote de Chrome
  // abortaba. Ademas, el userns anidado que Chromium crea despues de hacer exec.
  pid = fork();
  if (pid == 0) {
    if (setgid(1000) != 0 || setuid(1000) != 0)
      _exit(10);
    long c = syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | SIGCHLD,
                     0, 0, 0, 0);
    if (c < 0)
      _exit(12);
    if (c == 0) {
      // Chromium (EngageNamespaceSandboxInternal): el zygote debe ser el pid 1.
      if (getpid() != 1)
        _exit(19);
      if (ident_map(1000) != 0)
        _exit(20);
      if (unshare(CLONE_NEWUSER) != 0) // segundo espacio, ya sin privilegios de root
        _exit(21);
      if (ident_map(1000) != 0)
        _exit(22);
      long f = syscall(SYS_clone, CLONE_FS | SIGCHLD, 0, 0, 0, 0);
      if (f < 0)
        _exit(23);
      if (f == 0) {
        if (chroot("/proc/self/fdinfo/") != 0)
          _exit(1);
        if (chdir("/") != 0)
          _exit(2);
        _exit(0);
      }
      int fst = 0;
      if (waitpid((pid_t)f, &fst, 0) != (pid_t)f || !WIFEXITED(fst) || WEXITSTATUS(fst) != 0)
        _exit(24);
      if (open("/etc/passwd", O_RDONLY) >= 0 || errno != ENOENT)
        _exit(25); // el padre no quedo enjaulado
      if (access("/proc", F_OK) == 0)
        _exit(26); // Credentials::HasFileSystemAccess de Chromium
      _exit(0);
    }
    int st = 0;
    waitpid((pid_t)c, &st, 0);
    _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 99);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "sandbox Chromium: userns anidado + chroot por hijo CLONE_FS enjaula al padre rc=%d sig=%d", rc, sg);

  // 3b2) pidfd dentro de un espacio de PID (GLib y Flatpak bajo bwrap): pidfd_open recibe
  // el pid del espacio y waitid(P_PIDFD) recoge a ese hijo, con su pid en siginfo.
  pid = fork();
  if (pid == 0) {
    if (setgid(1000) != 0 || setuid(1000) != 0)
      _exit(10);
    long c = syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0);
    if (c < 0)
      _exit(12);
    if (c == 0) {
      pid_t h = fork();
      if (h == 0) {
        usleep(200000);
        _exit(7);
      }
      int pfd = (int)syscall(434 /* pidfd_open */, h, 0);
      if (pfd < 0)
        _exit(20);
      siginfo_t si;
      memset(&si, 0, sizeof(si));
      if (syscall(SYS_waitid, 3 /* P_PIDFD */, pfd, &si, WEXITED, NULL) != 0)
        _exit(21);
      if (si.si_pid != h || si.si_status != 7)
        _exit(22);
      _exit(0);
    }
    int st = 0;
    waitpid((pid_t)c, &st, 0);
    _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 99);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "pidfd_open + waitid(P_PIDFD) dentro de un espacio de PID rc=%d sig=%d", rc, sg);

  // 3c) Espacio de PID: pid 1 dentro, pids propios, huerfanos y muerte del init.
  {
    int lk[2];
    if (pipe(lk) != 0)
      exit(2);
    pid = fork();
    if (pid == 0) {
      if (setgid(1000) != 0 || setuid(1000) != 0)
        _exit(10);
      long c = syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0);
      if (c < 0)
        _exit(12);
      if (c == 0) {
        if (getpid() != 1)
          _exit(30);
        if (getppid() != 0)
          _exit(31);
        pid_t g = fork();
        if (g == 0) {
          if (getpid() != 2)
            _exit(40);
          if (getppid() != 1)
            _exit(41);
          kill(1, SIGTERM); // el init del espacio la ignora (sin manejador)
          if (setsid() != 2 || getpgid(0) != 2 || getsid(0) != 2)
            _exit(44); // sesion y grupo con los numeros del espacio
          _exit(7);
        }
        if (g != 2)
          _exit(32);
        int gst = 0;
        if (waitpid(g, &gst, 0) != g || !WIFEXITED(gst) || WEXITSTATUS(gst) != 7)
          _exit(33);
        char b[16];
        ssize_t n = readlink("/proc/self", b, sizeof(b) - 1);
        if (n <= 0)
          _exit(34);
        b[n] = 0;
        if (strcmp(b, "1") != 0)
          _exit(34);
        if (kill(1, 0) != 0)
          _exit(35);
        {
          char st[512];
          int sfd = open("/proc/1/status", O_RDONLY);
          ssize_t sn = sfd >= 0 ? read(sfd, st, sizeof(st) - 1) : -1;
          if (sfd >= 0)
            close(sfd);
          if (sn <= 0)
            _exit(42);
          st[sn] = 0;
          if (!strstr(st, "\nPid:\t1\n"))
            _exit(43); // /proc/N/status con los pids del espacio
        }
        {
          // Chromium (IsMultiThreaded): fstatat(/proc, "self/task/") con nlink == 3.
          int pfd = open("/proc/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
          struct stat tst;
          memset(&tst, 0, sizeof(tst));
          int fr = pfd >= 0 ? fstatat(pfd, "self/task/", &tst, 0) : -1;
          fprintf(stderr, "SEC-DIAG ns task nlink=%ld fr=%d pfd=%d\n", (long)tst.st_nlink, fr, pfd);
          if (fr != 0 || tst.st_nlink != 3)
            _exit(45);
          if (pfd >= 0)
            close(pfd);
        }
        if (kill(99, 0) == 0 || errno != ESRCH)
          _exit(36);
        if (getpgid(0) != 0 && getpgid(0) != 1)
          _exit(37); // grupo del espacio exterior: no visible (0)
        // Un nieto que sobrevive al init: debe morir con el (lk[1] se cierra).
        pid_t h = fork();
        if (h == 0) {
          for (;;)
            sleep(1);
        }
        _exit(h > 0 ? 0 : 38);
      }
      int cst = 0;
      if (waitpid((pid_t)c, &cst, 0) != (pid_t)c)
        _exit(50);
      _exit(WIFEXITED(cst) ? WEXITSTATUS(cst) : 99);
    }
    close(lk[1]);
    rc = wait_child(pid, &sg);
    CHECK(rc == 0, "espacio de PID: pid 1/ppid 0, pids propios, wait, /proc/self rc=%d sig=%d", rc, sg);
    // Al salir el init del espacio mueren los demas: se cierra su extremo y hay EOF.
    struct pollfd lpf = {.fd = lk[0], .events = POLLIN};
    int lpr = poll(&lpf, 1, 8000);
    char lcc;
    ssize_t lrn = lpr > 0 ? read(lk[0], &lcc, 1) : -2;
    CHECK(lpr > 0 && lrn == 0, "al salir el init del espacio de PID mueren los demas (poll=%d read=%ld)", lpr, (long)lrn);
    close(lk[0]);
  }

  // 3c2) Chromium: un fd de directorio abierto antes del chroot sigue valiendo despues
  // (IsMultiThreaded hace fstatat(proc_fd, "self/task/") ya enjaulado).
  {
    pid = fork();
    if (pid == 0) {
      int pfd = open("/proc/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      if (pfd < 0)
        _exit(10);
      if (chroot("/proc/self/fdinfo/") != 0 || chdir("/") != 0)
        _exit(11);
      struct stat tst;
      memset(&tst, 0, sizeof(tst));
      if (fstatat(pfd, "self/task/", &tst, 0) != 0)
        _exit(12);
      _exit(tst.st_nlink == 3 ? 0 : 13);
    }
    rc = wait_child(pid, &sg);
    CHECK(rc == 0, "dirfd previo al chroot: fstatat(proc, self/task) nlink 3 rc=%d", rc);
  }

  // 3d) fs compartido: unshare(CLONE_FS) repetido, kill(-1) sin tope, senales al
  // init (tgkill, bloqueadas) y grupos cuyo lider ya se recogio.
  {
    char cwd0[256] = "";
    if (chdir("/tmp") == 0)
      getcwd(cwd0, sizeof(cwd0));
    int fsok = 1;
    for (int it = 0; it < 40 && fsok; it++) {
      pid = fork();
      if (pid == 0) {
        long c = syscall(SYS_clone, CLONE_FS | SIGCHLD, 0, 0, 0, 0);
        if (c < 0)
          _exit(1);
        if (c == 0) {
          for (int k = 0; k < 3; k++)
            if (unshare(CLONE_FS) != 0)
              _exit(2);
          if (chdir("/") != 0)
            _exit(3);
          _exit(0);
        }
        int st2 = 0;
        waitpid((pid_t)c, &st2, 0);
        char cw[256] = "";
        getcwd(cw, sizeof(cw));
        _exit(WIFEXITED(st2) && WEXITSTATUS(st2) == 0 && strcmp(cw, "/tmp") == 0 ? 0 : 4);
      }
      fsok = wait_child(pid, &sg) == 0;
    }
    CHECK(fsok, "unshare(CLONE_FS) repetido no toca el cwd del padre ni se acumula");
    pid = fork();
    if (pid == 0) {
      long c = syscall(SYS_clone, CLONE_FS | SIGCHLD, 0, 0, 0, 0);
      if (c == 0) {
        chdir("/");
        _exit(0);
      }
      int st2 = 0;
      waitpid((pid_t)c, &st2, 0);
      char cw[256] = "";
      getcwd(cw, sizeof(cw));
      _exit(strcmp(cw, "/") == 0 ? 0 : 5); // sin unshare, CLONE_FS comparte el cwd
    }
    CHECK(wait_child(pid, &sg) == 0, "CLONE_FS comparte el cwd");
    if (cwd0[0])
      chdir("/");

    // kill(-pgid) alcanza a un grupo de 100 procesos (sin tope de 32)
    pid = fork();
    if (pid == 0) {
      setpgid(0, 0);
      int ng = 100, up = 0;
      for (int i = 0; i < ng; i++) {
        pid_t k = fork();
        if (k == 0) {
          for (;;)
            sleep(1);
        }
        if (k > 0)
          up++;
      }
      if (up != ng)
        _exit(2);
      signal(SIGTERM, SIG_IGN);
      usleep(20000);
      if (kill(-getpgrp(), SIGTERM) != 0)
        _exit(3);
      int killed = 0;
      for (int i = 0; i < ng; i++) {
        int ws = 0;
        if (waitpid(-1, &ws, 0) > 0 && WIFSIGNALED(ws) && WTERMSIG(ws) == SIGTERM)
          killed++;
      }
      _exit(killed == ng ? 0 : 4);
    }
    rc = wait_child(pid, &sg);
    CHECK(rc == 0, "kill(-pgid) con 100 procesos en el grupo rc=%d sig=%d", rc, sg);

    pid = fork();
    if (pid == 0) {
      if (setgid(1000) != 0 || setuid(1000) != 0)
        _exit(10);
      long c = syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0);
      if (c < 0)
        _exit(12);
      if (c == 0) {
        // (a) kill(-1) alcanza a mas de 64 procesos
        int pp[2];
        if (pipe(pp) != 0)
          _exit(20);
        int nk = 100, started = 0;
        for (int i = 0; i < nk; i++) {
          pid_t k = fork();
          if (k == 0) {
            close(pp[0]);
            for (;;)
              sleep(1);
          }
          if (k > 0)
            started++;
        }
        if (started != nk)
          _exit(21);
        close(pp[0]);
        close(pp[1]);
        usleep(20000);
        if (kill(-1, SIGTERM) != 0)
          _exit(22);
        int killed = 0;
        for (int i = 0; i < nk; i++) {
          int ws = 0;
          if (waitpid(-1, &ws, 0) > 0 && WIFSIGNALED(ws) && WTERMSIG(ws) == SIGTERM)
            killed++;
        }
        if (killed != nk)
          _exit(23);
        // (b) tgkill y kill de un hijo al init: se ignoran (sin manejador)
        pid_t t = fork();
        if (t == 0) {
          syscall(SYS_tgkill, 1, 1, SIGTERM);
          kill(1, SIGTERM);
          _exit(0);
        }
        waitpid(t, NULL, 0);
        // (c) bloqueada: no se descarta, queda pendiente
        sigset_t bs, ps;
        sigemptyset(&bs);
        sigaddset(&bs, SIGUSR1);
        sigprocmask(SIG_BLOCK, &bs, NULL);
        t = fork();
        if (t == 0) {
          kill(1, SIGUSR1);
          _exit(0);
        }
        waitpid(t, NULL, 0);
        sigemptyset(&ps);
        sigpending(&ps);
        if (!sigismember(&ps, SIGUSR1))
          _exit(24);
        // (d) grupo con el lider ya recogido
        int gp[2];
        if (pipe(gp) != 0)
          _exit(25);
        pid_t a = fork();
        if (a == 0) {
          close(gp[0]);
          setpgid(0, 0);
          pid_t b = fork();
          if (b == 0) {
            write(gp[1], "x", 1);
            for (;;)
              sleep(1);
          }
          usleep(50000);
          _exit(b > 0 ? 0 : 1);
        }
        close(gp[1]);
        char c2;
        read(gp[0], &c2, 1);
        waitpid(a, NULL, 0); // el lider se recoge; queda su hijo en el grupo
        pid_t bb = -1;
        for (pid_t q = a + 1; q < a + 4 && bb < 0; q++)
          if (kill(q, 0) == 0)
            bb = q;
        if (bb < 0 || getpgid(bb) != a)
          _exit(26);
        if (kill(-a, 0) != 0)
          _exit(27);
        if (kill(-a, SIGKILL) != 0)
          _exit(28);
        int ws = 0;
        if (waitpid(-a, &ws, 0) != bb || !WIFSIGNALED(ws))
          _exit(29);
        _exit(0);
      }
      int cst = 0;
      if (waitpid((pid_t)c, &cst, 0) != (pid_t)c)
        _exit(50);
      _exit(WIFEXITED(cst) ? WEXITSTATUS(cst) : 99);
    }
    rc = wait_child(pid, &sg);
    CHECK(rc == 0, "espacio de PID: kill(-1) >64, init ignora tgkill, bloqueadas pendientes, grupo sin lider rc=%d sig=%d", rc, sg);
  }

  // 4) UTS: el nombre de host del espacio no se filtra al host.
  char host0[64] = "", host1[64] = "";
  gethostname(host0, sizeof(host0));
  pid = fork();
  if (pid == 0) {
    if (setuid(1000) != 0)
      _exit(10);
    if (unshare(CLONE_NEWUSER | CLONE_NEWUTS) != 0)
      _exit(11);
    if (sethostname("celda", 5) != 0)
      _exit(12);
    char h[64];
    gethostname(h, sizeof(h));
    _exit(strcmp(h, "celda") == 0 ? 0 : 13);
  }
  rc = wait_child(pid, &sg);
  gethostname(host1, sizeof(host1));
  CHECK(rc == 0 && strcmp(host0, host1) == 0, "UTS aislado (rc=%d '%s'->'%s')", rc, host0, host1);

  // 5) IPC: la clave SysV creada fuera no existe dentro.
  int shm = shmget(0x5ec70001, 4096, IPC_CREAT | 0600);
  pid = fork();
  if (pid == 0) {
    if (setuid(1000) != 0)
      _exit(10);
    if (unshare(CLONE_NEWUSER | CLONE_NEWIPC) != 0)
      _exit(11);
    int r = shmget(0x5ec70001, 0, 0);
    _exit((r < 0 && errno == ENOENT) ? 0 : 12);
  }
  rc = wait_child(pid, &sg);
  if (shm >= 0)
    shmctl(shm, IPC_RMID, NULL);
  CHECK(shm >= 0 && rc == 0, "IPC aislado (shm=%d rc=%d)", shm, rc);

  // 6) El padre (root) escribe el mapa del hijo; el hijo cambia de uid dentro.
  int go[2], ok[2];
  if (pipe(go) != 0 || pipe(ok) != 0)
    exit(2);
  pid = fork();
  if (pid == 0) {
    close(go[1]);
    close(ok[0]);
    if (unshare(CLONE_NEWUSER) != 0)
      _exit(10);
    if (write(ok[1], "x", 1) != 1)
      _exit(11);
    char c;
    if (read(go[0], &c, 1) != 1)
      _exit(12);
    if (getuid() != 0)
      _exit(13); // 0 -> 0 (raiz del host, rango 0..9)
    if (setuid(3) != 0 || getuid() != 3)
      _exit(14);
    if (setuid(11) == 0)
      _exit(15); // fuera del mapa 0..9
    struct stat st;
    char p[64];
    snprintf(p, sizeof(p), "/tmp/userns-%d", getppid());
    if (stat(p, &st) != 0 || st.st_uid != 3)
      _exit(16);
    _exit(0);
  }
  close(go[0]);
  close(ok[1]);
  char c0;
  if (read(ok[0], &c0, 1) == 1) {
    char p[64];
    snprintf(p, sizeof(p), "/proc/%d/uid_map", (int)pid);
    int w1 = wr(p, "0 0 10\n");
    snprintf(p, sizeof(p), "/proc/%d/setgroups", (int)pid);
    wr(p, "deny\n");
    snprintf(p, sizeof(p), "/proc/%d/gid_map", (int)pid);
    wr(p, "0 0 10\n");
    snprintf(p, sizeof(p), "/tmp/userns-%d", (int)getpid());
    int fd = open(p, O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) {
      fchown(fd, 3, 3);
      close(fd);
    }
    if (write(go[1], "g", 1) != 1)
      w1 = -1;
    rc = wait_child(pid, &sg);
    unlink(p);
    CHECK(w1 == 0 && rc == 0, "mapa escrito por el padre y setuid dentro (w=%d rc=%d)", w1, rc);
  } else {
    CHECK(0, "mapa por el padre: el hijo no arranco");
  }
  close(go[1]);
  close(ok[0]);

  // 7) Espacios anidados.
  pid = fork();
  if (pid == 0) {
    if (setgid(1000) != 0 || setuid(1000) != 0)
      _exit(10);
    if (unshare(CLONE_NEWUSER) != 0 || self_map(1000) != 0)
      _exit(11);
    if (unshare(CLONE_NEWUSER) != 0)
      _exit(12);
    if (getuid() != 65534)
      _exit(13);
    if (wr("/proc/self/setgroups", "deny\n") != 0 ||
        wr("/proc/self/gid_map", "0 0 1\n") != 0 ||
        wr("/proc/self/uid_map", "0 0 1\n") != 0)
      _exit(14);
    _exit(getuid() == 0 ? 0 : 15);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "userns anidado (rc=%d)", rc);

  // 8) Mount/cgroup namespaces: aceptados dentro de un userns.
  pid = fork();
  if (pid == 0) {
    if (setuid(1000) != 0)
      _exit(10);
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWCGROUP) != 0)
      _exit(11);
    _exit(0);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "unshare NEWNS|NEWCGROUP dentro de userns (rc=%d)", rc);

  // 9) Sin userns, un no-root no puede crear otros espacios.
  pid = fork();
  if (pid == 0) {
    if (setuid(1000) != 0)
      _exit(10);
    if (unshare(CLONE_NEWNET) == 0 || errno != EPERM)
      _exit(11);
    if (unshare(CLONE_NEWUTS) == 0 || errno != EPERM)
      _exit(12);
    _exit(0);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "no-root sin userns no crea NEWNET/NEWUTS (rc=%d)", rc);

  // 10) chroot clasico de root a un directorio.
  mkdir("/tmp/jail-s7", 0755);
  int jf = open("/tmp/jail-s7/dentro", O_CREAT | O_WRONLY, 0644);
  if (jf >= 0)
    close(jf);
  pid = fork();
  if (pid == 0) {
    if (chroot("/tmp/jail-s7") != 0)
      _exit(10);
    if (chdir("/") != 0)
      _exit(11);
    if (open("/dentro", O_RDONLY) < 0)
      _exit(12);
    if (open("/etc/passwd", O_RDONLY) >= 0)
      _exit(13);
    if (open("/../../../etc/passwd", O_RDONLY) >= 0)
      _exit(14);
    char cw[64];
    if (!getcwd(cw, sizeof(cw)) || strcmp(cw, "/") != 0)
      _exit(15);
    if (mkdir("/sub", 0755) != 0)
      _exit(16);
    if (chdir("/sub") != 0)
      _exit(17);
    if (!getcwd(cw, sizeof(cw)) || strcmp(cw, "/sub") != 0)
      _exit(18);
    if (chdir("../../..") != 0)
      _exit(19);
    if (!getcwd(cw, sizeof(cw)) || strcmp(cw, "/") != 0)
      _exit(20);
    _exit(0);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "chroot jaula de root (rc=%d)", rc);
  rmdir("/tmp/jail-s7/sub");
  unlink("/tmp/jail-s7/dentro");
  rmdir("/tmp/jail-s7");

  // 11) La sonda de los lanzadores (aurora-sandbox probe) da luz verde.
  pid = fork();
  if (pid == 0) {
    execl("/usr/bin/aurora-sandbox", "aurora-sandbox", "probe", "-q", (char *)NULL);
    _exit(127);
  }
  rc = wait_child(pid, &sg);
  CHECK(rc == 0, "aurora-sandbox probe (rc=%d sig=%d)", rc, sg);
}

// Los huérfanos pasan al pid 1, que tiene que ser init (quien los recoge) y no
// un driver .aur: si no, quedan zombis para siempre.
static void test_huerfanos(void) {
  char comm[32] = "";
  int fd = open("/proc/1/comm", O_RDONLY);
  if (fd >= 0) {
    ssize_t n = read(fd, comm, sizeof(comm) - 1);
    if (n > 0)
      comm[n] = 0;
    close(fd);
  }
  comm[strcspn(comm, "\n")] = 0;
  CHECK(strcmp(comm, "init") == 0, "el pid 1 es init (es '%s')", comm);
  int p[2];
  if (pipe(p) != 0)
    return;
  pid_t pid = fork();
  if (pid == 0) {
    pid_t yo = getpid();
    if (fork() == 0) {
      for (int i = 0; i < 1000 && getppid() == yo; i++)
        usleep(1000);
      int pp = getppid();
      _exit(write(p[1], &pp, sizeof(pp)) != sizeof(pp));
    }
    _exit(0);
  }
  close(p[1]);
  waitpid(pid, NULL, 0);
  int pp = -1;
  if (read(p[0], &pp, sizeof(pp)) != sizeof(pp))
    pp = -1;
  close(p[0]);
  CHECK(pp == 1, "un huerfano pasa al pid 1 (ppid=%d)", pp);
  CHECK(kill(1, SIGUSR1) == 0 && kill(1, 0) == 0, "init ignora senales sin manejador");
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "child") == 0)
    return child_main();
  if (argc > 1 && strcmp(argv[1], "seccomp-exec") == 0) {
    errno = 0;
    return syscall(SYS_getppid) == -1 ? 0 : 1; // el filtro sobrevive a execve
  }
  if (argc > 1 && strcmp(argv[1], "euid") == 0) {
    printf("%d\n", (int)geteuid());
    return 0;
  }
  const char *self = argv[0][0] == '/' ? argv[0] : "/proc/self/exe";
  setvbuf(stdout, NULL, _IOLBF, 0);
  printf("SEC-TEST: inicio uid=%d\n", (int)getuid());
  test_huerfanos();
  test_random();
  test_aslr(self);
  test_mmap_min();
  test_kptr();
  test_dmesg();
  test_umip();
  test_mounts(self);
  test_firewall();
  test_seccomp(self);
  test_userns(self);
  printf("SEC-TEST: %d correctas, %d fallos\n", g_pass, g_fail);
  printf("SEC-TEST: %s\n", g_fail ? "FAIL" : "PASS");
  return g_fail ? 1 : 0;
}
