// Espacios de montaje como los usa bubblewrap (Flatpak): userns + mountns sin
// privilegios, tmpfs como base, dos pivot_root, binds de directorios y ficheros,
// remount ro, /proc y devpts propios, y un socket AF_UNIX visto por un bind.
//   gcc -O2 -static -o mntns_test tests/compat/mntns_test.c && ./mntns_test
// (como usuario normal y como root)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define OK(cond, name)                                                          \
  do {                                                                          \
    int ok_ = (cond);                                                           \
    printf("MNTNS %s %s", ok_ ? "ok  " : "FAIL", name);                         \
    if (!ok_)                                                                   \
      printf(" (errno=%d %s)", errno, strerror(errno));                         \
    printf("\n");                                                               \
    fails += !ok_;                                                              \
  } while (0)

static int put(const char *path, const char *txt) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0)
    return -1;
  ssize_t n = write(fd, txt, strlen(txt));
  close(fd);
  return n == (ssize_t)strlen(txt) ? 0 : -1;
}
static int has(const char *path, const char *txt) {
  char b[65536] = "";
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return 0;
  size_t o = 0;
  ssize_t n;
  while (o < sizeof(b) - 1 && (n = read(fd, b + o, sizeof(b) - 1 - o)) > 0)
    o += (size_t)n;
  close(fd);
  b[o] = 0;
  return strstr(b, txt) != NULL;
}

static int sandbox(uid_t uid, gid_t gid) {
  int hostproc = open("/proc", O_PATH); // como bubblewrap: antes del unshare
  if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) {
    OK(0, "unshare user+mnt");
    return 1;
  }
  char m[64];
  put("/proc/self/setgroups", "deny");
  snprintf(m, sizeof(m), "%u %u 1", uid, uid);
  OK(put("/proc/self/uid_map", m) == 0, "uid_map");
  snprintf(m, sizeof(m), "%u %u 1", gid, gid);
  OK(put("/proc/self/gid_map", m) == 0, "gid_map");

  OK(mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL) == 0, "mount MS_SLAVE /");
  OK(mount("tmpfs", "/tmp", "tmpfs", MS_NODEV | MS_NOSUID, "mode=0755") == 0, "tmpfs base");
  OK(chdir("/tmp") == 0, "chdir base");
  mkdir("newroot", 0755);
  OK(mount("newroot", "newroot", NULL, MS_BIND | MS_REC, NULL) == 0, "bind newroot");
  mkdir("oldroot", 0755);
  int procfd = open("/proc", O_PATH);
  OK(syscall(SYS_pivot_root, "/tmp", "oldroot") == 0, "pivot_root base");
  OK(chdir("/") == 0, "chdir /");
  // La raiz nueva se monto encima de /tmp: lo de debajo es del arbol viejo.
  OK(has("/oldroot/tmp/mntns-host", "en el tmp"), "/tmp tapado sigue en oldroot");
  OK(openat(procfd, "self/status", O_RDONLY) >= 0, "dirfd abierto antes del pivot");
  OK(openat(hostproc, "self/mountinfo", O_RDONLY) >= 0, "dirfd abierto antes del unshare");

  mkdir("/newroot/usr", 0755);
  OK(mount("/oldroot/usr", "/newroot/usr", NULL, MS_BIND | MS_REC, NULL) == 0, "bind /usr");
  OK(mount("none", "/newroot/usr", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID, NULL) == 0,
     "remount ro");
  symlink("usr/bin", "/newroot/bin");
  symlink("usr/lib", "/newroot/lib");
  symlink("usr/lib64", "/newroot/lib64");
  mkdir("/newroot/proc", 0755);
  OK(mount("proc", "/newroot/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0, "mount proc");
  mkdir("/newroot/dev", 0755);
  OK(mount("tmpfs", "/newroot/dev", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") == 0, "tmpfs dev");
  put("/newroot/dev/null", "");
  OK(mount("/oldroot/dev/null", "/newroot/dev/null", NULL, MS_BIND, NULL) == 0, "bind fichero (null)");
  mkdir("/newroot/dev/pts", 0755);
  OK(mount("devpts", "/newroot/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC,
           "newinstance,ptmxmode=0666,mode=620") == 0, "mount devpts");
  mkdir("/newroot/app", 0755);
  OK(mount("/oldroot/var/tmp/mntns-app", "/newroot/app", NULL, MS_BIND | MS_REC, NULL) == 0, "bind app");
  mkdir("/newroot/run", 0755);
  put("/newroot/run/sock", "");
  OK(mount("/oldroot/var/tmp/mntns-sock", "/newroot/run/sock", NULL, MS_BIND, NULL) == 0, "bind socket");
  put("/newroot/info", "[Application]\n");
  // Como bwrap --ro-bind-data: fichero temporal, bind, y se borra el temporal.
  put("/bindfile", "datos del bind\n");
  put("/newroot/conf", "");
  OK(mount("/bindfile", "/newroot/conf", NULL, MS_BIND, NULL) == 0, "bind del temporal");
  OK(unlink("/bindfile") == 0, "borrar el temporal");

  OK(mount("oldroot", "oldroot", NULL, MS_REC | MS_PRIVATE, NULL) == 0, "oldroot private");
  OK(umount2("oldroot", MNT_DETACH) == 0, "umount oldroot");
  int oldfd = open("/", O_DIRECTORY | O_RDONLY);
  OK(chdir("/newroot") == 0, "chdir newroot");
  OK(syscall(SYS_pivot_root, ".", ".") == 0, "pivot_root . .");
  OK(fchdir(oldfd) == 0, "fchdir oldroot");
  OK(umount2(".", MNT_DETACH) == 0, "umount . .");
  OK(chdir("/") == 0, "chdir / final");

  OK(openat(hostproc, "self/status", O_RDONLY) >= 0, "dirfd de /proc tras soltar la raiz vieja");
  OK(has("/app/hola", "desde fuera"), "fichero del bind");
  OK(has("/info", "[Application]"), "fichero del tmpfs base");
  OK(has("/conf", "datos del bind"), "bind de fichero borrado sigue legible");
  OK(access("/usr/bin/env", X_OK) == 0, "/usr visible");
  OK(put("/usr/mntns-x", "x") != 0 && errno == EROFS, "/usr es ro");
  OK(access("/oldroot", F_OK) != 0 && access("/newroot", F_OK) != 0, "sin restos");
  OK(access("/var", F_OK) != 0 && access("/etc", F_OK) != 0, "el host no se ve");
  OK(has("/proc/self/mountinfo", " /app "), "mountinfo propio");
  int nfd = open("/dev/null", O_WRONLY);
  OK(nfd >= 0 && write(nfd, "a", 1) == 1, "/dev/null");

  int s = socket(AF_UNIX, SOCK_STREAM, 0);
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  strcpy(a.sun_path, "/run/sock");
  OK(connect(s, (struct sockaddr *)&a, sizeof(a)) == 0, "socket por el bind");
  if (write(s, "!", 1) != 1)
    fails++;
  put("/app/desde-dentro", "si");
  // Segundo userns dentro del primero (bubblewrap): gid_map sin repetir
  // "setgroups deny", que se hereda.
  OK(unshare(CLONE_NEWUSER) == 0, "userns anidado");
  snprintf(m, sizeof(m), "%u %u 1", uid, uid);
  OK(put("/proc/self/uid_map", m) == 0, "uid_map anidado");
  snprintf(m, sizeof(m), "%u %u 1", gid, gid);
  OK(put("/proc/self/gid_map", m) == 0, "gid_map anidado");
  return fails;
}

int main(void) {
  uid_t uid = getuid();
  gid_t gid = getgid();
  mkdir("/var/tmp/mntns-app", 0755);
  if (uid == 0 && chown("/var/tmp/mntns-app", 0, 0) != 0)
    perror("chown");
  put("/var/tmp/mntns-app/hola", "desde fuera\n");
  put("/tmp/mntns-host", "en el tmp\n");
  unlink("/var/tmp/mntns-app/desde-dentro");
  unlink("/var/tmp/mntns-sock");
  int ls = socket(AF_UNIX, SOCK_STREAM, 0);
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  strcpy(a.sun_path, "/var/tmp/mntns-sock");
  OK(bind(ls, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(ls, 4) == 0, "socket fuera");
  // En tmpfs (como el de Wayland): abrirlo con O_PATH vale, sin O_PATH no.
  struct sockaddr_un t = {.sun_family = AF_UNIX};
  strcpy(t.sun_path, "/tmp/mntns-sock-tmp");
  unlink(t.sun_path);
  int ts = socket(AF_UNIX, SOCK_STREAM, 0);
  OK(bind(ts, (struct sockaddr *)&t, sizeof(t)) == 0, "socket en tmpfs");
  OK(open(t.sun_path, O_PATH) >= 0, "O_PATH sobre un socket");
  OK(open(t.sun_path, O_RDONLY) < 0 && errno == ENXIO, "sin O_PATH da ENXIO");
  OK(listen(ts, 1) == 0, "listen en tmpfs");
  unlink("/tmp/mntns-sock-enlace");
  struct sockaddr_un l = {.sun_family = AF_UNIX};
  strcpy(l.sun_path, "/tmp/mntns-sock-enlace");
  int cs = socket(AF_UNIX, SOCK_STREAM, 0);
  OK(symlink(t.sun_path, l.sun_path) == 0 &&
         connect(cs, (struct sockaddr *)&l, sizeof(l)) == 0,
     "connect por un enlace");

  fflush(stdout);
  pid_t p = fork();
  if (p == 0) {
    int r = sandbox(uid, gid);
    fflush(stdout);
    _exit(r ? 1 : 0);
  }
  int st = 0;
  waitpid(p, &st, 0);
  OK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "sandbox");
  // Fuera nada ha cambiado.
  OK(access("/etc/passwd", F_OK) == 0 && access("/usr/bin/env", X_OK) == 0, "host intacto");
  OK(has("/var/tmp/mntns-app/desde-dentro", "si"), "escritura visible fuera");
  OK(!has("/proc/self/mountinfo", " /app "), "mounts privados");
  printf("MNTNS-TEST: %d fallos\n", fails);
  return fails != 0;
}
