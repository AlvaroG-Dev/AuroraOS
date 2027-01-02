// FIONREAD en tuberías, terminal (pty) y sockets TCP/UDP, y la fecha de un enlace y de su destino.
// gcc -static -o fionread_test fionread_test.c; vale en Linux y en Aurora.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
static int bad;
static void is(const char *n, int got, int want) { bad += got != want; printf("%s %s: %d (esperado %d)\n", got == want ? "OK   " : "FALLO", n, got, want); }
static int avail(int fd) { int n = -1; usleep(50000); return ioctl(fd, FIONREAD, &n) ? -1 : n; }
int main(void) {
  int p[2]; char b[8];
  pipe(p); is("tuberia vacia", avail(p[0]), 0);
  write(p[1], "hola", 4); is("tuberia", avail(p[0]), 4);
  read(p[0], b, 1); close(p[1]); is("tuberia sin escritor", avail(p[0]), 3);
  int m = posix_openpt(O_RDWR | O_NOCTTY); grantpt(m); unlockpt(m);
  int s = open(ptsname(m), O_RDWR | O_NOCTTY);
  write(m, "abc\n", 4); is("terminal", avail(s), 4);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}; socklen_t l = sizeof a;
  int k = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
  bind(k, (void *)&a, l); listen(k, 1); getsockname(k, (void *)&a, &l); connect(c, (void *)&a, l);
  int d = accept(k, 0, 0); is("tcp vacio", avail(d), 0);
  send(c, "abcde", 5, 0); send(c, "fg", 2, 0); is("tcp", avail(d), 7);
  int u = socket(AF_INET, SOCK_DGRAM, 0), v = socket(AF_INET, SOCK_DGRAM, 0);
  a.sin_port = 0; bind(u, (void *)&a, l); getsockname(u, (void *)&a, &l);
  sendto(v, "xyz", 3, 0, (void *)&a, l); sendto(v, "q", 1, 0, (void *)&a, l); is("udp", avail(u), 3);
  unlink("/tmp/fio-l"); symlink("/tmp/fio-f", "/tmp/fio-l"); close(creat("/tmp/fio-f", 0644));
  struct timespec t[2] = {{1000, 0}, {1000, 0}}, w[2] = {{2000, 0}, {2000, 0}}; struct stat f, e;
  utimensat(AT_FDCWD, "/tmp/fio-l", t, AT_SYMLINK_NOFOLLOW); utimensat(AT_FDCWD, "/tmp/fio-l", w, 0);
  stat("/tmp/fio-f", &f); lstat("/tmp/fio-l", &e);
  is("fecha del archivo", (int)f.st_mtime, 2000); is("fecha del enlace", (int)e.st_mtime, 1000);
  return bad;
}
