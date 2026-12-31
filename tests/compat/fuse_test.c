// FUSE de verdad por /dev/fuse, sin libfuse: un proceso hace de demonio con un
// sistema de ficheros en memoria y el otro lo usa. Tambien lee el FS que sirve
// revokefs-fuse o cualquier libfuse: mismo protocolo.
// El demonio contesta con writev y varios hilos, como libfuse.
//   gcc -O2 -static -pthread -o fuse_test tests/compat/fuse_test.c && ./fuse_test  (root)
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define OK(cond, name)                                                         \
  do {                                                                         \
    int ok_ = (cond);                                                          \
    printf("FUSE %s %s", ok_ ? "ok  " : "FAIL", name);                         \
    if (!ok_)                                                                  \
      printf(" (errno=%d %s)", errno, strerror(errno));                        \
    printf("\n");                                                              \
    fflush(stdout);                                                            \
    fails += !ok_;                                                             \
  } while (0)

// --- demonio -----------------------------------------------------------------
#define NN 64
#define CAP (512 * 1024)
static struct node {
  int used, parent;
  char name[64];
  uint32_t mode;
  size_t size;
  char *data;
} N[NN] = {[1] = {.used = 1, .mode = S_IFDIR | 0755}};

static void attr_of(int i, struct fuse_attr *a) {
  memset(a, 0, sizeof(*a));
  a->ino = (uint64_t)i;
  a->mode = N[i].mode;
  a->size = N[i].size;
  a->nlink = 1;
  a->blksize = 4096;
}

static int find(int dir, const char *name) {
  for (int i = 2; i < NN; i++)
    if (N[i].used && N[i].parent == dir && !strcmp(N[i].name, name))
      return i;
  return 0;
}

static int add(int dir, const char *name, uint32_t mode) {
  if (find(dir, name))
    return -EEXIST;
  for (int i = 2; i < NN; i++)
    if (!N[i].used) {
      N[i].used = 1;
      N[i].parent = dir;
      N[i].mode = mode;
      N[i].size = 0;
      snprintf(N[i].name, sizeof(N[i].name), "%s", name);
      if (!N[i].data)
        N[i].data = calloc(1, CAP);
      return i;
    }
  return -ENOSPC;
}

static void reply(int fd, uint64_t unique, int err, const void *d, size_t n) {
  struct fuse_out_header h = {
      .len = (uint32_t)(sizeof(h) + (err ? 0 : n)), .error = err,
      .unique = unique};
  struct iovec v[2] = {{&h, sizeof(h)}, {(void *)d, err ? 0 : n}};
  if (writev(fd, v, v[1].iov_len ? 2 : 1) != (ssize_t)h.len && errno != ENOENT)
    perror("daemon writev");
}

static void entry_reply(int fd, uint64_t unique, int i) {
  if (i <= 0) {
    reply(fd, unique, i ? i : -ENOENT, NULL, 0);
    return;
  }
  struct fuse_entry_out e = {.nodeid = (uint64_t)i};
  attr_of(i, &e.attr);
  reply(fd, unique, 0, &e, sizeof(e));
}

static pthread_mutex_t big_lock = PTHREAD_MUTEX_INITIALIZER;

static void *worker(void *arg_fd) {
  int fd = (int)(long)arg_fd;
  char *buf = malloc(CAP + 4096);
  for (;;) {
    ssize_t r = read(fd, buf, CAP + 4096);
    if (r < 0) {
      if (errno == EINTR || errno == EAGAIN)
        continue;
      _exit(errno == ENODEV ? 0 : 2); // desmontado
    }
    struct fuse_in_header *h = (void *)buf;
    void *arg = buf + sizeof(*h);
    int id = (int)h->nodeid;
    pthread_mutex_lock(&big_lock);
    switch (h->opcode) {
    case FUSE_INIT: {
      struct fuse_init_out o = {.major = 7, .minor = 31, .max_write = 65536,
                                .max_readahead = 65536};
      reply(fd, h->unique, 0, &o, sizeof(o));
      break;
    }
    case FUSE_FORGET:
      break;
    case FUSE_LOOKUP:
      entry_reply(fd, h->unique, find(id, arg));
      break;
    case FUSE_GETATTR: {
      struct fuse_attr_out o = {0};
      attr_of(id, &o.attr);
      reply(fd, h->unique, 0, &o, sizeof(o));
      break;
    }
    case FUSE_SETATTR: {
      struct fuse_setattr_in *s = arg;
      if (s->valid & FATTR_SIZE) {
        if (s->size > CAP) {
          reply(fd, h->unique, -EFBIG, NULL, 0);
          break;
        }
        if (s->size < N[id].size)
          memset(N[id].data + s->size, 0, N[id].size - s->size);
        N[id].size = s->size;
      }
      if (s->valid & FATTR_MODE)
        N[id].mode = s->mode;
      struct fuse_attr_out o = {0};
      attr_of(id, &o.attr);
      reply(fd, h->unique, 0, &o, sizeof(o));
      break;
    }
    case FUSE_MKDIR: {
      struct fuse_mkdir_in *m = arg;
      entry_reply(fd, h->unique,
                  add(id, (char *)(m + 1), S_IFDIR | (m->mode & 07777)));
      break;
    }
    case FUSE_SYMLINK: {
      const char *name = arg, *target = name + strlen(name) + 1;
      int i = add(id, name, S_IFLNK | 0777);
      if (i > 0) {
        N[i].size = strlen(target);
        memcpy(N[i].data, target, N[i].size);
      }
      entry_reply(fd, h->unique, i);
      break;
    }
    case FUSE_READLINK:
      reply(fd, h->unique, 0, N[id].data, N[id].size);
      break;
    case FUSE_CREATE: {
      struct fuse_create_in *c = arg;
      int i = add(id, (char *)(c + 1), S_IFREG | (c->mode & 07777));
      if (i < 0) {
        reply(fd, h->unique, i, NULL, 0);
        break;
      }
      struct {
        struct fuse_entry_out e;
        struct fuse_open_out o;
      } o = {0};
      o.e.nodeid = (uint64_t)i;
      attr_of(i, &o.e.attr);
      o.o.fh = (uint64_t)i;
      reply(fd, h->unique, 0, &o, sizeof(o));
      break;
    }
    case FUSE_OPEN:
    case FUSE_OPENDIR: {
      struct fuse_open_out o = {.fh = (uint64_t)id};
      reply(fd, h->unique, 0, &o, sizeof(o));
      break;
    }
    case FUSE_READ: {
      struct fuse_read_in *in = arg;
      size_t off = in->offset, n = in->size;
      if (off > N[id].size)
        off = N[id].size;
      if (n > N[id].size - off)
        n = N[id].size - off;
      reply(fd, h->unique, 0, N[id].data + off, n);
      break;
    }
    case FUSE_WRITE: {
      struct fuse_write_in *in = arg;
      if (in->offset + in->size > CAP) {
        reply(fd, h->unique, -ENOSPC, NULL, 0);
        break;
      }
      memcpy(N[id].data + in->offset, in + 1, in->size);
      if (in->offset + in->size > N[id].size)
        N[id].size = in->offset + in->size;
      struct fuse_write_out o = {.size = in->size};
      reply(fd, h->unique, 0, &o, sizeof(o));
      break;
    }
    case FUSE_READDIR: {
      struct fuse_read_in *in = arg;
      static char out[8192];
      size_t len = 0;
      for (uint64_t i = in->offset < 2 ? 2 : in->offset; i < NN; i++) {
        if (!N[i].used || N[i].parent != id)
          continue;
        size_t nl = strlen(N[i].name);
        size_t sz = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + nl);
        if (len + sz > in->size || len + sz > sizeof(out))
          break;
        struct fuse_dirent *d = (void *)(out + len);
        memset(d, 0, sz);
        d->ino = i;
        d->off = i + 1;
        d->namelen = (uint32_t)nl;
        d->type = (N[i].mode & S_IFMT) >> 12;
        memcpy(d->name, N[i].name, nl);
        len += sz;
      }
      reply(fd, h->unique, 0, out, len);
      break;
    }
    case FUSE_UNLINK:
    case FUSE_RMDIR: {
      int i = find(id, arg);
      int err = i ? 0 : -ENOENT;
      if (i && h->opcode == FUSE_RMDIR)
        for (int k = 2; k < NN; k++)
          if (N[k].used && N[k].parent == i)
            err = -ENOTEMPTY;
      if (!err)
        N[i].used = 0;
      reply(fd, h->unique, err, NULL, 0);
      break;
    }
    case FUSE_RENAME: {
      struct fuse_rename_in *in = arg;
      const char *a = (char *)(in + 1), *b = a + strlen(a) + 1;
      int i = find(id, a), old = find((int)in->newdir, b);
      if (i) {
        if (old && old != i)
          N[old].used = 0;
        N[i].parent = (int)in->newdir;
        snprintf(N[i].name, sizeof(N[i].name), "%s", b);
      }
      reply(fd, h->unique, i ? 0 : -ENOENT, NULL, 0);
      break;
    }
    case FUSE_STATFS: {
      struct fuse_statfs_out o = {.st = {.bsize = 4096, .frsize = 4096,
                                         .blocks = 1000, .bfree = 900,
                                         .bavail = 900, .namelen = 63}};
      reply(fd, h->unique, 0, &o, sizeof(o));
      break;
    }
    case FUSE_FLUSH:
      reply(fd, h->unique, strcmp(N[id].name, "flushfail") ? 0 : -EIO, NULL, 0);
      break;
    case FUSE_RELEASE:
    case FUSE_RELEASEDIR:
    case FUSE_FSYNC:
      reply(fd, h->unique, 0, NULL, 0);
      break;
    default:
      reply(fd, h->unique, -ENOSYS, NULL, 0);
    }
    pthread_mutex_unlock(&big_lock);
  }
  return NULL;
}

static void serve(int fd) {
  pthread_t t;
  for (int i = 0; i < 3; i++)
    pthread_create(&t, NULL, worker, (void *)(long)fd);
  worker((void *)(long)fd);
}

// --- clientes en paralelo y sockets por mensajes -----------------------------
static const char *g_mnt;
static void *creator(void *arg) {
  int k = (int)(long)arg;
  for (int i = 0; i < 8; i++) {
    char p[256], want[32], got[32] = "";
    snprintf(p, sizeof(p), "%s/c%d_%d", g_mnt, k, i);
    snprintf(want, sizeof(want), "hilo %d vez %d", k, i);
    int fd = open(p, O_CREAT | O_WRONLY, 0600);
    if (fd < 0 || write(fd, want, strlen(want)) != (ssize_t)strlen(want))
      return (void *)1;
    close(fd);
    fd = open(p, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, got, sizeof(got) - 1);
    close(fd);
    unlink(p);
    if (n != (ssize_t)strlen(want) || memcmp(got, want, (size_t)n))
      return (void *)1;
  }
  return NULL;
}

static void msg_sockets(void) {
  static char out[100000], in[120000];
  int sv[2];
  for (size_t i = 0; i < sizeof(out); i++)
    out[i] = (char)(i * 13);
  OK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0, "socketpair seqpacket");
  OK(write(sv[0], out, sizeof(out)) == (ssize_t)sizeof(out), "write 100 KB");
  write(sv[0], "fin", 3);
  OK(read(sv[1], in, sizeof(in)) == (ssize_t)sizeof(out) &&
         !memcmp(in, out, sizeof(out)),
     "un read, un mensaje entero");
  OK(read(sv[1], in, sizeof(in)) == 3, "el siguiente mensaje aparte");
  struct iovec w[2] = {{out, 10}, {out + 10, 20000}};
  OK(writev(sv[0], w, 2) == 20010, "writev");
  struct iovec r[2] = {{in, 7}, {in + 7, sizeof(in) - 7}};
  OK(readv(sv[1], r, 2) == 20010 && !memcmp(in, out, 20010),
     "writev es un solo mensaje y readv lo reparte");
  close(sv[0]);
  close(sv[1]);
}

// --- cliente -----------------------------------------------------------------
int main(void) {
  const char *mnt = "/tmp/fuse_test.mnt";
  char path[256], path2[256], buf[4096];
  struct stat st;
  signal(SIGPIPE, SIG_IGN);
  alarm(120);
  mkdir(mnt, 0755);
  int dev = open("/dev/fuse", O_RDWR | O_CLOEXEC);
  OK(dev >= 0, "open /dev/fuse");
  char opts[128];
  snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=0,group_id=0",
           dev);
  OK(mount("fuse_test", mnt, "fuse.test", MS_NOSUID | MS_NODEV, opts) == 0,
     "mount fuse");
  pid_t d = fork();
  if (d == 0)
    serve(dev);
  close(dev); // solo el demonio tiene el fd

#define P(x) (snprintf(path, sizeof(path), "%s/%s", mnt, x), path)
#define P2(x) (snprintf(path2, sizeof(path2), "%s/%s", mnt, x), path2)
  OK(stat(mnt, &st) == 0 && S_ISDIR(st.st_mode), "stat de la raiz");
  OK(stat(P("no_hay"), &st) == -1 && errno == ENOENT, "ENOENT");
  int fd = open(P("a.txt"), O_CREAT | O_EXCL | O_WRONLY, 0444);
  OK(fd >= 0, "create 0444 y escribible");
  OK(write(fd, "hola mundo\n", 11) == 11, "write");
  OK(fstat(fd, &st) == 0 && st.st_size == 11, "fstat tras write");
  close(fd);
  fd = open(P("a.txt"), O_RDONLY);
  OK(fd >= 0 && read(fd, buf, sizeof(buf)) == 11 &&
         !memcmp(buf, "hola mundo\n", 11),
     "read");
  OK(lseek(fd, 0, SEEK_END) == 11, "SEEK_END");
  close(fd);

  // Grande: varias peticiones por llamada y lectura por mmap.
  static char big[300000], back[300000];
  for (size_t i = 0; i < sizeof(big); i++)
    big[i] = (char)(i * 7 + i / 4096);
  fd = open(P("big"), O_CREAT | O_RDWR, 0644);
  size_t done = 0;
  while (done < sizeof(big)) {
    ssize_t w = write(fd, big + done, sizeof(big) - done);
    if (w <= 0)
      break;
    done += (size_t)w;
  }
  OK(done == sizeof(big), "write 300 KB");
  done = 0;
  while (done < sizeof(big)) {
    ssize_t r = pread(fd, back + done, sizeof(back) - done, (off_t)done);
    if (r <= 0)
      break;
    done += (size_t)r;
  }
  OK(done == sizeof(big) && !memcmp(big, back, sizeof(big)), "read 300 KB");
  char *m = mmap(NULL, sizeof(big), PROT_READ, MAP_PRIVATE, fd, 0);
  OK(m != MAP_FAILED && !memcmp(m, big, sizeof(big)), "mmap");
  if (m != MAP_FAILED)
    munmap(m, sizeof(big));
  OK(ftruncate(fd, 5) == 0 && fstat(fd, &st) == 0 && st.st_size == 5,
     "ftruncate");
  OK(fsync(fd) == 0, "fsync");
  close(fd);

  OK(mkdir(P("d"), 0700) == 0, "mkdir");
  OK(mkdir(P("d"), 0700) == -1 && errno == EEXIST, "mkdir EEXIST");
  OK(rename(P("a.txt"), P2("d/b.txt")) == 0, "rename a otro directorio");
  OK(stat(P("d/b.txt"), &st) == 0 && st.st_size == 11, "stat tras rename");
  OK(chmod(P("d/b.txt"), 0640) == 0 && stat(path, &st) == 0 &&
         (st.st_mode & 07777) == 0640,
     "chmod");
  OK(symlink("d/b.txt", P("l")) == 0, "symlink");
  ssize_t n = readlink(P("l"), buf, sizeof(buf));
  OK(n == 7 && !memcmp(buf, "d/b.txt", 7), "readlink");
  OK(stat(P("l"), &st) == 0 && st.st_size == 11, "stat por el symlink");

  DIR *dir = opendir(mnt);
  int seen = 0;
  struct dirent *e;
  while (dir && (e = readdir(dir)))
    seen |= !strcmp(e->d_name, "big") ? 1 : !strcmp(e->d_name, "d") ? 2
            : !strcmp(e->d_name, "l") ? 4 : 0;
  if (dir)
    closedir(dir);
  OK(seen == 7, "readdir");
  int lnk = 0;
  dir = opendir(mnt);
  while (dir && (e = readdir(dir)))
    if (!strcmp(e->d_name, "l"))
      lnk = e->d_type == DT_LNK;
  if (dir)
    closedir(dir);
  OK(lnk, "d_type de un enlace");

  fd = open(P("flushfail"), O_CREAT | O_WRONLY, 0600);
  OK(fd >= 0 && close(fd) == -1 && errno == EIO, "close devuelve el error de FLUSH");
  unlink(P("flushfail"));

  g_mnt = mnt;
  pthread_t th[4];
  int bad = 0;
  for (int k = 0; k < 4; k++)
    pthread_create(&th[k], NULL, creator, (void *)(long)k);
  for (int k = 0; k < 4; k++) {
    void *res;
    pthread_join(th[k], &res);
    bad += res != NULL;
  }
  OK(!bad, "create en paralelo");

  // Como lo busca fusermount -u.
  char line[512];
  int listed = 0;
  FILE *mt = fopen("/etc/mtab", "r");
  while (mt && fgets(line, sizeof(line), mt))
    listed |= strstr(line, mnt) && strstr(line, " fuse.test ") &&
              strstr(line, "user_id=0");
  if (mt)
    fclose(mt);
  OK(listed, "/etc/mtab lo lista con tipo y user_id");

  struct statfs sf;
  OK(statfs(mnt, &sf) == 0 && sf.f_type == 0x65735546 && sf.f_bfree == 900,
     "statfs");
  OK(rmdir(P("d")) == -1 && errno == ENOTEMPTY, "rmdir ENOTEMPTY");
  OK(unlink(P("d/b.txt")) == 0, "unlink");
  OK(rmdir(P("d")) == 0, "rmdir");
  OK(stat(P("d"), &st) == -1 && errno == ENOENT, "ya no esta");

  pid_t u = fork();
  if (u == 0) {
    if (setgid(1000) || setuid(1000))
      _exit(2);
    _exit(stat(mnt, &st) == 0 && stat(P("big"), &st) == 0 ? 1 : 0);
  }
  int ws = 0;
  waitpid(u, &ws, 0);
  OK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "otro usuario sin allow_other");

  OK(umount(mnt) == 0, "umount");
  ws = 0;
  OK(waitpid(d, &ws, 0) == d && WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
     "el demonio recibe ENODEV");

  // El demonio muere con el montaje puesto: errores, no cuelgues.
  dev = open("/dev/fuse", O_RDWR | O_CLOEXEC);
  snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=0,group_id=0",
           dev);
  OK(mount("fuse_test", mnt, "fuse", 0, opts) == 0, "segundo mount");
  d = fork();
  if (d == 0)
    serve(dev);
  close(dev);
  OK(stat(mnt, &st) == 0, "stat segundo");
  kill(d, SIGKILL);
  waitpid(d, &ws, 0);
  OK(stat(P("x"), &st) == -1, "demonio muerto: error");
  OK(umount(mnt) == 0, "umount sin demonio");

  // Demonio colgado: desmontar no toca memoria liberada y suelta al que espera.
  dev = open("/dev/fuse", O_RDWR | O_CLOEXEC);
  snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=0,group_id=0",
           dev);
  OK(mount("fuse_test", mnt, "fuse", 0, opts) == 0, "tercer mount");
  d = fork();
  if (d == 0)
    serve(dev);
  close(dev);
  OK(stat(mnt, &st) == 0, "stat tercero");
  kill(d, SIGSTOP);
  usleep(200000);
  pid_t w = fork();
  if (w == 0)
    _exit(stat(P("x"), &st) == -1 ? 0 : 1);
  usleep(300000);
  OK(umount(mnt) == 0, "umount con el demonio colgado");
  ws = 0;
  OK(waitpid(w, &ws, 0) == w && WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
     "quien esperaba recibe error");
  kill(d, SIGKILL);
  waitpid(d, &ws, 0);

  msg_sockets();

  printf("FUSE FIN %d fallos\n", fails);
  return fails != 0;
}
