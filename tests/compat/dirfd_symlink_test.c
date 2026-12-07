// dirfd_symlink_test: lo que hace Wine al buscar una DLL en el prefijo
// (open del directorio, openat/fstatat/getdents relativos al dirfd) a traves
// de dosdevices/c: -> ../drive_c, dentro de un bind (/tmp y /data con la raiz
// en el medio). Uso: dirfd_symlink_test <dir-base>
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int fails;
#define CHK(c, ...) do { if (c) printf("DFS ok   " __VA_ARGS__); else { fails++; printf("DFS FALLA (errno %d) ", errno); printf(__VA_ARGS__); } printf("\n"); } while (0)

static int has_entry(int dfd, const char *name) {
  char buf[4096];
  int fd = openat(dfd, ".", O_RDONLY | O_DIRECTORY);
  if (fd < 0) return -1;
  long n;
  int found = 0;
  while ((n = syscall(SYS_getdents64, fd, buf, sizeof buf)) > 0)
    for (long o = 0; o < n;) {
      struct dirent64 *d = (struct dirent64 *)(buf + o);
      if (!strcmp(d->d_name, name)) found = 1;
      o += d->d_reclen;
    }
  close(fd);
  return found;
}

static void run(const char *base) {
  char p[512];
  printf("DFS --- %s\n", base);
  snprintf(p, sizeof p, "%s/dosdevices", base);
  int dd = open(p, O_RDONLY | O_DIRECTORY);
  CHK(dd >= 0, "open %s", p);
  struct stat st;
  CHK(fstatat(dd, "c:", &st, 0) == 0 && S_ISDIR(st.st_mode), "fstatat(dosdevices, c:) dir");
  CHK(fstatat(dd, "c:", &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode), "fstatat nofollow c: lnk");
  int c = openat(dd, "c:", O_RDONLY | O_DIRECTORY);
  CHK(c >= 0, "openat(dosdevices, c:)");
  int w = openat(c, "windows", O_RDONLY | O_DIRECTORY);
  CHK(w >= 0, "openat(c:, windows)");
  int s = openat(w, "system32", O_RDONLY | O_DIRECTORY);
  CHK(s >= 0, "openat(windows, system32)");
  CHK(fstatat(s, "kernel32.dll", &st, 0) == 0, "fstatat(system32, kernel32.dll)");
  int f = openat(s, "kernel32.dll", O_RDONLY);
  CHK(f >= 0, "openat(system32, kernel32.dll)");
  CHK(has_entry(s, "kernel32.dll") == 1, "getdents(system32) lista kernel32.dll");
  CHK(has_entry(dd, "c:") == 1, "getdents(dosdevices) lista c:");
  CHK(openat(dd, "c:/windows/system32/kernel32.dll", O_RDONLY) >= 0, "openat(dosdevices, c:/windows/...)");
  CHK(openat(dd, "z:/usr/lib/wine/x86_64-windows/kernel32.dll", O_RDONLY) >= 0, "openat(dosdevices, z:/usr/lib/wine/...)");
  snprintf(p, sizeof p, "%s/dosdevices/c:/windows/system32/kernel32.dll", base);
  CHK(open(p, O_RDONLY) >= 0, "open %s", p);
  CHK(fchdir(s) == 0 && open("kernel32.dll", O_RDONLY) >= 0, "fchdir(system32) + open relativo");
  char cwd[512];
  CHK(getcwd(cwd, sizeof cwd) != NULL, "getcwd = %s", cwd);
  CHK(chdir(base) == 0 && open("dosdevices/c:/windows/system32/kernel32.dll", O_RDONLY) >= 0, "chdir(base) + open relativo por c:");
}

int main(int argc, char **argv) {
  const char *b = argc > 1 ? argv[1] : "/tmp/dfs";
  char p[512];
  snprintf(p, sizeof p, "mkdir -p %s/dosdevices %s/drive_c/windows/system32 && echo x > %s/drive_c/windows/system32/kernel32.dll && ln -sfn ../drive_c %s/dosdevices/c: && ln -sfn / %s/dosdevices/z:", b, b, b, b, b);
  if (system(p) != 0) printf("DFS no se pudo preparar %s\n", b);
  run(b);
  snprintf(p, sizeof p, "/oldroot%s", b);
  if (access(p, F_OK) == 0) run(p);
  printf("DFS %d fallos\nDFS-DONE\n", fails);
  return fails != 0;
}
