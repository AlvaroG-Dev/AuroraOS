// aurora-sandbox — comprueba y activa el aislamiento que usan Firefox/Chromium.
//   aurora-sandbox probe [-q]   ¿ofrece el kernel userns+chroot+seccomp?
//   aurora-sandbox on|off       (des)activa el sandbox de Firefox (/etc/aurora/sandbox)
//   aurora-sandbox status
// Sin dependencias: lo usa el lanzador /usr/bin/firefox antes de arrancar.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

#define FLAG_FILE "/etc/aurora/sandbox"

static int quiet;
#define SAY(...)                                                               \
  do {                                                                         \
    if (!quiet)                                                                \
      printf(__VA_ARGS__);                                                     \
  } while (0)

static int wr(const char *path, const char *s) {
  int fd = open(path, O_WRONLY);
  if (fd < 0)
    return -1;
  ssize_t n = write(fd, s, strlen(s));
  close(fd);
  return n == (ssize_t)strlen(s) ? 0 : -1;
}

// Cada comprobacion en un hijo: si algo mata o falla, el padre lo ve.
static int step(const char *name, int (*fn)(void)) {
  pid_t p = fork();
  if (p == 0) {
    int r = fn();
    _exit(r ? (r | ((errno & 0x1f) << 3)) : 0);
  }
  int st = 0;
  waitpid(p, &st, 0);
  int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
  if (ok)
    SAY("  %-34s ok\n", name);
  else
    SAY("  %-34s FALLA (%s %d, errno %d)\n", name, WIFEXITED(st) ? "codigo" : "senal",
        WIFEXITED(st) ? (WEXITSTATUS(st) & 7) : WTERMSIG(st),
        WIFEXITED(st) ? (WEXITSTATUS(st) >> 3) : 0);
  return ok;
}

static int t_userns(void) {
  if (unshare(CLONE_NEWUSER) != 0)
    return 1;
  return 0;
}

static int t_map(void) {
  uid_t u = getuid();
  gid_t g = getgid();
  if (unshare(CLONE_NEWUSER) != 0)
    return 1;
  char b[64];
  if (wr("/proc/self/setgroups", "deny\n") != 0)
    return 2;
  snprintf(b, sizeof(b), "0 %u 1\n", (unsigned)g);
  if (wr("/proc/self/gid_map", b) != 0)
    return 3;
  snprintf(b, sizeof(b), "0 %u 1\n", (unsigned)u);
  if (wr("/proc/self/uid_map", b) != 0)
    return 4;
  return getuid() == 0 ? 0 : 5;
}

static int t_chroot(void) {
  uid_t u = getuid(); // antes de unshare: dentro, sin mapa, valdrian 65534
  gid_t g = getgid();
  if (unshare(CLONE_NEWUSER) != 0)
    return 1;
  char b[64];
  wr("/proc/self/setgroups", "deny\n");
  snprintf(b, sizeof(b), "0 %u 1\n", (unsigned)g);
  wr("/proc/self/gid_map", b);
  snprintf(b, sizeof(b), "0 %u 1\n", (unsigned)u);
  if (wr("/proc/self/uid_map", b) != 0)
    return 2;
  if (chroot("/proc/self/fdinfo") != 0)
    return 3;
  if (chdir("/") != 0)
    return 4;
  return open("/etc/passwd", O_RDONLY) < 0 ? 0 : 5;
}

static int t_clone(void) {
  long c = syscall(SYS_clone, CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | SIGCHLD,
                   0, 0, 0, 0);
  if (c < 0)
    return 1;
  if (c == 0)
    _exit(getpid() == 1 ? 0 : 3); // en un espacio de PID nuevo somos el pid 1
  int st;
  waitpid((pid_t)c, &st, 0);
  return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : 2;
}

static int t_seccomp(void) {
  struct sock_filter f[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {.len = sizeof(f) / sizeof(f[0]), .filter = f};
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
    return 1;
  if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC,
              &prog) != 0)
    return 2;
  errno = 0;
  if (syscall(SYS_getppid) != -1 || errno != EPERM)
    return 3;
  return getpid() > 0 ? 0 : 4;
}

static int probe(void) {
  SAY("Sonda del aislamiento (kernel de Aurora):\n");
  int ok = 1;
  ok &= step("espacio de usuario (unshare)", t_userns);
  ok &= step("uid_map/gid_map/setgroups", t_map);
  ok &= step("chroot(/proc/self/fdinfo)", t_chroot);
  ok &= step("clone NEWUSER|NEWPID|NEWNET", t_clone);
  ok &= step("seccomp filtro + TSYNC", t_seccomp);
  SAY("%s\n", ok ? "Resultado: el kernel ofrece todo lo necesario." : "Resultado: falta algo; los navegadores deben usar --no-sandbox.");
  return ok ? 0 : 1;
}

int main(int argc, char **argv) {
  const char *cmd = argc > 1 ? argv[1] : "status";
  for (int i = 2; i < argc; i++)
    if (!strcmp(argv[i], "-q"))
      quiet = 1;
  if (!strcmp(cmd, "probe"))
    return probe();
  if (!strcmp(cmd, "on")) {
    quiet = 1;
    if (probe() != 0) {
      fprintf(stderr, "aurora-sandbox: el kernel no ofrece lo necesario; no se activa\n");
      return 1;
    }
    mkdir("/etc/aurora", 0755);
    int fd = open(FLAG_FILE, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) {
      perror(FLAG_FILE);
      return 1;
    }
    close(fd);
    puts("Sandbox de Firefox activado (reinicia Firefox).");
    return 0;
  }
  if (!strcmp(cmd, "off")) {
    unlink(FLAG_FILE);
    puts("Sandbox de Firefox desactivado.");
    return 0;
  }
  if (!strcmp(cmd, "status")) {
    printf("Sandbox de Firefox: %s\n", access(FLAG_FILE, F_OK) == 0 ? "activado" : "desactivado");
    return 0;
  }
  fprintf(stderr, "uso: aurora-sandbox probe [-q] | on | off | status\n");
  return 2;
}
