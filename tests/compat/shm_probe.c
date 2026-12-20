// SysV SHM: tras IPC_RMID con attaches vivos el id debe seguir valido (Linux);
// MIT-SHM (Xwayland adjunta tras el RMID del cliente) lo necesita.
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>
int main(void) {
  int fails = 0;
  int id = shmget(IPC_PRIVATE, 65536, IPC_CREAT | 0600);
  char *a = shmat(id, 0, 0);
  if (id < 0 || a == (void *)-1) { printf("FALLO: shmget/shmat\n"); return 1; }
  strcpy(a, "hola");
  if (shmctl(id, IPC_RMID, 0) != 0) { printf("FALLO: RMID\n"); fails++; }
  pid_t c = fork();
  if (c == 0) {
    char *b = shmat(id, 0, 0);
    if (b == (void *)-1) { printf("FALLO: shmat tras RMID: %s\n", strerror(errno)); _exit(1); }
    _exit(strcmp(b, "hola") ? 2 : 0);
  }
  int st; waitpid(c, &st, 0);
  if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FALLO: hijo (%d)\n", st); fails++; }
  shmdt(a);
  // tras el ultimo detach el id deja de valer y se puede reutilizar tabla
  for (int i = 0; i < 300; i++) {
    int x = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    if (x < 0) { printf("FALLO: tabla llena en %d (%s)\\n", i, strerror(errno)); fails++; break; }
    char *p = shmat(x, 0, 0); shmctl(x, IPC_RMID, 0); shmdt(p);
  }
  printf("SHM-PROBE: %s\n", fails ? "FALLOS" : "OK");
  return fails;
}
