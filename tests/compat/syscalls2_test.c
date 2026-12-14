// tests/compat/syscalls2_test.c — syscalls de la capa Linux añadidas junto con
// statfs: statvfs/fstatfs (incluido sobre un bind mount), sendfile con offset,
// copy_file_range, splice, utimes/utime/futimesat, sync_file_range, openat2,
// SysV semget/semop/semctl y msgget/msgsnd/msgrcv/msgctl, get_mempolicy.
// Programa Linux normal (glibc estática). Escribe "SYS2-TEST: N/M OK" al final.
// Se puede compilar y ejecutar también en un Linux del host como oráculo.
#define _GNU_SOURCE
#pragma GCC diagnostic ignored "-Wunused-result"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/mount.h>
#include <sys/sem.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>

static int pass, total;
#define CHECK(c, ...)                                                          \
  do {                                                                         \
    total++;                                                                   \
    if (c) {                                                                   \
      pass++;                                                                  \
      printf("ok   ");                                                         \
    } else {                                                                   \
      printf("FALLO ");                                                        \
    }                                                                          \
    printf(__VA_ARGS__);                                                       \
    printf("\n");                                                              \
    fflush(stdout);                                                            \
  } while (0)

union semun_ {
  int val;
  struct semid_ds *buf;
  unsigned short *array;
};

struct mbuf {
  long mtype;
  char mtext[64];
};

static int mkfile(const char *p, const char *data) {
  int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0)
    return -1;
  write(fd, data, strlen(data));
  return fd;
}

int main(void) {
  char dir[] = "/tmp/sys2XXXXXX";
  if (!mkdtemp(dir)) {
    printf("SYS2-TEST: sin /tmp\n");
    return 1;
  }
  char a[128], b[128];

  // ---- statfs / statvfs / fstatfs ----
  struct statvfs sv;
  CHECK(statvfs(dir, &sv) == 0, "statvfs(%s) errno=%d", dir, errno);
  CHECK(sv.f_bsize > 0 && sv.f_frsize > 0, "statvfs bsize=%lu frsize=%lu", sv.f_bsize, sv.f_frsize);
  CHECK(sv.f_blocks >= sv.f_bfree && sv.f_bfree >= sv.f_bavail, "statvfs blocks>=bfree>=bavail");
  struct statvfs sr;
  CHECK(statvfs("/", &sr) == 0 && sr.f_namemax >= 64, "statvfs(/) namemax=%lu", sr.f_namemax);
  struct statfs sf;
  CHECK(statfs("/proc", &sf) == 0 && sf.f_type != 0, "statfs(/proc) type=%lx", (long)sf.f_type);
  snprintf(a, sizeof a, "%s/f1", dir);
  int fd1 = mkfile(a, "0123456789abcdef");
  CHECK(fstatfs(fd1, &sf) == 0 && sf.f_bsize > 0, "fstatfs(fichero)");
  int pp[2];
  pipe(pp);
  CHECK(fstatfs(pp[0], &sf) == 0, "fstatfs(pipe) errno=%d", errno);
  CHECK(statvfs("/no/existe", &sv) == -1 && errno == ENOENT, "statvfs ENOENT errno=%d", errno);
  close(pp[0]);
  close(pp[1]);
  // bind mount: statvfs debe dar lo del origen (antes ENOSYS)
  snprintf(a, sizeof a, "%s/src", dir);
  snprintf(b, sizeof b, "%s/dst", dir);
  mkdir(a, 0755);
  mkdir(b, 0755);
  if (mount(a, b, NULL, MS_BIND, NULL) == 0) {
    CHECK(statvfs(b, &sv) == 0, "statvfs sobre bind mount errno=%d", errno);
    umount(b);
  } else {
    printf("skip bind mount (errno=%d)\n", errno);
  }

  // ---- sendfile con offset ----
  snprintf(a, sizeof a, "%s/f1", dir);
  snprintf(b, sizeof b, "%s/f2", dir);
  int in = open(a, O_RDONLY);
  int out = open(b, O_RDWR | O_CREAT | O_TRUNC, 0644);
  off_t off = 4;
  ssize_t n = sendfile(out, in, &off, 6);
  char buf[64] = {0};
  pread(out, buf, 6, 0);
  CHECK(n == 6 && off == 10 && !memcmp(buf, "456789", 6), "sendfile offset n=%zd off=%ld '%s'", n,
        (long)off, buf);
  CHECK(lseek(in, 0, SEEK_CUR) == 0, "sendfile con offset no mueve el fd de entrada");

  // ---- copy_file_range ----
  snprintf(b, sizeof b, "%s/f3", dir);
  int o3 = open(b, O_RDWR | O_CREAT | O_TRUNC, 0644);
  loff_t oi = 2, oo = 0;
  ssize_t c = syscall(SYS_copy_file_range, in, &oi, o3, &oo, 8, 0);
  memset(buf, 0, sizeof buf);
  pread(o3, buf, 8, 0);
  CHECK(c == 8 && oi == 10 && oo == 8 && !memcmp(buf, "23456789", 8), "copy_file_range c=%zd '%s'", c,
        buf);

  // ---- splice fichero -> pipe -> fichero ----
  pipe(pp);
  loff_t so = 0;
  ssize_t s1 = splice(in, &so, pp[1], NULL, 16, 0);
  snprintf(b, sizeof b, "%s/f4", dir);
  int o4 = open(b, O_RDWR | O_CREAT | O_TRUNC, 0644);
  ssize_t s2 = splice(pp[0], NULL, o4, NULL, 16, 0);
  memset(buf, 0, sizeof buf);
  pread(o4, buf, 16, 0);
  CHECK(s1 == 16 && s2 == 16 && !memcmp(buf, "0123456789abcdef", 16), "splice %zd/%zd '%s'", s1, s2,
        buf);
  close(pp[0]);
  close(pp[1]);

  // ---- utimes / utime / futimesat ----
  struct timeval tv[2] = {{1000000000, 0}, {1000000123, 0}};
  snprintf(a, sizeof a, "%s/f1", dir);
  CHECK(utimes(a, tv) == 0, "utimes errno=%d", errno);
  struct stat st;
  stat(a, &st);
  CHECK(st.st_mtime == 1000000123, "utimes mtime=%ld", (long)st.st_mtime);
  struct utimbuf ub = {1100000000, 1100000456};
  CHECK(utime(a, &ub) == 0, "utime errno=%d", errno);
  stat(a, &st);
  CHECK(st.st_mtime == 1100000456, "utime mtime=%ld", (long)st.st_mtime);
  CHECK(syscall(SYS_futimesat, AT_FDCWD, a, tv) == 0, "futimesat errno=%d", errno);
  stat(a, &st);
  CHECK(st.st_mtime == 1000000123, "futimesat mtime=%ld", (long)st.st_mtime);

  // ---- sync_file_range / get_mempolicy / openat2 ----
  CHECK(syscall(SYS_sync_file_range, fd1, 0, 0, 0) == 0, "sync_file_range errno=%d", errno);
  int mode = -1;
  CHECK(syscall(SYS_get_mempolicy, &mode, NULL, 0, NULL, 0) == 0 && mode == 0, "get_mempolicy mode=%d",
        mode);
  struct {
    unsigned long long flags, mode, resolve;
  } how = {O_RDONLY, 0, 0};
  int o2fd = syscall(SYS_openat2, AT_FDCWD, a, &how, sizeof how);
  CHECK(o2fd >= 0, "openat2 fd=%d errno=%d", o2fd, errno);
  if (o2fd >= 0)
    close(o2fd);

  // ---- FD_CLOEXEC no sobrevive al cierre del fd (apt -> dpkg --status-fd) ----
  {
    int t = open("/dev/null", O_RDONLY | O_CLOEXEC);
    int closed = t;
    close(t);
    int pq[2];
    pipe(pq);
    int hit = (pq[0] == closed || pq[1] == closed);
    CHECK(fcntl(pq[0], F_GETFD) == 0 && fcntl(pq[1], F_GETFD) == 0,
          "pipe() no hereda FD_CLOEXEC de un fd cerrado (reutiliza=%d)", hit);
    close(pq[0]);
    close(pq[1]);
  }

  // ---- SysV semáforos ----
  int sid = semget(IPC_PRIVATE, 2, IPC_CREAT | 0600);
  CHECK(sid >= 0, "semget errno=%d", errno);
  union semun_ su;
  su.val = 3;
  CHECK(semctl(sid, 0, SETVAL, su) == 0, "semctl SETVAL");
  CHECK(semctl(sid, 0, GETVAL) == 3, "semctl GETVAL");
  struct sembuf dec = {0, -2, 0};
  CHECK(semop(sid, &dec, 1) == 0 && semctl(sid, 0, GETVAL) == 1, "semop -2");
  struct sembuf dec_nb = {0, -5, IPC_NOWAIT};
  CHECK(semop(sid, &dec_nb, 1) == -1 && errno == EAGAIN, "semop NOWAIT EAGAIN errno=%d", errno);
  struct timespec ts = {0, 50 * 1000 * 1000};
  struct sembuf dec_wait = {0, -5, 0};
  CHECK(semtimedop(sid, &dec_wait, 1, &ts) == -1 && errno == EAGAIN, "semtimedop timeout errno=%d",
        errno);
  pid_t ch = fork();
  if (ch == 0) {
    usleep(100 * 1000);
    struct sembuf inc = {0, 4, 0};
    semop(sid, &inc, 1);
    _exit(0);
  }
  struct sembuf need = {0, -5, 0}; // valor 1 + 4 del hijo = 5
  CHECK(semop(sid, &need, 1) == 0, "semop bloquea y despierta errno=%d", errno);
  waitpid(ch, NULL, 0);
  unsigned short arr[2] = {7, 9}, got[2] = {0, 0};
  su.array = arr;
  semctl(sid, 0, SETALL, su);
  su.array = got;
  semctl(sid, 0, GETALL, su);
  CHECK(got[0] == 7 && got[1] == 9, "SETALL/GETALL %u %u", got[0], got[1]);
  struct semid_ds sd;
  su.buf = &sd;
  CHECK(semctl(sid, 0, IPC_STAT, su) == 0 && sd.sem_nsems == 2, "semctl IPC_STAT nsems=%lu",
        (unsigned long)sd.sem_nsems);
  CHECK(semctl(sid, 0, IPC_RMID) == 0, "semctl IPC_RMID");
  CHECK(semctl(sid, 0, GETVAL) == -1, "semctl tras RMID falla");

  // ---- SysV colas de mensajes ----
  int qid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
  CHECK(qid >= 0, "msgget errno=%d", errno);
  struct mbuf m1 = {2, "dos"}, m2 = {1, "uno"}, r;
  CHECK(msgsnd(qid, &m1, 4, 0) == 0 && msgsnd(qid, &m2, 4, 0) == 0, "msgsnd x2");
  CHECK(msgrcv(qid, &r, 64, 1, 0) == 4 && !strcmp(r.mtext, "uno"), "msgrcv tipo 1 '%s'", r.mtext);
  CHECK(msgrcv(qid, &r, 64, 0, 0) == 4 && !strcmp(r.mtext, "dos"), "msgrcv cualquiera '%s'", r.mtext);
  CHECK(msgrcv(qid, &r, 64, 0, IPC_NOWAIT) == -1 && errno == ENOMSG, "msgrcv vacia ENOMSG errno=%d",
        errno);
  ch = fork();
  if (ch == 0) {
    usleep(100 * 1000);
    struct mbuf m3 = {5, "hijo"};
    msgsnd(qid, &m3, 5, 0);
    _exit(0);
  }
  CHECK(msgrcv(qid, &r, 64, 5, 0) == 5 && !strcmp(r.mtext, "hijo"), "msgrcv bloquea y despierta '%s'",
        r.mtext);
  waitpid(ch, NULL, 0);
  struct msqid_ds md;
  CHECK(msgctl(qid, IPC_STAT, &md) == 0 && md.msg_qnum == 0, "msgctl IPC_STAT qnum=%lu",
        (unsigned long)md.msg_qnum);
  CHECK(msgctl(qid, IPC_RMID, NULL) == 0, "msgctl IPC_RMID");

  printf("SYS2-TEST: %d/%d OK\n", pass, total);
  return pass == total ? 0 : 1;
}
