// tests/compat/clip_native.c — portapapeles de las apps nativas desde un script:
//   clip_native set < fichero ; clip_native get > fichero
//   clip_native recibe N fichero     lee N bytes del terminal en crudo (pegar)
//   gcc -O2 -static -o clip_native tests/compat/clip_native.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>
#define ASYS_CLIP_SET 0x1078
#define ASYS_CLIP_GET 0x1079
int main(int argc, char **argv) {
  enum { CAP = 8 << 20 };
  char *b = malloc(CAP);
  if (argc > 1 && !strcmp(argv[1], "set")) {
    size_t n = fread(b, 1, CAP, stdin);
    return syscall(ASYS_CLIP_SET, b, n, NULL) < 0;
  }
  if (argc > 3 && !strcmp(argv[1], "recibe")) {
    struct termios t;
    tcgetattr(0, &t);
    cfmakeraw(&t);
    tcsetattr(0, TCSANOW, &t);
    size_t want = strtoul(argv[2], NULL, 10), got = 0;
    ssize_t r;
    while (got < want && (r = read(0, b + got, want - got)) > 0)
      got += (size_t)r;
    for (size_t i = 0; i < got; i++)
      if (b[i] == '\r')
        b[i] = '\n';
    FILE *f = fopen(argv[3], "w");
    fwrite(b, 1, got, f);
    fclose(f);
    return got != want;
  }
  long n = syscall(ASYS_CLIP_GET, b, CAP, NULL);
  if (n > 0)
    fwrite(b, 1, (size_t)n, stdout);
  return n < 0;
}
