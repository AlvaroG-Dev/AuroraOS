// /proc/<pid>/root de un proceso en otro espacio de montaje: como en Linux, se
// ve SU raiz (flatpak-portal lee asi /.flatpak-info de quien le llama).
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_fail;
static void check(const char *what, int ok) {
  printf("PROCROOT %s %s\n", ok ? "ok  " : "FALLO", what);
  g_fail += !ok;
}

static void put(const char *path, const char *v) {
  int fd = open(path, O_WRONLY);
  if (fd >= 0) {
    (void)!write(fd, v, strlen(v));
    close(fd);
  }
}

// Espacio de montaje propio como lo hace bubblewrap sin privilegios.
static int own_ns(void) {
  unsigned uid = getuid(), gid = getgid();
  char m[64];
  if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
    return unshare(CLONE_NEWNS);
  put("/proc/self/setgroups", "deny");
  snprintf(m, sizeof(m), "%u %u 1", uid, uid);
  put("/proc/self/uid_map", m);
  snprintf(m, sizeof(m), "%u %u 1", gid, gid);
  put("/proc/self/gid_map", m);
  return 0;
}

static int reads(int dirfd, const char *path) {
  char b[16] = {0};
  int fd = openat(dirfd, path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return 0;
  ssize_t n = read(fd, b, sizeof(b) - 1);
  close(fd);
  return n == 5 && !strcmp(b, "jaula");
}

static int runs_as_root(const char *path) {
  pid_t p = fork();
  int st = 0;
  if (p == 0) {
    execl(path, path, "euid", NULL);
    _exit(1);
  }
  waitpid(p, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// Lo que monta otro usuario en su espacio (un FUSE puede decir "root, 4755") no
// da privilegios a quien lo mira por /proc/<pid>/root, y su solo-lectura vale.
#define D "/mnt/procroot-d"
static void sin_privilegios(void) {
  char p[128];
  int up[2], down[2], s = open("/proc/self/exe", O_RDONLY);
  int d = open("/mnt/procroot-suid", O_WRONLY | O_CREAT | O_TRUNC, 0755);
  char b[4096], c = 0;
  ssize_t k;
  while ((k = read(s, b, sizeof(b))) > 0)
    (void)!write(d, b, k);
  close(d);
  close(s);
  mkdir(D, 0755);
  close(open(D "/f", O_WRONLY | O_CREAT, 0644));
  if (chmod("/mnt/procroot-suid", 04755) || chown(D, 1000, 1000) ||
      chown(D "/f", 1000, 1000) || pipe(up) || pipe(down))
    _exit(1);
  if (setgid(1000) || setuid(1000))
    _exit(1);
  pid_t pid = fork();
  if (pid == 0) {
    c = own_ns() == 0 && mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0 &&
        mount(D, D, NULL, MS_BIND, NULL) == 0 &&
        mount(NULL, D, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) == 0;
    write(up[1], &c, 1);
    read(down[0], &c, 1);
    _exit(0);
  }
  read(up[0], &c, 1);
  check("uid 1000: el hijo monta en su espacio", c == 1);
  check("setuid por su ruta normal si da root", runs_as_root("/mnt/procroot-suid") == 42);
  snprintf(p, sizeof(p), "/proc/%d/root/mnt/procroot-suid", pid);
  check("por /proc/<pid>/root corre sin privilegios", runs_as_root(p) == 7);
  check("chmod directo", chmod(D "/f", 0600) == 0);
  snprintf(p, sizeof(p), "/proc/%d/root" D "/f", pid);
  check("chmod por /proc/<pid>/root da EROFS", chmod(p, 0644) != 0 && errno == EROFS);
  check("truncate tambien", truncate(p, 0) != 0 && errno == EROFS);
  check("y abrir para escribir", open(p, O_WRONLY) < 0 && errno == EROFS);
  write(down[1], &c, 1);
  waitpid(pid, NULL, 0);
  fflush(stdout);
  _exit(g_fail);
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "euid"))
    return geteuid() == 0 ? 42 : 7;
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (getuid() == 0 && mount("tmpfs", "/mnt", "tmpfs", 0, "mode=755") == 0) { // sin nosuid
    pid_t t = fork();
    int st = 0;
    if (t == 0)
      sin_privilegios();
    waitpid(t, &st, 0);
    g_fail += WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    umount("/mnt");
  }
  int up[2], down[2];
  if (pipe(up) || pipe(down))
    return 1;
  pid_t pid = fork();
  if (pid == 0) {
    char c = 0;
    if (own_ns() == 0 &&
        mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0 &&
        mount("tmpfs", "/tmp", "tmpfs", 0, NULL) == 0) {
      int fd = open("/tmp/marca", O_WRONLY | O_CREAT, 0600);
      c = fd >= 0 && write(fd, "jaula", 5) == 5;
    }
    write(up[1], &c, 1);
    read(down[0], &c, 1);
    _exit(0);
  }
  char c = 0, p[128], l[64] = {0};
  read(up[0], &c, 1);
  check("el hijo monta su /tmp", c == 1);
  check("nosotros no lo vemos", access("/tmp/marca", F_OK) != 0);

  snprintf(p, sizeof(p), "/proc/%d/root/tmp/marca", pid);
  check("se lee por /proc/<pid>/root/...", reads(AT_FDCWD, p));

  snprintf(p, sizeof(p), "/proc/%d/root", pid);
  int root = open(p, O_RDONLY | O_NONBLOCK | O_DIRECTORY | O_CLOEXEC);
  check("abre la raiz como directorio", root >= 0);
  check("y openat dentro de ella", root >= 0 && reads(root, "tmp/marca"));
  struct stat st;
  check("fstatat dentro de ella",
        root >= 0 && fstatat(root, "tmp/marca", &st, 0) == 0 && st.st_size == 5);
  ssize_t n = readlink(p, l, sizeof(l) - 1);
  check("readlink sigue diciendo /", n == 1 && l[0] == '/');

  write(down[1], &c, 1);
  waitpid(pid, NULL, 0);
  printf("PROCROOT-TEST: %d fallos\n", g_fail);
  return g_fail != 0;
}
