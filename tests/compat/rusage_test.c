// getrusage / wait4 / times: stime, fallos de pagina y cambios de contexto
// ya no son 0. Uso: rusage_test  (imprime RUSAGE-TEST: OK o FAIL)
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <sys/mman.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("  FALLO: " __VA_ARGS__); printf("\n"); bad++; } } while (0)

static void work(void) {
  char *p = mmap(0, 8 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  for (long i = 0; i < (8 << 20); i += 4096) p[i] = 1;   // fallos de pagina
  for (int i = 0; i < 300; i++) sched_yield();            // cambios de contexto
  for (int i = 0; i < 20000; i++) getppid();               // tiempo en syscalls
  for (volatile long i = 0; i < 20000000; i++) ;           // tiempo de usuario
  usleep(20000);                                           // bloqueo voluntario
}

int main(void) {
  work();
  struct rusage ru;
  CHECK(getrusage(RUSAGE_SELF, &ru) == 0, "getrusage");
  printf("self: utime=%ld.%06ld stime=%ld.%06ld minflt=%ld majflt=%ld nvcsw=%ld nivcsw=%ld maxrss=%ld KB\n",
         (long)ru.ru_utime.tv_sec, (long)ru.ru_utime.tv_usec, (long)ru.ru_stime.tv_sec,
         (long)ru.ru_stime.tv_usec, ru.ru_minflt, ru.ru_majflt, ru.ru_nvcsw, ru.ru_nivcsw, ru.ru_maxrss);
  CHECK(ru.ru_minflt >= 100, "minflt=%ld (esperado >= 100: 8 MiB, hasta 16 paginas por fallo)", ru.ru_minflt);
  CHECK(ru.ru_nvcsw >= 1, "nvcsw=%ld", ru.ru_nvcsw);
  CHECK(ru.ru_stime.tv_sec * 1000000L + ru.ru_stime.tv_usec > 0, "stime = 0");
  CHECK(ru.ru_maxrss >= 8 * 1024, "maxrss=%ld KB (esperado >= 8192)", ru.ru_maxrss);

  struct tms t;
  times(&t);
  CHECK(t.tms_stime > 0, "times: tms_stime = 0");

  pid_t c = fork();
  if (c == 0) { work(); _exit(0); }
  int st;
  struct rusage cr;
  CHECK(wait4(c, &st, 0, &cr) == c, "wait4");
  printf("hijo: stime=%ld.%06ld minflt=%ld nvcsw=%ld nivcsw=%ld maxrss=%ld KB\n",
         (long)cr.ru_stime.tv_sec, (long)cr.ru_stime.tv_usec, cr.ru_minflt, cr.ru_nvcsw,
         cr.ru_nivcsw, cr.ru_maxrss);
  CHECK(cr.ru_minflt >= 100, "wait4 minflt=%ld", cr.ru_minflt);
  CHECK(cr.ru_nvcsw >= 1, "wait4 nvcsw=%ld", cr.ru_nvcsw);
  CHECK(cr.ru_stime.tv_sec * 1000000L + cr.ru_stime.tv_usec > 0, "wait4 stime = 0");

  printf("RUSAGE-TEST: %s\n", bad ? "FAIL" : "OK");
  return bad != 0;
}
