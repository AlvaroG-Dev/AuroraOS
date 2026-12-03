// user/glibc/apps/aurora-tema/main.c
//
// Cambia (o consulta) el modo claro/oscuro del escritorio desde la terminal:
//   aurora-tema claro | oscuro | alternar | estado
//   aurora-tema --en SEGUNDOS claro|oscuro|alternar   (espera antes; pruebas)
// El kernel repinta marcos, Dock y menús y las apps nativas siguen el cambio.

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../syscall.h"
#include <stdlib.h>
#include <time.h>

#undef puts
#undef printf
#include <stdio.h>

int main(int argc, char **argv) {
  int i = 1;
  if (argc > 2 && !strcmp(argv[1], "--en")) {
    { struct timespec ts = {atoi(argv[2]), 0}; nanosleep(&ts, NULL); }
    i = 3;
  }
  const char *a = i < argc ? argv[i] : "estado";
  int light = (int)(sys_theme_get() & 1);
  if (!strcmp(a, "estado")) {
    printf("%s\n", light ? "claro" : "oscuro");
    return 0;
  }
  int want = !strcmp(a, "claro") ? 1 : !strcmp(a, "oscuro") ? 0 : !strcmp(a, "alternar") ? !light : -1;
  if (want < 0) {
    fprintf(stderr, "uso: aurora-tema claro|oscuro|alternar|estado\n");
    return 2;
  }
  return sys_theme_set(want) == 0 ? 0 : 1;
}
