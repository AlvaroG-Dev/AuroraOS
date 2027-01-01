// kernel/syscall.c
//
// ABI doble: rango 0..500 (Linux) y rango 0x1000+ (Aurora-only).
//
// Todos los handlers tienen prefijo k_ (Linux) o a_ (Aurora) para
// distinguir de un vistazo a qué ABI pertenecen.

#include "random.h"
#include "cmdline.h"
#include "power.h"
#include "syscall.h"
#include "flight.h"
#include "vdso.h"
#include "gfx/theme.h"
#include "rseq.h"
#include "smp_boot.h"
#include "cpu.h"
#include "epoll.h"
#include "kmod_sys.h"
#include "ext2.h"
#include "blkcow.h"
#include "fat32.h"
#include "iso9660.h"
#include "tmpfs.h"
#include "futex.h"
#include "gdt.h"
#include "gfx/compositor.h"
#include "gfx/winsrv.h"
#include "gfx/notify.h"
#include "heap.h"
#include "io.h"
#include "ipc.h"
#include "klog.h"
#include "memfd.h"
#include "net/byteorder.h"
#include "net/inet_socket.h"
#include "unix_socket.h"
#include "nl_uevent.h"
#include "net/netif.h"
#include "net/socket.h"
#include "paging.h"
#include "pf.h"
#include "pmm.h"
#include "pipe.h"
// [SysV shm] kernel/sysvshm.c
int64_t k_shmget(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_shmat(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_shmdt(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_shmctl(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
// [SysV sem/msg] kernel/sysvipc.c
int64_t k_semget(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_semop(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_semtimedop(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_semctl(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_msgget(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_msgsnd(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_msgrcv(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
int64_t k_msgctl(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
#include "process.h"
#include "sysctl.h"
#include "rtc.h"
#include "ktime.h"
#include "sched.h"
#include "serial.h"
#include "seccomp.h"
#include "userns.h"
#include "signal.h"
#include "signalfd.h"
#include "ptimer.h"
#include "timerfd.h"
#include "pidfd_inotify.h"
#include "mutex.h"
#include "spinlock.h"
#include "string.h"
#include "swap.h"
#include "uaccess.h"
#include "tmpfs.h"
#include "vfs.h"
#include "fuse.h"
#include <stddef.h>
#include <stdint.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#ifndef EISCONN
#define EISCONN 106
#endif

// spawn: limites fijos pequeños (buffers planos); execve usa un pool (PROCESS_ARGENV_POOL).
#define SPAWN_ARGS_MAX 16
#define SPAWN_ARG_STR_MAX 1024
#define SPAWN_ENVP_MAX 64
#define SPAWN_ENV_STR_MAX 256

extern void syscall_entry(void);

#define MSG_BUFFER_MAX 65536

// ---------------------------------------------------------------------------
// Trap frame del syscall en curso. Almacenamiento per-task. Ver
// sched.h:task_t.syscall_regs para el porqué del cambio desde global.
// ---------------------------------------------------------------------------
registers_t *syscall_current_regs(void) {
  task_t *t = sched_current();
  return t ? t->syscall_regs : NULL;
}

// ---------- helper de sleep ----------
//
// Duerme `ms`. 0, o -EINTR si llega una senal entregable.
static int sleep_ms_interruptible(uint64_t ms) {
  return sleep_until_interruptible(ktime_after(ms * 1000000ULL));
}

// ---------------------------------------------------------------------------
// Estructuras auxiliares
// ---------------------------------------------------------------------------
typedef struct {
  char name[32];
  uint32_t task_id; // 0 = slot libre
} kernel_service_t;

typedef struct {
  char name[128];
  uint32_t type;
  uint32_t _pad;
  uint64_t size;
} user_dirent_t;

static kernel_service_t g_services[KERNEL_SERVICES_MAX];
static spinlock_t g_services_lock;
// [setdomainname] Dominio del sistema. Cosmético: NIS lo usa, pero
// nada en Aurora depende de él. Lo devuelve k_uname().
static char g_domainname[64] = "(none)";

// ---------- readv / writev ----------
//
// struct iovec { void *iov_base; size_t iov_len; }  // 16 bytes en x86_64
//
// Los usa musl en __stdio_read/__stdio_write. Si no existen, printf() no
// vuelca (falla silenciosamente porque el error se ignora) y fgets() no
// funciona en absoluto.
struct k_iovec {
  uint64_t iov_base;
  uint64_t iov_len;
};

// struct msghdr de Linux x86_64 = 56 bytes.
struct k_msghdr {
  uint64_t msg_name; // struct sockaddr*
  uint32_t msg_namelen;
  uint32_t _pad0;
  uint64_t msg_iov; // struct iovec*
  uint64_t msg_iovlen;
  uint64_t msg_control; // ancillary data (ignorado)
  uint64_t msg_controllen;
  uint32_t msg_flags;
  uint32_t _pad1;
};
_Static_assert(sizeof(struct k_msghdr) == 56, "msghdr x86_64");

// ---------------------------------------------------------------------------
// struct rusage de Linux x86_64. Layout exacto, 144 bytes.
// ---------------------------------------------------------------------------
struct k_timeval_rs {
  int64_t tv_sec;
  int64_t tv_usec;
};

struct k_rusage {
  struct k_timeval_rs ru_utime; // 0x00
  struct k_timeval_rs ru_stime; // 0x10
  int64_t ru_maxrss;            // 0x20
  int64_t ru_ixrss;             // 0x28
  int64_t ru_idrss;             // 0x30
  int64_t ru_isrss;             // 0x38
  int64_t ru_minflt;            // 0x40
  int64_t ru_majflt;            // 0x48
  int64_t ru_nswap;             // 0x50
  int64_t ru_inblock;           // 0x58
  int64_t ru_oublock;           // 0x60
  int64_t ru_msgsnd;            // 0x68
  int64_t ru_msgrcv;            // 0x70
  int64_t ru_nsignals;          // 0x78
  int64_t ru_nvcsw;             // 0x80
  int64_t ru_nivcsw;            // 0x88
};

// Unidad de times(), /proc/<pid>/stat y siginfo: 100 por segundo (AT_CLKTCK).
#define USER_HZ_NS 10000000ULL

static struct k_timeval_rs ns_to_tv(uint64_t ns) {
  struct k_timeval_rs tv = {(int64_t)(ns / 1000000000ULL),
                            (int64_t)(ns % 1000000000ULL / 1000)};
  return tv;
}
_Static_assert(sizeof(struct k_rusage) == 144, "rusage layout x86_64");

// ---------------------------------------------------------------------------
// Servicios IPC (Aurora-specific)
// ---------------------------------------------------------------------------
void syscall_register_service(const char *name, uint32_t task_id) {
  if (!name || !name[0] || task_id == 0) {
    LOG_WARN("[SYS] register_service: parámetros inválidos");
    return;
  }

  unsigned long flags = spin_lock_irqsave(&g_services_lock);

  for (int i = 0; i < KERNEL_SERVICES_MAX; i++) {
    if (g_services[i].task_id != 0 &&
        strncmp(g_services[i].name, name, sizeof(g_services[i].name)) == 0) {
      g_services[i].task_id = task_id;
      spin_unlock_irqrestore(&g_services_lock, flags);
      LOG_INFO("[SYS] Servicio '%s' re-registrado con Task ID=%u", name,
               task_id);
      return;
    }
  }

  for (int i = 0; i < KERNEL_SERVICES_MAX; i++) {
    if (g_services[i].task_id == 0) {
      size_t j = 0;
      while (name[j] && j < sizeof(g_services[i].name) - 1) {
        g_services[i].name[j] = name[j];
        j++;
      }
      g_services[i].name[j] = '\0';
      g_services[i].task_id = task_id;
      spin_unlock_irqrestore(&g_services_lock, flags);
      LOG_INFO("[SYS] Servicio '%s' registrado con Task ID=%u", name, task_id);
      return;
    }
  }

  spin_unlock_irqrestore(&g_services_lock, flags);
  LOG_WARN("[SYS] No hay slots para registrar servicio '%s'", name);
}

static uint32_t syscall_lookup_service(const char *name) {
  if (!name || !name[0])
    return 0;

  unsigned long flags = spin_lock_irqsave(&g_services_lock);
  uint32_t found = 0;
  for (int i = 0; i < KERNEL_SERVICES_MAX; i++) {
    if (g_services[i].task_id != 0 &&
        strncmp(g_services[i].name, name, sizeof(g_services[i].name)) == 0) {
      found = g_services[i].task_id;
      break;
    }
  }
  spin_unlock_irqrestore(&g_services_lock, flags);
  return found;
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
static void prof_sys_init(int cpu);
void syscall_init(void) {
  for (int i = 0; i < KERNEL_SERVICES_MAX; i++) {
    g_services[i].name[0] = '\0';
    g_services[i].task_id = 0;
  }
  spin_init(&g_services_lock);

  uint64_t efer = rdmsr(MSR_EFER);
  efer |= EFER_SCE;
  wrmsr(MSR_EFER, efer);

  uint64_t star = ((uint64_t)KERNEL_CS << 32) | ((uint64_t)USER_STAR_BASE << 48);
  wrmsr(MSR_STAR, star);

  wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
  wrmsr(MSR_SFMASK, MSR_SFMASK_BITS);
  prof_sys_init(smp_processor_id());

  LOG_INFO("[SYSCALL] Syscalls inicializados (SCE, STAR, LSTAR).");
}

void syscall_init_ap(void) {
  uint64_t efer = rdmsr(MSR_EFER);
  efer |= EFER_SCE;
  wrmsr(MSR_EFER, efer);

  uint64_t star = ((uint64_t)KERNEL_CS << 32) | ((uint64_t)USER_STAR_BASE << 48);
  wrmsr(MSR_STAR, star);
  wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
  wrmsr(MSR_SFMASK, MSR_SFMASK_BITS);
  prof_sys_init(smp_processor_id());
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static inline uint64_t err(int e) { return (uint64_t)(-(int64_t)e); }

// Reloj de alta resolución para localizar syscalls que bloquean el kernel.
static inline uint64_t syscall_rdtsc(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}

typedef int64_t (*syscall_fn_t)(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t);

typedef struct {
  syscall_fn_t fn;
  const char *name;
} syscall_entry_t;

// ---------------------------------------------------------------------------
// [S7] chroot: path jaulado. Con proc->fs->root, las rutas absolutas del usuario
// cuelgan de la raiz y ".." no la sobrepasa. Los symlinks absolutos NO se
// reinterpretan dentro de la jaula (limitacion documentada).
// ---------------------------------------------------------------------------
static int jail_resolve(process_t *proc, int user_abs, const char *full,
                        char *out, size_t outlen) {
  char root[VFS_PATH_MAX];
  if (!proc || !process_fs_snapshot(proc, NULL, 0, root, sizeof(root)))
    return vfs_resolve_path("/", full, out, outlen);
  size_t rl = strlen(root);
  const char *v = full;
  if (!user_abs) {
    if (strncmp(full, root, rl) == 0 && (full[rl] == '/' || full[rl] == '\0'))
      v = full[rl] ? full + rl : "/";
    else // directorio (dirfd o cwd) de antes del chroot: como Linux, se resuelve desde el
      return vfs_resolve_path("/", full, out, outlen);
  }
  char vn[VFS_PATH_MAX];
  int rc = vfs_resolve_path("/", v, vn, sizeof(vn));
  if (rc != 0)
    return rc;
  size_t vl = strlen(vn);
  if (vl == 1 && vn[0] == '/')
    vl = 0;
  if (rl + vl + 1 > outlen)
    return -ENAMETOOLONG;
  memcpy(out, root, rl);
  memcpy(out + rl, vn, vl);
  out[rl + vl] = '\0';
  if (rl + vl == 0) {
    out[0] = '/';
    out[1] = '\0';
  }
  return 0;
}

static int resolve_user_path(process_t *proc, const char *uptr, char *out,
                             size_t outlen) {
  if (!uptr || !out || outlen < 2)
    return -EINVAL;
  char raw[VFS_PATH_MAX];
  long n = strncpy_from_user(raw, uptr, sizeof(raw));
  if (n < 0)
    return -EFAULT;
  if (n == 0)
    return -EINVAL;
  char cwd[VFS_PATH_MAX], rootb[VFS_PATH_MAX];
  int has_root = 0;
  if (proc)
    has_root = process_fs_snapshot(proc, cwd, sizeof(cwd), rootb, sizeof(rootb));
  else
    strcpy(cwd, "/");
  if (proc && has_root) {
    char full[VFS_PATH_MAX];
    if (raw[0] == '/') {
      memcpy(full, raw, strlen(raw) + 1);
    } else {
      size_t cl = strlen(cwd), rl2 = strlen(raw);
      if (cl + 1 + rl2 + 1 > sizeof(full))
        return -ENAMETOOLONG;
      memcpy(full, cwd, cl);
      full[cl] = '/';
      memcpy(full + cl + 1, raw, rl2 + 1);
    }
    return jail_resolve(proc, raw[0] == '/', full, out, outlen);
  }
  return vfs_resolve_path(cwd, raw, out, outlen);
}

// ---------------------------------------------------------------------------
// [df] Device id estable por filesystem montado.
//
// df, findmnt y mount deduplican y emparejan mounts por el número de
// device (st_dev en stat, columna maj:min en /proc/self/mountinfo). Si
// todos los FS comparten el mismo id, df colapsa /, /data, /proc, /sys
// y /dev a uno solo, y luego filtra los que reportan 0 bloques → "no
// file systems processed".
//
// Asignamos un id único por puntero a vfs_fs_ops. Todos los nodos de un
// mismo FS comparten el mismo ops, así que todos comparten el device.
// El primer slot es 32 (antes de 32 reservamos para el FS "desconocido").
// ---------------------------------------------------------------------------
#define FS_DEV_MAX 64
static const void *g_fs_dev_tab[FS_DEV_MAX];

uint64_t fs_dev_id(const void *fs) {
  if (!fs)
    return 31;
  for (int i = 0; i < FS_DEV_MAX; i++) {
    const void *cur = __atomic_load_n(&g_fs_dev_tab[i], __ATOMIC_ACQUIRE);
    if (cur == fs)
      return 32 + i;
    if (cur == NULL) {
      const void *expected = NULL;
      if (__atomic_compare_exchange_n(&g_fs_dev_tab[i], &expected, fs, 0,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
          expected == fs)
        return 32 + i;
    }
  }
  return 32 + FS_DEV_MAX;
}

static uint32_t stat_nlink(const vfs_stat_t *vs) {
  if (vs->nlink == VFS_NLINK_NONE)
    return 0;
  return vs->nlink ? vs->nlink : (vs->flags & VFS_DIRECTORY) ? 2 : 1;
}
static uint64_t stat_blocks(const vfs_stat_t *vs, uint64_t size) {
  if (vs->blocks == VFS_BLOCKS_NONE)
    return 0;
  return vs->blocks ? vs->blocks : (size + 511) / 512;
}

// Traduce un vfs_stat_t de Aurora al struct stat de Linux.
//
// `dev` debe ser el device id del FS (fs_dev_id(vfs_node_sb(node))), no un valor
// fijo, o df confunde todos los mounts con el mismo FS.
static void vfs_to_linux_stat(const vfs_stat_t *vs, uint64_t size, uint64_t dev,
                              linux_stat_t *out) {
  memset(out, 0, sizeof(*out));
  uint32_t mode = vs->mode;
  if (mode == 0) {
    if (vs->flags & VFS_DIRECTORY)
      mode = S_IFDIR | 0755;
    else if (vs->flags & VFS_CHARDEVICE)
      mode = S_IFCHR | 0666;
    else
      mode = S_IFREG | 0644;
  }
  out->st_dev = (int64_t)dev;
  out->st_ino = vs->inode;
  out->st_nlink = stat_nlink(vs);
  out->st_mode = mode;
  {
    process_t *sp_ = process_current();
    out->st_uid = cur_uid_view(sp_, vs->uid);
    out->st_gid = cur_gid_view(sp_, vs->gid);
  }
  out->st_rdev = (int64_t)vs->rdev;
  out->st_size = (int64_t)size;
  out->st_blksize = 512;
  out->st_blocks = (int64_t)stat_blocks(vs, size);
  out->st_mtime_sec = vs->mtime_sec;
  out->st_mtime_nsec = 0;
  out->st_atime_sec = vs->atime_sec ? vs->atime_sec : vs->mtime_sec;
  out->st_atime_nsec = 0;
  out->st_ctime_sec = vs->ctime_sec ? vs->ctime_sec : vs->mtime_sec;
  out->st_ctime_nsec = 0;
}

// ===========================================================================
//  LINUX ABI HANDLERS  (rango 0..500)
// ===========================================================================

// ---------- read/write ----------
static int64_t k_read(uint64_t fd, uint64_t buf, uint64_t count, uint64_t a4,
                      uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!access_ok((void *)buf, (size_t)count))
    return -EFAULT;
  return vfs_read_for_proc(proc, (int)fd, (void *)buf, (size_t)count);
}

static int64_t k_write(uint64_t fd, uint64_t buf, uint64_t count, uint64_t a4,
                       uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!access_ok((void *)buf, (size_t)count))
    return -EFAULT;
  return vfs_write_for_proc(proc, (int)fd, (const void *)buf, (size_t)count);
}

// ---------- pread64 / pwrite64 ----------
//
// [glibc] pread/pwrite = read/write con offset explícito, sin mover
// f->offset. glibc los usa para leer la cabecera ELF de un .so antes
// de decidir cómo mmap'earlo.
static int64_t k_pread64(uint64_t fd, uint64_t buf, uint64_t count,
                         uint64_t offset, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!access_ok((void *)buf, (size_t)count))
    return -EFAULT;
  if ((int64_t)offset < 0)
    return -EINVAL;
  return vfs_pread_for_proc(proc, (int)fd, (void *)buf, (size_t)count,
                            (uint64_t)offset);
}

static int64_t k_pwrite64(uint64_t fd, uint64_t buf, uint64_t count,
                          uint64_t offset, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!access_ok((void *)buf, (size_t)count))
    return -EFAULT;
  if ((int64_t)offset < 0)
    return -EINVAL;
  return vfs_pwrite_for_proc(proc, (int)fd, (const void *)buf, (size_t)count,
                             (uint64_t)offset);
}

// ---------- close ----------
static int64_t k_close(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return vfs_close_for_proc(proc, (int)fd);
}

// ---------- open / openat ----------
// [glibc] Núcleo reutilizable: toma un path ABSOLUTO ya resuelto.
static int64_t k_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg, uint64_t a4,
                       uint64_t a5);

// "/proc/self/fd/N", "/proc/<pid propio>/fd/N", "/dev/fd/N", "/dev/stdin"...:
// devuelve N o -1. Sirve para reabrir tuberias como hace Linux (bash usa
// /dev/fd/63 en `cmd < <(...)` y `diff <(a) <(b)`).
static int proc_self_fd_num(process_t *proc, const char *p) {
  const char *q = 0;
  if (strncmp(p, "/dev/fd/", 8) == 0)
    q = p + 8;
  else if (strcmp(p, "/dev/stdin") == 0)
    return 0;
  else if (strcmp(p, "/dev/stdout") == 0)
    return 1;
  else if (strcmp(p, "/dev/stderr") == 0)
    return 2;
  else if (strncmp(p, "/proc/self/fd/", 14) == 0)
    q = p + 14;
  else if (strncmp(p, "/proc/thread-self/fd/", 21) == 0)
    q = p + 21;
  else if (strncmp(p, "/proc/", 6) == 0 && p[6] >= '0' && p[6] <= '9') {
    const char *r = p + 6;
    uint32_t pid = 0;
    while (*r >= '0' && *r <= '9')
      pid = pid * 10 + (uint32_t)(*r++ - '0');
    if (pid != proc->pid || strncmp(r, "/fd/", 4) != 0)
      return -1;
    q = r + 4;
  }
  if (!q || !*q)
    return -1;
  int n = 0;
  while (*q >= '0' && *q <= '9') {
    n = n * 10 + (*q++ - '0');
    if (n >= MAX_PROCESS_FDS)
      return -1;
  }
  return *q ? -1 : n;
}

static int64_t do_open_resolved(process_t *proc, const char *kpath,
                                int linux_flags, uint32_t mode) {
  // open() de /dev/fd/N o /proc/self/fd/N de una tuberia: en Linux abre el
  // mismo pipe. Aqui equivale a dup(N) (mismo extremo). Antes el nodo de
  // procfs era un stub de solo stat y fallaba con EPERM.
  {
    int pfd = proc_self_fd_num(proc, kpath);
    if (pfd >= 0 && proc->fds[pfd] && proc->fds[pfd]->node &&
        vfs_node_is_pipe(proc->fds[pfd]->node))
      return k_fcntl((uint64_t)pfd,
                     (linux_flags & LINUX_O_CLOEXEC) ? 1030 : 0 /* F_DUPFD */,
                     0, 0, 0);
  }
  // [fix] O_TMPFILE = __O_TMPFILE (0x400000) | O_DIRECTORY (0x10000).
  // Hay que comprobar AMBOS bits: O_DIRECTORY solo (0x10000) es un
  // flag válido que `ls .` y `ls /` pasan en cada invocación, y un
  // check con disyunción (`flags & 0x410000`) los rechazaría por error.
  //
  // Devolvemos -EISDIR (NO -EOPNOTSUPP ni -ENOENT): es lo que aceptan a la vez
  // glibc (tempname.c) y libglnx (ostree/Flatpak) como "este FS no tiene
  // O_TMPFILE, crea un fichero con nombre aleatorio". Con ENOENT, Flatpak no
  // podia crear repositorios y con EOPNOTSUPP fallaban ed/nano/less.
  if ((linux_flags & 0x410000) == 0x410000) {
    return -EISDIR;
  }

  if (linux_flags & 0x200000) // O_PATH: solo cuentan CLOEXEC, DIRECTORY y NOFOLLOW
    linux_flags &= 0x200000 | LINUX_O_CLOEXEC | 0x30000;
  int want_dir = (linux_flags & 0x10000) != 0;  // O_DIRECTORY
  int no_follow = (linux_flags & 0x20000) != 0; // O_NOFOLLOW

  // O_NONBLOCK viaja hasta ops->open y queda en fd->flags (F_GETFL).
  int aflags = (linux_flags & LINUX_O_ACCMODE) == LINUX_O_WRONLY  ? O_WRONLY
               : (linux_flags & LINUX_O_ACCMODE) == LINUX_O_RDWR ? O_RDWR
                                                                 : O_RDONLY;
  aflags |= (linux_flags & LINUX_O_NONBLOCK);
  aflags |= linux_flags & 0x200000; // O_PATH: un socket se abre asi (bubblewrap)
  if (linux_flags & 010000) // O_DSYNC (incluido en O_SYNC)
    aflags |= VFS_O_SYNC;

  int created_here = 0;
  int fd;
  // /dev/ptmx y /dev/pts/N los abre el VFS aparte.
  int is_pty = strcmp(kpath, "/dev/ptmx") == 0 || strncmp(kpath, "/dev/pts/", 9) == 0;
  if (is_pty) {
    fd = vfs_open_for_proc(proc, kpath, aflags);
  } else {
    int excl = (linux_flags & (LINUX_O_CREAT | LINUX_O_EXCL)) ==
               (LINUX_O_CREAT | LINUX_O_EXCL);
    // Con O_CREAT|O_EXCL un symlink cuenta como que ya existe, aunque cuelgue.
    int lerr = 0;
    vfs_node_t *node = vfs_lookup_err(kpath, no_follow || excl, &lerr);
    if (node && excl) {
      vfs_node_free(node);
      return -EEXIST;
    }
    if (!node && lerr == -ENOENT && (linux_flags & LINUX_O_CREAT) && !want_dir) {
      uint32_t cm = mode & 07777 & ~process_umask(proc);
      int crc = vfs_create(kpath, cm);
      if (crc == -EEXIST) { // otro se ha adelantado, o un enlace que cuelga
        if (excl)
          return crc;
        char *to = (char *)kmalloc_dirty(VFS_PATH_MAX);
        if (!to)
          return -ENOMEM;
        if (!no_follow && vfs_resolve_links(kpath, to) == 0)
          crc = vfs_create(to, cm);
        kfree(to);
      }
      if (crc == 0)
        created_here = 1;
      else if (crc != -EEXIST)
        return crc;
      node = vfs_lookup_err(kpath, no_follow, &lerr);
    }
    if (node && node->is_symlink) { // solo con O_NOFOLLOW
      vfs_node_free(node);
      // O_PATH|O_NOFOLLOW: el fd apunta al propio symlink (systemd/libudev).
      if (linux_flags & 0x200000)
        return vfs_open_nofollow_for_proc(proc, kpath, O_RDONLY);
      return -ELOOP;
    }
    int is_dir = node && (node->flags & VFS_DIRECTORY) != 0;
    if (!node) {
      fd = lerr;
    } else if (want_dir && !is_dir) {
      vfs_node_free(node);
      return -ENOTDIR;
    } else if (is_dir && ((linux_flags & LINUX_O_CREAT) || aflags & (O_WRONLY | O_RDWR))) {
      vfs_node_free(node);
      return -EISDIR;
    } else {
      // Para truncar hace falta permiso de escritura en el mount.
      fd = vfs_open_node_for_proc(
          proc, node, aflags | (created_here ? 0 : linux_flags & LINUX_O_TRUNC),
          created_here);
    }
  }
  if (fd < 0) {
    // git/coreutils sondean ENOENT constantemente (buscan un objeto
    // loose antes de caer al packfile). Solo logueamos si NO es un
    // ENOENT "aburrido" — es decir, si falló algo que el caller
    // esperaba que existiera (create, write, exec...).
    int boring =
        (fd == -ENOENT &&
         !(linux_flags & (LINUX_O_CREAT | LINUX_O_WRONLY | LINUX_O_RDWR)));
    // Wine/glibc ponen nombre a cada hilo en /proc/<pid>/task/<tid>/comm.
    if (fd == -ENOENT && strncmp(kpath, "/proc/", 6) == 0) {
      const char *t = kpath + 6;
      while (*t && *t != '/') t++;
      if (strncmp(t, "/task/", 6) == 0)
        boring = 1;
    }
    if (!boring)
      LOG_INFO("[OPEN-FAIL] path='%s' flags=0x%x rc=%d", kpath, linux_flags,
               fd);
    return fd;
  }

  if (!created_here && (linux_flags & LINUX_O_TRUNC)) {
    file_descriptor_t *f = proc->fds[fd];
    if (f && f->node && f->node->ops && f->node->ops->truncate)
      (void)f->node->ops->truncate(f->node, 0);
  }
  if (linux_flags & LINUX_O_APPEND) {
    file_descriptor_t *f = proc->fds[fd];
    if (f && f->node) {
      f->offset = f->node->size;
      f->flags |= VFS_O_APPEND; // write() reposiciona al final en cada llamada
    }
  }
  return fd;
}

// Ahora do_open_common es solo "resolver user-ptr → path absoluto → open".
static int64_t do_open_common(process_t *proc, const char *raw_path,
                              int linux_flags, uint32_t mode) {
  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, raw_path, path, sizeof(path));
  if (rc != 0)
    return rc;
  return do_open_resolved(proc, path, linux_flags, mode);
}

static int64_t k_openat(uint64_t dfd, uint64_t path, uint64_t flags,
                        uint64_t mode, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  // [glibc] El cast debe ser a (int), NO a (int64_t). glibc pasa
  // AT_FDCWD cero-extendido (0x00000000FFFFFF9C), y el cast a int64_t
  // daría 4294967196 en lugar de -100, entrando al branch por error.
  if ((int)dfd != AT_FDCWD) {
    int kfd = (int)dfd;
    if (kfd < 0 || kfd >= MAX_PROCESS_FDS || !proc->fds[kfd])
      return -EBADF;
    vfs_node_t *dir_node = proc->fds[kfd]->node;
    if (!dir_node || !(dir_node->flags & VFS_DIRECTORY))
      return -ENOTDIR;

    char rel[VFS_PATH_MAX];
    long n = strncpy_from_user(rel, (const char *)path, sizeof(rel));
    if (n < 0)
      return -EFAULT;
    if (n == 0)
      return -EINVAL;

    char full[VFS_PATH_MAX];
    if (rel[0] == '/') {
      size_t rl = strlen(rel);
      if (rl >= sizeof(full))
        return -ENAMETOOLONG;
      memcpy(full, rel, rl + 1);
    } else {
      const char *base = dir_node->name;
      size_t bl = strlen(base);
      size_t rl = strlen(rel);
      int base_is_root = (bl == 1 && base[0] == '/');
      size_t needed = base_is_root ? (1 + rl + 1) : (bl + 1 + rl + 1);
      if (needed > sizeof(full))
        return -ENAMETOOLONG;
      if (base_is_root) {
        full[0] = '/';
        memcpy(full + 1, rel, rl + 1);
      } else {
        memcpy(full, base, bl);
        full[bl] = '/';
        memcpy(full + bl + 1, rel, rl + 1);
      }
    }

    char norm[VFS_PATH_MAX];
    int rc = jail_resolve(proc, rel[0] == '/', full, norm, sizeof(norm));
    if (rc != 0)
      return rc;
    return do_open_resolved(proc, norm, (int)flags, (uint32_t)mode);
  }

  return do_open_common(proc, (const char *)path, (int)flags, (uint32_t)mode);
}

static int64_t k_open(uint64_t path, uint64_t flags, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return do_open_common(proc, (const char *)path, (int)flags, (uint32_t)a3);
}

// creat(path, mode) == open(path, O_CREAT|O_WRONLY|O_TRUNC, mode). glibc la usa
// en wl-copy (fichero temporal del portapapeles).
static int64_t k_creat(uint64_t path, uint64_t mode, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return do_open_common(proc, (const char *)path,
                        LINUX_O_CREAT | LINUX_O_TRUNC | LINUX_O_WRONLY,
                        (uint32_t)mode);
}

// ---------- lseek ----------
static int64_t k_lseek(uint64_t fd, uint64_t offset, uint64_t whence,
                       uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return vfs_seek_for_proc(proc, (int)fd, (int64_t)offset, (int)whence);
}

// ---------- fstat / stat / fstatat ----------
// ---------- fstat / stat / fstatat ----------
static int64_t k_fstat(uint64_t fd, uint64_t statbuf, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!access_ok((void *)statbuf, sizeof(linux_stat_t)))
    return -EFAULT;

  vfs_stat_t vs;
  int rc = vfs_fstat_for_proc(proc, (int)fd, &vs);
  if (rc != 0)
    return rc;

  // [df] Device del FS subyacente, no un 1 fijo.
  uint64_t dev = 31;
  if ((int)fd >= 0 && (int)fd < MAX_PROCESS_FDS && proc->fds[fd] &&
      proc->fds[fd]->node)
    dev = fs_dev_id(vfs_node_sb(proc->fds[fd]->node));

  linux_stat_t ls;
  vfs_to_linux_stat(&vs, vs.size, dev, &ls);
  // Un memfd es un fichero sin nombre: Linux da st_nlink = 0, y su tamano es el
  // actual del objeto compartido (un nodo reabierto por /proc/self/fd/N guarda
  // una copia vieja; Firefox compara st_size con lo que va a mapear y, si es
  // menor, rechaza la memoria compartida: "PlatformHandle is not safe to map").
  if ((int)fd >= 0 && (int)fd < MAX_PROCESS_FDS && proc->fds[fd] &&
      memfd_is_node(proc->fds[fd]->node)) {
    ls.st_nlink = 0;
    int64_t msz = memfd_node_size(proc->fds[fd]->node);
    if (msz >= 0) {
      ls.st_size = msz;
      ls.st_blocks = (msz + 511) / 512;
    }
  }
  if (copy_to_user((void *)statbuf, &ls, sizeof(ls)) < 0)
    return -EFAULT;
  return 0;
}

static int64_t do_stat_path(process_t *proc, const char *upath,
                            uint64_t statbuf, uint64_t flags) {
  if (!access_ok((void *)statbuf, sizeof(linux_stat_t)))
    return -EFAULT;

  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, upath, path, sizeof(path));
  if (rc != 0)
    return rc;

  int no_follow = (flags & AT_SYMLINK_NOFOLLOW) ? 1 : 0;
  int lerr;
  vfs_node_t *node = vfs_lookup_err(path, no_follow, &lerr);
  if (!node)
    return lerr;

  vfs_stat_t vs = {
      .flags = node->flags,
      .size = node->size,
      .inode = node->inode,
      .mtime_sec = node->mtime_sec,
      .mode = node->mode,
      .uid = node->uid,
      .gid = node->gid,
      .rdev = node->rdev,
      .nlink = node->nlink,
      .atime_sec = node->atime_sec,
      .ctime_sec = node->ctime_sec,
      .blocks = node->blocks,
  };
  // [df] Capturar el device ANTES de liberar el nodo.
  uint64_t dev = fs_dev_id(vfs_node_sb(node));
  vfs_node_free(node);

  linux_stat_t ls;
  vfs_to_linux_stat(&vs, vs.size, dev, &ls);
  if (copy_to_user((void *)statbuf, &ls, sizeof(ls)) < 0)
    return -EFAULT;
  return 0;
}

static int64_t k_stat(uint64_t path, uint64_t statbuf, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return do_stat_path(proc, (const char *)path, statbuf, 0);
}

static int64_t k_lstat(uint64_t path, uint64_t statbuf, uint64_t a3,
                       uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return do_stat_path(proc, (const char *)path, statbuf, AT_SYMLINK_NOFOLLOW);
}

static int64_t k_fstatat(uint64_t dfd, uint64_t path, uint64_t statbuf,
                         uint64_t flags, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  if ((int)dfd == AT_FDCWD)
    return do_stat_path(proc, (const char *)path, statbuf, flags);

  // [FIX] dirfd real: combinar node->name + rel, como en k_openat.
  int kfd = (int)dfd;
  if (kfd < 0 || kfd >= MAX_PROCESS_FDS || !proc->fds[kfd])
    return -EBADF;
  vfs_node_t *dir_node = proc->fds[kfd]->node;
  if (!dir_node || !(dir_node->flags & VFS_DIRECTORY))
    return -ENOTDIR;

  char rel[VFS_PATH_MAX];
  long n = strncpy_from_user(rel, (const char *)path, sizeof(rel));
  if (n < 0)
    return -EFAULT;
  if (n == 0)
    return -EINVAL;

  char full[VFS_PATH_MAX];
  if (rel[0] == '/') {
    size_t rl = strlen(rel);
    if (rl >= sizeof(full))
      return -ENAMETOOLONG;
    memcpy(full, rel, rl + 1);
  } else {
    const char *base = dir_node->name;
    size_t bl = strlen(base);
    size_t rl = strlen(rel);
    int base_is_root = (bl == 1 && base[0] == '/');
    size_t needed = base_is_root ? (1 + rl + 1) : (bl + 1 + rl + 1);
    if (needed > sizeof(full))
      return -ENAMETOOLONG;
    if (base_is_root) {
      full[0] = '/';
      memcpy(full + 1, rel, rl + 1);
    } else {
      memcpy(full, base, bl);
      full[bl] = '/';
      memcpy(full + bl + 1, rel, rl + 1);
    }
  }

  char norm[VFS_PATH_MAX];
  int rc = jail_resolve(proc, rel[0] == '/', full, norm, sizeof(norm));
  if (rc != 0)
    return rc;

  if (!access_ok((void *)statbuf, sizeof(linux_stat_t)))
    return -EFAULT;

  int no_follow = (flags & AT_SYMLINK_NOFOLLOW) ? 1 : 0;
  int lerr;
  vfs_node_t *node = vfs_lookup_err(norm, no_follow, &lerr);
  if (!node)
    return lerr;

  vfs_stat_t vs = {
      .flags = node->flags,
      .size = node->size,
      .inode = node->inode,
      .mtime_sec = node->mtime_sec,
      .mode = node->mode,
      .uid = node->uid,
      .gid = node->gid,
      .rdev = node->rdev,
      .nlink = node->nlink,
      .atime_sec = node->atime_sec,
      .ctime_sec = node->ctime_sec,
      .blocks = node->blocks,
  };
  // [df] Capturar el device ANTES de liberar el nodo.
  uint64_t dev = fs_dev_id(vfs_node_sb(node));
  vfs_node_free(node);

  linux_stat_t ls;
  vfs_to_linux_stat(&vs, vs.size, dev, &ls);
  if (copy_to_user((void *)statbuf, &ls, sizeof(ls)) < 0)
    return -EFAULT;
  return 0;
}

// ---------- access ----------
static int64_t k_access(uint64_t path, uint64_t mode, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  char p[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path, p, sizeof(p));
  if (rc != 0)
    return rc;

  int lerr;
  vfs_node_t *node = vfs_lookup_err(p, 0, &lerr);
  if (!node)
    return lerr;

  // [3.4.d] access(2) usa REAL uid/gid, no efectivos. Como hoy no hay
  // setuid activo, euid == uid siempre; cuando lo haya, habrá que
  // cambiar vfs_check_access para aceptar un flag.
  int acc = vfs_check_access_real(node, (int)mode);
  vfs_node_free(node);
  return acc;
}

// ---------- mkdir / unlink / rename ----------
static int64_t k_mkdir(uint64_t path, uint64_t mode, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char p[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path, p, sizeof(p));
  if (rc != 0)
    return rc;
  // [3.4.c] El mode de mkdir(2) ya viene filtrado por umask. Si el
  // caller pasa 0, usamos 0777 & ~umask (como hace glibc).
  uint32_t m = (uint32_t)mode;
  if (m == 0)
    m = 0777;
  m &= ~process_umask(proc);
  return vfs_mkdir(p, m);
}

// Resuelve `upath` (puntero de usuario) relativo a `dfd`. AT_FDCWD => cwd.
static int resolve_at_path(process_t *proc, int dfd, const char *upath,
                           char *out, size_t outlen) {
  if (dfd == AT_FDCWD)
    return resolve_user_path(proc, upath, out, outlen);
  if (dfd < 0 || dfd >= MAX_PROCESS_FDS || !proc->fds[dfd])
    return -EBADF;
  vfs_node_t *dir_node = proc->fds[dfd]->node;
  if (!dir_node || !(dir_node->flags & VFS_DIRECTORY))
    return -ENOTDIR;

  char rel[VFS_PATH_MAX];
  long n = strncpy_from_user(rel, upath, sizeof(rel));
  if (n < 0)
    return -EFAULT;
  if (n == 0)
    return -EINVAL;
  if (rel[0] == '/')
    return jail_resolve(proc, 1, rel, out, outlen);

  char full[VFS_PATH_MAX];
  const char *base = dir_node->name;
  size_t bl = strlen(base), rl = strlen(rel);
  int root = (bl == 1 && base[0] == '/');
  if ((root ? 1 + rl + 1 : bl + 1 + rl + 1) > sizeof(full))
    return -ENAMETOOLONG;
  if (root) {
    full[0] = '/';
    memcpy(full + 1, rel, rl + 1);
  } else {
    memcpy(full, base, bl);
    full[bl] = '/';
    memcpy(full + bl + 1, rel, rl + 1);
  }
  return jail_resolve(proc, 0, full, out, outlen);
}

static int64_t k_mkdirat(uint64_t dfd, uint64_t path, uint64_t mode,
                         uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char p[VFS_PATH_MAX];
  int rc = resolve_at_path(proc, (int)dfd, (const char *)path, p, sizeof(p));
  if (rc != 0)
    return rc;
  uint32_t m = (uint32_t)mode ? (uint32_t)mode : 0777;
  return vfs_mkdir(p, m & ~process_umask(proc));
}

static int64_t k_unlinkat(uint64_t dfd, uint64_t path, uint64_t flags,
                          uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (flags & ~(uint64_t)AT_REMOVEDIR)
    return -EINVAL;
  char p[VFS_PATH_MAX];
  int rc = resolve_at_path(proc, (int)dfd, (const char *)path, p, sizeof(p));
  if (rc != 0)
    return rc;
  int lerr;
  vfs_node_t *n = vfs_lookup_err(p, 1, &lerr);
  if (!n)
    return lerr;
  int is_dir = (n->flags & VFS_DIRECTORY) != 0;
  vfs_node_free(n);
  if ((flags & AT_REMOVEDIR) && !is_dir)
    return -ENOTDIR;
  if (!(flags & AT_REMOVEDIR) && is_dir)
    return -EISDIR;
  return vfs_unlink(p);
}

static int64_t k_renameat(uint64_t odfd, uint64_t oldp, uint64_t ndfd,
                          uint64_t newp, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char op[VFS_PATH_MAX], np[VFS_PATH_MAX];
  int rc = resolve_at_path(proc, (int)odfd, (const char *)oldp, op, sizeof(op));
  if (rc != 0)
    return rc;
  rc = resolve_at_path(proc, (int)ndfd, (const char *)newp, np, sizeof(np));
  if (rc != 0)
    return rc;
  return vfs_rename(op, np);
}

static int64_t k_unlink(uint64_t path, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  // unlink(2) = unlinkat(AT_FDCWD, path, 0): un directorio da -EISDIR.
  return k_unlinkat((uint64_t)AT_FDCWD, path, 0, 0, 0);
}

static int64_t k_rename(uint64_t oldp, uint64_t newp, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char op[VFS_PATH_MAX], np[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)oldp, op, sizeof(op));
  if (rc != 0)
    return rc;
  rc = resolve_user_path(proc, (const char *)newp, np, sizeof(np));
  if (rc != 0)
    return rc;
  return vfs_rename(op, np);
}

// ---------- chdir / getcwd ----------
static int64_t k_chdir(uint64_t path, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char p[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path, p, sizeof(p));
  if (rc != 0)
    return rc;

  int lerr;
  vfs_node_t *node = vfs_lookup_err(p, 0, &lerr);
  if (!node)
    return lerr;
  if (!(node->flags & VFS_DIRECTORY)) {
    vfs_node_free(node);
    return -ENOTDIR;
  }

  // [3.4.d] Requerir X para entrar al directorio.
  int acc = vfs_check_access(node, VFS_X_OK);
  if (acc != 0) {
    vfs_node_free(node);
    return acc;
  }

  vfs_node_free(node);

  return process_fs_set_cwd(proc, p);
}

static int64_t k_fchdir(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  int kfd = (int)fd;
  if (kfd < 0 || kfd >= MAX_PROCESS_FDS || !proc->fds[kfd])
    return -EBADF;
  vfs_node_t *node = proc->fds[kfd]->node;
  if (!node || !(node->flags & VFS_DIRECTORY))
    return -ENOTDIR;

  // Copiamos node->name (path completo del directorio) a proc->fs->cwd.
  return process_fs_set_cwd(proc, node->name);
}

static int64_t k_getcwd(uint64_t buf, uint64_t size, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!buf || size == 0)
    return -EINVAL;
  char cwb[VFS_PATH_MAX], rtb[VFS_PATH_MAX];
  const char *cw = cwb;
  if (process_fs_snapshot(proc, cwb, sizeof(cwb), rtb, sizeof(rtb))) {
    size_t rl = strlen(rtb);
    if (strncmp(cw, rtb, rl) == 0 && (cw[rl] == '/' || cw[rl] == '\0'))
      cw = cw[rl] ? cw + rl : "/";
    else
      cw = "/";
  }
  size_t len = strlen(cw) + 1;
  if (len > (size_t)size)
    return -ERANGE;
  if (copy_to_user((void *)buf, cw, len) < 0)
    return -EFAULT;
  return (int64_t)len;
}

// ---------- mmap / munmap / mprotect / brk ----------
//
// Linux x86_64: mmap(addr, length, prot, flags, fd, offset)
//   rdi=addr, rsi=length, rdx=prot, r10=flags, r8=fd, r9=offset
//
// El dispatcher pasa 5 args (rdi,rsi,rdx,r10,r8) → fd llega como a5.
// El offset (r9) hay que leerlo desde el trap frame; el dispatcher no
// lo propaga.
static int64_t k_mmap(uint64_t addr, uint64_t length, uint64_t prot,
                      uint64_t flags, uint64_t fd) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  registers_t *regs = syscall_current_regs();
  uint64_t offset = regs ? regs->r9 : 0;

  return sys_mmap(proc, addr, length, prot, flags, (int)fd, offset);
}

static int64_t k_munmap(uint64_t addr, uint64_t length, uint64_t a3,
                        uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return sys_munmap(proc, addr, length);
}

static int64_t k_mremap(uint64_t old_addr, uint64_t old_size, uint64_t new_size,
                        uint64_t flags, uint64_t new_addr) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return sys_mremap(proc, old_addr, old_size, new_size, flags, new_addr);
}

// ---------- madvise ----------
//
// madvise(addr, len, advice). Linux lo usa para hints de VM. Ninguno
// de los advices cambia el comportamiento visible para Aurora hoy:
//   MADV_NORMAL/RANDOM/SEQUENTIAL/WILLNEED: hints, no-op.
//   MADV_DONTNEED/MADV_FREE: liberar páginas. Implementarlo bien
//   requiere partir VMAs a nivel de página. De momento aceptamos y no
//   hacemos nada (el contenido sigue accesible — degradación benigna).
static int64_t k_madvise(uint64_t addr, uint64_t len, uint64_t advice,
                         uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return sys_madvise(proc, addr, len, advice);
}

// msync(addr, len, flags): vuelca los ficheros respaldados por MAP_SHARED que
// toquen [addr, addr+len). Siempre síncrono (MS_ASYNC/MS_SYNC dan igual).
static int64_t k_msync(uint64_t addr, uint64_t len, uint64_t flags, uint64_t a4,
                       uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if ((addr & 0xFFF) || (flags & ~7ULL))
    return -EINVAL;
  uint64_t end = addr + len;
  if (end < addr)
    return -ENOMEM;
  // El fsync va sin mm_lock (es E/S), y se sigue por direccion: entre medias otro
  // hilo puede cambiar los mapeos.
  int rc = 0;
  vfs_node_t *last = NULL;
  for (uint64_t at = addr; at < end;) {
    mm_lock(proc);
    vma_t *v = vma_first(proc, at);
    vfs_node_t *n = NULL;
    if (v && v->start < end) {
      at = v->end;
      if (v->type == VMA_SHARED && v->file_fd && v->file_fd->node &&
          v->file_fd->node->ops && v->file_fd->node->ops->fsync &&
          v->file_fd->node != last) {
        n = v->file_fd->node;
        vfs_node_ref(n);
      }
    } else {
      at = end;
    }
    mm_unlock(proc);
    if (!n)
      continue;
    int r = n->ops->fsync(n);
    if (r != 0)
      rc = r;
    if (last)
      vfs_node_free(last);
    last = n;
  }
  if (last)
    vfs_node_free(last);
  return rc;
}

static int64_t k_brk(uint64_t addr, uint64_t a2, uint64_t a3, uint64_t a4,
                     uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  uint64_t old = proc->heap_end;
  if (addr == 0)
    return (int64_t)old;

  if (addr < proc->heap_start || addr > proc->heap_max)
    return (int64_t)old;

  int64_t delta = (int64_t)(addr - old);
  void *r = process_sbrk(proc, delta);
  if (r == (void *)-1)
    return (int64_t)old;
  return (int64_t)addr;
}

// ---------- espacios de PID: pid de usuario <-> pid global ----------
// El kernel usa siempre el pid global; las syscalls traducen aqui. Dentro del
// espacio inicial no cambia nada.
static int in_pidns(process_t *self) { return self && pidns_of(self)->level > 0; }

// Proceso vivo que el llamante conoce como `upid`.
static process_t *find_user_pid(uint32_t upid) {
  process_t *self = process_current();
  if (!in_pidns(self))
    return process_find_by_pid(upid);
  uint32_t g = process_gpid_from_user(self, upid, 0);
  return g ? process_find_by_pid(g) : NULL;
}

// Pid global de un pid de usuario (0 = no existe en su espacio).
static uint32_t user_to_gpid(uint32_t upid) {
  process_t *self = process_current();
  if (!in_pidns(self))
    return upid;
  return process_gpid_from_user(self, upid, 0);
}

// Id de hilo recibido de usuario -> tid global. Los lideres se traducen por su
// pid de espacio; los demas hilos conservan su tid global.
static uint32_t user_tid_to_global(uint32_t tid) {
  process_t *self = process_current();
  if (!in_pidns(self))
    return tid;
  uint32_t g = process_gpid_from_user(self, tid, 0);
  return g ? g : tid;
}

// tid que ve el llamante de su propio hilo: el lider, su pid en el espacio.
static uint32_t self_user_tid(task_t *t) {
  process_t *self = process_current();
  uint32_t tid = task_tid(t);
  if (in_pidns(self) && tid == self->pid)
    return process_user_pid(self, self);
  return tid;
}

// pid global (de un pgid/sid guardado) -> el que ve el llamante; 0 si no lo ve.
static uint32_t gpid_to_user(uint32_t gpid) {
  process_t *self = process_current();
  if (!in_pidns(self))
    return gpid;
  return process_gpid_to_user(self, gpid);
}

// ---------- getpid / set_tid_address / gettid ----------
static int64_t k_getpid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  return proc ? (int64_t)process_user_pid(proc, proc) : -EFAULT;
}

static int64_t k_set_tid_address(uint64_t tidptr, uint64_t a2, uint64_t a3,
                                 uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  task_t *t = sched_current();
  if (!t)
    return -EFAULT;
  t->clear_child_tid = (uint32_t *)tidptr;
  // Devuelve el tid (musl lo guarda como tid del hilo principal y raise()
  // hace tkill con el). Antes devolvia task->id, que no es ni pid ni tid.
  return (int64_t)self_user_tid(t);
}

// ---------- sysinfo (99) ----------
//
// Estructura Linux x86_64, 112 bytes. Rellenamos uptime, totalram,
// freeram, procs. loads[] a 0 (no medimos load average real). Los
// campos que no tocamos van a 0.
struct k_sysinfo {
  int64_t uptime;
  uint64_t loads[3];
  uint64_t totalram;
  uint64_t freeram;
  uint64_t sharedram;
  uint64_t bufferram;
  uint64_t totalswap;
  uint64_t freeswap;
  uint16_t procs;
  uint16_t pad;
  uint64_t totalhigh;
  uint64_t freehigh;
  uint32_t mem_unit;
  uint8_t _f[0];
};
_Static_assert(sizeof(struct k_sysinfo) == 112, "sysinfo layout x86_64");

struct count_ctx {
  uint32_t n;
};
static int count_proc_cb(process_t *p, void *arg) {
  (void)p;
  ((struct count_ctx *)arg)->n++;
  return 0;
}

static int64_t k_sysinfo(uint64_t info_ptr, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (!info_ptr)
    return -EFAULT;
  if (!access_ok((void *)info_ptr, sizeof(struct k_sysinfo)))
    return -EFAULT;

  struct k_sysinfo si;
  memset(&si, 0, sizeof(si));
  si.uptime = (int64_t)(sched_get_ticks() / 1000);
  si.loads[0] = si.loads[1] = si.loads[2] = 0;
  si.totalram = pmm_total_usable_pages() * (uint64_t)PAGE_SIZE; // [FIX B]
  si.freeram = pmm_free_pages_count() * (uint64_t)PAGE_SIZE;
  si.totalswap = swap_total_bytes();
  si.freeswap = swap_free_bytes();
  si.mem_unit = 1;

  struct count_ctx cc = {.n = 0};
  extern void process_for_each(int (*cb)(process_t *, void *), void *arg);
  process_for_each(count_proc_cb, &cc);
  si.procs = (uint16_t)(cc.n > 0xFFFF ? 0xFFFF : cc.n);

  if (copy_to_user((void *)info_ptr, &si, sizeof(si)) < 0)
    return -EFAULT;
  return 0;
}

// ---------- get/set uid/gid (POSIX) ----------
//
// [3.4.b] Aurora arranca como root. La semántica es la de Linux sin
// capabilities: uid==0 puede todo; el resto solo puede cambiar a
// valores que ya tiene.

static int64_t k_getuid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  return p ? (int64_t)cur_uid_view(p, p->uid) : -EFAULT;
}

static int64_t k_geteuid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                         uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  return p ? (int64_t)cur_uid_view(p, p->euid) : -EFAULT;
}

static int64_t k_getgid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  return p ? (int64_t)cur_gid_view(p, p->gid) : -EFAULT;
}

static int64_t k_getegid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                         uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  return p ? (int64_t)cur_gid_view(p, p->egid) : -EFAULT;
}

// setuid(uid). Linux x86_64:
//   - root: uid = euid = suid = uid_new
//   - no-root, uid_new == uid || euid || suid: euid = uid_new
//   - no-root, otro: EPERM
static int64_t k_setuid_raw(uint64_t uid, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  uint32_t u = cur_make_kuid(p, (uint32_t)uid);
  if (u == USERNS_NONE)
    return -EINVAL;
  if (cap_in_ns(p, CAP_SETUID)) {
    p->uid = u;
    p->euid = u;
    p->suid = u;
    p->fsuid = u;
    return 0;
  }
  if (u == p->uid || u == p->euid || u == p->suid) {
    p->euid = u;
    p->fsuid = u;
    return 0;
  }
  return -EPERM;
}

static int64_t k_setuid(uint64_t uid, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  process_t *p = process_current();
  uint32_t ou = p ? p->uid : 0, oe = p ? p->euid : 0, os = p ? p->suid : 0;
  int64_t rc = k_setuid_raw(uid, a2, a3, a4, a5);
  if (rc == 0 && p)
    process_caps_after_setuid(p, ou, oe, os);
  return rc;
}

static int64_t k_setgid(uint64_t gid, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  uint32_t g = cur_make_kgid(p, (uint32_t)gid);
  if (g == USERNS_NONE)
    return -EINVAL;
  if (cap_in_ns(p, CAP_SETGID)) {
    p->gid = g;
    p->egid = g;
    p->sgid = g;
    p->fsgid = g;
    return 0;
  }
  if (g == p->gid || g == p->egid || g == p->sgid) {
    p->egid = g;
    p->fsgid = g;
    return 0;
  }
  return -EPERM;
}

// setreuid(ruid, euid). -1 significa "no cambiar".
static int64_t k_setreuid_raw(uint64_t ruid, uint64_t euid, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  int32_t r = (int32_t)ruid;
  int32_t e = (int32_t)euid;
  if (r != -1) {
    uint32_t k_ = cur_make_kuid(p, (uint32_t)r);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    r = (int32_t)k_;
  }
  if (e != -1) {
    uint32_t k_ = cur_make_kuid(p, (uint32_t)e);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    e = (int32_t)k_;
  }
  int was_root = (cap_in_ns(p, CAP_SETUID));

  if (r != -1) {
    if (!was_root && (uint32_t)r != p->uid && (uint32_t)r != p->euid)
      return -EPERM;
    p->uid = (uint32_t)r;
    // Linux actualiza suid si ruid != old euid o euid cambia.
    if (was_root || (uint32_t)r != p->suid)
      p->suid = (uint32_t)r;
  }
  if (e != -1) {
    if (!was_root && (uint32_t)e != p->uid && (uint32_t)e != p->euid &&
        (uint32_t)e != p->suid)
      return -EPERM;
    p->euid = (uint32_t)e;
    p->fsuid = (uint32_t)e;
  }
  return 0;
}

static int64_t k_setreuid(uint64_t ruid, uint64_t euid, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  process_t *p = process_current();
  uint32_t ou = p ? p->uid : 0, oe = p ? p->euid : 0, os = p ? p->suid : 0;
  int64_t rc = k_setreuid_raw(ruid, euid, a3, a4, a5);
  if (rc == 0 && p)
    process_caps_after_setuid(p, ou, oe, os);
  return rc;
}

static int64_t k_setregid(uint64_t rgid, uint64_t egid, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  int32_t r = (int32_t)rgid;
  int32_t e = (int32_t)egid;
  if (r != -1) {
    uint32_t k_ = cur_make_kgid(p, (uint32_t)r);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    r = (int32_t)k_;
  }
  if (e != -1) {
    uint32_t k_ = cur_make_kgid(p, (uint32_t)e);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    e = (int32_t)k_;
  }
  int was_root = (cap_in_ns(p, CAP_SETGID));

  if (r != -1) {
    if (!was_root && (uint32_t)r != p->gid && (uint32_t)r != p->egid)
      return -EPERM;
    p->gid = (uint32_t)r;
    if (was_root || (uint32_t)r != p->sgid)
      p->sgid = (uint32_t)r;
  }
  if (e != -1) {
    if (!was_root && (uint32_t)e != p->gid && (uint32_t)e != p->egid &&
        (uint32_t)e != p->sgid)
      return -EPERM;
    p->egid = (uint32_t)e;
    p->fsgid = (uint32_t)e;
  }
  return 0;
}

// setresuid(ruid, euid, suid). -1 = no cambiar.
// Linux: si el proceso no es root, cada valor solo puede ir a uid/euid/suid
// actuales. Si lo es, puede ir a cualquier valor.
static int64_t k_setresuid_raw(uint64_t ruid, uint64_t euid, uint64_t suid,
                           uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  int32_t r = (int32_t)ruid, e = (int32_t)euid, s = (int32_t)suid;
  if (r != -1) {
    uint32_t k_ = cur_make_kuid(p, (uint32_t)r);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    r = (int32_t)k_;
  }
  if (e != -1) {
    uint32_t k_ = cur_make_kuid(p, (uint32_t)e);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    e = (int32_t)k_;
  }
  if (s != -1) {
    uint32_t k_ = cur_make_kuid(p, (uint32_t)s);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    s = (int32_t)k_;
  }
  int was_root = (cap_in_ns(p, CAP_SETUID));

  if (!was_root) {
    // Cada valor debe estar entre los uid/euid/suid actuales.
    if (r != -1 && (uint32_t)r != p->uid && (uint32_t)r != p->euid &&
        (uint32_t)r != p->suid)
      return -EPERM;
    if (e != -1 && (uint32_t)e != p->uid && (uint32_t)e != p->euid &&
        (uint32_t)e != p->suid)
      return -EPERM;
    if (s != -1 && (uint32_t)s != p->uid && (uint32_t)s != p->euid &&
        (uint32_t)s != p->suid)
      return -EPERM;
  }
  if (r != -1)
    p->uid = (uint32_t)r;
  if (e != -1) {
    p->euid = (uint32_t)e;
    p->fsuid = (uint32_t)e;
  }
  if (s != -1)
    p->suid = (uint32_t)s;
  return 0;
}

static int64_t k_setresuid(uint64_t ruid, uint64_t euid, uint64_t suid,
                           uint64_t a4, uint64_t a5) {
  process_t *p = process_current();
  uint32_t ou = p ? p->uid : 0, oe = p ? p->euid : 0, os = p ? p->suid : 0;
  int64_t rc = k_setresuid_raw(ruid, euid, suid, a4, a5);
  if (rc == 0 && p)
    process_caps_after_setuid(p, ou, oe, os);
  return rc;
}

static int64_t k_setresgid(uint64_t rgid, uint64_t egid, uint64_t sgid,
                           uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  int32_t r = (int32_t)rgid, e = (int32_t)egid, s = (int32_t)sgid;
  if (r != -1) {
    uint32_t k_ = cur_make_kgid(p, (uint32_t)r);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    r = (int32_t)k_;
  }
  if (e != -1) {
    uint32_t k_ = cur_make_kgid(p, (uint32_t)e);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    e = (int32_t)k_;
  }
  if (s != -1) {
    uint32_t k_ = cur_make_kgid(p, (uint32_t)s);
    if (k_ == USERNS_NONE)
      return -EINVAL;
    s = (int32_t)k_;
  }
  int was_root = (cap_in_ns(p, CAP_SETGID));

  if (!was_root) {
    if (r != -1 && (uint32_t)r != p->gid && (uint32_t)r != p->egid &&
        (uint32_t)r != p->sgid)
      return -EPERM;
    if (e != -1 && (uint32_t)e != p->gid && (uint32_t)e != p->egid &&
        (uint32_t)e != p->sgid)
      return -EPERM;
    if (s != -1 && (uint32_t)s != p->gid && (uint32_t)s != p->egid &&
        (uint32_t)s != p->sgid)
      return -EPERM;
  }
  if (r != -1)
    p->gid = (uint32_t)r;
  if (e != -1) {
    p->egid = (uint32_t)e;
    p->fsgid = (uint32_t)e;
  }
  if (s != -1)
    p->sgid = (uint32_t)s;
  return 0;
}

// getresuid(&ruid, &euid, &suid): escribe tres uint32_t en userland.
static int64_t k_getresuid(uint64_t r_ptr, uint64_t e_ptr, uint64_t s_ptr,
                           uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  uint32_t vals[3] = {cur_uid_view(p, p->uid), cur_uid_view(p, p->euid),
                      cur_uid_view(p, p->suid)};
  uint64_t ptrs[3] = {r_ptr, e_ptr, s_ptr};
  for (int i = 0; i < 3; i++) {
    if (ptrs[i] == 0)
      continue;
    if (!access_ok((void *)ptrs[i], sizeof(uint32_t)))
      return -EFAULT;
    if (copy_to_user((void *)ptrs[i], &vals[i], sizeof(uint32_t)) < 0)
      return -EFAULT;
  }
  return 0;
}

static int64_t k_getresgid(uint64_t r_ptr, uint64_t e_ptr, uint64_t s_ptr,
                           uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  uint32_t vals[3] = {cur_gid_view(p, p->gid), cur_gid_view(p, p->egid),
                      cur_gid_view(p, p->sgid)};
  uint64_t ptrs[3] = {r_ptr, e_ptr, s_ptr};
  for (int i = 0; i < 3; i++) {
    if (ptrs[i] == 0)
      continue;
    if (!access_ok((void *)ptrs[i], sizeof(uint32_t)))
      return -EFAULT;
    if (copy_to_user((void *)ptrs[i], &vals[i], sizeof(uint32_t)) < 0)
      return -EFAULT;
  }
  return 0;
}

// setfsuid / setfsgid. Solo un proceso con euid==0 puede cambiarlos a
// algo distinto de los uid/gid actuales. Los usan algunas libc para
// cambiar credenciales temporalmente.
static int64_t k_setfsuid(uint64_t uid, uint64_t a2, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  uint32_t old = cur_uid_view(p, p->fsuid);
  uint32_t u = cur_make_kuid(p, (uint32_t)uid);
  if (u == USERNS_NONE)
    return (int64_t)old;
  uint32_t oldk = p->fsuid;
  if (cap_in_ns(p, CAP_SETUID) || u == p->uid || u == p->euid || u == p->suid ||
      u == p->fsuid)
    p->fsuid = u;
  {
    // [U6] Capacidades "de sistema de ficheros" siguen a fsuid (Linux).
    const uint64_t fsmask = (1ULL << CAP_CHOWN) | (1ULL << CAP_DAC_OVERRIDE) |
                            (1ULL << CAP_DAC_READ_SEARCH) | (1ULL << CAP_FOWNER) |
                            (1ULL << CAP_FSETID);
    int was0 = uid_rootlike(p, oldk), now0 = uid_rootlike(p, p->fsuid);
    if (was0 && !now0)
      p->cap_eff &= ~fsmask;
    else if (!was0 && now0)
      p->cap_eff |= (p->cap_prm & fsmask);
  }
  return (int64_t)old; // Linux devuelve el valor anterior
}

static int64_t k_setfsgid(uint64_t gid, uint64_t a2, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  uint32_t old = cur_gid_view(p, p->fsgid);
  uint32_t g = cur_make_kgid(p, (uint32_t)gid);
  if (g == USERNS_NONE)
    return (int64_t)old;
  if (cap_in_ns(p, CAP_SETGID) || g == p->gid || g == p->egid || g == p->sgid ||
      g == p->fsgid)
    p->fsgid = g;
  return (int64_t)old;
}

// getgroups(size, list). Sin grupos suplementarios, size==0 devuelve 0.
// Con size>0 devuelve -EINVAL si size < ngroups, o escribe los grupos.
static int64_t k_getgroups(uint64_t size, uint64_t list, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if (size == 0)
    return p->ngroups;
  if ((int)size < p->ngroups)
    return -EINVAL;
  if (p->ngroups == 0)
    return 0;
  if (!access_ok((void *)list, (size_t)p->ngroups * sizeof(uint32_t)))
    return -EFAULT;
  uint32_t gv[NGROUPS_MAX];
  for (int i = 0; i < p->ngroups && i < NGROUPS_MAX; i++)
    gv[i] = cur_gid_view(p, p->groups[i]);
  if (copy_to_user((void *)list, gv, (size_t)p->ngroups * sizeof(uint32_t)) < 0)
    return -EFAULT;
  return p->ngroups;
}

// setgroups(size, list). Solo root. Máximo NGROUPS_MAX.
static int64_t k_setgroups(uint64_t size, uint64_t list, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if (!cap_in_ns(p, CAP_SETGID))
    return -EPERM;
  if (p->userns && p->userns->setgroups_deny)
    return -EPERM;
  if (size > NGROUPS_MAX)
    return -EINVAL;
  if (size == 0) {
    p->ngroups = 0;
    return 0;
  }
  if (!access_ok((void *)list, (size_t)size * sizeof(uint32_t)))
    return -EFAULT;
  uint32_t tmp[NGROUPS_MAX];
  if (copy_from_user(tmp, (void *)list, (size_t)size * sizeof(uint32_t)) < 0)
    return -EFAULT;
  for (uint64_t i = 0; i < size; i++) {
    uint32_t kg = cur_make_kgid(p, tmp[i]);
    if (kg == USERNS_NONE)
      return -EINVAL;
    tmp[i] = kg;
  }
  for (uint64_t i = 0; i < size; i++)
    p->groups[i] = tmp[i];
  p->ngroups = (int)size;
  return 0;
}

// umask(mask): devuelve el anterior y establece el nuevo.
static int64_t k_umask(uint64_t mask, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  return (int64_t)process_umask_set(p, (uint32_t)mask & 0777);
}

// ---------- getppid ----------
static int64_t k_getppid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                         uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  // El padre fuera del espacio de PID (init del espacio): 0, como Linux.
  return (int64_t)gpid_to_user(proc->ppid);
}

// ---------- process groups / sessions ----------

static int64_t k_setpgid(uint64_t pid, uint64_t pgid, uint64_t a3, uint64_t a4,
                         uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  process_t *self = process_current();
  if (!self)
    return -EFAULT;

  // pid y pgid llegan en el espacio de PID del llamante; dentro se usan los globales.
  process_t *target = (pid == 0) ? self : find_user_pid((uint32_t)pid);
  if (!target)
    return -ESRCH;
  uint32_t target_pid = target->pid;
  uint32_t target_pgid = target_pid;
  if (pgid != 0 && (!in_pidns(self) || (uint32_t)pgid != process_user_pid(target, self))) {
    target_pgid = process_pgid_from_user(self, (uint32_t)pgid);
    if (!target_pgid)
      return -EPERM;
  }

  if (target_pgid == 0)
    return -EINVAL;

  // Solo puedes cambiar tu propio grupo, o el de un hijo directo.
  if (target_pid != self->pid && target->ppid != self->pid)
    return -EPERM;

  // No puedes mover un proceso a otra sesión.
  if (target->sid != self->sid)
    return -EPERM;

  // Un session leader no puede cambiar su grupo.
  if (target->sid == target->pid)
    return -EPERM;

  // El pgid debe existir: o es el pid del target mismo (crea grupo),
  // o hay algún proceso en ese grupo dentro de la misma sesión.
  if (target_pgid != target_pid) {
    process_t *p = process_find_by_pid(target_pgid);
    if (!p || p->pgid != target_pgid || p->sid != target->sid)
      return -EPERM;
  }

  target->pgid = target_pgid;
  process_set_pgid_ns(target, target_pgid);
  return 0;
}

static int64_t k_getpgid(uint64_t pid, uint64_t a2, uint64_t a3, uint64_t a4,
                         uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *self = process_current();
  if (!self)
    return -EFAULT;

  process_t *target = (pid == 0) ? self : find_user_pid((uint32_t)pid);
  if (!target)
    return -ESRCH;
  return (int64_t)process_pgid_user(target, self);
}

static int64_t k_getpgrp(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                         uint64_t a5) {
  return k_getpgid(0, a2, a3, a4, a5);
}

static int64_t k_setsid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *self = process_current();
  if (!self)
    return -EFAULT;

  // Si ya es líder de sesión, no puede volver a crearla.
  if (self->sid == self->pid)
    return -EPERM;

  self->sid = self->pid;
  self->pgid = self->pid;
  process_set_sid_ns(self);
  self->ctty = NULL; // [CTTY] setsid desasocia el terminal de control
  return (int64_t)process_user_pid(self, self);
}

static int64_t k_getsid(uint64_t pid, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *self = process_current();
  if (!self)
    return -EFAULT;

  process_t *target = (pid == 0) ? self : find_user_pid((uint32_t)pid);
  if (!target)
    return -ESRCH;
  return (int64_t)process_sid_user(target, self);
}

// ---------- prctl ----------
//
// Multiplexado. Aurora no tiene namespaces ni core dumps: lo desconocido
// se acepta con 0 (éxito), como antes.
//
//   1/2 PR_SET/GET_PDEATHSIG → real (señal al morir el padre)
//   3  PR_GET_DUMPABLE    → devolver 1
//   4  PR_SET_DUMPABLE    → ignorar
//   15 PR_SET_NAME        → real en el hilo principal (comm: ps, top,
//                           /proc/PID/comm); en los demás hilos se ignora
//   16 PR_GET_NAME        → comm del proceso
//   38/39 PR_SET/GET_NO_NEW_PRIVS → real (execve ya no concede setuid)
static int64_t k_prctl(uint64_t option, uint64_t arg2, uint64_t arg3,
                       uint64_t arg4, uint64_t arg5) {
  switch (option) {
  case 3: /* PR_GET_DUMPABLE */
    return 1;
  case 8: /* PR_SET_KEEPCAPS */ {
    process_t *pp = process_current();
    if (!pp || arg2 > 1)
      return -EINVAL;
    pp->keepcaps = (uint8_t)arg2;
    return 0;
  }
  case 7: /* PR_GET_KEEPCAPS */ {
    process_t *pp = process_current();
    return pp ? pp->keepcaps : 0;
  }
  case 23: /* PR_CAPBSET_READ */ {
    process_t *pp = process_current();
    if (!pp || arg2 > CAP_LAST_CAP)
      return -EINVAL;
    return (pp->cap_bnd >> arg2) & 1;
  }
  case 24: /* PR_CAPBSET_DROP */ {
    process_t *pp = process_current();
    if (!pp || arg2 > CAP_LAST_CAP)
      return -EINVAL;
    if (!cap_raised(pp, CAP_SETPCAP))
      return -EPERM;
    pp->cap_bnd &= ~(1ULL << arg2);
    return 0;
  }
  case 47: /* PR_CAP_AMBIENT: 1=IS_SET 2=RAISE 3=LOWER 4=CLEAR_ALL */ {
    process_t *pp = process_current();
    if (!pp)
      return -EINVAL;
    if (arg2 == 4) {
      pp->cap_amb = 0;
      return 0;
    }
    if (arg3 > CAP_LAST_CAP)
      return -EINVAL;
    uint64_t bit = 1ULL << arg3;
    if (arg2 == 1)
      return (pp->cap_amb & bit) != 0;
    if (arg2 == 3) {
      pp->cap_amb &= ~bit;
      return 0;
    }
    if (arg2 == 2) {
      if (!(pp->cap_prm & bit) || !(pp->cap_inh & bit))
        return -EPERM;
      pp->cap_amb |= bit;
      return 0;
    }
    return -EINVAL;
  }
  case 21: /* PR_GET_SECCOMP */ {
    process_t *pp = process_current();
    return pp ? pp->seccomp_mode : 0;
  }
  case 22: /* PR_SET_SECCOMP */ {
    process_t *pp = process_current();
    if (!pp)
      return -EINVAL;
    if (arg2 == 1)
      return seccomp_install_strict(pp);
    if (arg2 == 2) {
      // arg3 = struct sock_fprog { u16 len; struct sock_filter *filter; }
      uint64_t prog = arg3, hdr[2];
      if (!prog || copy_from_user(hdr, (const void *)prog, 16) != 0)
        return -EFAULT;
      return seccomp_install_filter(pp, prog, 0);
    }
    return -EINVAL;
  }
  case 38: /* PR_SET_NO_NEW_PRIVS: solo 1, irreversible */ {
    if (arg2 != 1 || arg3 || arg4 || arg5)
      return -EINVAL;
    process_t *pp = process_current();
    if (pp)
      pp->no_new_privs = 1;
    return 0;
  }
  case 39: /* PR_GET_NO_NEW_PRIVS */ {
    process_t *pp = process_current();
    return pp ? pp->no_new_privs : 0;
  }
  case 1: /* PR_SET_PDEATHSIG */ {
    process_t *pp = process_current();
    if (arg2 >= 65)
      return -EINVAL;
    if (pp)
      pp->pdeath_sig = (int)arg2;
    return 0;
  }
  case 2: /* PR_GET_PDEATHSIG */ {
    process_t *pp = process_current();
    int v = pp ? pp->pdeath_sig : 0;
    if (!arg2 || copy_to_user((void *)arg2, &v, sizeof(v)) < 0)
      return -EFAULT;
    return 0;
  }
  case 15: /* PR_SET_NAME */ {
    process_t *pp = process_current();
    task_t *t = sched_current();
    char nm[16];
    if (!arg2)
      return -EFAULT;
    // Hasta 16 bytes; Linux trunca a 15 + terminador.
    if (copy_from_user(nm, (void *)arg2, sizeof(nm)) < 0) {
      // Puede acabar cerca del final de una página: byte a byte.
      size_t i = 0;
      for (; i < sizeof(nm); i++)
        if (copy_from_user(&nm[i], (void *)(arg2 + i), 1) < 0 || !nm[i])
          break;
      if (i == 0)
        return -EFAULT;
      if (i == sizeof(nm))
        i--;
      nm[i] = 0;
    }
    nm[15] = 0;
    if (pp && t && t->tid == 0)
      memcpy(pp->comm, nm, sizeof(nm));
    return 0;
  }
  case 16: /* PR_GET_NAME */ {
    process_t *pp = process_current();
    char nm[16] = {0};
    if (pp) {
      const char *src = pp->comm[0] ? pp->comm : pp->name;
      for (int i = 0; i < 15 && src[i]; i++)
        nm[i] = src[i];
    }
    if (!arg2 || copy_to_user((void *)arg2, nm, sizeof(nm)) < 0)
      return -EFAULT;
    return 0;
  }
  default:
    return 0;
  }
}

// ---------- kill ----------
static int64_t k_kill(uint64_t pid, uint64_t sig, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  int32_t kpid = (int32_t)pid;
  int ksig = (int)sig;

  // Dentro de un espacio de PID, el pid o grupo llegan en ese espacio.
  if (in_pidns(process_current())) {
    if (kpid > 0) {
      uint32_t g = user_to_gpid((uint32_t)kpid);
      if (!g)
        return -ESRCH;
      kpid = (int32_t)g;
    } else if (kpid < -1) {
      // El lider del grupo puede haber salido ya: vale tambien un zombi.
      uint32_t g = process_pgid_from_user(process_current(), (uint32_t)(-kpid));
      if (!g)
        return -ESRCH;
      kpid = -(int32_t)g;
    }
  }
  if (kpid == -1 && ksig != 0 && ksig > 0 && ksig < SIG_MAX) {
    // kill(-1): todos los procesos visibles (los de su espacio de PID), salvo el
    // propio y el pid 1 global.
    return process_signal_all_visible(process_current(), ksig);
  }

  // Señal 0 = comprobar existencia, sin enviar. Linux la acepta.
  if (ksig == 0) {
    if (kpid > 0) {
      process_t *tp = process_find_by_pid((uint32_t)kpid);
      if (!tp)
        return -ESRCH;
      return process_may_signal(process_current(), tp) ? 0 : -EPERM;
    }
    if (kpid == 0)
      return process_current() ? 0 : -ESRCH;
    return process_pgrp_exists((uint32_t)(-kpid)) ? 0 : -ESRCH;
  }

  if (ksig < 1 || ksig >= SIG_MAX)
    return -EINVAL;

  if (kpid > 0) {
    // [U1.3] Permisos de kill(2).
    process_t *tp = process_find_by_pid((uint32_t)kpid);
    if (tp && !process_may_signal(process_current(), tp))
      return -EPERM;
    {
      // El init de un espacio de PID ignora las senales sin manejador que le
      // llegan desde dentro de su espacio (salvo KILL/STOP desde fuera).
      process_t *self = process_current();
      if (tp && self && pidns_init_drops(self, tp, ksig))
        return 0;
    }
    int r = process_kill((uint32_t)kpid, ksig);
    if (r == -ESRCH) {
      // Como Linux, kill() con el tid de un hilo secundario va a su proceso.
      task_t *th = sched_find_tid_get((uint32_t)kpid);
      if (th) {
        r = th->proc ? process_kill(th->proc->pid, ksig) : -ESRCH;
        task_put(th);
      }
    }
    return r;
  }
  if (kpid == 0) {
    // kill(0, sig): todo el grupo de procesos del que llama (antes solo se
    // lo mandaba a si mismo; `timeout` de coreutils cuenta con el grupo).
    process_t *self = process_current();
    if (!self)
      return -ESRCH;
    int n = process_signal_pgrp_checked(self->pgid, 1ULL << ksig, self);
    return n < 0 ? n : 0;
  }

  // kpid < 0: enviar a todos los procesos del grupo -kpid.
  uint32_t grp = (uint32_t)(-kpid);
  int n = process_signal_pgrp_checked(grp, 1ULL << ksig, process_current());
  return n < 0 ? n : 0;
}

// ---------- pipe / dup2 ----------
static int64_t k_pipe_impl(uint64_t fds_ptr, int *out_rd, int *out_wr) {
  if (!fds_ptr) {
    LOG_ERR("[PIPE] return -EINVAL (fds_ptr=NULL)");
    return -EINVAL;
  }
  if (!access_ok((void *)fds_ptr, 2 * sizeof(int))) {
    LOG_ERR("[PIPE] return -EFAULT (access_ok falla, fds_ptr=%p)",
            (void *)fds_ptr);
    return -EFAULT;
  }

  process_t *proc = process_current();
  if (!proc) {
    LOG_ERR("[PIPE] return -EFAULT (no current process)");
    return -EFAULT;
  }

  int rd = -1, wr = -1;
  vfs_node_t *re = NULL, *we = NULL;
  int rc = vfs_pipe_create(&re, &we);
  if (rc != 0) {
    LOG_ERR("[PIPE] return rc=%d (vfs_pipe_create falló)", rc);
    return rc;
  }

  file_descriptor_t *rfd = (file_descriptor_t *)kzalloc(sizeof(*rfd));
  file_descriptor_t *wfd = (file_descriptor_t *)kzalloc(sizeof(*wfd));
  if (!rfd || !wfd) {
    kfree(rfd);
    kfree(wfd);
    vfs_node_free(re);
    vfs_node_free(we);
    return -ENOMEM;
  }

  rfd->node = re;
  rfd->flags = O_RDONLY;
  rfd->ref_count = 1;
  wait_queue_init(&rfd->read_wq);
  wait_queue_init(&rfd->write_wq);

  wfd->node = we;
  wfd->flags = O_WRONLY;
  wfd->ref_count = 1;
  wait_queue_init(&wfd->read_wq);
  wait_queue_init(&wfd->write_wq);

  // Instalacion bajo fd_lock: elegir los numeros sin cerrojo daba el mismo fd
  // a dos hilos que creaban pipes/abrian ficheros a la vez.
  rd = vfs_fd_install_ref(proc, rfd, 0);
  if (rd < 0) {
    vfs_fd_put_ref(rfd);
    vfs_fd_put_ref(wfd);
    return rd;
  }
  wr = vfs_fd_install_ref(proc, wfd, 0);
  if (wr < 0) {
    vfs_close_for_proc(proc, rd);
    vfs_fd_put_ref(wfd);
    return wr;
  }

  int user_fds[2] = {rd, wr};
  if (copy_to_user((void *)fds_ptr, user_fds, sizeof(user_fds)) < 0) {
    LOG_ERR("[PIPE] return -EFAULT (copy_to_user falló, fds_ptr=%p)",
            (void *)fds_ptr);
    vfs_close_for_proc(proc, rd);
    vfs_close_for_proc(proc, wr);
    return -EFAULT;
  }

  LOG_TRACE("[PIPE] OK rd=%d wr=%d", rd, wr);
  if (out_rd)
    *out_rd = rd;
  if (out_wr)
    *out_wr = wr;
  return 0;
}

static int64_t k_pipe(uint64_t fds_ptr, uint64_t a2, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return k_pipe_impl(fds_ptr, NULL, NULL);
}

static int64_t k_dup2(uint64_t oldfd, uint64_t newfd, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  int ofd = (int)oldfd, nfd = (int)newfd;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (ofd < 0 || ofd >= MAX_PROCESS_FDS || !proc->fds[ofd])
    return -EBADF;
  if (nfd < 0 || nfd >= MAX_PROCESS_FDS)
    return -EBADF;
  if (ofd == nfd)
    return nfd;

  file_descriptor_t *f = proc->fds[ofd];

  // Tomar la referencia ANTES de cerrar nfd: si nfd apuntaba al mismo
  // file_descriptor_t, el contador no puede llegar a 0 por el camino.
  __atomic_fetch_add(&f->ref_count, 1, __ATOMIC_ACQ_REL);

  if (proc->fds[nfd]) {
    vfs_close_for_proc(proc, nfd);
  }

  proc->fds[nfd] = f;
  fd_cloexec_clr(proc, nfd);
  // [FIX] ELIMINADA esta línea: el ref ya se incrementó arriba con
  // __atomic_fetch_add. Antes estaba duplicada y cada dup2 dejaba el
  // file_descriptor_t con un ref huérfano, así que el write end de un
  // pipe nunca llegaba a 0 y el reader bloqueaba en read() para siempre
  // (dmesg | wc -c).
  // f->ref_count++;
  return nfd;
}

static int64_t k_dup3(uint64_t oldfd, uint64_t newfd, uint64_t flags,
                      uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  // dup3 es dup2 + flag opcional. Solo O_CLOEXEC (0x80000) es válido.
  if (flags & ~0x80000ULL)
    return -EINVAL;
  // A diferencia de dup2, dup3(old, new) con old == new es EINVAL.
  if ((int)oldfd == (int)newfd)
    return -EINVAL;

  int64_t r = k_dup2(oldfd, newfd, 0, 0, 0);
  if (r < 0)
    return r;
  if (flags & 0x80000ULL) {
    process_t *p = process_current();
    if (p)
      fd_cloexec_set(p, (int)newfd);
  }
  return r;
}

// readv/writev sobre un fd por mensajes (/dev/fuse, socket DGRAM/SEQPACKET):
// un solo mensaje repartido en los trozos, no uno por trozo.
static int64_t msg_iov(process_t *proc, int fd, uint64_t iov_uptr,
                       uint64_t iovcnt, int write) {
  struct k_iovec *v = (struct k_iovec *)kmalloc(iovcnt * sizeof(*v));
  if (!v)
    return -ENOMEM;
  int64_t r = -EFAULT;
  uint8_t *buf = NULL;
  size_t total = 0;
  if (copy_from_user(v, (void *)iov_uptr, iovcnt * sizeof(*v)) < 0)
    goto out;
  for (uint64_t i = 0; i < iovcnt; i++) {
    if (v[i].iov_len > (1u << 20) || total + v[i].iov_len > (1u << 20)) {
      r = -EMSGSIZE;
      goto out;
    }
    if (v[i].iov_len &&
        !access_ok((void *)v[i].iov_base, (size_t)v[i].iov_len))
      goto out;
    total += (size_t)v[i].iov_len;
  }
  buf = (uint8_t *)kmalloc(total ? total : 1);
  if (!buf) {
    r = -ENOMEM;
    goto out;
  }
  if (write) {
    size_t off = 0;
    for (uint64_t i = 0; i < iovcnt; off += v[i].iov_len, i++)
      if (v[i].iov_len && copy_from_user(buf + off, (void *)v[i].iov_base,
                                         (size_t)v[i].iov_len) < 0)
        goto out;
  }
  r = vfs_msg_io(proc, fd, buf, total, write);
  if (!write && r > 0) {
    size_t off = 0;
    for (uint64_t i = 0; i < iovcnt && off < (size_t)r; i++) {
      size_t n = (size_t)v[i].iov_len;
      if (n > (size_t)r - off)
        n = (size_t)r - off;
      if (n && copy_to_user((void *)v[i].iov_base, buf + off, n) < 0) {
        r = -EFAULT;
        break;
      }
      off += n;
    }
  }
out:
  kfree(buf);
  kfree(v);
  return r;
}

static int64_t k_writev(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt,
                        uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (iovcnt == 0)
    return 0;
  if (iovcnt > 1024)
    return -EINVAL;
  if (!access_ok((void *)iov_uptr, iovcnt * sizeof(struct k_iovec)))
    return -EFAULT;

  if (vfs_fd_is_msg(proc, (int)fd))
    return msg_iov(proc, (int)fd, iov_uptr, iovcnt, 1);

  struct k_iovec local[16];
  int64_t total = 0;
  uint64_t done = 0;
  while (done < iovcnt) {
    uint64_t batch = iovcnt - done;
    if (batch > 16)
      batch = 16;
    if (copy_from_user(local,
                       (void *)(iov_uptr + done * sizeof(struct k_iovec)),
                       batch * sizeof(struct k_iovec)) < 0)
      return total > 0 ? total : -EFAULT;

    for (uint64_t i = 0; i < batch; i++) {
      if (local[i].iov_len == 0)
        continue;
      if (!access_ok((void *)local[i].iov_base, (size_t)local[i].iov_len))
        return total > 0 ? total : -EFAULT;
      int64_t r =
          vfs_write_for_proc(proc, (int)fd, (const void *)local[i].iov_base,
                             (size_t)local[i].iov_len);
      if (r < 0)
        return total > 0 ? total : r;
      total += r;
      // Short write: paramos y devolvemos lo que llevamos.
      if ((uint64_t)r < local[i].iov_len)
        return total;
    }
    done += batch;
  }
  return total;
}

static int64_t k_readv(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt,
                       uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (iovcnt == 0)
    return 0;
  if (iovcnt > 1024)
    return -EINVAL;
  if (!access_ok((void *)iov_uptr, iovcnt * sizeof(struct k_iovec)))
    return -EFAULT;

  if (vfs_fd_is_msg(proc, (int)fd) == VFS_MSG_SOCKET)
    return msg_iov(proc, (int)fd, iov_uptr, iovcnt, 0);

  struct k_iovec local[16];
  int64_t total = 0;
  uint64_t done = 0;
  while (done < iovcnt) {
    uint64_t batch = iovcnt - done;
    if (batch > 16)
      batch = 16;
    if (copy_from_user(local,
                       (void *)(iov_uptr + done * sizeof(struct k_iovec)),
                       batch * sizeof(struct k_iovec)) < 0)
      return total > 0 ? total : -EFAULT;

    for (uint64_t i = 0; i < batch; i++) {
      if (local[i].iov_len == 0)
        continue;
      if (!access_ok((void *)local[i].iov_base, (size_t)local[i].iov_len))
        return total > 0 ? total : -EFAULT;
      // Con algo ya leido, un flujo vacio termina la llamada: no se espera a mas.
      if (total > 0 && vfs_fd_would_block(proc, (int)fd))
        return total;
      int64_t r = vfs_read_for_proc(proc, (int)fd, (void *)local[i].iov_base,
                                    (size_t)local[i].iov_len);
      if (r < 0)
        return total > 0 ? total : r;
      total += r;
      if (r == 0)
        return total; // EOF
      if ((uint64_t)r < local[i].iov_len)
        return total;
    }
    done += batch;
  }
  return total;
}

// ---------- preadv / pwritev (+ v2) ----------
// Como readv/writev pero con offset explícito (sin mover el del fd). En los
// v2, offset -1 = el offset actual (readv/writev); los flags RWF_* se aceptan
// sin efecto (RWF_NOWAIT, RWF_HIPRI, RWF_DSYNC, RWF_SYNC, RWF_APPEND).
static int64_t do_prwv(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt,
                       uint64_t offset, int write) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if ((int64_t)offset < 0)
    return -EINVAL;
  if (iovcnt == 0)
    return 0;
  if (iovcnt > 1024)
    return -EINVAL;
  if (!access_ok((void *)iov_uptr, iovcnt * sizeof(struct k_iovec)))
    return -EFAULT;
  int64_t total = 0;
  for (uint64_t i = 0; i < iovcnt; i++) {
    struct k_iovec v;
    if (copy_from_user(&v, (void *)(iov_uptr + i * sizeof(v)), sizeof(v)) < 0)
      return total > 0 ? total : -EFAULT;
    if (v.iov_len == 0)
      continue;
    if (!access_ok((void *)v.iov_base, (size_t)v.iov_len))
      return total > 0 ? total : -EFAULT;
    int64_t r = write ? vfs_pwrite_for_proc(proc, (int)fd, (const void *)v.iov_base,
                                            (size_t)v.iov_len, offset + (uint64_t)total)
                      : vfs_pread_for_proc(proc, (int)fd, (void *)v.iov_base,
                                           (size_t)v.iov_len, offset + (uint64_t)total);
    if (r < 0)
      return total > 0 ? total : r;
    total += r;
    if ((uint64_t)r < v.iov_len)
      break; // corto o EOF
  }
  return total;
}

static int64_t k_readv(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt,
                       uint64_t a4, uint64_t a5);
static int64_t k_writev(uint64_t fd, uint64_t iov_uptr, uint64_t iovcnt,
                        uint64_t a4, uint64_t a5);

static int64_t k_preadv(uint64_t fd, uint64_t iov, uint64_t cnt, uint64_t off,
                        uint64_t a5) {
  (void)a5;
  return do_prwv(fd, iov, cnt, off, 0);
}
static int64_t k_pwritev(uint64_t fd, uint64_t iov, uint64_t cnt, uint64_t off,
                         uint64_t a5) {
  (void)a5;
  return do_prwv(fd, iov, cnt, off, 1);
}
// preadv2/pwritev2: (fd, iov, cnt, pos_l, pos_h, flags); en x86_64 pos_l
// lleva el offset entero. El 6.º argumento (flags) no llega aquí: se ignora.
static int64_t k_preadv2(uint64_t fd, uint64_t iov, uint64_t cnt, uint64_t off,
                         uint64_t a5) {
  (void)a5;
  if ((int64_t)off == -1)
    return k_readv(fd, iov, cnt, 0, 0);
  return do_prwv(fd, iov, cnt, off, 0);
}
static int64_t k_pwritev2(uint64_t fd, uint64_t iov, uint64_t cnt, uint64_t off,
                          uint64_t a5) {
  (void)a5;
  if ((int64_t)off == -1)
    return k_writev(fd, iov, cnt, 0, 0);
  return do_prwv(fd, iov, cnt, off, 1);
}

// ---------- fdatasync (75) / syncfs (306) ----------
static int64_t k_fsync(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5);
static int64_t k_sync(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                      uint64_t a5);
static int64_t k_fdatasync(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4,
                           uint64_t a5) {
  return k_fsync(fd, a2, a3, a4, a5); // sin distinguir metadatos
}
static int64_t k_syncfs(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  process_t *proc = process_current();
  if (!proc || (int)fd < 0 || (int)fd >= MAX_PROCESS_FDS || !proc->fds[fd])
    return -EBADF;
  return k_sync(0, a2, a3, a4, a5); // todos los FS (Linux: solo el del fd)
}

// ---------- close_range (436) ----------
// close_range(first, last, flags): CLOSE_RANGE_CLOEXEC (4) marca en vez de
// cerrar; CLOSE_RANGE_UNSHARE (2) no hace falta (no hay tablas compartidas
// entre procesos). Lo usan systemd, glib (g_spawn), Python subprocess y
// OpenSSH para no filtrar fds al hijo.
static int64_t k_close_range(uint64_t first, uint64_t last, uint64_t flags,
                             uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (flags & ~6ULL)
    return -EINVAL;
  if ((uint32_t)first > (uint32_t)last)
    return -EINVAL;
  uint64_t hi = (uint32_t)last;
  if (hi >= MAX_PROCESS_FDS)
    hi = MAX_PROCESS_FDS - 1;
  for (uint64_t i = (uint32_t)first; i <= hi; i++) {
    if (!proc->fds[i])
      continue;
    if (flags & 4)
      fd_cloexec_set(proc, (int)i);
    else
      vfs_close_for_proc(proc, (int)i);
  }
  return 0;
}

// ---------- renameat2 (316) ----------
// RENAME_NOREPLACE (1): EEXIST si el destino existe. RENAME_EXCHANGE (2) y
// RENAME_WHITEOUT (4) no existen aquí: EINVAL, y glibc/coreutils caen a
// rename normal (mv lo hace así en kernels sin soporte).
static int64_t k_renameat2(uint64_t odfd, uint64_t oldp, uint64_t ndfd,
                           uint64_t newp, uint64_t flags) {
  if (flags & ~1ULL)
    return -EINVAL;
  if (flags & 1) {
    process_t *proc = process_current();
    if (!proc)
      return -EFAULT;
    char np[VFS_PATH_MAX];
    int rc = resolve_at_path(proc, (int)ndfd, (const char *)newp, np, sizeof(np));
    if (rc != 0)
      return rc;
    vfs_node_t *n = vfs_lookup_nofollow(np);
    if (n) {
      vfs_node_free(n);
      return -EEXIST;
    }
  }
  return k_renameat(odfd, oldp, ndfd, newp, 0);
}

// ---------- planificador: prioridades y políticas ----------
// Un solo planificador (round-robin con nice): SCHED_OTHER/BATCH/IDLE se
// aceptan; SCHED_FIFO/RR (tiempo real) solo con prioridad 1..99 y se
// tratan como OTHER. Antes: ENOSYS, y PipeWire, JACK o los hilos de audio
// de Chrome/Firefox se quejaban.
#define K_SCHED_OTHER 0
#define K_SCHED_FIFO 1
#define K_SCHED_RR 2
#define K_SCHED_BATCH 3
#define K_SCHED_IDLE 5
static int64_t k_sched_get_priority_max(uint64_t pol, uint64_t a2, uint64_t a3,
                                        uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  pol &= ~0x40000000ULL; // SCHED_RESET_ON_FORK
  if (pol == K_SCHED_FIFO || pol == K_SCHED_RR)
    return 99;
  if (pol == K_SCHED_OTHER || pol == K_SCHED_BATCH || pol == K_SCHED_IDLE)
    return 0;
  return -EINVAL;
}
static int64_t k_sched_get_priority_min(uint64_t pol, uint64_t a2, uint64_t a3,
                                        uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  pol &= ~0x40000000ULL;
  if (pol == K_SCHED_FIFO || pol == K_SCHED_RR)
    return 1;
  if (pol == K_SCHED_OTHER || pol == K_SCHED_BATCH || pol == K_SCHED_IDLE)
    return 0;
  return -EINVAL;
}
static int64_t k_sched_setscheduler(uint64_t pid, uint64_t pol, uint64_t param,
                                    uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  if ((int64_t)pid < 0)
    return -EINVAL;
  if (pid && !find_user_pid((uint32_t)pid)) {
    task_t *t = sched_find_tid_get(user_tid_to_global((uint32_t)pid));
    if (!t)
      return -ESRCH;
    task_put(t);
  }
  int prio = 0;
  if (!param || copy_from_user(&prio, (void *)param, sizeof(prio)) < 0)
    return -EFAULT;
  pol &= ~0x40000000ULL;
  if (pol == K_SCHED_FIFO || pol == K_SCHED_RR)
    return (prio >= 1 && prio <= 99) ? 0 : -EINVAL;
  if (pol == K_SCHED_OTHER || pol == K_SCHED_BATCH || pol == K_SCHED_IDLE)
    return prio == 0 ? 0 : -EINVAL;
  return -EINVAL;
}
static int64_t k_sched_setparam(uint64_t pid, uint64_t param, uint64_t a3,
                                uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  int prio = 0;
  if (!param || copy_from_user(&prio, (void *)param, sizeof(prio)) < 0)
    return -EFAULT;
  (void)pid;
  return prio == 0 ? 0 : -EINVAL; // política OTHER: prioridad 0
}
static int64_t k_sched_rr_get_interval(uint64_t pid, uint64_t tp, uint64_t a3,
                                       uint64_t a4, uint64_t a5) {
  (void)pid; (void)a3; (void)a4; (void)a5;
  int64_t ts[2] = {0, 10 * 1000 * 1000}; // cuanto de 10 ms
  if (!tp || copy_to_user((void *)tp, ts, sizeof(ts)) < 0)
    return -EFAULT;
  return 0;
}

// ---------- mlock & co. (149-152, 325) ----------
// No hay swap a disco de páginas anónimas: la memoria ya está "bloqueada".
// Se valida lo básico y se devuelve éxito (gpg, ssh-agent, PipeWire,
// navegadores lo piden y abortan o avisan con ENOSYS).
static int64_t k_mlock(uint64_t addr, uint64_t len, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if (addr + len < addr)
    return -EINVAL;
  return 0;
}
static int64_t k_mlockall(uint64_t flags, uint64_t a2, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  if (!flags || (flags & ~7ULL)) // MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT
    return -EINVAL;
  return 0;
}
static int64_t k_munlockall(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                            uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return 0;
}

// ---------- personality (135) ----------
// Solo PER_LINUX (0). 0xffffffff = consultar.
static int64_t k_personality(uint64_t persona, uint64_t a2, uint64_t a3,
                             uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  process_t *pp = process_current();
  uint32_t old = pp ? pp->persona : 0;
  if ((uint32_t)persona == 0xffffffffu)
    return (int64_t)old;
  // Solo PER_LINUX (byte bajo 0); ADDR_NO_RANDOMIZE (0x0040000) se guarda y
  // desactiva el ASLR en los exec siguientes. El resto de banderas se ignora.
  if (((uint32_t)persona & 0xff) == 0) {
    if (pp)
      pp->persona = (uint32_t)persona & 0x0040000u;
    return (int64_t)old;
  }
  return -EINVAL;
}

// ---------- readahead (187) / ioprio (251-252) ----------
static int64_t k_readahead(uint64_t fd, uint64_t off, uint64_t cnt, uint64_t a4,
                           uint64_t a5) {
  (void)off; (void)cnt; (void)a4; (void)a5;
  process_t *proc = process_current();
  if (!proc || (int)fd < 0 || (int)fd >= MAX_PROCESS_FDS || !proc->fds[fd])
    return -EBADF;
  return 0; // pista: la caché de bloques ya lee por adelantado
}
static int64_t k_ioprio_set(uint64_t which, uint64_t who, uint64_t prio,
                            uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  if (which < 1 || which > 3)
    return -EINVAL;
  // Solo la clase "idle" (3) y para uno mismo cambia algo (bdev_idle_gate).
  task_t *t = sched_current();
  if (which == 1 && t && (who == 0 || who == t->id))
    t->io_idle = (prio >> 13) == 3;
  return 0;
}
static int64_t k_ioprio_get(uint64_t which, uint64_t who, uint64_t a3,
                            uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if (which < 1 || which > 3)
    return -EINVAL;
  task_t *t = sched_current();
  if (which == 1 && t && (who == 0 || who == t->id) && t->io_idle)
    return 3 << 13; // IOPRIO_CLASS_IDLE
  return (2 << 13) | 4; // IOPRIO_CLASS_BE, nivel 4 (el de Linux por omisión)
}

// ---------- mincore (27) ----------
// Todo lo mapeado cuenta como residente (las páginas que aún no se han
// tocado también: se traen en el primer acceso sin E/S casi siempre).
static int64_t k_mincore(uint64_t addr, uint64_t len, uint64_t vec, uint64_t a4,
                         uint64_t a5) {
  (void)a4; (void)a5;
  if (addr & 0xFFF)
    return -EINVAL;
  uint64_t pages = (len + 0xFFF) >> 12;
  if (addr + len < addr || addr + len > 0x0000800000000000ULL)
    return -ENOMEM;
  // Como Linux: ENOMEM si alguna pagina del rango no esta mapeada (sin VMA).
  // Wine y libunwind sondean asi si una direccion esta libre; con "todo
  // mapeado" Wine recorria 2^25 paginas una a una en cada proceso.
  process_t *proc = process_current();
  if (!proc)
    return -ENOMEM;
  uint8_t buf[64];
  mm_lock(proc);
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  for (uint64_t i = 0; i < pages;) {
    uint64_t va = addr + (i << 12);
    vma_t *v = vma_find(proc, va);
    uint64_t lim;
    if (v) {
      lim = v->end;
    } else if (va >= proc->heap_start && va < proc->heap_end) {
      lim = (proc->heap_end + 0xFFF) & ~0xFFFULL; // heap de brk (bajo demanda)
    } else if (proc->stack_low && va >= proc->stack_low && va < proc->stack_base) {
      lim = proc->stack_base; // pila (crece por fallos, sin VMA propio)
    } else if (paging_get_phys_in(pml4, va)) {
      lim = va + 0x1000; // mapeada sin VMA (heap de brk, ELF antiguo...)
    } else {
      mm_unlock(proc);
      return -ENOMEM;
    }
    uint64_t n = 0;
    while (n < sizeof(buf) && i + n < pages && addr + ((i + n) << 12) < lim) {
      buf[n] = paging_get_phys_in(pml4, addr + ((i + n) << 12)) ? 1 : 0;
      n++;
    }
    mm_unlock(proc);
    if (copy_to_user((void *)(vec + i), buf, n) < 0)
      return -EFAULT;
    mm_lock(proc);
    i += n;
  }
  mm_unlock(proc);
  return 0;
}

// ---------- rt_sigqueueinfo (129) / rt_tgsigqueueinfo (297) ----------
// Se entrega la señal; el siginfo propio (si_value de sigqueue) no viaja.
static int64_t k_kill(uint64_t pid, uint64_t sig, uint64_t a3, uint64_t a4,
                      uint64_t a5);
static int64_t k_tgkill(uint64_t tgid, uint64_t tid, uint64_t sig, uint64_t a4,
                        uint64_t a5);
static int64_t k_rt_sigqueueinfo(uint64_t pid, uint64_t sig, uint64_t info,
                                 uint64_t a4, uint64_t a5) {
  (void)info; (void)a4; (void)a5;
  if ((int64_t)pid <= 0)
    return -EINVAL;
  return k_kill(pid, sig, 0, 0, 0);
}
static int64_t k_rt_tgsigqueueinfo(uint64_t tgid, uint64_t tid, uint64_t sig,
                                   uint64_t info, uint64_t a5) {
  (void)info; (void)a5;
  return k_tgkill(tgid, tid, sig, 0, 0);
}

// ---------- sched_yield ----------
static int64_t k_sched_yield(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                             uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  sched_yield_user();
  return 0;
}

// ---------- exit_group ----------
static int64_t k_exit_group(uint64_t code, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_exit_group_current((int)code);
  // no retorna
}

// ---------- arch_prctl (CRÍTICO para musl) ----------
static int64_t k_arch_prctl(uint64_t code, uint64_t addr, uint64_t a3,
                            uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  switch (code) {
  case ARCH_SET_FS:
    // [FIX #GP] El FS base DEBE ser una dirección canónica de userspace.
    // Si no lo es, wrmsr(MSR_FS_BASE) dispara #GP(0) y tumba el kernel.
    // git y glibc pueden pasar valores corruptos si hay un bug en el
    // loader o en la inicialización de TLS, y el kernel no debe morir
    // por ello — debe rechazarlo con -EPERM.
    if (!paging_is_canonical(addr)) {
      LOG_WARN("[ARCH_PRCTL] ARCH_SET_FS con valor no canónico: %p",
               (void *)addr);
      return -EPERM;
    }
    {
      // Como Linux: %fs vuelve al selector nulo (si el hilo tenía cargado
      // un TLS de 32 bits, su base dejaría de valer).
      __asm__ volatile("mov %0, %%fs" ::"r"((uint32_t)0));
      // Del hilo que llama (antes se ponía en el principal aunque llamara
      // otro hilo).
      task_t *ct = sched_current();
      if (ct && ct->proc == proc)
        ct->fs_base = addr;
      if (!ct || ct == proc->task)
        proc->fs_base = addr;
    }
    wrmsr(0xC0000100, addr);
    return 0;

  case ARCH_GET_FS: {
    task_t *ct = sched_current();
    uint64_t val = (ct && ct->proc == proc) ? ct->fs_base : proc->fs_base;
    if (!access_ok((void *)addr, sizeof(uint64_t)))
      return -EFAULT;
    if (copy_to_user((void *)addr, &val, sizeof(val)) < 0)
      return -EFAULT;
    return 0;
  }

  // %gs de userland (Wine x86_64 guarda ahí el TEB: %gs:0x30). En el kernel
  // está en MSR_KERNEL_GS_BASE; el swapgs de la vuelta la pone en %gs.
  case ARCH_SET_GS: {
    if (!paging_is_canonical(addr) || addr >= 0x0000800000000000ULL)
      return -EPERM;
    task_t *ct = sched_current();
    if (!ct)
      return -EFAULT;
    ct->gs_base = addr;
    wrmsr(MSR_KERNEL_GS_BASE, addr);
    return 0;
  }
  case ARCH_GET_GS: {
    task_t *ct = sched_current();
    uint64_t val = ct ? ct->gs_base : 0;
    if (!access_ok((void *)addr, sizeof(uint64_t)))
      return -EFAULT;
    if (copy_to_user((void *)addr, &val, sizeof(val)) < 0)
      return -EFAULT;
    return 0;
  }

  default:
    return -EINVAL;
  }
}

// ---------- getdents64 ----------
//
// Escribe el linux_dirent64 en un buffer del kernel y lo copia con
// copy_to_user. Escribir directamente al VA del usuario (memcpy o
// asignación de campos) funciona en CPUs sin SMAP, pero en CPUs con
// SMAP (Haswell+, o QEMU con -cpu host) dispara un #PF en modo kernel
// porque el kernel no puede tocar páginas de userland sin stac().
extern char g_strace_comm[32];
static int64_t k_getdents64(uint64_t fd, uint64_t dirp, uint64_t count,
                            uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if ((int)fd < 0 || (int)fd >= MAX_PROCESS_FDS || !proc->fds[fd])
    return -EBADF;

  file_descriptor_t *f = proc->fds[fd];
  if (!f->node || !(f->node->flags & VFS_DIRECTORY))
    return -ENOTDIR;

  if (!access_ok((void *)dirp, count))
    return -EFAULT;

  // Se prepara todo en un buffer del kernel y se copia de una vez.
  size_t want = count < 65536 ? (size_t)count : 65536;
  uint64_t t0 = sched_get_ticks();
  uint8_t small[512];
  uint8_t *kb = want <= sizeof(small) ? small : (uint8_t *)kmalloc_dirty(want);
  if (!kb)
    return -ENOMEM;
  f = vfs_fd_get_ref(proc, (int)fd);
  if (!f) {
    if (kb != small)
      kfree(kb);
    return -EBADF;
  }
  mutex_lock(&f->lock);
  uint64_t dpos = f->offset;
  int64_t gr = vfs_getdents(f->node, &dpos, kb, want);
  if (gr > 0 && copy_to_user((void *)dirp, kb, (size_t)gr) < 0)
    gr = -EFAULT;
  if (gr >= 0)
    f->offset = dpos;
  mutex_unlock(&f->lock);
  if (kb != small)
    kfree(kb);
  if (gr < 0) {
    vfs_fd_put_ref(f);
    return gr;
  }
  size_t pos = (size_t)gr;

  if (g_strace_comm[0] && pos > 0 && (f->node->name[0] == '/' || strlen(f->node->name) <= 3)) {
    // Diagnostico: nombres que vera el usuario (Chromium sandbox).
    char nm[96];
    size_t o = 0;
    for (size_t q = 0; q + 19 < pos && o + 8 < sizeof(nm) && q < 160;) {
      uint8_t tmp[32];
      uint16_t rl;
      if (copy_from_user(tmp, (uint8_t *)dirp + q, 24) < 0) break;
      rl = *(uint16_t *)(tmp + 16);
      if (rl < 24) break;
      for (int z = 19; z < 24 && tmp[z] && o + 2 < sizeof(nm); z++)
        nm[o++] = (char)tmp[z];
      nm[o++] = ',';
      q += rl;
    }
    nm[o] = 0;
    LOG_INFO("[GETDENTS-FD] %s names=%s type0 pos=%lu", f->node->name, nm,
             (unsigned long)pos);
  }

  uint64_t dt = sched_get_ticks() - t0;
  if (dt > 20)
    LOG_WARN("[GETDENTS] %s: %lu bytes en %lu ms", f->node->name,
             (unsigned long)pos, (unsigned long)dt);
  vfs_fd_put_ref(f);
  return (int64_t)pos;
}

// ---------- uname ----------
static int64_t k_uname(uint64_t buf, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  struct {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
  } u;
  memset(&u, 0, sizeof(u));
  strcpy(u.sysname, "Aurora");
  extern char g_hostname[64];
  size_t hnl = strlen(g_hostname);
  if (hnl >= sizeof(u.nodename))
    hnl = sizeof(u.nodename) - 1;
  process_t *up = process_current();
  const char *hn = (up && up->uts_host) ? up->uts_host : g_hostname;
  hnl = strlen(hn);
  if (hnl >= sizeof(u.nodename))
    hnl = sizeof(u.nodename) - 1;
  memcpy(u.nodename, hn, hnl); // sethostname se refleja en uname
  strcpy(u.release, "0.1.0");
  strcpy(u.version, "AuroraOS 0.1.0");
  strcpy(u.machine, "x86_64");
  size_t dnl = strlen(g_domainname);
  if (dnl >= sizeof(u.domainname))
    dnl = sizeof(u.domainname) - 1;
  memcpy(u.domainname, g_domainname, dnl);
  u.domainname[dnl] = '\0';

  if (!access_ok((void *)buf, sizeof(u)))
    return -EFAULT;
  if (copy_to_user((void *)buf, &u, sizeof(u)) < 0)
    return -EFAULT;
  return 0;
}

// ---------- readlink ----------
static int64_t k_readlink(uint64_t path, uint64_t buf, uint64_t bufsiz,
                          uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!buf || bufsiz == 0)
    return -EINVAL;
  if (!access_ok((void *)buf, bufsiz))
    return -EFAULT;

  char p[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path, p, sizeof(p));
  if (rc != 0)
    return rc;

  char target[VFS_PATH_MAX];
  rc = vfs_readlink(p, target, sizeof(target));
  if (rc < 0)
    return rc;

  size_t n = (size_t)rc;
  if (n > bufsiz)
    n = bufsiz;
  if (copy_to_user((void *)buf, target, n) < 0)
    return -EFAULT;
  return (int64_t)n;
}

// [3.1] symlink(target, linkpath).
static int64_t k_symlink(uint64_t target_ptr, uint64_t linkpath_ptr,
                         uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  char target[VFS_PATH_MAX];
  long tl = strncpy_from_user(target, (const char *)target_ptr, sizeof(target));
  if (tl < 0)
    return -EFAULT;
  if (tl == 0)
    return -EINVAL;

  char linkpath[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)linkpath_ptr, linkpath,
                             sizeof(linkpath));
  if (rc != 0)
    return rc;

  return vfs_symlink(target, linkpath);
}

static int64_t k_symlinkat(uint64_t target_ptr, uint64_t newdfd,
                           uint64_t linkpath_ptr, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  if ((int)newdfd == AT_FDCWD)
    return k_symlink(target_ptr, linkpath_ptr, 0, 0, 0);
  // dirfd real (GNU tar crea los symlinks con symlinkat(dirfd)).
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char target[VFS_PATH_MAX];
  long tl = strncpy_from_user(target, (const char *)target_ptr, sizeof(target));
  if (tl < 0)
    return -EFAULT;
  if (tl == 0)
    return -EINVAL;
  char linkpath[VFS_PATH_MAX];
  int rc = resolve_at_path(proc, (int)newdfd, (const char *)linkpath_ptr,
                           linkpath, sizeof(linkpath));
  if (rc != 0)
    return rc;
  return vfs_symlink(target, linkpath);
}

// ---------- sigaltstack (131) ----------
//
// int sigaltstack(const stack_t *ss, stack_t *old_ss);
//
// struct stack_t Linux x86_64 (24 bytes):
//   void  *ss_sp    (8)
//   int    ss_flags (4)
//   <4 bytes pad>
//   size_t ss_size  (8)
//
// Flags:
//   SS_ONSTACK    (1)      — solo lo pone el kernel. Rechazar del user.
//   SS_DISABLE    (2)      — desactivar.
//   SS_AUTODISARM (1<<31)  — desactivar automáticamente al entrar al handler.
//
// Aurora no usa la pila alternativa al entregar señales todavía;
// solo persistimos el valor para que faulthandler y Python no se
// quejen. Cuando se implemente SA_ONSTACK real, la lógica va en
// signal.c:deliver() (construir el frame en proc->sigaltstack_sp+size
// en vez de regs->rsp).
#define SS_ONSTACK 1
#define SS_DISABLE 2
#define SS_AUTODISARM (1u << 31)
#define MINSIGSTKSZ 2048

struct k_stack_t {
  uint64_t ss_sp;
  int32_t ss_flags;
  int32_t _pad;
  uint64_t ss_size;
};
_Static_assert(sizeof(struct k_stack_t) == 24, "stack_t layout x86_64");

static int64_t k_sigaltstack(uint64_t ss_uptr, uint64_t oss_uptr, uint64_t a3,
                             uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  task_t *t = sched_current();
  if (!t || !t->proc)
    return -EFAULT;
  // SS_ONSTACK: el hilo está ejecutando sobre su altstack (no se puede
  // cambiar mientras tanto).
  int onstack = 0;
  if (t->ss_sp && !(t->ss_flags & SS_DISABLE) && t->syscall_regs) {
    uint64_t usp = t->syscall_regs->rsp;
    onstack = usp > t->ss_sp && usp <= t->ss_sp + t->ss_size;
  }

  // 1) Devolver estado actual (antes de tocar nada).
  if (oss_uptr) {
    if (!access_ok((void *)oss_uptr, sizeof(struct k_stack_t)))
      return -EFAULT;
    struct k_stack_t old = {
        .ss_sp = t->ss_sp,
        .ss_flags = onstack ? SS_ONSTACK : t->ss_flags,
        ._pad = 0,
        .ss_size = t->ss_size,
    };
    if (copy_to_user((void *)oss_uptr, &old, sizeof(old)) < 0)
      return -EFAULT;
  }

  if (!ss_uptr)
    return 0;

  // 2) Aplicar nuevo valor.
  if (!access_ok((void *)ss_uptr, sizeof(struct k_stack_t)))
    return -EFAULT;
  struct k_stack_t nss;
  if (copy_from_user(&nss, (void *)ss_uptr, sizeof(nss)) < 0)
    return -EFAULT;

  if (onstack)
    return -EPERM;
  // SS_ONSTACK (1) lo aceptan Linux y glibc como "activar" (igual que 0).
  nss.ss_flags &= ~SS_ONSTACK;

  // Solo SS_DISABLE y SS_AUTODISARM son válidos del user.
  if (nss.ss_flags & ~(SS_DISABLE | (int32_t)SS_AUTODISARM))
    return -EINVAL;

  if (nss.ss_flags & SS_DISABLE) {
    // Linux exige ss_size == 0 con SS_DISABLE.
    if (nss.ss_size != 0 || nss.ss_sp != 0)
      return -EINVAL;
    t->ss_sp = 0;
    t->ss_size = 0;
    t->ss_flags = SS_DISABLE;
  } else {
    if (nss.ss_size < MINSIGSTKSZ)
      return -ENOMEM;
    t->ss_sp = nss.ss_sp;
    t->ss_size = nss.ss_size;
    t->ss_flags = nss.ss_flags & (int32_t)SS_AUTODISARM;
  }
  return 0;
}

// ---------- tkill ----------
//
// tkill(tid, sig): señal dirigida a un hilo concreto (tid del hilo
// principal = pid). BusyBox ash lo usa en job control; musl en raise() y
// pthread_kill().
// [U1.3] Permisos de tkill/tgkill: el hilo `tid` pertenece a un proceso cuyo
// uid debe ser señalable por el llamante.
static int tid_signal_allowed(uint32_t tid) {
  process_t *target = NULL;
  task_t *t = sched_find_tid_get(tid);
  if (t) {
    target = t->proc;
    int ok = target ? process_may_signal(process_current(), target) : 1;
    task_put(t);
    return ok;
  }
  target = process_find_by_pid(tid);
  return target ? process_may_signal(process_current(), target) : 1;
}

// El init de un espacio de PID descarta lo que no maneja (ver pidns_init_drops).
static int tid_init_drops(uint32_t gtid, int sig) {
  process_t *tp = NULL;
  task_t *t = sched_find_tid_get(gtid);
  if (t) {
    tp = t->proc;
    int d = tp ? pidns_init_drops(process_current(), tp, sig) : 0;
    task_put(t);
    return d;
  }
  tp = process_find_by_pid(gtid);
  return tp ? pidns_init_drops(process_current(), tp, sig) : 0;
}

static int64_t k_tkill(uint64_t tid, uint64_t sig, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if ((int32_t)tid <= 0)
    return -EINVAL;
  tid = user_tid_to_global((uint32_t)tid);
  if (sig == 0) {
    task_t *t = sched_find_tid_get((uint32_t)tid);
    if (t) {
      task_put(t);
      return 0;
    }
    return process_find_by_pid((uint32_t)tid) ? 0 : -ESRCH;
  }
  if (sig >= SIG_MAX)
    return -EINVAL;
  if (!tid_signal_allowed((uint32_t)tid))
    return -EPERM;
  if (tid_init_drops((uint32_t)tid, (int)sig))
    return 0;
  return signal_send_tid((uint32_t)tid, (int)sig);
}

// ---------- tgkill ----------
//
// tgkill(tgid, tid, sig): señal al hilo `tid` del proceso `tgid` (tid
// del hilo principal = pid). ESRCH si el hilo no es de ese proceso.
//
// glibc lo usa en raise() y pthread_kill(). Sin esto, abort() no puede
// matar el proceso y sigue ejecutando con estado corrupto → hlt.
static int64_t k_tgkill(uint64_t tgid, uint64_t tid, uint64_t sig, uint64_t a4,
                        uint64_t a5) {
  (void)a4;
  (void)a5;
  if ((int32_t)tgid <= 0 || (int32_t)tid <= 0 || sig >= SIG_MAX)
    return -EINVAL;
  if (in_pidns(process_current())) {
    tgid = user_to_gpid((uint32_t)tgid);
    if (!tgid)
      return -ESRCH;
    tid = user_tid_to_global((uint32_t)tid);
  }
  uint32_t owner = 0;
  task_t *t = sched_find_tid_get((uint32_t)tid);
  if (t) {
    owner = t->proc ? t->proc->pid : 0;
    task_put(t);
  } else if (process_find_by_pid((uint32_t)tid)) {
    owner = (uint32_t)tid; // hilo principal
  }
  if (owner == 0 || owner != (uint32_t)tgid)
    return -ESRCH;
  if (!tid_signal_allowed((uint32_t)tid))
    return -EPERM;
  if (sig == 0)
    return 0;
  if (tid_init_drops((uint32_t)tid, (int)sig))
    return 0;
  return signal_send_tid((uint32_t)tid, (int)sig);
}

// ---------- readlinkat ----------
//
// readlinkat(dirfd, path, buf, bufsiz). AT_FDCWD o dirfd numérico.
// Reutilizamos k_readlink resolviendo el path con el cwd correcto.
static int64_t k_readlinkat(uint64_t dirfd, uint64_t path, uint64_t buf,
                            uint64_t bufsiz, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!buf || bufsiz == 0)
    return -EINVAL;
  if (!access_ok((void *)buf, bufsiz))
    return -EFAULT;

  // Ruta vacia: readlink del propio fd (O_PATH sobre un symlink).
  char first = 1;
  if (path && copy_from_user(&first, (void *)path, 1) < 0)
    return -EFAULT;
  if (first == 0) {
    int fdn = (int)dirfd;
    if (fdn < 0 || fdn >= MAX_PROCESS_FDS || !proc->fds[fdn] ||
        !proc->fds[fdn]->node)
      return -EBADF;
    vfs_node_t *nd = proc->fds[fdn]->node;
    if (!nd->is_symlink)
      return -EINVAL;
    size_t n = strlen(nd->link_target);
    if (n > bufsiz)
      n = bufsiz;
    if (copy_to_user((void *)buf, nd->link_target, n) < 0)
      return -EFAULT;
    return (int64_t)n;
  }

  if ((int)dirfd == AT_FDCWD)
    return k_readlink(path, buf, bufsiz, 0, 0);

  char p[VFS_PATH_MAX];
  int rc = resolve_at_path(proc, (int)dirfd, (const char *)path, p, sizeof(p));
  if (rc != 0)
    return rc;
  char target[VFS_PATH_MAX];
  rc = vfs_readlink(p, target, sizeof(target));
  if (rc < 0)
    return rc;
  size_t n = (size_t)rc;
  if (n > bufsiz)
    n = bufsiz;
  if (copy_to_user((void *)buf, target, n) < 0)
    return -EFAULT;
  return (int64_t)n;
}

// ---------- faccessat ----------
//
// faccessat(dirfd, path, mode, flags). Con flags=0 se comporta como
// access(path, mode). Con AT_EACCESS no cambia nada aquí porque todo
// corre como root. Ignoramos `mode` como hace k_access (no hay permisos
// reales, todo es accesible si existe).
static int64_t k_faccessat(uint64_t dirfd, uint64_t path, uint64_t mode,
                           uint64_t flags, uint64_t a5) {
  (void)a5;
  if ((int)dirfd == AT_FDCWD)
    return k_access(path, mode, 0, 0, 0);
  // Ruta relativa a un dirfd (libudev/systemd comprueban "uevent" asi).
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char p[VFS_PATH_MAX];
  int rc = resolve_at_path(proc, (int)dirfd, (const char *)path, p, sizeof(p));
  if (rc != 0)
    return rc;
  int lerr;
  vfs_node_t *nd = vfs_lookup_err(p, (flags & 0x100), &lerr);
  if (!nd)
    return lerr;
  int acc = (flags & 0x200) /* AT_EACCESS */ ? vfs_check_access(nd, (int)mode)
                                             : vfs_check_access_real(nd, (int)mode);
  vfs_node_free(nd);
  return acc;
}

// ---------- pipe2 ----------
//
// Implementamos O_CLOEXEC de verdad porque los descriptores de un pipe
// se usan normalmente como fds temporales de un pipeline. Así, un
// fork()+execve() no puede conservar accidentalmente un extremo del pipe
// y retrasar el EOF del lector.
//
// O_NONBLOCK: lo mismo que fcntl(F_SETFL) en los dos extremos (read y
// write devuelven EAGAIN en vez de dormir).
static int64_t k_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg, uint64_t a4,
                       uint64_t a5);
static int64_t k_pipe2(uint64_t fds_ptr, uint64_t flags, uint64_t a3,
                       uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  // O_NONBLOCK y O_DIRECT (modo paquete, aquí sin efecto) también: Qt, libuv,
  // Rust (mio) y Wayland piden pipe2(O_CLOEXEC | O_NONBLOCK); antes EINVAL.
  const uint64_t supported = LINUX_O_CLOEXEC | LINUX_O_NONBLOCK | 0x4000 /* O_DIRECT */;
  if (flags & ~supported)
    return -EINVAL;

  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  int rd = -1, wr = -1;
  int64_t rc = k_pipe_impl(fds_ptr, &rd, &wr);
  if (rc < 0)
    return rc;

  // Antes faltaban las llaves: el extremo de escritura salía SIEMPRE con
  // FD_CLOEXEC y pipe2(fds, 0) + exec perdía la escritura del pipe.
  if (flags & LINUX_O_CLOEXEC) {
    fd_cloexec_set(proc, rd);
    fd_cloexec_set(proc, wr);
  }
  if (flags & LINUX_O_NONBLOCK) {
    k_fcntl((uint64_t)rd, F_SETFL, LINUX_O_NONBLOCK, 0, 0);
    k_fcntl((uint64_t)wr, F_SETFL, LINUX_O_NONBLOCK, 0, 0);
  }

  return 0;
}

// [3.2] link(oldpath, newpath): hard link. FAT32 → -EPERM, tarfs → -EROFS.
static int64_t k_link(uint64_t oldp, uint64_t newp, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char op[VFS_PATH_MAX], np[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)oldp, op, sizeof(op));
  if (rc != 0)
    return rc;
  rc = resolve_user_path(proc, (const char *)newp, np, sizeof(np));
  if (rc != 0)
    return rc;
  return vfs_link(op, np);
}

// linkat(olddirfd, oldpath, newdirfd, newpath, flags). ostree (Flatpak) enlaza
// siempre relativo a descriptores de directorio.
static int64_t k_linkat(uint64_t olddfd, uint64_t oldp, uint64_t newdfd,
                        uint64_t newp, uint64_t flags) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (flags & ~(uint64_t)0x400) // AT_SYMLINK_FOLLOW; AT_EMPTY_PATH no
    return -EINVAL;
  char op[VFS_PATH_MAX], np[VFS_PATH_MAX];
  int rc = resolve_at_path(proc, (int)olddfd, (const char *)oldp, op, sizeof(op));
  if (rc != 0)
    return rc;
  rc = resolve_at_path(proc, (int)newdfd, (const char *)newp, np, sizeof(np));
  if (rc != 0)
    return rc;
  if (flags & 0x400) {
    vfs_node_t *n = vfs_lookup(op); // su name es la ruta ya sin symlinks
    if (!n)
      return -ENOENT;
    memcpy(op, n->name, strlen(n->name) + 1);
    vfs_node_free(n);
  }
  return vfs_link(op, np);
}

// ---------------------------------------------------------------------------
// ioctls de interfaz de red. ifconfig los emite sobre un socket AF_INET:
//   sd = socket(AF_INET, SOCK_DGRAM, 0);
//   ioctl(sd, SIOCGIFCONF, &ifconf);
//   ioctl(sd, SIOCGIFADDR, &ifreq);
//   ioctl(sd, SIOCSIFADDR, &ifreq);
// ...
//
// Interceptamos ANTES del dispatch al nodo VFS: el fd es un socket (no
// un nodo normal), y sus ioctls no van a la implementación del nodo.
// ---------------------------------------------------------------------------

struct k_sockaddr {
  uint16_t sa_family;
  uint8_t sa_data[14];
};
_Static_assert(sizeof(struct k_sockaddr) == 16, "sockaddr != 16 bytes");

// Estructura ifreq (Linux x86_64): 40 bytes.
//   char ifr_name[16];
//   union { ... } ifr_ifru;   // 24 bytes
struct k_ifreq {
  char ifr_name[16];
  union {
    struct k_sockaddr ifr_addr;
    struct k_sockaddr ifr_netmask;
    struct k_sockaddr ifr_broadaddr;
    struct k_sockaddr ifr_dstaddr;
    struct {
      uint16_t sa_family;
      uint8_t hwaddr[14];
    } ifr_hwaddr;
    short ifr_flags;
    int32_t ifr_mtu;
    int32_t ifr_ifindex;
    char ifr_data[24];
  } ifr_ifru;
};
_Static_assert(sizeof(struct k_ifreq) == 40, "ifreq != 40 bytes");

// struct ifconf (Linux x86_64): int len; void *buf; (padding)
struct k_ifconf {
  int32_t ifc_len;
  int32_t _pad;
  void *ifc_buf;
  char _tail[16];
};

// Números Linux (linux/sockios.h)
#define SIOCGIFCONF 0x8912
#define SIOCGIFFLAGS 0x8913
#define SIOCSIFFLAGS 0x8914
#define SIOCGIFADDR 0x8915
#define SIOCSIFADDR 0x8916
#define SIOCGIFDSTADDR 0x8917
#define SIOCGIFBRDADDR 0x8919
#define SIOCGIFNETMASK 0x891B
#define SIOCSIFNETMASK 0x891C
#define SIOCGIFMTU 0x8921
#define SIOCGIFHWADDR 0x8927
#define SIOCGIFNAME 0x8910
#define SIOCGIFINDEX 0x8933

// Flags de ifconfig (linux/if.h)
#define IFF_UP 0x1
#define IFF_BROADCAST 0x2
#define IFF_LOOPBACK 0x8
#define IFF_RUNNING 0x40
#define IFF_MULTICAST 0x1000

#define AF_INET_ 2

// Rellena un sockaddr_in (16 bytes) con family=AF_INET y `ip` en
// NETWORK byte order. sockaddr_in.sin_addr SIEMPRE es big-endian,
// independientemente del endian del host.
static void ifreq_fill_sockaddr(uint32_t ip, struct k_sockaddr *out) {
  uint8_t *bytes = (uint8_t *)out;
  bytes[0] = AF_INET_; // sa_family (u16 LE en memoria)
  bytes[1] = 0;
  bytes[2] = 0; // sa_port (u16 BE)
  bytes[3] = 0;
  // sa_addr: BIG-ENDIAN en memoria. El byte más significativo va primero.
  bytes[4] = (uint8_t)((ip >> 24) & 0xFF);
  bytes[5] = (uint8_t)((ip >> 16) & 0xFF);
  bytes[6] = (uint8_t)((ip >> 8) & 0xFF);
  bytes[7] = (uint8_t)(ip & 0xFF);
  for (int i = 8; i < 16; i++)
    bytes[i] = 0;
}

// Lee un sockaddr_in (16 bytes) y devuelve la IP en HOST ORDER.
// El campo sin_addr está en BIG-ENDIAN; hay que invertirlo al leer.
static uint32_t sockaddr_to_ip(const uint8_t sa[16]) {
  return ((uint32_t)sa[4] << 24) | ((uint32_t)sa[5] << 16) |
         ((uint32_t)sa[6] << 8) | ((uint32_t)sa[7]);
}

// Extrae ifr_name del ifreq del usuario. Devuelve NULL si vacío.
static int k_ifreq_read(uint64_t arg, struct k_ifreq *out) {
  if (!arg || !access_ok((void *)arg, sizeof(*out)))
    return -EFAULT;
  if (copy_from_user(out, (void *)arg, sizeof(*out)) < 0)
    return -EFAULT;
  out->ifr_name[15] = '\0';
  return 0;
}

static int k_ifreq_write(uint64_t arg, const struct k_ifreq *in) {
  if (!access_ok((void *)arg, sizeof(*in)))
    return -EFAULT;
  if (copy_to_user((void *)arg, in, sizeof(*in)) < 0)
    return -EFAULT;
  return 0;
}

static int64_t k_ioctl_netif(uint64_t fd, unsigned long req, uint64_t arg) {
  process_t *proc = process_current();
  if (!proc)
    return -ENOTTY;
  // Como en Linux, los ioctls de interfaz valen en cualquier socket: glibc
  // (if_nametoindex, __opensock) abre un AF_UNIX antes que un AF_INET.
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s && !unix_fd_is_socket(proc, (int)fd) && !nl_fd_is_socket(proc, (int)fd))
    return -ENOTTY;

  // ---------------------------------------------------------------------
  // SIOCGIFCONF usa struct ifconf (24 bytes), NO ifreq (40 bytes).
  // Lo tratamos aparte, ANTES de intentar leer un ifreq.
  // ---------------------------------------------------------------------
  if (req == SIOCGIFCONF) {
    struct k_ifconf ifc;
    if (!access_ok((void *)arg, sizeof(ifc)))
      return -EFAULT;
    if (copy_from_user(&ifc, (void *)arg, sizeof(ifc)) < 0)
      return -EFAULT;
    if (ifc.ifc_len < 0)
      return -EINVAL;

    int total = netif_count();

    // Length probe: ifc_buf == NULL → devolver el tamaño necesario.
    if (ifc.ifc_buf == NULL) {
      int need = total * (int)sizeof(struct k_ifreq);
      if (copy_to_user((void *)arg, &need, 4) < 0)
        return -EFAULT;
      return 0;
    }

    int max_entries = ifc.ifc_len / (int)sizeof(struct k_ifreq);
    int written = 0;
    for (int i = 0; i < total && written < max_entries; i++) {
      netif_t *p = netif_get_by_index(i);
      if (!p)
        continue;
      struct k_ifreq out;
      memset(&out, 0, sizeof(out));
      size_t nl = strlen(p->name);
      if (nl > 15)
        nl = 15;
      memcpy(out.ifr_name, p->name, nl);
      ifreq_fill_sockaddr(p->ip, &out.ifr_ifru.ifr_addr);
      uint64_t dst = (uint64_t)ifc.ifc_buf + (uint64_t)written * sizeof(out);
      if (copy_to_user((void *)dst, &out, sizeof(out)) < 0)
        return -EFAULT;
      written++;
    }
    int used = written * (int)sizeof(struct k_ifreq);
    if (copy_to_user((void *)arg, &used, 4) < 0)
      return -EFAULT;
    return 0;
  }

  // ---------------------------------------------------------------------
  // Resto de ioctls: SÍ usan struct ifreq (40 bytes).
  // ---------------------------------------------------------------------
  struct k_ifreq r;
  int rc = k_ifreq_read(arg, &r);
  if (rc != 0)
    return rc;

  // SIOCGIFNAME: indice -> nombre. Los indices son la posicion en la lista
  // de interfaces + 1 (los mismos que da NETLINK_ROUTE).
  if (req == SIOCGIFNAME) {
    int32_t idx = r.ifr_ifru.ifr_ifindex;
    netif_t *p = idx > 0 ? netif_get_by_index(idx - 1) : NULL;
    if (!p)
      return -ENODEV;
    memset(r.ifr_name, 0, sizeof(r.ifr_name));
    size_t nl = strlen(p->name);
    memcpy(r.ifr_name, p->name, nl > 15 ? 15 : nl);
    return k_ifreq_write(arg, &r);
  }
  if (req == SIOCGIFINDEX) {
    for (int i = 0; i < 64; i++) {
      netif_t *p = netif_get_by_index(i);
      if (!p)
        break;
      if (strcmp(p->name, r.ifr_name) == 0) {
        r.ifr_ifru.ifr_ifindex = i + 1;
        return k_ifreq_write(arg, &r);
      }
    }
    return -ENODEV;
  }

  // Si el nombre está vacío, usar el primero. Linux devuelve el nombre
  // en ifr_name para el caso "sin argumento".
  netif_t *n = r.ifr_name[0] ? netif_lookup(r.ifr_name) : netif_get_by_index(0);
  if (!n)
    return -ENODEV;

  switch (req) {
  case SIOCGIFADDR:
    ifreq_fill_sockaddr(n->ip, &r.ifr_ifru.ifr_addr);
    return k_ifreq_write(arg, &r);

  case SIOCSIFADDR: {
    uint8_t sa[16];
    if (copy_from_user(sa, (void *)(arg + 16), 16) < 0)
      return -EFAULT;
    uint32_t ip = sockaddr_to_ip(sa);
    netif_set_addr(n, ip, n->netmask, n->gateway);
    return 0;
  }

  case SIOCGIFNETMASK:
    ifreq_fill_sockaddr(n->netmask, &r.ifr_ifru.ifr_netmask);
    return k_ifreq_write(arg, &r);

  case SIOCSIFNETMASK: {
    uint8_t sa[16];
    if (copy_from_user(sa, (void *)(arg + 16), 16) < 0)
      return -EFAULT;
    uint32_t mask = sockaddr_to_ip(sa);
    netif_set_addr(n, n->ip, mask, n->gateway);
    return 0;
  }

  case SIOCGIFBRDADDR:
  case SIOCGIFDSTADDR: {
    uint32_t bc = n->ip | ~n->netmask;
    ifreq_fill_sockaddr(bc, &r.ifr_ifru.ifr_broadaddr);
    return k_ifreq_write(arg, &r);
  }

  case SIOCGIFFLAGS: {
    short flags = 0;
    if (n->is_up)
      flags |= IFF_UP | IFF_RUNNING;
    if (n->is_loopback)
      flags |= IFF_LOOPBACK;
    else
      flags |= IFF_BROADCAST | IFF_MULTICAST;
    r.ifr_ifru.ifr_flags = flags;
    return k_ifreq_write(arg, &r);
  }

  case SIOCSIFFLAGS: {
    short flags;
    if (copy_from_user(&flags, (void *)(arg + 16), 2) < 0)
      return -EFAULT;
    netif_set_up(n, (flags & IFF_UP) ? 1 : 0);
    return 0;
  }

  case SIOCGIFHWADDR: {
    memset(&r.ifr_ifru, 0, sizeof(r.ifr_ifru));
    r.ifr_ifru.ifr_hwaddr.sa_family = 1; // ARPHRD_ETHER
    memcpy(r.ifr_ifru.ifr_hwaddr.hwaddr, n->mac, 6);
    return k_ifreq_write(arg, &r);
  }

  case SIOCGIFMTU:
    r.ifr_ifru.ifr_mtu = 1500;
    return k_ifreq_write(arg, &r);

  default:
    return -ENOTTY;
  }
}

// ---------- ioctl ----------
static int64_t k_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg, uint64_t a4,
                       uint64_t a5);
static int64_t k_ioctl(uint64_t fd, uint64_t req, uint64_t arg, uint64_t a4,
                       uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  int kfd = (int)fd;
  if (kfd < 0 || kfd >= MAX_PROCESS_FDS || !proc->fds[kfd])
    return -EBADF;

  unsigned long kreq = (unsigned long)(uint32_t)req;

  // FIONBIO (os.set_blocking de Python, muchos programas): O_NONBLOCK on/off.
  if (kreq == 0x5421UL) {
    int v = 0;
    if (copy_from_user(&v, (void *)arg, sizeof(v)) < 0)
      return -EFAULT;
    int cur = proc->fds[kfd]->flags;
    int nf = v ? (cur | LINUX_O_NONBLOCK) : (cur & ~LINUX_O_NONBLOCK);
    return k_fcntl(fd, 4 /* F_SETFL */, (uint64_t)nf, 0, 0);
  }

  // [NET] Intentar ioctls de interfaz de red. Si no aplica, fallback
  // al nodo VFS.
  int64_t net_rc = k_ioctl_netif(fd, kreq, arg);
  if (net_rc != -ENOTTY)
    return net_rc;

  return vfs_node_ioctl(proc->fds[kfd]->node, kreq, arg);
}

// ---------- clock_gettime ----------
//
// CLOCK_REALTIME (0) debe devolver epoch UNIX — es lo que usan
// touch/date/gettimeofday para saber "ahora".
// CLOCK_MONOTONIC (1), CLOCK_BOOTTIME (7) y el resto devuelven tiempo desde el
// boot. CLOCK_PROCESS_CPUTIME_ID (2) devuelve la CPU consumida por el proceso.
#define CLOCK_REALTIME_ 0
#define CLOCK_MONOTONIC_ 1

int64_t kernel_realtime_ms(void) { return ktime_real_ns() / 1000000; }

static int put_timespec(uint64_t uptr, uint64_t ns) {
  struct {
    int64_t sec;
    int64_t nsec;
  } ts = {(int64_t)(ns / 1000000000ULL), (int64_t)(ns % 1000000000ULL)};
  if (!access_ok((void *)uptr, sizeof(ts)) ||
      copy_to_user((void *)uptr, &ts, sizeof(ts)) < 0)
    return -EFAULT;
  return 0;
}

// Reloj de CPU: 2 = proceso actual, 3 = hilo actual, negativo = el de
// clock_getcpuclockid()/pthread_getcpuclockid(): (~id << 3) | hilo << 2 | tipo.
static int cpu_clock_ns(int clockid, uint64_t *out) {
  uint32_t id = 0;
  int thread = clockid == 3;
  if (clockid < 0) {
    id = (uint32_t) ~(clockid >> 3);
    thread = (clockid & 4) != 0;
    if ((clockid & 3) == 3)
      return -EINVAL;
  }
  task_t *self = sched_current();
  if (thread) {
    if (id == 0 || id == task_tid(self)) {
      sched_self_run_ns(out, NULL);
      return 0;
    }
    task_t *t = sched_find_tid_get(id);
    if (!t || t->proc != self->proc) {
      if (t)
        task_put(t);
      return -EINVAL;
    }
    *out = __atomic_load_n(&t->run_ns, __ATOMIC_RELAXED);
    task_put(t);
    return 0;
  }
  process_t *p = process_current();
  if (id != 0 && (!p || id != p->pid)) {
    p = process_find_by_pid(id);
    if (!p)
      return -EINVAL;
    *out = __atomic_load_n(&p->run_ns, __ATOMIC_RELAXED);
    return 0;
  }
  sched_self_run_ns(NULL, out);
  return 0;
}

static int clock_read(int clockid, uint64_t *ns) {
  switch (clockid) {
  case 0:  // REALTIME
  case 5:  // REALTIME_COARSE
  case 8:  // REALTIME_ALARM
  case 11: // TAI (sin tabla de segundos intercalares, como Linux al arrancar)
    *ns = (uint64_t)ktime_real_ns();
    return 0;
  case 1: // MONOTONIC
  case 4: // MONOTONIC_RAW
  case 6: // MONOTONIC_COARSE
  case 7: // BOOTTIME (sin suspension)
  case 9: // BOOTTIME_ALARM
    *ns = ktime_ns();
    return 0;
  case 10:
    return -EINVAL;
  default:
    return clockid > 11 ? -EINVAL : cpu_clock_ns(clockid, ns);
  }
}

static int64_t k_clock_getres(uint64_t clockid, uint64_t res_ptr, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  int id = (int)clockid;
  uint64_t v;
  int r = clock_read(id, &v);
  if (r < 0)
    return r;
  if (!res_ptr)
    return 0;
  // 1 ns, como Linux con temporizadores de alta resolucion.
  return put_timespec(res_ptr, id == 5 || id == 6 || !ktime_hres() ? 1000000 : 1);
}

static int64_t k_clock_gettime(uint64_t clockid, uint64_t tp, uint64_t a3,
                               uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  uint64_t ns = 0;
  int r = clock_read((int)clockid, &ns);
  return r < 0 ? r : put_timespec(tp, ns);
}

static int64_t k_gettimeofday(uint64_t tv_ptr, uint64_t tz_ptr, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  if (tv_ptr) {
    struct {
      int64_t sec;
      int64_t usec;
    } tv;
    if (!access_ok((void *)tv_ptr, sizeof(tv)))
      return -EFAULT;

    int64_t now = ktime_real_ns();
    tv.sec = now / 1000000000LL;
    tv.usec = now % 1000000000LL / 1000;
    if (copy_to_user((void *)tv_ptr, &tv, sizeof(tv)) < 0)
      return -EFAULT;
  }

  if (tz_ptr) {
    struct {
      int32_t minutes_west;
      int32_t dst_time;
    } tz = {0};
    if (!access_ok((void *)tz_ptr, sizeof(tz)))
      return -EFAULT;
    if (copy_to_user((void *)tz_ptr, &tz, sizeof(tz)) < 0)
      return -EFAULT;
  }
  return 0;
}

static int64_t k_time(uint64_t tloc, uint64_t a2, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;

  int64_t epoch = ktime_real_ns() / 1000000000LL;
  if (tloc && copy_to_user((void *)tloc, &epoch, sizeof(epoch)) < 0)
    return -EFAULT;
  return epoch;
}

// ---------- poll / ppoll / select / pselect6 ----------

struct k_pollfd {
  int32_t fd;
  int16_t events;
  int16_t revents;
};

struct k_timespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};

// POLL* bits (Linux).
#define POLLIN 0x0001
#define POLLPRI 0x0002
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010
#define POLLNVAL 0x0020

// Plazos de poll/select: instante de ktime_ns(), 0 = sin plazo. Un plazo
// relativo de 0 es un instante ya pasado: mirar una vez y volver.
static int64_t read_rel_timespec(uint64_t uptr, uint64_t *deadline) {
  struct k_timespec ts;
  *deadline = 0;
  if (!uptr)
    return 0;
  if (!access_ok((void *)uptr, sizeof(ts)) ||
      copy_from_user(&ts, (void *)uptr, sizeof(ts)) < 0)
    return -EFAULT;
  if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
    return -EINVAL;
  *deadline = ktime_after(ktime_from_ts(ts.tv_sec, ts.tv_nsec));
  return 0;
}

// Linux deja en el plazo del usuario lo que quedaba (select, pselect6, ppoll).
// Si no se puede escribir, se ignora: el resultado de la llamada ya vale.
static void put_remaining(uint64_t uptr, uint64_t deadline, bool usec) {
  if (!uptr || !deadline)
    return;
  uint64_t now = ktime_ns();
  uint64_t left = deadline > now ? deadline - now : 0;
  int64_t v[2] = {(int64_t)(left / 1000000000ULL),
                  (int64_t)(left % 1000000000ULL / (usec ? 1000 : 1))};
  (void)copy_to_user((void *)uptr, v, sizeof(v));
}

// Un fd en espera: referencia al fichero (no puede liberarse mientras) y enlace
// en su cola, para que cualquiera de ellos despierte a poll.
struct poll_ent {
  file_descriptor_t *file;
  wait_queue_t *target;
  wait_queue_sub_t sub;
  uint32_t seq;  // avisos de `target`
  uint32_t seen; // `seq` la ultima vez que se miro el fd
};

struct poll_ctx {
  struct k_pollfd *fds;
  struct poll_ent *ents;
  uint32_t nfds;
  process_t *proc;
  int ready;
  bool full; // mirar todos, no solo los que han avisado
};

// Evalua los fds y dice si alguno tiene eventos. Corre desde wait_event_*() con
// la tarea ya BLOCKED: no debe coger mutex ni soltar la ultima referencia de un
// fichero. Tras la primera vuelta dormido solo se miran los que han avisado: con
// cientos de fds, repasarlos todos por cada aviso era casi todo el coste.
static bool poll_scan(void *arg) {
  struct poll_ctx *ctx = (struct poll_ctx *)arg;
  bool full = ctx->full;
  int ready = 0;
  ctx->full = false;
  for (uint32_t i = 0; i < ctx->nfds; i++) {
    struct k_pollfd *p = &ctx->fds[i];
    struct poll_ent *e = &ctx->ents[i];
    if (p->fd < 0) {
      p->revents = 0;
      continue;
    }
    uint32_t seq = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
    if (!full && seq == e->seen) {
      if (p->revents)
        ready++;
      continue;
    }
    e->seen = seq;
    // Cerrado por otro hilo durante la espera: POLLNVAL.
    p->revents = e->file && ctx->proc->fds[p->fd]
                     ? (int16_t)vfs_node_poll(e->file->node, p->events)
                     : POLLNVAL;
    if (p->revents)
      ready++;
  }
  ctx->ready = ready;
  return ready > 0;
}

#define POLL_STACK_FDS 16
#define POLL_NET_NS 1000000000ULL       // red de seguridad: volver a mirar
#define POLL_NET_NOWQ_NS 100000000ULL   // el nodo no dice en que cola avisa
extern wait_queue_t *drm_syncobj_wq(void);

// Repaso mientras se espera un fence de la GPU, por si el hardware no llega a
// avisar: cada 1 ms al principio (un fotograma), y cada vez mas espaciado. Un
// programa parado con un fence pendiente despertaba 1000 veces por segundo.
uint64_t poll_fence_net_ns(uint64_t waited_ns) {
  if (waited_ns < 20000000ULL)
    return 1000000ULL;
  return waited_ns < 100000000ULL ? 4000000ULL : 16000000ULL;
}

// `ents` sin inicializar, nfds elementos. deadline: ktime_ns(), 0 = sin plazo.
// Devuelve cuantos fds tienen eventos.
static int64_t do_poll_common(struct k_pollfd *kfds, struct poll_ent *ents,
                              uint32_t nfds, uint64_t deadline) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (nfds == 0)
    return sleep_until_interruptible(deadline);
  struct poll_ctx ctx = {
      .fds = kfds, .ents = ents, .nfds = nfds, .proc = proc, .full = true};
  for (uint32_t i = 0; i < nfds; i++) {
    ents[i].file = kfds[i].fd < 0 ? NULL : vfs_fd_get_ref(proc, kfds[i].fd);
    ents[i].target = NULL;
    ents[i].seq = ents[i].seen = 0;
  }

  int64_t ret = 0;
  if (poll_scan(&ctx)) {
    ret = ctx.ready;
    goto out;
  }
  uint64_t start = ktime_ns();
  if (deadline && start >= deadline)
    goto out;

  wait_queue_t wq;
  wait_queue_init(&wq);
  uint64_t net = POLL_NET_NS;
  bool fence = false;
  wait_queue_t *fence_wq = drm_syncobj_wq();
  for (uint32_t i = 0; i < nfds; i++) {
    file_descriptor_t *f = ents[i].file;
    if (!f || !f->node || !f->node->ops || !f->node->ops->poll)
      continue;
    wait_queue_t *t = f->node->ops->poll_wq ? f->node->ops->poll_wq(f->node)
                                            : NULL;
    if (!t) {
      t = &f->read_wq;
      net = POLL_NET_NOWQ_NS;
    }
    // La interrupcion de la GPU despierta esta cola en cuanto el fence se
    // cumple; el sondeo cubre un aviso que el hardware no llegue a dar.
    if (t == fence_wq)
      fence = true;
    ents[i].target = t;
    wait_queue_sub_attach(t, &ents[i].sub, &wq, &ents[i].seq);
  }

  for (;;) {
    uint64_t now = ktime_ns();
    uint64_t until = now + (fence ? poll_fence_net_ns(now - start) : net);
    if (deadline && deadline < until)
      until = deadline;
    ctx.full = true;
    int r = wait_event_interruptible_until(&wq, poll_scan, &ctx, until);
    if (r < 0) {
      ret = -EINTR;
      break;
    }
    if (r > 0) {
      ret = ctx.ready;
      break;
    }
    if (deadline && ktime_ns() >= deadline)
      break;
  }

  for (uint32_t i = 0; i < nfds; i++)
    if (ents[i].target)
      wait_queue_sub_detach(ents[i].target, &ents[i].sub);
out:
  for (uint32_t i = 0; i < nfds; i++)
    if (ents[i].file)
      vfs_fd_put_ref(ents[i].file);
  return ret;
}

static int64_t do_poll_user(uint64_t fds_ptr, uint64_t nfds,
                            uint64_t deadline) {
  if (nfds > MAX_PROCESS_FDS)
    return -EINVAL;
  size_t bytes = nfds * sizeof(struct k_pollfd);
  if (nfds && !access_ok((void *)fds_ptr, bytes))
    return -EFAULT;
  struct k_pollfd small[POLL_STACK_FDS], *kfds = small;
  struct poll_ent small_ents[POLL_STACK_FDS], *ents = small_ents;
  if (nfds > POLL_STACK_FDS) {
    ents = (struct poll_ent *)kmalloc_dirty(nfds * sizeof(*ents) + bytes);
    if (!ents)
      return -ENOMEM;
    kfds = (struct k_pollfd *)(ents + nfds);
  }
  int64_t r = -EFAULT;
  if (!nfds || copy_from_user(kfds, (void *)fds_ptr, bytes) >= 0) {
    r = do_poll_common(kfds, ents, (uint32_t)nfds, deadline);
    if (r >= 0 && nfds && copy_to_user((void *)fds_ptr, kfds, bytes) < 0)
      r = -EFAULT;
  }
  if (ents != small_ents)
    kfree(ents);
  return r;
}

static int64_t k_poll(uint64_t fds_ptr, uint64_t nfds, uint64_t timeout_ms,
                      uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  int32_t ms = (int32_t)timeout_ms; // int en el ABI: -1 llega como 0xffffffff
  return do_poll_user(fds_ptr, nfds,
                      ms < 0 ? 0 : ktime_after((uint64_t)ms * 1000000ULL));
}

static int64_t k_ppoll(uint64_t fds_ptr, uint64_t nfds, uint64_t ts_ptr,
                       uint64_t sigmask, uint64_t sigsetsize) {
  uint64_t deadline;
  int64_t r = read_rel_timespec(ts_ptr, &deadline);
  if (r == 0)
    r = sigmask_push(sigmask, sigsetsize);
  if (r < 0)
    return r;
  r = do_poll_user(fds_ptr, nfds, deadline);
  sigmask_pop(r);
  put_remaining(ts_ptr, deadline, false);
  return r;
}

// ---------- clock_settime / settimeofday / adjtimex ----------

struct k_timeval {
  int64_t tv_sec;
  int64_t tv_usec;
};

extern int rtc_set_epoch(int64_t epoch);

// Mueve ya el reloj del sistema y el del vDSO (el RTC lo pone quien llama) y
// recoloca lo que espera a una hora de pared.
static void realtime_set(int64_t ns) {
  int64_t old = ktime_real_offset_ns();
  ktime_set_real_ns(ns);
  int64_t delta = ktime_real_offset_ns() - old;
  timerfd_clock_was_set(delta);
  ptimer_clock_was_set(delta);
  compositor_notify_clock_tick();
}

static int64_t k_clock_settime(uint64_t clockid, uint64_t tp, uint64_t a3,
                               uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!capable(CAP_SYS_TIME))
    return -EPERM;
  // Solo soportamos CLOCK_REALTIME (0). El resto son inmutables
  // (MONOTONIC, BOOTTIME) o por-proceso (CPUTIME).
  if (clockid != 0)
    return -EINVAL;
  if (!access_ok((void *)tp, 16))
    return -EFAULT;
  struct k_timespec ts;
  if (copy_from_user(&ts, (void *)tp, sizeof(ts)) < 0)
    return -EFAULT;
  if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
    return -EINVAL;
  if (!rtc_set_epoch(ts.tv_sec))
    return -EIO;
  realtime_set((int64_t)ktime_from_ts(ts.tv_sec, ts.tv_nsec));
  return 0;
}

static int64_t k_settimeofday(uint64_t tv_ptr, uint64_t tz_ptr, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
  (void)tz_ptr;
  (void)a3;
  (void)a4;
  (void)a5;
  if (tv_ptr && !capable(CAP_SYS_TIME))
    return -EPERM;
  if (tv_ptr) {
    if (!access_ok((void *)tv_ptr, sizeof(struct k_timeval)))
      return -EFAULT;
    struct k_timeval tv;
    if (copy_from_user(&tv, (void *)tv_ptr, sizeof(tv)) < 0)
      return -EFAULT;
    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000)
      return -EINVAL;
    if (!rtc_set_epoch(tv.tv_sec))
      return -EIO;
    realtime_set((int64_t)ktime_from_ts(tv.tv_sec, tv.tv_usec * 1000));
  }
  return 0;
}

// adjtimex: hwclock -a lo usa. No soportamos ajuste de deriva; devolvemos
// valores razonables (Linux: struct timex relleno). hwclock solo comprueba
// el return, así que con 0 basta.
static int64_t k_adjtimex(uint64_t tx_ptr, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (tx_ptr) {
    // Rellenamos 128 bytes con ceros como hace Linux en modo
    // "solo lectura". Es suficiente para que hwclock no se queje.
    if (!access_ok((void *)tx_ptr, 128))
      return -EFAULT;
    uint8_t zeros[128] = {0};
    if (copy_to_user((void *)tx_ptr, zeros, sizeof(zeros)) < 0)
      return -EFAULT;
  }
  return 0;
}

// ---------- set_robust_list ----------
static int64_t k_set_robust_list(uint64_t head, uint64_t len, uint64_t a3,
                                 uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (len != 24) // sizeof(struct robust_list_head)
    return -EINVAL;
  sched_current()->robust_list = head; // se lee al morir el hilo
  return 0;
}

// ---------- getrandom ----------
static int64_t k_getrandom(uint64_t buf, uint64_t buflen, uint64_t flags,
                           uint64_t a4, uint64_t a5) {
  (void)flags;
  (void)a4;
  (void)a5;
  if (buflen == 0)
    return 0;
  if (!access_ok((void *)buf, buflen))
    return -EFAULT;

  // Nunca bloquea: el generador se siembra al arrancar (ver random.c).
  size_t written = 0;
  uint8_t out[256];
  while (written < buflen) {
    size_t n = buflen - written;
    if (n > sizeof(out))
      n = sizeof(out);
    random_bytes(out, n);
    if (copy_to_user((uint8_t *)buf + written, out, n) < 0) {
      memset(out, 0, sizeof(out));
      return -EFAULT;
    }
    written += n;
  }
  memset(out, 0, sizeof(out));
  return (int64_t)buflen;
}

// ---------- fcntl: locks de registro (F_GETLK/F_SETLK/F_SETLKW + OFD) ----------
//
// apt/dpkg/sqlite/etc. toman locks con fcntl(F_SETLK[W]) o F_OFD_SETLK[W].
// Antes caían en `default: -EINVAL` ("no se pudo adquirir el lock", -22).
//
// Tabla global de rangos [start,end) (end=UINT64_MAX = hasta EOF). Clave del
// dueño: POSIX → pid del proceso; OFD → puntero a la open file description.
// Los locks POSIX se sueltan al cerrar cualquier fd del fichero y al salir
// el proceso (posix_lock_release_*); los OFD, al morir la descripción.
#define PLOCK_MAX 512
#define PL_RD 0
#define PL_WR 1
#define PL_UN 2
struct k_flock64 {
  int16_t l_type;
  int16_t l_whence;
  int32_t _pad0;
  int64_t l_start;
  int64_t l_len;
  int32_t l_pid;
  int32_t _pad1;
};
_Static_assert(sizeof(struct k_flock64) == 32, "struct flock x86_64");

struct plock {
  void *fs;
  uint64_t ino;
  uint64_t owner;
  uint32_t pid;
  uint64_t start, end;
  int type; // PL_RD / PL_WR
  int used;
};
static struct plock g_plocks[PLOCK_MAX];
// 0 = no hay ninguno puesto y close() no tiene nada que buscar.
static int g_plock_any;
static spinlock_t g_plock_lock;

static int plock_overlap(const struct plock *l, uint64_t s, uint64_t e) {
  return l->start < e && s < l->end;
}

// Busca un lock ajeno que choque. Llamar con g_plock_lock tomado.
static struct plock *plock_find_conflict(void *fs, uint64_t ino,
                                         uint64_t owner, int type, uint64_t s,
                                         uint64_t e) {
  for (int i = 0; i < PLOCK_MAX; i++) {
    struct plock *l = &g_plocks[i];
    if (!l->used || l->fs != fs || l->ino != ino || l->owner == owner)
      continue;
    if (!plock_overlap(l, s, e))
      continue;
    if (type == PL_WR || l->type == PL_WR)
      return l;
  }
  return NULL;
}

// Quita [s,e) de los locks del dueño (recorta/parte). 0 ok, -ENOLCK sin hueco.
// Llamar con g_plock_lock tomado.
static int plock_remove_range(void *fs, uint64_t ino, uint64_t owner,
                              uint64_t s, uint64_t e) {
  for (int i = 0; i < PLOCK_MAX; i++) {
    struct plock *l = &g_plocks[i];
    if (!l->used || l->fs != fs || l->ino != ino || l->owner != owner ||
        !plock_overlap(l, s, e))
      continue;
    int left = l->start < s, right = l->end > e;
    if (left && right) {
      int j;
      for (j = 0; j < PLOCK_MAX; j++)
        if (!g_plocks[j].used)
          break;
      if (j == PLOCK_MAX)
        return -ENOLCK;
      g_plocks[j] = *l;
      g_plocks[j].start = e;
      l->end = s;
    } else if (left) {
      l->end = s;
    } else if (right) {
      l->start = e;
    } else {
      l->used = 0;
    }
  }
  return 0;
}

static int plock_insert(void *fs, uint64_t ino, uint64_t owner, uint32_t pid,
                        int type, uint64_t s, uint64_t e) {
  int rc = plock_remove_range(fs, ino, owner, s, e);
  if (rc < 0)
    return rc;
  for (int i = 0; i < PLOCK_MAX; i++) {
    struct plock *l = &g_plocks[i];
    if (l->used)
      continue;
    l->fs = fs;
    l->ino = ino;
    l->owner = owner;
    l->pid = pid;
    l->start = s;
    l->end = e;
    l->type = type;
    l->used = 1;
    __atomic_store_n(&g_plock_any, 1, __ATOMIC_RELEASE);
    return 0;
  }
  return -ENOLCK;
}

// Tras soltar (con g_plock_lock): ¿queda alguno puesto?
static void plock_recount(void) {
  int any = 0;
  for (int i = 0; i < PLOCK_MAX && !any; i++)
    any = g_plocks[i].used;
  __atomic_store_n(&g_plock_any, any, __ATOMIC_RELEASE);
}

// Cierre de un fd (POSIX: suelta todos los locks del proceso sobre el fichero).
void posix_lock_release_file(uint32_t pid, void *fs, uint64_t ino) {
  if (!__atomic_load_n(&g_plock_any, __ATOMIC_ACQUIRE))
    return;
  unsigned long fl = spin_lock_irqsave(&g_plock_lock);
  for (int i = 0; i < PLOCK_MAX; i++) {
    struct plock *l = &g_plocks[i];
    if (l->used && l->pid == pid && l->owner == (uint64_t)pid && l->fs == fs &&
        l->ino == ino)
      l->used = 0;
  }
  plock_recount();
  spin_unlock_irqrestore(&g_plock_lock, fl);
}

void posix_lock_release_pid(uint32_t pid) {
  if (!__atomic_load_n(&g_plock_any, __ATOMIC_ACQUIRE))
    return;
  unsigned long fl = spin_lock_irqsave(&g_plock_lock);
  for (int i = 0; i < PLOCK_MAX; i++)
    if (g_plocks[i].used && g_plocks[i].pid == pid &&
        g_plocks[i].owner == (uint64_t)pid)
      g_plocks[i].used = 0;
  plock_recount();
  spin_unlock_irqrestore(&g_plock_lock, fl);
}

// La descripción OFD muere: soltar sus locks.
void posix_lock_release_ofd(void *desc) {
  if (!__atomic_load_n(&g_plock_any, __ATOMIC_ACQUIRE))
    return;
  unsigned long fl = spin_lock_irqsave(&g_plock_lock);
  for (int i = 0; i < PLOCK_MAX; i++)
    if (g_plocks[i].used && g_plocks[i].owner == (uint64_t)desc &&
        g_plocks[i].pid == 0)
      g_plocks[i].used = 0;
  plock_recount();
  spin_unlock_irqrestore(&g_plock_lock, fl);
}

static int64_t k_fcntl_lock(process_t *proc, file_descriptor_t *f, uint64_t cmd,
                            uint64_t arg) {
  int ofd = (cmd >= 36 && cmd <= 38);       // F_OFD_GETLK/SETLK/SETLKW
  int getlk = (cmd == 5 || cmd == 36);      // F_GETLK
  int wait = (cmd == 7 || cmd == 38);       // F_SETLKW
  if (!f->node)
    return -EBADF;
  if (!arg || !access_ok((void *)arg, sizeof(struct k_flock64)))
    return -EFAULT;
  struct k_flock64 fl;
  if (copy_from_user(&fl, (void *)arg, sizeof(fl)) < 0)
    return -EFAULT;
  if (fl.l_type != PL_RD && fl.l_type != PL_WR && fl.l_type != PL_UN)
    return -EINVAL;
  if (ofd && fl.l_pid != 0)
    return -EINVAL;
  if (fl.l_type == PL_RD && (f->flags & 3) == 1)
    return -EBADF; // RDLCK sobre fd O_WRONLY
  if (fl.l_type == PL_WR && (f->flags & 3) == 0)
    return -EBADF; // WRLCK sobre fd O_RDONLY

  int64_t base;
  switch (fl.l_whence) {
  case 0: base = 0; break;
  case 1: base = (int64_t)f->offset; break;
  case 2: base = (int64_t)f->node->size; break;
  default: return -EINVAL;
  }
  int64_t st = base + fl.l_start;
  uint64_t s, e;
  if (fl.l_len >= 0) {
    if (st < 0)
      return -EINVAL;
    s = (uint64_t)st;
    e = fl.l_len == 0 ? UINT64_MAX : s + (uint64_t)fl.l_len;
  } else { // len negativo: [st+len, st)
    int64_t b = st + fl.l_len;
    if (b < 0)
      return -EINVAL;
    s = (uint64_t)b;
    e = (uint64_t)st;
  }
  if (e <= s && e != UINT64_MAX)
    return -EINVAL;

  void *fs = (void *)vfs_node_sb(f->node);
  uint64_t ino = (uint64_t)f->node->inode;
  uint64_t owner = ofd ? (uint64_t)(uintptr_t)f : (uint64_t)proc->pid;
  uint32_t pid = ofd ? 0 : proc->pid;

  if (getlk) {
    unsigned long fx = spin_lock_irqsave(&g_plock_lock);
    struct plock *c = plock_find_conflict(
        fs, ino, owner, fl.l_type == PL_UN ? PL_RD : fl.l_type, s, e);
    if (c) {
      fl.l_type = (int16_t)c->type;
      fl.l_whence = 0;
      fl.l_start = (int64_t)c->start;
      fl.l_len = c->end == UINT64_MAX ? 0 : (int64_t)(c->end - c->start);
      fl.l_pid = ofd ? -1 : (int32_t)c->pid;
    } else {
      fl.l_type = PL_UN;
    }
    spin_unlock_irqrestore(&g_plock_lock, fx);
    if (copy_to_user((void *)arg, &fl, sizeof(fl)) < 0)
      return -EFAULT;
    return 0;
  }

  for (;;) {
    unsigned long fx = spin_lock_irqsave(&g_plock_lock);
    int rc;
    if (fl.l_type == PL_UN) {
      rc = plock_remove_range(fs, ino, owner, s, e);
    } else if (plock_find_conflict(fs, ino, owner, fl.l_type, s, e)) {
      rc = -EAGAIN;
    } else {
      rc = plock_insert(fs, ino, owner, pid, fl.l_type, s, e);
    }
    spin_unlock_irqrestore(&g_plock_lock, fx);
    if (rc != -EAGAIN || !wait)
      return rc;
    if (sleep_ms_interruptible(10) < 0)
      return -EINTR;
  }
}

// ---------- fcntl ----------
//
// musl lo usa en __stdio_init_file (F_GETFD, F_GETFL) y en las rutas de
// dup2/O_APPEND/O_NONBLOCK. Sin él, printf() inicializa el FILE con
// flags basura y revienta al primer flush.
//
// Comandos Linux x86_64:
//   F_DUPFD=0, F_GETFD=1, F_SETFD=2, F_GETFL=3, F_SETFL=4,
//   F_DUPFD_CLOEXEC=1030.
static int64_t k_flock(uint64_t fd, uint64_t operation, uint64_t a3,
                       uint64_t a4, uint64_t a5);

static int64_t k_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg, uint64_t a4,
                       uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  int kfd = (int)fd;
  if (kfd < 0 || kfd >= MAX_PROCESS_FDS || !proc->fds[kfd])
    return -EBADF;

  file_descriptor_t *f = proc->fds[kfd];

  switch (cmd) {
  case F_DUPFD:
  case F_DUPFD_CLOEXEC: {
    int minfd = (int)arg;
    if (minfd < 0 || minfd >= MAX_PROCESS_FDS)
      return -EINVAL;
    int free_fd = -1;
    mutex_lock(&proc->fd_lock);
    for (int i = minfd; i < MAX_PROCESS_FDS; i++) {
      if (!proc->fds[i]) {
        free_fd = i;
        break;
      }
    }
    if (free_fd < 0) {
      mutex_unlock(&proc->fd_lock);
      return -EMFILE;
    }
    __atomic_fetch_add(&f->ref_count, 1, __ATOMIC_ACQ_REL);
    proc->fds[free_fd] = f;
    mutex_unlock(&proc->fd_lock);
    // [FD_CLOEXEC] POSIX: F_DUPFD limpia CLOEXEC en el nuevo fd.
    // F_DUPFD_CLOEXEC lo pone.
    if (cmd == F_DUPFD_CLOEXEC)
      fd_cloexec_set(proc, free_fd);
    else
      fd_cloexec_clr(proc, free_fd);
    return (int64_t)free_fd;
  }
  case F_GETFD:
    return fd_cloexec_test(proc, kfd) ? FD_CLOEXEC : 0;
  case F_SETFD:
    if ((int)arg & FD_CLOEXEC)
      fd_cloexec_set(proc, kfd);
    else
      fd_cloexec_clr(proc, kfd);
    return 0;
  case F_GETFL: {
    // Sin los bits internos de Aurora (VFS_O_*): en su lugar los de Linux.
    int64_t v = (int64_t)(f->flags & ~(VFS_O_APPEND | VFS_O_SYNC));
    if (f->flags & VFS_O_APPEND)
      v |= LINUX_O_APPEND;
    if (f->flags & VFS_O_SYNC)
      v |= 0x101000; // O_SYNC
    return v;
  }
  case F_SETFL: {
    int newflags = (int)arg;
    // [LinuxKPI L4] O_ASYNC (SIGIO al dueño de F_SETOWN): solo en ficheros
    // que lo implementan (setfl); el resto lo ignora, como antes.
    // Como Linux, F_SETFL también cambia O_APPEND (y acepta O_DIRECT y
    // O_NOATIME, que aquí no hacen nada); antes O_APPEND se perdía y un
    // fcntl(fd, F_SETFL, fl | O_APPEND) seguía escribiendo encima.
    const int settable = LINUX_O_NONBLOCK | LINUX_O_ASYNC | LINUX_O_APPEND |
                         0x4000 /* O_DIRECT */ | 0x40000 /* O_NOATIME */;
    int want = (f->flags & ~(settable | VFS_O_APPEND)) | (newflags & settable);
    if (newflags & LINUX_O_APPEND) { // bit interno que mira write()
      want |= VFS_O_APPEND;
      if (f->node && (f->node->flags & VFS_FILE))
        f->offset = f->node->size;
    }
    if (f->node && f->node->ops && f->node->ops->setfl) {
      int rc = f->node->ops->setfl(f, want);
      if (rc < 0)
        return rc;
    } else {
      want &= ~LINUX_O_ASYNC;
    }
    f->flags = want;

    // Si el fd es un socket, propagar el flag al socket_t.
    socket_t *s = inet_socket_from_fd(proc, kfd);
    if (s)
      socket_set_nonblock(s, (newflags & LINUX_O_NONBLOCK) ? 1 : 0);
    if (unix_fd_is_socket(proc, kfd))
      unix_set_nonblock(proc, kfd, (newflags & LINUX_O_NONBLOCK) != 0);
    return 0;
  }
  case 8: /* F_SETOWN */
    f->owner = (int)arg;
    if (f->node && f->node->ops && f->node->ops->setfl)
      f->node->ops->setfl(f, f->flags); // [LinuxKPI L4] dueño nuevo
    return 0;
  case 9: /* F_GETOWN */
    return f->owner;
  case 15: /* F_SETOWN_EX: struct f_owner_ex {int type; pid_t pid;} */ {
    int ex[2];
    if (copy_from_user(ex, (void *)arg, sizeof(ex)) < 0)
      return -EFAULT;
    if (ex[0] < 0 || ex[0] > 2) // F_OWNER_TID / PID / PGRP
      return -EINVAL;
    f->owner = ex[0] == 2 ? -ex[1] : ex[1];
    if (f->node && f->node->ops && f->node->ops->setfl)
      f->node->ops->setfl(f, f->flags);
    return 0;
  }
  case 16: /* F_GETOWN_EX */ {
    int ex[2] = {f->owner < 0 ? 2 : 1, f->owner < 0 ? -f->owner : f->owner};
    if (copy_to_user((void *)arg, ex, sizeof(ex)) < 0)
      return -EFAULT;
    return 0;
  }
  case 10: /* F_SETSIG: SIGIO es la única señal de E/S asíncrona aquí */
    return (arg == 0 || arg == 29 /* SIGIO */) ? 0 : -EINVAL;
  case 11: /* F_GETSIG */
    return 0;
  case 1025: /* F_GETLEASE: sin leases */
    return 2; /* F_UNLCK */
  case 1024: /* F_SETLEASE */
    return arg == 2 ? 0 : -EAGAIN;
  case 1031: /* F_SETPIPE_SZ: tamaño fijo, informa del real */
  case 1032: /* F_GETPIPE_SZ */
    if (!vfs_node_is_pipe(f->node))
      return -EBADF;
    if (cmd == 1031 && arg > PIPE_BUF_SIZE)
      return -EPERM; // como Linux por encima de pipe-max-size sin CAP
    return PIPE_BUF_SIZE;
  case 5:  /* F_GETLK */
  case 6:  /* F_SETLK */
  case 7:  /* F_SETLKW */
  case 36: /* F_OFD_GETLK */
  case 37: /* F_OFD_SETLK */
  case 38: /* F_OFD_SETLKW */
    return k_fcntl_lock(proc, f, cmd, arg);
  case 1033: /* F_ADD_SEALS */
    if (!f->node || !memfd_is_node(f->node))
      return -EINVAL;
    return memfd_fcntl_add_seals(f->node, (uint32_t)arg);

  case 1034: /* F_GET_SEALS */ {
    if (!f->node || !memfd_is_node(f->node))
      return -EINVAL;
    uint32_t seals = 0;
    int rc = memfd_fcntl_get_seals(f->node, &seals);
    if (rc < 0)
      return rc;
    return (int64_t)seals;
  }
  default:
    return -EINVAL;
  }
}

static int64_t k_dup(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4,
                     uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return k_fcntl(fd, F_DUPFD, 0, 0, 0);
}

// select/pselect6: convertimos fd_set a un array de pollfd y reusamos
// do_poll_common. El tamaño de fd_set en x86_64 Linux es 128 bytes (1024 bits).
#define FD_SET_BYTES 128

static int64_t do_select_common(uint64_t nfds, uint64_t readfds,
                                uint64_t writefds, uint64_t exceptfds,
                                uint64_t deadline) {
  if ((int64_t)nfds < 0)
    return -EINVAL;
  if (nfds == 0)
    return do_poll_common(NULL, NULL, 0, deadline);
  if (nfds > 1024)
    nfds = 1024;

  // Solo lo que ocupan nfds bits, en palabras de 64 como Linux: con menos de
  // 1024, el resto del fd_set no es del usuario (puede ni estar reservado).
  size_t bytes = (nfds + 63) / 64 * 8;
  uint64_t kset[3][FD_SET_BYTES / 8];
  uint64_t uset[3] = {readfds, writefds, exceptfds};
  static const short set_ev[3] = {POLLIN, POLLOUT, POLLPRI};
  uint32_t npfd = 0;
  for (int k = 0; k < 3; k++) {
    memset(kset[k], 0, bytes);
    if (uset[k] && copy_from_user(kset[k], (void *)uset[k], bytes) < 0)
      return -EFAULT;
  }
  if (nfds % 64)
    for (int k = 0; k < 3; k++)
      kset[k][nfds / 64] &= (1ULL << (nfds % 64)) - 1;
  for (size_t w = 0; w < bytes / 8; w++)
    for (uint64_t any = kset[0][w] | kset[1][w] | kset[2][w]; any; any &= any - 1)
      npfd++;

  struct poll_ent small_ents[POLL_STACK_FDS], *ents = small_ents;
  struct k_pollfd small[POLL_STACK_FDS], *pfds = small;
  if (npfd > POLL_STACK_FDS) {
    ents =
        (struct poll_ent *)kmalloc_dirty(npfd * (sizeof(*ents) + sizeof(*pfds)));
    if (!ents)
      return -ENOMEM;
    pfds = (struct k_pollfd *)(ents + npfd);
  }
  uint32_t np = 0;
  for (size_t w = 0; w < bytes / 8; w++) {
    uint64_t any = kset[0][w] | kset[1][w] | kset[2][w];
    for (; any; any &= any - 1) {
      int bit = __builtin_ctzll(any);
      short ev = 0;
      for (int k = 0; k < 3; k++)
        if (kset[k][w] >> bit & 1)
          ev |= set_ev[k];
      pfds[np++] = (struct k_pollfd){(int32_t)(w * 64 + (size_t)bit), ev, 0};
    }
  }

  int64_t r = do_poll_common(pfds, ents, npfd, deadline);
  // Un fd no abierto es EBADF, no "listo".
  for (uint32_t k = 0; r > 0 && k < npfd; k++)
    if (pfds[k].revents & POLLNVAL)
      r = -EBADF;
  if (r >= 0) {
    static const short set_rev[3] = {POLLIN | POLLHUP | POLLERR,
                                     POLLOUT | POLLERR | POLLHUP, POLLPRI};
    int64_t total = 0;
    for (int k = 0; k < 3; k++)
      memset(kset[k], 0, bytes);
    for (uint32_t i = 0; i < npfd; i++)
      for (int k = 0; k < 3; k++)
        if ((pfds[i].events & set_ev[k]) && (pfds[i].revents & set_rev[k])) {
          kset[k][pfds[i].fd / 64] |= 1ULL << (pfds[i].fd % 64);
          total++;
        }
    r = total;
    for (int k = 0; k < 3; k++)
      if (uset[k] && copy_to_user((void *)uset[k], kset[k], bytes) < 0)
        r = -EFAULT;
  }
  if (ents != small_ents)
    kfree(ents);
  return r;
}

static int64_t k_select(uint64_t nfds, uint64_t r, uint64_t w, uint64_t e,
                        uint64_t tv_ptr) {
  uint64_t deadline = 0;
  if (tv_ptr) {
    struct k_timeval tv;
    if (!access_ok((void *)tv_ptr, sizeof(tv)) ||
        copy_from_user(&tv, (void *)tv_ptr, sizeof(tv)) < 0)
      return -EFAULT;
    if (tv.tv_sec < 0 || tv.tv_usec < 0)
      return -EINVAL;
    // Como Linux, admite tv_usec >= 1 s.
    uint64_t rel = ktime_from_ts(tv.tv_sec, 0);
    rel += (uint64_t)tv.tv_usec > (KTIME_FOREVER - rel) / 1000
               ? KTIME_FOREVER - rel
               : (uint64_t)tv.tv_usec * 1000;
    deadline = ktime_after(rel);
  }
  int64_t ret = do_select_common(nfds, r, w, e, deadline);
  put_remaining(tv_ptr, deadline, true);
  return ret;
}

static int64_t k_pselect6(uint64_t nfds, uint64_t r, uint64_t w, uint64_t e,
                          uint64_t ts_ptr) {
  // Sexto argumento (r9): {const sigset_t *ss; size_t ss_len}.
  registers_t *regs = syscall_current_regs();
  uint64_t sig_ptr = regs ? regs->r9 : 0, sig[2] = {0, 0};
  if (sig_ptr && (!access_ok((void *)sig_ptr, sizeof(sig)) ||
                  copy_from_user(sig, (void *)sig_ptr, sizeof(sig)) < 0))
    return -EFAULT;
  uint64_t deadline;
  int64_t ret = read_rel_timespec(ts_ptr, &deadline);
  if (ret == 0)
    ret = sigmask_push(sig[0], sig[1]);
  if (ret < 0)
    return ret;
  ret = do_select_common(nfds, r, w, e, deadline);
  sigmask_pop(ret);
  put_remaining(ts_ptr, deadline, false);
  return ret;
}

// ---------- nanosleep / clock_nanosleep ----------
static int64_t read_timespec(uint64_t uptr, uint64_t *ns) {
  struct k_timespec ts;
  if (!access_ok((void *)uptr, sizeof(ts)) ||
      copy_from_user(&ts, (void *)uptr, sizeof(ts)) < 0)
    return -EFAULT;
  if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
    return -EINVAL;
  *ns = ktime_from_ts(ts.tv_sec, ts.tv_nsec);
  return 0;
}

static int64_t k_nanosleep(uint64_t req_ptr, uint64_t rem_ptr, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  uint64_t rel;
  int64_t r = read_timespec(req_ptr, &rel);
  if (r < 0)
    return r;
  if (rel == 0)
    return 0;
  uint64_t deadline = ktime_after(rel);
  if (sleep_until_interruptible(deadline) == 0)
    return 0;
  uint64_t now = ktime_ns();
  if (now >= deadline)
    return 0; // la senal llego con el plazo ya cumplido
  if (rem_ptr && put_timespec(rem_ptr, deadline - now) < 0)
    return -EFAULT;
  return -EINTR;
}

// ---------- [4.1] statfs / fstatfs ----------
struct k_statfs {
  int64_t f_type;
  int64_t f_bsize;
  uint64_t f_blocks;
  uint64_t f_bfree;
  uint64_t f_bavail;
  uint64_t f_files;
  uint64_t f_ffree;
  int32_t f_fsid[2];
  int64_t f_namelen;
  int64_t f_frsize;
  int64_t f_flags;
  int64_t f_spare[4];
};
_Static_assert(sizeof(struct k_statfs) == 120, "statfs layout x86_64");

static int64_t do_statfs_path(const char *path, uint64_t buf_uptr) {
  if (!access_ok((void *)buf_uptr, sizeof(struct k_statfs)))
    return -EFAULT;
  struct vfs_statfs vs;
  int rc = vfs_statfs(path, &vs);
  if (rc != 0)
    return rc;
  struct k_statfs ks;
  memset(&ks, 0, sizeof(ks));
  ks.f_type = (int64_t)vs.f_type;
  ks.f_bsize = (int64_t)vs.f_bsize;
  ks.f_blocks = vs.f_blocks;
  ks.f_bfree = vs.f_bfree;
  ks.f_bavail = vs.f_bavail;
  ks.f_files = vs.f_files;
  ks.f_ffree = vs.f_ffree;
  ks.f_namelen = (int64_t)vs.f_namelen;
  ks.f_frsize = (int64_t)vs.f_frsize;
  ks.f_fsid[0] = (int32_t)(vs.f_fsid & 0xffffffffu);
  ks.f_fsid[1] = (int32_t)(vs.f_fsid >> 32);
  // ST_* de Linux: RDONLY=1 NOSUID=2 NODEV=4 NOEXEC=8 SYNCHRONOUS=16 NOATIME=1024
  ks.f_flags = (int64_t)vs.f_flags;
  if (copy_to_user((void *)buf_uptr, &ks, sizeof(ks)) < 0)
    return -EFAULT;
  return 0;
}

static int64_t k_statfs(uint64_t path_uptr, uint64_t buf_uptr, uint64_t a3,
                        uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path_uptr, path, sizeof(path));
  if (rc != 0)
    return rc;
  return do_statfs_path(path, buf_uptr);
}

static int64_t k_fstatfs(uint64_t fd, uint64_t buf_uptr, uint64_t a3,
                         uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if ((int)fd < 0 || (int)fd >= MAX_PROCESS_FDS || !proc->fds[fd])
    return -EBADF;
  const char *nm = proc->fds[fd]->node->name;
  int64_t r = (nm && nm[0] == '/') ? do_statfs_path(nm, buf_uptr) : -ENOENT;
  if (r == -ENOENT || r == -ENOSYS) {
    // fd anonimo (pipe, socket, eventfd, memfd borrado...): Linux contesta con
    // el magic del pseudo-FS en vez de fallar; asi fstatfs() nunca da ENOSYS.
    if (!access_ok((void *)buf_uptr, sizeof(struct k_statfs)))
      return -EFAULT;
    struct k_statfs ks;
    memset(&ks, 0, sizeof(ks));
    ks.f_type = 0x01021994; // TMPFS_MAGIC (memfd/shm); pipefs y sockfs piden lo mismo
    ks.f_bsize = 4096;
    ks.f_frsize = 4096;
    ks.f_namelen = 255;
    if (copy_to_user((void *)buf_uptr, &ks, sizeof(ks)) < 0)
      return -EFAULT;
    return 0;
  }
  return r;
}

// ---------------------------------------------------------------------------
// [statx] struct statx de Linux x86_64, 256 bytes.
//
// Layout exacto (include/uapi/linux/stat.h):
//   0x00 stx_mask (u32)          0x04 stx_blksize (u32)
//   0x08 stx_attributes (u64)    0x10 stx_nlink (u32)
//   0x14 stx_uid (u32)           0x18 stx_gid (u32)
//   0x1c stx_mode (u16)          0x1e __spare0 (u16)
//   0x20 stx_ino (u64)           0x28 stx_size (u64)
//   0x30 stx_blocks (u64)        0x38 stx_attributes_mask (u64)
//   0x40 stx_atime (16B)         0x50 stx_btime (16B)
//   0x60 stx_ctime (16B)         0x70 stx_mtime (16B)
//   0x80 stx_rdev_major/minor    0x88 stx_dev_major/minor
//   0x90 stx_mnt_id              0x98 stx_dio_mem_align
//   0x9c stx_dio_offset_align    0xa0 __spare3[12] (96B)
// ---------------------------------------------------------------------------
struct k_statx_ts {
  int64_t tv_sec;
  uint32_t tv_nsec;
  int32_t __reserved;
};

struct k_statx {
  uint32_t stx_mask;
  uint32_t stx_blksize;
  uint64_t stx_attributes;
  uint32_t stx_nlink;
  uint32_t stx_uid;
  uint32_t stx_gid;
  uint16_t stx_mode;
  uint16_t __spare0;
  uint64_t stx_ino;
  uint64_t stx_size;
  uint64_t stx_blocks;
  uint64_t stx_attributes_mask;
  struct k_statx_ts stx_atime;
  struct k_statx_ts stx_btime;
  struct k_statx_ts stx_ctime;
  struct k_statx_ts stx_mtime;
  uint32_t stx_rdev_major;
  uint32_t stx_rdev_minor;
  uint32_t stx_dev_major;
  uint32_t stx_dev_minor;
  uint64_t stx_mnt_id;
  uint32_t stx_dio_mem_align;
  uint32_t stx_dio_offset_align;
  uint64_t __spare3[12];
};
_Static_assert(sizeof(struct k_statx) == 256, "statx layout x86_64");

#define STATX_BASIC_STATS 0x000007ffU

#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif

// Traduce un vfs_stat_t al struct statx. Reutiliza el mismo esquema de
// device que vfs_to_linux_stat (0:<minor>) para que coincida con el
// resto del kernel (df/mountinfo/maps usan el mismo).
static void vfs_to_statx(const vfs_stat_t *vs, uint64_t size, uint64_t dev,
                         struct k_statx *out) {
  memset(out, 0, sizeof(*out));

  uint32_t mode = vs->mode;
  if (mode == 0) {
    if (vs->flags & VFS_DIRECTORY)
      mode = S_IFDIR | 0755;
    else if (vs->flags & VFS_CHARDEVICE)
      mode = S_IFCHR | 0666;
    else
      mode = S_IFREG | 0644;
  }

  out->stx_mask = STATX_BASIC_STATS;
  out->stx_blksize = 512;
  out->stx_nlink = stat_nlink(vs);
  out->stx_uid = vs->uid;
  out->stx_gid = vs->gid;
  out->stx_mode = (uint16_t)(mode & 0xFFFF);
  out->stx_ino = vs->inode;
  out->stx_size = size;
  out->stx_blocks = stat_blocks(vs, size);
  out->stx_atime.tv_sec = vs->atime_sec ? vs->atime_sec : vs->mtime_sec;
  out->stx_mtime.tv_sec = vs->mtime_sec;
  out->stx_ctime.tv_sec = vs->ctime_sec ? vs->ctime_sec : vs->mtime_sec;

  uint32_t ftype = mode & S_IFMT;
  if (ftype == S_IFCHR || ftype == S_IFBLK) {
    out->stx_rdev_major = (vs->rdev >> 8) & 0xFF;
    out->stx_rdev_minor = vs->rdev & 0xFF;
  }
  out->stx_dev_major = 0;
  out->stx_dev_minor = (uint32_t)dev;
}

// ---------------------------------------------------------------------------
// statx(dirfd, path, flags, mask, statxbuf). Linux 332.
//
// Implementación mínima, suficiente para glibc y coreutils 9.x:
//   - AT_FDCWD + path absoluto o relativo al cwd: camino normal.
//   - dirfd real + path relativo: combina como fstatat.
//   - AT_EMPTY_PATH con fd real: stat del nodo del fd.
//   - AT_SYMLINK_NOFOLLOW: no sigue el symlink final.
//
// El `mask` del llamante se ignora: siempre rellenamos STATX_BASIC_STATS.
// Es lo que hace Linux para la mayoría de FS: devuelve más de lo pedido
// y el llamante filtra.
// ---------------------------------------------------------------------------
static int64_t k_statx(uint64_t dfd, uint64_t path_uptr, uint64_t flags,
                       uint64_t mask, uint64_t statxbuf) {
  (void)mask;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!access_ok((void *)statxbuf, sizeof(struct k_statx)))
    return -EFAULT;

  int32_t kdfd = (int32_t)dfd;
  int no_follow = (flags & AT_SYMLINK_NOFOLLOW) ? 1 : 0;

  // AT_EMPTY_PATH con fd real: stat del nodo del fd.
  if ((flags & AT_EMPTY_PATH) && kdfd != AT_FDCWD) {
    if (kdfd < 0 || kdfd >= MAX_PROCESS_FDS || !proc->fds[kdfd])
      return -EBADF;
    char chk[2];
    long n = strncpy_from_user(chk, (const char *)path_uptr, sizeof(chk));
    if (n < 0)
      return -EFAULT;
    if (n != 0)
      return -EINVAL;

    vfs_stat_t vs;
    int rc = vfs_fstat_for_proc(proc, kdfd, &vs);
    if (rc != 0)
      return rc;
    uint64_t dev = fs_dev_id(vfs_node_sb(proc->fds[kdfd]->node));
    struct k_statx sx;
    vfs_to_statx(&vs, vs.size, dev, &sx);
    if (copy_to_user((void *)statxbuf, &sx, sizeof(sx)) < 0)
      return -EFAULT;
    return 0;
  }

  char path[VFS_PATH_MAX];
  if (kdfd == AT_FDCWD) {
    int rc =
        resolve_user_path(proc, (const char *)path_uptr, path, sizeof(path));
    if (rc != 0)
      return rc;
  } else {
    if (kdfd < 0 || kdfd >= MAX_PROCESS_FDS || !proc->fds[kdfd])
      return -EBADF;
    vfs_node_t *dir_node = proc->fds[kdfd]->node;
    if (!dir_node || !(dir_node->flags & VFS_DIRECTORY))
      return -ENOTDIR;

    char rel[VFS_PATH_MAX];
    long n = strncpy_from_user(rel, (const char *)path_uptr, sizeof(rel));
    if (n < 0)
      return -EFAULT;
    if (n == 0)
      return -EINVAL;

    char full[VFS_PATH_MAX];
    if (rel[0] == '/') {
      size_t rl = strlen(rel);
      if (rl >= sizeof(full))
        return -ENAMETOOLONG;
      memcpy(full, rel, rl + 1);
    } else {
      const char *base = dir_node->name;
      size_t bl = strlen(base);
      size_t rl = strlen(rel);
      int base_is_root = (bl == 1 && base[0] == '/');
      size_t needed = base_is_root ? (1 + rl + 1) : (bl + 1 + rl + 1);
      if (needed > sizeof(full))
        return -ENAMETOOLONG;
      if (base_is_root) {
        full[0] = '/';
        memcpy(full + 1, rel, rl + 1);
      } else {
        memcpy(full, base, bl);
        full[bl] = '/';
        memcpy(full + bl + 1, rel, rl + 1);
      }
    }
    int rc = jail_resolve(proc, rel[0] == '/', full, path, sizeof(path));
    if (rc != 0)
      return rc;
  }

  int lerr;
  vfs_node_t *node = vfs_lookup_err(path, no_follow, &lerr);
  if (!node)
    return lerr;

  vfs_stat_t vs = {
      .flags = node->flags,
      .size = node->size,
      .inode = node->inode,
      .mtime_sec = node->mtime_sec,
      .mode = node->mode,
      .uid = node->uid,
      .gid = node->gid,
      .rdev = node->rdev,
      .nlink = node->nlink,
      .atime_sec = node->atime_sec,
      .ctime_sec = node->ctime_sec,
      .blocks = node->blocks,
  };
  uint64_t dev = fs_dev_id(vfs_node_sb(node));
  vfs_node_free(node);

  struct k_statx sx;
  vfs_to_statx(&vs, vs.size, dev, &sx);
  if (copy_to_user((void *)statxbuf, &sx, sizeof(sx)) < 0)
    return -EFAULT;
  return 0;
}

// ---------- fork / clone / wait4 ----------
static int64_t k_fork(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return sys_fork();
}

// ---------------------------------------------------------------------------
// vfork (syscall 58).
//
// En Linux comparte el address space del padre y lo bloquea hasta que
// el hijo hace execve() o _exit(). Busybox lo usa en `time`, `nice`,
// y el spawn de ash para ahorrar la copia de memoria en el caso
// "fork + execve inmediato".
//
// Aquí lo implementamos como fork(), que ahora es copy-on-write: no se copia
// memoria hasta que alguien escribe, así que el patrón fork+execve cuesta casi
// lo mismo que un vfork real (solo se clonan las tablas de páginas).
//
// La diferencia real (padre bloqueado hasta execve) la omitimos por
// ahora: busybox `time` espera con wait4 inmediatamente después, así
// que no depende de ese bloqueo.
// ---------------------------------------------------------------------------
static int64_t k_vfork(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return sys_fork();
}

// ¿Puede montar/desmontar? En la tabla inicial, solo root de verdad; en un
// espacio privado, quien tenga CAP_SYS_ADMIN en el userns que lo creo.
static int may_mount(process_t *p) {
  if (!p->mntns)
    return p->euid == 0 && capable(CAP_SYS_ADMIN);
  void *owner = vfs_mntns_owner(p->mntns);
  if (!owner)
    return capable(CAP_SYS_ADMIN);
  return p->userns == owner && cap_in_ns(p, CAP_SYS_ADMIN);
}

// ---------- pivot_root ----------
static int64_t k_pivot_root(uint64_t new_root_uptr, uint64_t put_old_uptr,
                            uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!may_mount(proc))
    return -EPERM;

  char nr[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)new_root_uptr, nr, sizeof(nr));
  if (rc != 0)
    return rc;

  char po[VFS_PATH_MAX];
  rc = resolve_user_path(proc, (const char *)put_old_uptr, po, sizeof(po));
  if (rc != 0)
    return rc;

  return vfs_pivot_root(nr, po);
}

// En x86_64 Linux, clone(flags, stack, ptid, tls, ctid). Solo soportamos
// el caso "fork-like": flags cuyo byte bajo es la señal de salida y
// ningún bit CLONE_* activo. Cualquier otro uso devuelve -ENOSYS.
// ---------------------------------------------------------------------------
// clone(2) x86_64.
//   rdi = flags
//   rsi = stack
//   rdx = parent_tidptr
//   r10 = child_tidptr
//   r8  = tls
//
// Flags soportados:
//   CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
//   CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID |
//   CLONE_CHILD_CLEARTID
// Cualquier otro bit (namespaces, CLONE_VFORK, CLONE_PTRACE, ...) → -EINVAL.
//
// El byte bajo son los bits de señal de salida (SIGCHLD típicamente);
// los ignoramos porque ya enviamos SIGCHLD al padre en process_exit.
//
// Sin CLONE_THREAD (aunque tenga CLONE_VM) → fork() normal.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// clone(2) x86_64.
//   rdi = flags
//   rsi = stack
//   rdx = parent_tidptr
//   r10 = child_tidptr
//   r8  = tls
//
// Convención musl 1.2.x: además de esos 5 args del syscall, musl deja
// r9 = fn (el entrypoint del thread) y el arg en [stack]. El kernel
// solo tiene que preservar los registros tal cual (los pasa al hijo
// vía sched_create_forked_user_task_ex) y poner rax=0 en el hijo. El
// hijo ejecuta `call *%r9` él solo.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// [S7] Espacios de nombres. Ver docs/Plan_Seguridad.md (S7) para el alcance:
//   USER   real (uid_map/gid_map, caps por espacio)
//   UTS    hostname propio       IPC  claves SysV separadas
//   NET    aislado = sin sockets AF_INET (solo AF_UNIX/netlink)
//   PID    solo marca (los pids siguen siendo los globales)
//   NS/CGROUP/TIME  aceptados sin efecto (mount() sigue exigiendo
//          privilegio global, asi que dentro de un espacio de usuario falla)
// ---------------------------------------------------------------------------
#define CLONE_NEWTIME_F 0x00000080ULL
#define CLONE_NEWNS_F 0x00020000ULL
#define CLONE_NEWCGROUP_F 0x02000000ULL
#define CLONE_NEWUTS_F 0x04000000ULL
#define CLONE_NEWIPC_F 0x08000000ULL
#define CLONE_NEWUSER_F 0x10000000ULL
#define CLONE_NEWPID_F 0x20000000ULL
#define CLONE_NEWNET_F 0x40000000ULL
#define NS_FLAGS_CLONE                                                        \
  (CLONE_NEWNS_F | CLONE_NEWCGROUP_F | CLONE_NEWUTS_F | CLONE_NEWIPC_F |      \
   CLONE_NEWUSER_F | CLONE_NEWPID_F | CLONE_NEWNET_F)

typedef struct {
  struct user_ns *userns;
  char *uts_host;
  void *mntns;
  int new_mnt;
  uint32_t ipcns;
  uint8_t netns;
  pidns_t *pid_kids;
  int new_pid;
  uint64_t cap_eff, cap_prm, cap_inh;
  int new_user, new_uts;
} ns_saved_t;

static uint32_t g_ipcns_next = 1;

static int sec_userns_enabled(void) {
  char v[8];
  return !(cmdline_get("sec.userns", v, sizeof(v)) == 1 && v[0] == '0');
}

extern char g_hostname[64];

static void ns_rollback(process_t *p, ns_saved_t *sv);

static int ns_enter(process_t *p, uint64_t flags, ns_saved_t *sv) {
  memset(sv, 0, sizeof(*sv));
  flags &= NS_FLAGS_CLONE | CLONE_NEWTIME_F;
  sv->userns = p->userns;
  sv->uts_host = p->uts_host;
  sv->mntns = p->mntns;
  sv->ipcns = p->ipcns;
  sv->netns = p->netns;
  sv->pid_kids = p->pidns_kids;
  sv->cap_eff = p->cap_eff;
  sv->cap_prm = p->cap_prm;
  sv->cap_inh = p->cap_inh;
  if (!flags)
    return 0;
  if (flags & CLONE_NEWUSER_F) {
    if (!sec_userns_enabled() && !capable(CAP_SYS_ADMIN)) {
      LOG_INFO("[SEC] userns denegado (sec.userns=0) pid=%u", (unsigned)p->pid);
      return -EPERM;
    }
    if (process_fs_has_root(p))
      return -EPERM; // Linux: no se crea userns desde un chroot
    struct user_ns *ns = userns_create(p);
    if (!ns)
      return -ENOSPC;
    p->userns = ns;
    p->cap_eff = p->cap_prm = CAP_FULL_MASK;
    sv->new_user = 1;
  }
  if (flags & ~CLONE_NEWUSER_F) {
    if (!cap_in_ns(p, CAP_SYS_ADMIN)) {
      if (sv->new_user) {
        userns_put(p->userns);
        p->userns = sv->userns;
        p->cap_eff = sv->cap_eff;
        p->cap_prm = sv->cap_prm;
      }
      return -EPERM;
    }
  }
  if (flags & CLONE_NEWNS_F) {
    void *ns = vfs_mntns_clone(p->userns);
    if (!ns) {
      if (sv->new_user) {
        userns_put(p->userns);
        p->userns = sv->userns;
        p->cap_eff = sv->cap_eff;
        p->cap_prm = sv->cap_prm;
      }
      return -ENOMEM;
    }
    p->mntns = ns;
    sv->new_mnt = 1;
  }
  if (flags & CLONE_NEWUTS_F) {
    p->uts_host = kstrdup(p->uts_host ? p->uts_host : g_hostname);
    sv->new_uts = 1;
  }
  if (flags & CLONE_NEWIPC_F)
    p->ipcns = __atomic_add_fetch(&g_ipcns_next, 1, __ATOMIC_RELAXED);
  if (flags & CLONE_NEWNET_F)
    p->netns = 1;
  if (flags & CLONE_NEWPID_F) {
    // Los hijos que cree p (clone: el hijo; unshare: los siguientes) viven en
    // un espacio de PID nuevo y el primero es su pid 1.
    pidns_t *kids = pidns_new(pidns_of(p));
    if (!kids) {
      ns_rollback(p, sv);
      return -ENOMEM;
    }
    p->pidns_kids = kids;
    sv->new_pid = 1;
  }
  LOG_INFO("[SEC] ns pid=%u flags=0x%lx user=%d", (unsigned)p->pid,
           (unsigned long)flags, sv->new_user);
  return 0;
}

// Deshace ns_enter (el padre de un clone con CLONE_NEW*: solo el hijo cambia).
static void ns_rollback(process_t *p, ns_saved_t *sv) {
  if (sv->new_user)
    userns_put(p->userns);
  if (sv->new_uts && p->uts_host)
    kfree(p->uts_host);
  if (sv->new_mnt)
    vfs_mntns_put(p->mntns);
  p->mntns = sv->mntns;
  p->userns = sv->userns;
  p->uts_host = sv->uts_host;
  p->ipcns = sv->ipcns;
  p->netns = sv->netns;
  if (sv->new_pid)
    pidns_put(p->pidns_kids);
  p->pidns_kids = sv->pid_kids;
  p->cap_eff = sv->cap_eff;
  p->cap_prm = sv->cap_prm;
  p->cap_inh = sv->cap_inh;
}

// Confirma ns_enter (unshare): se sueltan las referencias anteriores.
static void ns_commit(process_t *p, ns_saved_t *sv) {
  (void)p;
  if (sv->new_user)
    userns_put(sv->userns);
  if (sv->new_uts && sv->uts_host)
    kfree(sv->uts_host);
  if (sv->new_mnt)
    vfs_mntns_put(sv->mntns);
  if (sv->new_pid)
    pidns_put(sv->pid_kids);
}

#define CLONE_VM 0x00000100ULL
#define CLONE_FS 0x00000200ULL
#define CLONE_FILES 0x00000400ULL
#define CLONE_SIGHAND 0x00000800ULL
#define CLONE_THREAD 0x00010000ULL
#define CLONE_SYSVSEM 0x00040000ULL
#define CLONE_SETTLS 0x00080000ULL
#define CLONE_PARENT_SETTID 0x00100000ULL
#define CLONE_CHILD_CLEARTID 0x00200000ULL
#define CLONE_DETACHED 0x00400000ULL
#define CLONE_VFORK 0x00004000ULL
#define CLONE_CHILD_SETTID 0x01000000ULL

static int64_t k_clone(uint64_t flags, uint64_t stack, uint64_t ptid,
                       uint64_t ctid, uint64_t tls) {
  process_t *parent = process_current();
  if (!parent)
    return -EINVAL;
  registers_t *r = syscall_current_regs();
  if (!r)
    return -EINVAL;

  uint64_t supported = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                       CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS |
                       CLONE_PARENT_SETTID | CLONE_CHILD_SETTID |
                       CLONE_CHILD_CLEARTID | CLONE_DETACHED | CLONE_VFORK;
  uint64_t unknown = flags & ~(supported | NS_FLAGS_CLONE | 0xffULL);
  if (unknown) {
    LOG_WARN("[CLONE] flags no soportados: 0x%lx", (unsigned long)unknown);
    return -EINVAL;
  }

  // posix_spawn de glibc: clone(CLONE_VM|CLONE_VFORK|SIGCHLD, pila_nueva).
  // Se emula con fork COW arrancando el hijo en la pila indicada (el padre no
  // se bloquea; si el exec del hijo falla, sale con 127 como en vfork).
  if (!(flags & CLONE_THREAD)) {
    uint32_t *f_ptid = (flags & CLONE_PARENT_SETTID) ? (uint32_t *)ptid : NULL;
    uint32_t *f_set = (flags & CLONE_CHILD_SETTID) ? (uint32_t *)ctid : NULL;
    uint32_t *f_clear = (flags & CLONE_CHILD_CLEARTID) ? (uint32_t *)ctid : NULL;
    if (flags & NS_FLAGS_CLONE) {
      // Solo el hijo cambia de espacios: se aplican al padre, se hace el
      // fork (que hereda) y se restauran.
      ns_saved_t sv;
      int nrc = ns_enter(parent, flags, &sv);
      if (nrc < 0)
        return nrc;
      int64_t frc = sys_clone_process_fs(stack, f_ptid, f_set, f_clear,
                                         !!(flags & CLONE_FS));
      ns_rollback(parent, &sv);
      return frc;
    }
    return sys_clone_process_fs(stack, f_ptid, f_set, f_clear,
                                !!(flags & CLONE_FS));
  }
  if (flags & NS_FLAGS_CLONE)
    return -EINVAL; // CLONE_NEW* con CLONE_THREAD no existe
  if (!(flags & CLONE_VM))
    return -EINVAL;

  uint64_t tls_val = (flags & CLONE_SETTLS) ? tls : 0;
  uint64_t *ptid_ptr = (flags & CLONE_PARENT_SETTID) ? (uint64_t *)ptid : NULL;
  // [FIX] CHILD_SETTID y CHILD_CLEARTID son flags INDEPENDIENTES:
  //   CHILD_SETTID   → escribe el tid al clonar
  //   CHILD_CLEARTID → limpia a 0 y futex-wake al morir
  // Antes los mezclábamos y machacábamos __thread_list_lock de musl.
  uint64_t *ctid_set_ptr =
      (flags & CLONE_CHILD_SETTID) ? (uint64_t *)ctid : NULL;
  uint64_t *ctid_clear_ptr =
      (flags & CLONE_CHILD_CLEARTID) ? (uint64_t *)ctid : NULL;

  task_t *child = process_clone_thread(parent, r, stack, tls_val, ptid_ptr,
                                       ctid_set_ptr, ctid_clear_ptr);
  if (!child)
    return -ENOMEM;
  int64_t tid = task_tid(child);
  task_put(child);
  return tid;
}

// ---------------------------------------------------------------------------
// clone3(2) x86_64.
//
//   struct clone_args {
//     __u64 flags;           // 0x00
//     __u64 pidfd;           // 0x08
//     __u64 child_tid;       // 0x10
//     __u64 parent_tid;      // 0x18
//     __u64 exit_signal;     // 0x20
//     __u64 stack;           // 0x28
//     __u64 stack_size;      // 0x30
//     __u64 tls;             // 0x38
//     __u64 set_tid;         // 0x40  (VER1)
//     __u64 set_tid_size;    // 0x48  (VER1)
//     __u64 cgroup;          // 0x50  (VER2)
//   };
//
// Linux acepta structs de tamaño 64 (VER0), 72 (VER1), 80 (VER2) u 88
// (VER3) y zero-rellena lo que no venga. La parte que nos interesa
// (hasta tls) siempre está en VER0, así que con size >= 64 vamos sobrados.
//
// Estrategia:
//   - CLONE_PIDFD y CLONE_INTO_CGROUP no soportados → -EINVAL.
//     glibc cae a clone() si ve EINVAL (nptl/clone3.c).
//   - set_tid / set_tid_size: los ignoramos. glibc 2.35+ lo pasa para
//     "reservar" un tid, pero lee el tid real de CLONE_PARENT_SETTID o
//     CLONE_CHILD_SETTID, así que no le importa que no respetemos su
//     petición.
//   - stack/stack_size: clone3 pasa base+tamaño; clone() clásico espera
//     el TOP. Convertimos stack_top = stack + stack_size.
// ---------------------------------------------------------------------------
#define CLONE_ARGS_SIZE_VER0 64

struct k_clone_args {
  uint64_t flags;
  uint64_t pidfd;
  uint64_t child_tid;
  uint64_t parent_tid;
  uint64_t exit_signal;
  uint64_t stack;
  uint64_t stack_size;
  uint64_t tls;
  uint64_t set_tid;
  uint64_t set_tid_size;
  uint64_t cgroup;
};

static int64_t k_clone3(uint64_t uargs, uint64_t size, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;

  if (size < CLONE_ARGS_SIZE_VER0)
    return -EINVAL;
  if (size > sizeof(struct k_clone_args))
    size = sizeof(struct k_clone_args);
  if (!access_ok((void *)uargs, (size_t)size))
    return -EFAULT;

  struct k_clone_args args;
  memset(&args, 0, sizeof(args));
  if (copy_from_user(&args, (void *)uargs, (size_t)size) < 0)
    return -EFAULT;

  // Features que no tenemos. glibc cae a clone() con EINVAL.
  if (args.flags & (CLONE_PIDFD | CLONE_INTO_CGROUP)) {
    LOG_WARN("[CLONE3] flags no soportados: 0x%lx",
             (unsigned long)(args.flags & (CLONE_PIDFD | CLONE_INTO_CGROUP)));
    return -EINVAL;
  }

  // Reutilizamos el camino de clone(2) clásico.
  uint64_t stack_top = args.stack + args.stack_size;
  if (stack_top < args.stack)
    return -EINVAL;

  return k_clone(args.flags, stack_top, args.parent_tid, args.child_tid,
                 args.tls);
}

static int64_t k_exit(uint64_t code, uint64_t a2, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_exit_current((int)code);
  // no retorna
}

static int64_t k_wait4(uint64_t pid, uint64_t status_ptr, uint64_t options,
                       uint64_t rusage_ptr, uint64_t a5) {
  (void)a5;
  process_t *self = process_current();
  if (!self)
    return -EFAULT;

  LOG_TRACE("[WAIT4] self=%u pid=%ld options=0x%lx", self->pid,
            (long)(int32_t)pid, (unsigned long)options);

  int32_t aurora_status = 0;
  proc_rusage_t ru = {0};
  int r =
      process_waitpid(self, (int32_t)pid, &aurora_status, &ru, (int)options);
  LOG_TRACE("[WAIT4] -> %d", r);
  if (r < 0)
    return r;

  // r == 0 → WNOHANG sin hijos listos. No tocar status/rusage.
  // r > 0 → pid de un hijo recogido.
  if (r > 0) {
    if (status_ptr) {
      if (!access_ok((void *)status_ptr, sizeof(int32_t)))
        return -EFAULT;
      // process_waitpid ya escribió el status en formato Linux:
      //   exited:    (code & 0xff) << 8
      //   stopped:   ((sig & 0xff) << 8) | 0x7f
      //   continued: 0xffff
      if (put_user_u32((uint32_t *)status_ptr, (uint32_t)aurora_status) < 0)
        return -EFAULT;
    }
    if (rusage_ptr) {
      if (!access_ok((void *)rusage_ptr, sizeof(struct k_rusage)))
        return -EFAULT;

      struct k_rusage kr;
      memset(&kr, 0, sizeof(kr));

      kr.ru_utime = ns_to_tv(ru.utime_ns);
      kr.ru_stime = ns_to_tv(ru.stime_ns);
      kr.ru_maxrss = ru.maxrss_kb;
      kr.ru_minflt = (int64_t)ru.minflt;
      kr.ru_majflt = (int64_t)ru.majflt;
      kr.ru_nvcsw = (int64_t)ru.nvcsw;
      kr.ru_nivcsw = (int64_t)ru.nivcsw;

      if (copy_to_user((void *)rusage_ptr, &kr, sizeof(kr)) < 0)
        return -EFAULT;
    }
  }
  return r;
}

// [EXECVE-LOCK] process_execve_prepare cambia el address space del
// proceso actual y toca estructuras VMA/PMM compartidas. Mantener los
// execve serializados evita que dos CPUs entren simultáneamente en esa
// ruta. El lock se inicializa estáticamente: NO puede haber un "lazy init"
// concurrente que reinicialice el spinlock mientras otra CPU ya lo está
// usando.
// [Plan_GCC] MUTEX, no spinlock: process_execve_prepare lee el ELF del disco
// (ext2 -> driver AHCI de usuario) y duerme. Con un spinlock con IRQs
// desactivadas, dos CPUs hacian execve a la vez, la segunda giraba sin
// interrupciones y el que dormia con el cerrojo nunca despertaba: cuelgue total
// (visto en `./configure`, que lanza muchos procesos).
static mutex_t g_execve_lock = {0};
// Diagnostico: quien tiene el cerrojo de execve y desde cuando (ticks). Lo
// vigila execve_hold_watchdog() desde el tick de 5 s.
extern volatile uint64_t tick_count;
volatile uint64_t g_execve_since = 0;
volatile uint32_t g_execve_holder = 0;

// ¿Es una app grafica? (kernel -> aurora-run). Reconoce Chromium/Electron por el
// icudtl.dat de su carpeta y el resto de apps por las bibliotecas graficas de sus
// DT_NEEDED (Wayland, X11, GTK, Qt, SDL, EGL/GL, Vulkan). Los comandos (ls, bash...)
// no enlazan ninguna: no se tocan. Si falla cualquier lectura, devuelve 0.
static int exec_needs_gui_lib(const char *name) {
  static const char *const pre[] = {
      "libwayland-client", "libX11.so", "libxcb.so", "libgtk-", "libgdk-",
      "libQt5Gui", "libQt6Gui", "libSDL2", "libSDL3", "libglfw", "libEGL.so",
      "libGL.so", "libvulkan", NULL};
  for (int i = 0; pre[i]; i++)
    if (!strncmp(name, pre[i], strlen(pre[i])))
      return 1;
  return 0;
}

static int exec_is_gui_app(const char *path) {
  char probe[VFS_PATH_MAX];
  size_t pl = strlen(path);
  if (pl < 2 || pl + 16 >= VFS_PATH_MAX)
    return 0;
  memcpy(probe, path, pl + 1);
  char *sl = NULL;
  for (char *q = probe; *q; q++)
    if (*q == '/')
      sl = q;
  if (!sl)
    return 0;
  strcpy(sl + 1, "icudtl.dat");
  vfs_node_t *pn = vfs_lookup(probe);
  if (pn) {
    vfs_node_free(pn);
    return 1;
  }
  vfs_node_t *n = vfs_lookup(path);
  if (!n)
    return 0;
  int res = 0;
  uint8_t *buf = NULL;
  if ((n->flags & VFS_DIRECTORY) || !n->ops || !n->ops->read)
    goto out;
  buf = (uint8_t *)kmalloc(4096 + 8192 + 8192);
  if (!buf)
    goto out;
  uint8_t *ph = buf, *dyn = buf + 4096, *str = buf + 4096 + 8192;
  uint8_t eh[64];
  if (n->ops->read(n, 0, 64, (char *)eh) < 64 || memcmp(eh, "\x7f" "ELF", 4) || eh[4] != 2)
    goto out;
  uint64_t phoff = *(uint64_t *)(eh + 0x20);
  uint16_t phsz = *(uint16_t *)(eh + 0x36), phn = *(uint16_t *)(eh + 0x38);
  if (phsz != 56 || phn == 0 || phn > 70 || phoff > (1u << 20))
    goto out;
  if (n->ops->read(n, phoff, (size_t)phn * 56, (char *)ph) < (int64_t)phn * 56)
    goto out;
  uint64_t dyn_off = 0, dyn_sz = 0;
  for (int i = 0; i < phn; i++) {
    uint8_t *h = ph + i * 56;
    if (*(uint32_t *)h == 2) { // PT_DYNAMIC
      dyn_off = *(uint64_t *)(h + 8);
      dyn_sz = *(uint64_t *)(h + 32);
    }
  }
  if (!dyn_sz)
    goto out;
  if (dyn_sz > 8192)
    dyn_sz = 8192;
  int64_t dr = n->ops->read(n, dyn_off, dyn_sz, (char *)dyn);
  if (dr < 16)
    goto out;
  uint64_t strtab = 0, strsz = 0;
  for (int64_t i = 0; i + 16 <= dr; i += 16) {
    uint64_t tag = *(uint64_t *)(dyn + i), val = *(uint64_t *)(dyn + i + 8);
    if (tag == 0)
      break;
    if (tag == 5)
      strtab = val;
    else if (tag == 10)
      strsz = val;
  }
  if (!strtab || !strsz)
    goto out;
  if (strsz > 8191)
    strsz = 8191;
  uint64_t stroff = 0; // vaddr -> offset del fichero (PT_LOAD)
  for (int i = 0; i < phn; i++) {
    uint8_t *h = ph + i * 56;
    uint64_t off = *(uint64_t *)(h + 8), va = *(uint64_t *)(h + 16), fsz = *(uint64_t *)(h + 32);
    if (*(uint32_t *)h == 1 && strtab >= va && strtab < va + fsz) {
      stroff = strtab - va + off;
      break;
    }
  }
  if (!stroff)
    goto out;
  int64_t sr = n->ops->read(n, stroff, strsz, (char *)str);
  if (sr <= 0)
    goto out;
  str[sr] = 0;
  for (int64_t i = 0; i + 16 <= dr; i += 16) {
    uint64_t tag = *(uint64_t *)(dyn + i), val = *(uint64_t *)(dyn + i + 8);
    if (tag == 0)
      break;
    if (tag == 1 && val < (uint64_t)sr && exec_needs_gui_lib((const char *)str + val)) {
      res = 1;
      break;
    }
  }
out:
  if (buf)
    kfree(buf);
  vfs_node_free(n);
  return res;
}

static int64_t k_execve(uint64_t path_ptr, uint64_t argv_ptr, uint64_t envp_ptr,
                        uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  mutex_lock(&g_execve_lock);
  g_execve_holder = proc->pid;
  g_execve_since = tick_count;
  int64_t ret = -EFAULT;

  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path_ptr, path, sizeof(path));
  if (rc != 0) {
    ret = rc;
    goto out;
  }
  // execve("/proc/self/exe") (Chromium/Electron relanzan asi sus procesos
  // hijo): hay que resolverlo ANTES de guardar exe_path, o el enlace
  // /proc/self/exe pasa a apuntarse a si mismo y el exec da ENOENT.
  {
    char pidpath[40];
    snprintf(pidpath, sizeof(pidpath), "/proc/%u/exe", (unsigned)proc->pid);
    if ((strcmp(path, "/proc/self/exe") == 0 || strcmp(path, pidpath) == 0) &&
        proc->exe_path[0]) {
      size_t el = strlen(proc->exe_path);
      if (el >= sizeof(path))
        el = sizeof(path) - 1;
      memcpy(path, proc->exe_path, el);
      path[el] = '\0';
    }
  }
  process_set_exe_path(proc, path); // ← NUEVO
  LOG_INFO("[EXECVE] pid=%u path=%s", proc->pid, path);

  // [Plan_GCC] argv/envp en un pool compacto de heap (antes: 16 argumentos
  // fijos de 1 KiB y 64 variables de 256 B, truncados EN SILENCIO: gcc llama a
  // cc1/as/ld con decenas de argumentos y llegaban cortados). Limites: hasta
  // PROCESS_ARGV_MAX/PROCESS_ENVP_MAX entradas y PROCESS_ARGENV_POOL bytes en
  // total (E2BIG si se superan, como Linux).
  size_t ptr_bytes = (size_t)(PROCESS_ARGV_MAX + PROCESS_ENVP_MAX) * sizeof(char *);
  char *buf = (char *)kmalloc(ptr_bytes + PROCESS_ARGENV_POOL);
  if (!buf) {
    ret = -ENOMEM;
    goto out;
  }
  const char **kargv = (const char **)buf;
  const char **kenvp = kargv + PROCESS_ARGV_MAX;
  char *pool = buf + ptr_bytes;
  size_t pool_used = 0;

  int argc = 0;
  if (argv_ptr) {
    for (int i = 0;; i++) {
      uint64_t uptr;
      if (get_user_u64(&uptr, (const uint64_t *)(argv_ptr + (uint64_t)i * 8)) <
          0) {
        kfree(buf);
        ret = -EFAULT;
        goto out;
      }
      if (uptr == 0)
        break;
      if (i >= PROCESS_ARGV_MAX) {
        kfree(buf);
        ret = -E2BIG;
        goto out;
      }
      size_t room = PROCESS_ARGENV_POOL - pool_used;
      if (room > PROCESS_ARG_STR_MAX)
        room = PROCESS_ARG_STR_MAX;
      long m = room ? strncpy_from_user(&pool[pool_used], (const char *)uptr, room)
                    : (long)room;
      if (m < 0) {
        kfree(buf);
        ret = -EFAULT;
        goto out;
      }
      if ((size_t)m >= room) { // sin sitio (o cadena demasiado larga)
        kfree(buf);
        ret = -E2BIG;
        goto out;
      }
      kargv[i] = &pool[pool_used];
      pool_used += (size_t)m + 1;
      argc++;
    }
  }

  int envc = 0;
  if (envp_ptr) {
    for (int i = 0;; i++) {
      uint64_t uptr;
      if (get_user_u64(&uptr, (const uint64_t *)(envp_ptr + (uint64_t)i * 8)) <
          0) {
        kfree(buf);
        ret = -EFAULT;
        goto out;
      }
      if (uptr == 0)
        break;
      if (i >= PROCESS_ENVP_MAX - 1) { // deja hueco al NULL de process_set_envp
        kfree(buf);
        ret = -E2BIG;
        goto out;
      }
      size_t room = PROCESS_ARGENV_POOL - pool_used;
      if (room > PROCESS_ENV_STR_MAX)
        room = PROCESS_ENV_STR_MAX;
      long m = room ? strncpy_from_user(&pool[pool_used], (const char *)uptr, room)
                    : (long)room;
      if (m < 0) {
        kfree(buf);
        ret = -EFAULT;
        goto out;
      }
      if ((size_t)m >= room) {
        kfree(buf);
        ret = -E2BIG;
        goto out;
      }
      kenvp[i] = &pool[pool_used];
      pool_used += (size_t)m + 1;
      envc++;
    }
  }

  // Scripts "#!interprete [arg]" (como binfmt_script de Linux): hasta 4 niveles.
  // argv pasa a [interprete, arg?, ruta_del_script, argv[1..]].
  for (int depth = 0; depth < 4; depth++) {
    char hdr[256];
    int hn = 0;
    vfs_node_t *sn = vfs_lookup(path);
    if (sn) {
      if (!(sn->flags & VFS_DIRECTORY) && sn->ops && sn->ops->read) {
        int64_t rd = sn->ops->read(sn, 0, sizeof(hdr) - 1, hdr);
        hn = rd > 0 ? (int)rd : 0;
      }
      vfs_node_free(sn);
    }
    // Programas Windows (MZ/PE), como binfmt_misc de Linux: los abre el
    // lanzador de Aurora, que decide con que (Wine, mini-VM...). argv pasa a
    // [aurora-run, --binfmt, ruta, argv[1..]].
    if (hn >= 2 && hdr[0] == 'M' && hdr[1] == 'Z') {
      static const char runner[] = "/usr/bin/aurora-run";
      static const char flag[] = "--binfmt";
      vfs_node_t *rn = vfs_lookup(runner);
      if (!rn) {
        kfree(buf);
        ret = -ENOEXEC;
        goto out;
      }
      vfs_node_free(rn);
      size_t pl = strlen(path);
      if (argc + 2 > PROCESS_ARGV_MAX ||
          pool_used + pl + 1 + sizeof(runner) + sizeof(flag) > PROCESS_ARGENV_POOL) {
        kfree(buf);
        ret = -E2BIG;
        goto out;
      }
      char *spath = &pool[pool_used];
      memcpy(spath, path, pl + 1);
      pool_used += pl + 1;
      char *rpool = &pool[pool_used];
      memcpy(rpool, runner, sizeof(runner));
      pool_used += sizeof(runner);
      char *fpool = &pool[pool_used];
      memcpy(fpool, flag, sizeof(flag));
      pool_used += sizeof(flag);
      if (argc == 0)
        argc = 1;
      kargv[0] = spath; // argv[0] original -> ruta real del .exe
      for (int i = argc - 1; i >= 0; i--)
        kargv[i + 2] = kargv[i];
      kargv[0] = rpool;
      kargv[1] = fpool;
      argc += 2;
      memcpy(path, runner, sizeof(runner));
      process_set_exe_path(proc, path);
      LOG_INFO("[EXECVE] MZ -> %s", path);
      break; // aurora-run es ELF
    }
    if (hn < 3 || hdr[0] != '#' || hdr[1] != '!')
      break;
    hdr[hn] = '\0';
    char *nl = (char *)memchr(hdr, '\n', (size_t)hn);
    if (nl)
      *nl = '\0';
    char *ip = hdr + 2;
    while (*ip == ' ' || *ip == '\t')
      ip++;
    char *ie = ip;
    while (*ie && *ie != ' ' && *ie != '\t')
      ie++;
    char *oa = NULL;
    if (*ie) {
      *ie++ = '\0';
      while (*ie == ' ' || *ie == '\t')
        ie++;
      if (*ie) {
        oa = ie;
        size_t ol = strlen(oa);
        while (ol && (oa[ol - 1] == ' ' || oa[ol - 1] == '\t' ||
                      oa[ol - 1] == '\r'))
          oa[--ol] = '\0';
        if (!ol)
          oa = NULL;
      }
    }
    size_t il = strlen(ip);
    while (il && ip[il - 1] == '\r')
      ip[--il] = '\0';
    if (il == 0 || ip[0] != '/' || il >= VFS_PATH_MAX) {
      kfree(buf);
      ret = -ENOENT;
      goto out;
    }
    int extra = oa ? 2 : 1; // interprete (+ arg) delante de la ruta del script
    size_t pl = strlen(path), ol2 = oa ? strlen(oa) : 0;
    if (argc + extra > PROCESS_ARGV_MAX ||
        pool_used + pl + 1 + il + 1 + ol2 + 1 > PROCESS_ARGENV_POOL) {
      kfree(buf);
      ret = -E2BIG;
      goto out;
    }
    char *spath = &pool[pool_used];
    memcpy(spath, path, pl + 1);
    pool_used += pl + 1;
    char *ipool = &pool[pool_used];
    memcpy(ipool, ip, il + 1);
    pool_used += il + 1;
    char *opool = NULL;
    if (oa) {
      opool = &pool[pool_used];
      memcpy(opool, oa, ol2 + 1);
      pool_used += ol2 + 1;
    }
    if (argc == 0) {
      argc = 1; // argv[0] inexistente: se rellena con la ruta del script
      kargv[0] = spath;
    } else {
      kargv[0] = spath;
    }
    for (int i = argc - 1; i >= 0; i--)
      kargv[i + extra] = kargv[i];
    kargv[0] = ipool;
    if (opool)
      kargv[1] = opool;
    argc += extra;
    memcpy(path, ip, il + 1);
    process_set_exe_path(proc, path);
    LOG_INFO("[EXECVE] #! -> %s", path);
  }

  // Apps graficas (Chrome, Chromium, VS Code, Firefox, apps GTK/Qt/SDL...): SIEMPRE
  // pasan por aurora-run, se abran desde el Dock, un script (google-chrome), una
  // terminal o sudo. aurora-run les pone los parametros comunes de /etc/aurora/run-
  // defaults.conf (hoy --no-sandbox y --disable-gpu para Chromium: su sandbox no
  // arranca aqui y muere con int3) y el entorno de escritorio. Cuando haya GPU y
  // sandbox para todos, se vacia ese fichero. Los comandos (ls, bash...) no enlazan
  // bibliotecas graficas y no se tocan. aurora-run pone en AURORA_RUN la carpeta del
  // programa que lanza: lo de esa carpeta (zygote, crashpad...) no se redirige otra
  // vez, y los hijos de Chromium (--type=) tampoco.
  {
    static const char runner[] = "/usr/bin/aurora-run";
    int skip = !strcmp(path, runner);
    for (int i = 0; !skip && i < envc; i++)
      if (!strncmp(kenvp[i], "AURORA_RUN=", 11)) {
        const char *d = kenvp[i] + 11;
        const char *sl = NULL;
        for (const char *q = path; *q; q++)
          if (*q == '/')
            sl = q;
        size_t dl = sl ? (size_t)(sl - path) : 1;
        if (strlen(d) == dl && !strncmp(d, sl ? path : ".", dl))
          skip = 1;
      }
    for (int i = 0; !skip && i < argc; i++)
      if (!strncmp(kargv[i], "--type=", 7))
        skip = 1;
    size_t pl = strlen(path);
    if (!skip && pl > 1 && argc + 1 <= PROCESS_ARGV_MAX &&
        pool_used + pl + 1 + sizeof(runner) <= PROCESS_ARGENV_POOL && exec_is_gui_app(path)) {
      vfs_node_t *rn = vfs_lookup(runner);
      if (rn) {
        vfs_node_free(rn);
        char *spath = &pool[pool_used];
        memcpy(spath, path, pl + 1);
        pool_used += pl + 1;
        char *rpool = &pool[pool_used];
        memcpy(rpool, runner, sizeof(runner));
        pool_used += sizeof(runner);
        if (argc == 0)
          argc = 1;
        for (int i = argc - 1; i >= 1; i--)
          kargv[i + 1] = kargv[i];
        kargv[0] = rpool;
        kargv[1] = spath; // aurora-run PROGRAMA args...
        argc += 1;
        memcpy(path, runner, sizeof(runner));
        process_set_exe_path(proc, path);
        LOG_INFO("[EXECVE] app grafica -> %s", path);
      }
    }
  }

  uint64_t new_entry = 0, new_rsp = 0;
  rc = process_execve_prepare(path, argc, kargv, envc, kenvp, &new_entry,
                              &new_rsp);
  kfree(buf);
  if (rc != 0) {
    ret = rc;
    goto out;
  }
  LOG_INFO("[EXECVE] pid=%u rc=%lld", proc->pid, (long long)rc);
  // execve deja de compartir raiz, cwd y umask (como Linux: unshare_fs).
  if (proc->fs && __atomic_load_n(&proc->fs->refs, __ATOMIC_ACQUIRE) > 1) {
    fs_t *nfs = fs_dup(proc->fs);
    if (nfs)
      process_fs_swap(proc, nfs);
  }

  // execve descarta el registro rseq: el area vivia en la imagen anterior y la
  // nueva libc la registra de nuevo. Si no, rseq_exit_to_user() escribiria en
  // esa direccion (ahora sin VMA o dentro del .text de la libc nueva).
  task_t *exec_task = sched_current();
  if (exec_task) {
    exec_task->rseq_ptr = 0;
    exec_task->rseq_len = exec_task->rseq_sig = 0;
    exec_task->rseq_sw = exec_task->rseq_seen = 0;
  }

  registers_t *regs = syscall_current_regs();
  if (!regs) {
    ret = -EINVAL;
    goto out;
  }
  regs->rip = new_entry;
  regs->rsp = new_rsp;
  // [Plan_GCC] Como en Linux (start_thread), el programa nuevo arranca con los
  // registros a cero. Antes conservaba los del execve: rdx = envp del padre
  // (un puntero a su heap). El ABI x86-64 dice que rdx en _start es el
  // "rtld_fini" que debe registrarse con atexit; un binario ESTATICO de glibc
  // lo llamaba al salir (rip = puntero al heap, NX) y moria con SIGSEGV tras
  // imprimir. Los dinamicos no lo notaban: ld.so pone su propio rdx.
  regs->r15 = regs->r14 = regs->r13 = regs->r12 = regs->r11 = regs->r10 = 0;
  regs->r9 = regs->r8 = regs->rdi = regs->rsi = regs->rbp = regs->rbx = 0;
  regs->rdx = regs->rcx = 0;
  LOG_INFO("[EXECVE-IRET] pid=%u rip=%p rsp=%p", proc->pid, (void *)regs->rip,
           (void *)regs->rsp);

  ret = 0;

out:
  g_execve_since = 0;
  g_execve_holder = 0;
  mutex_unlock(&g_execve_lock);
  return ret;
}

// ---------- gettid ----------
static int64_t k_gettid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  task_t *t = sched_current();
  if (!t)
    return -EFAULT;
  // Hilo principal: tid == pid (abort() de glibc hace tgkill(getpid(),
  // gettid())). Hilos de clone(CLONE_THREAD): su tid propio.
  return (int64_t)self_user_tid(t);
}

// Copia `count` bytes de `in` a `out` con un buffer del kernel. off_in/off_out
// (si no son NULL) son posiciones explicitas: se usan y se avanzan en vez de
// las del fd (que no cambian), como pide sendfile(off), copy_file_range y
// splice. Devuelve los bytes copiados o -errno si no se copio ninguno.
static int64_t fd_xfer(file_descriptor_t *in, uint64_t *off_in, file_descriptor_t *out,
                       uint64_t *off_out, uint64_t count) {
  if (!out->node || !out->node->ops || !out->node->ops->write)
    return -EINVAL;
  if (!in->node || !in->node->ops || !in->node->ops->read)
    return -EINVAL;
  const size_t CHUNK = count > 16384 ? 65536 : 16384;
  uint8_t *buf = (uint8_t *)kmalloc_dirty(CHUNK);
  if (!buf)
    return -ENOMEM;
  uint64_t ipos = off_in ? *off_in : in->offset;
  uint64_t opos = off_out ? *off_out : out->offset;
  if (!off_out && (out->flags & VFS_O_APPEND) && out->node->size > opos)
    opos = out->node->size;
  uint64_t total = 0;
  int64_t err_first = 0;
  while (total < count) {
    size_t chunk = count - total;
    if (chunk > CHUNK)
      chunk = CHUNK;
    int64_t r = in->node->ops->read(in->node, ipos, chunk, buf);
    if (r < 0) {
      err_first = r;
      break;
    }
    if (r == 0)
      break;
    int64_t w = out->node->ops->write(out->node, opos, (size_t)r, buf);
    if (w < 0) {
      err_first = w;
      break;
    }
    ipos += (uint64_t)w;
    opos += (uint64_t)w;
    total += (uint64_t)w;
    if (w < r || (size_t)r < chunk)
      break;
  }
  kfree(buf);
  if (total == 0 && err_first < 0)
    return err_first;
  if (off_in)
    *off_in = ipos;
  else
    in->offset = ipos;
  if (off_out)
    *off_out = opos;
  else
    out->offset = opos;
  return (int64_t)total;
}

static file_descriptor_t *xfer_fd(process_t *proc, uint64_t fd) {
  if ((int)fd < 0 || (int)fd >= MAX_PROCESS_FDS)
    return NULL;
  return proc->fds[fd];
}

static int64_t k_sendfile(uint64_t out_fd, uint64_t in_fd, uint64_t offset_ptr,
                          uint64_t count, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  file_descriptor_t *out = xfer_fd(proc, out_fd);
  file_descriptor_t *in = xfer_fd(proc, in_fd);
  if (!out || !in)
    return -EBADF;
  if (count > 0x7ffff000ULL)
    count = 0x7ffff000ULL;
  if (offset_ptr) {
    uint64_t off;
    if (get_user_u64(&off, (const uint64_t *)offset_ptr) < 0)
      return -EFAULT;
    if ((int64_t)off < 0)
      return -EINVAL;
    int64_t r = fd_xfer(in, &off, out, NULL, count);
    if (r >= 0 && put_user_u64((uint64_t *)offset_ptr, off) < 0)
      return -EFAULT;
    return r;
  }
  return fd_xfer(in, NULL, out, NULL, count);
}

// copy_file_range(fd_in, off_in*, fd_out, off_out*, len, flags). El 6o argumento
// (flags, siempre 0) no llega a los handlers de 5 argumentos.
static int64_t k_copy_file_range(uint64_t fd_in, uint64_t off_in_ptr, uint64_t fd_out,
                                 uint64_t off_out_ptr, uint64_t len) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  file_descriptor_t *in = xfer_fd(proc, fd_in);
  file_descriptor_t *out = xfer_fd(proc, fd_out);
  if (!in || !out)
    return -EBADF;
  if ((in->node && (in->node->flags & VFS_DIRECTORY)) ||
      (out->node && (out->node->flags & VFS_DIRECTORY)))
    return -EISDIR;
  uint64_t oi = 0, oo = 0;
  if (off_in_ptr && get_user_u64(&oi, (const uint64_t *)off_in_ptr) < 0)
    return -EFAULT;
  if (off_out_ptr && get_user_u64(&oo, (const uint64_t *)off_out_ptr) < 0)
    return -EFAULT;
  if (len > 0x7ffff000ULL)
    len = 0x7ffff000ULL;
  int64_t r = fd_xfer(in, off_in_ptr ? &oi : NULL, out, off_out_ptr ? &oo : NULL, len);
  if (r >= 0) {
    if (off_in_ptr && put_user_u64((uint64_t *)off_in_ptr, oi) < 0)
      return -EFAULT;
    if (off_out_ptr && put_user_u64((uint64_t *)off_out_ptr, oo) < 0)
      return -EFAULT;
  }
  return r;
}

// splice(fd_in, off_in*, fd_out, off_out*, len, flags): uno de los dos fds es
// un pipe (el offset de un pipe debe ser NULL: ESPIPE). Se copia por el
// kernel; los flags (MOVE/NONBLOCK/MORE) son pistas y no llegan (6o arg).
static int64_t k_splice(uint64_t fd_in, uint64_t off_in_ptr, uint64_t fd_out,
                        uint64_t off_out_ptr, uint64_t len) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  file_descriptor_t *in = xfer_fd(proc, fd_in);
  file_descriptor_t *out = xfer_fd(proc, fd_out);
  if (!in || !out)
    return -EBADF;
  return k_copy_file_range(fd_in, off_in_ptr, fd_out, off_out_ptr, len);
}

// tee(): duplicar sin consumir no esta soportado; los llamantes (GLib, systemd)
// caen a read/write al ver EINVAL.
static int64_t k_tee(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return -EINVAL;
}

// vmsplice(fd, iov, nr_segs, flags): equivale a writev sobre el pipe.
static int64_t k_vmsplice(uint64_t fd, uint64_t iov, uint64_t nr, uint64_t flags, uint64_t a5) {
  (void)flags;
  return k_writev(fd, iov, nr, 0, a5);
}

// sync_file_range(fd, off, nbytes, flags): solo una pista de escritura; basta
// validar el fd (dpkg la llama antes de fsync).
static int64_t k_sync_file_range(uint64_t fd, uint64_t off, uint64_t nbytes, uint64_t flags,
                                 uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!xfer_fd(proc, fd))
    return -EBADF;
  if (flags & ~7ULL || (int64_t)off < 0 || (int64_t)nbytes < 0)
    return -EINVAL;
  return 0;
}

// ---------- [4.2] fsync / chmod / fchmod / chown / fchown ----------
static int64_t k_fsync(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  int kfd = (int)fd;
  if (kfd < 0 || kfd >= MAX_PROCESS_FDS || !proc->fds[kfd])
    return -EBADF;
  vfs_node_t *node = proc->fds[kfd]->node;
  if (!node)
    return -EBADF;
  if (node->ops && node->ops->fsync)
    return node->ops->fsync(node);
  return 0;
}

// ---------- chmod / fchmod / fchmodat ----------
//
// [3.4.c] Implementación real. El VFS comprueba permisos:
// root o owner pueden chmod. FS sin soporte devuelven -EPERM/-EROFS.

static int64_t k_chmod(uint64_t path_ptr, uint64_t mode, uint64_t a3,
                       uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path_ptr, path, sizeof(path));
  if (rc != 0)
    return rc;
  return vfs_chmod(path, (uint32_t)mode);
}

static int64_t k_fchmod(uint64_t fd, uint64_t mode, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if ((int)fd < 0 || (int)fd >= MAX_PROCESS_FDS || !proc->fds[fd])
    return -EBADF;
  return vfs_fchmod(proc->fds[fd], (uint32_t)mode);
}

static int64_t k_fchmodat(uint64_t dfd, uint64_t path_ptr, uint64_t mode,
                          uint64_t flags, uint64_t a5) {
  (void)flags;
  (void)a5;
  if ((int)dfd != AT_FDCWD) {
    // [Plan_GCC] dirfd real + ruta relativa (GNU tar, coreutils/gnulib).
    process_t *proc = process_current();
    if (!proc)
      return -EFAULT;
    char path[VFS_PATH_MAX];
    int rc = resolve_at_path(proc, (int)dfd, (const char *)path_ptr, path,
                             sizeof(path));
    if (rc != 0)
      return rc;
    return vfs_chmod(path, (uint32_t)mode);
  }
  return k_chmod(path_ptr, mode, 0, 0, 0);
}

// fchmodat2(dfd, path, mode, flags) [452]: glibc >= 2.39 lo usa para
// fchmodat(..., AT_SYMLINK_NOFOLLOW) (GNU tar lo llama en cada directorio).
// Sin esta syscall el fallback de glibc (open O_PATH + /proc/self/fd) daba EINVAL.
static int64_t k_fchmodat2(uint64_t dfd, uint64_t path_ptr, uint64_t mode,
                           uint64_t flags, uint64_t a5) {
  if (flags & ~0x1100ULL) // AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH
    return -EINVAL;
  char c = 0;
  if ((flags & 0x1000) && path_ptr &&
      copy_from_user(&c, (const void *)path_ptr, 1) == 0 && c == '\0')
    return k_fchmod(dfd, mode, 0, 0, 0);
  return k_fchmodat(dfd, path_ptr, mode, 0, a5);
}

// ---------- chown / fchown / lchown ----------
//
// [3.4.c] uid/gid = -1 deja el campo intacto. Solo root.

static int64_t k_chown(uint64_t path_ptr, uint64_t uid, uint64_t gid,
                       uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  {
    process_t *cp_ = process_current();
    if (cp_ && cp_->userns) {
      if ((int32_t)uid != -1) {
        uint32_t k_ = cur_make_kuid(cp_, (uint32_t)uid);
        if (k_ == USERNS_NONE)
          return -EINVAL;
        uid = k_;
      }
      if ((int32_t)gid != -1) {
        uint32_t k_ = cur_make_kgid(cp_, (uint32_t)gid);
        if (k_ == USERNS_NONE)
          return -EINVAL;
        gid = k_;
      }
    }
  }
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path_ptr, path, sizeof(path));
  if (rc != 0)
    return rc;
  return vfs_chown(path, (uint32_t)uid, (uint32_t)gid);
}

static int64_t k_fchown(uint64_t fd, uint64_t uid, uint64_t gid, uint64_t a4,
                        uint64_t a5) {
  (void)a4;
  (void)a5;
  {
    process_t *cp_ = process_current();
    if (cp_ && cp_->userns) {
      if ((int32_t)uid != -1) {
        uint32_t k_ = cur_make_kuid(cp_, (uint32_t)uid);
        if (k_ == USERNS_NONE)
          return -EINVAL;
        uid = k_;
      }
      if ((int32_t)gid != -1) {
        uint32_t k_ = cur_make_kgid(cp_, (uint32_t)gid);
        if (k_ == USERNS_NONE)
          return -EINVAL;
        gid = k_;
      }
    }
  }
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if ((int)fd < 0 || (int)fd >= MAX_PROCESS_FDS || !proc->fds[fd])
    return -EBADF;
  return vfs_fchown(proc->fds[fd], (uint32_t)uid, (uint32_t)gid);
}

static int64_t k_lchown(uint64_t path_ptr, uint64_t uid, uint64_t gid,
                        uint64_t a4, uint64_t a5) {
  // lchown == chown para FS que no soportan symlink-follow at chown.
  // tarfs es RO, así que devolverá -EROFS igual.
  return k_chown(path_ptr, uid, gid, a4, a5);
}

// fchownat(dfd, path, uid, gid, flags): AT_FDCWD o ruta absoluta; con
// AT_EMPTY_PATH y ruta vacia equivale a fchown(dfd).
static int64_t k_fchownat(uint64_t dfd, uint64_t path_ptr, uint64_t uid,
                          uint64_t gid, uint64_t flags) {
  if (flags & ~0x1100ULL) // AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH
    return -EINVAL;
  char c = 0;
  if ((flags & 0x1000) && path_ptr && copy_from_user(&c, (const void *)path_ptr, 1) == 0 &&
      c == '\0')
    return k_fchown(dfd, uid, gid, 0, 0);
  if ((int)dfd != AT_FDCWD) {
    // [Plan_GCC] dirfd real + ruta relativa (antes: EINVAL).
    process_t *proc = process_current();
    if (!proc)
      return -EFAULT;
    char path[VFS_PATH_MAX];
    int rc = resolve_at_path(proc, (int)dfd, (const char *)path_ptr, path,
                             sizeof(path));
    if (rc != 0)
      return rc;
    return vfs_chown(path, (uint32_t)uid, (uint32_t)gid);
  }
  return k_chown(path_ptr, uid, gid, 0, 0);
}

// ---------- [4.2] utimensat ----------
#define UTIME_NOW 0x3FFFFFFFLL
#define UTIME_OMIT 0x3FFFFFFELL

struct k_ts64 {
  int64_t tv_sec;
  int64_t tv_nsec;
};

// [U1] utimensat: hora concreta = dueño o root; NULL/UTIME_NOW = dueño, root
// o con permiso de escritura.
static int utimes_permitted(process_t *proc, vfs_node_t *node, int explicit_time) {
  if (cap_raised(proc, CAP_FOWNER) || proc->fsuid == node->uid)
    return 0;
  if (explicit_time)
    return -EPERM;
  return vfs_check_access(node, 2) == 0 ? 0 : -EACCES;
}

static int64_t k_utimensat(uint64_t dfd, uint64_t path_uptr,
                           uint64_t times_uptr, uint64_t flags, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (flags & ~0x100ULL)
    return -EINVAL; // solo AT_SYMLINK_NOFOLLOW

  int64_t mtime_sec = 0;
  int ut_explicit = 0; // hora concreta: solo dueño/root (Linux); si no, basta escribir
  if (times_uptr) {
    struct k_ts64 times[2];
    if (!access_ok((void *)times_uptr, sizeof(times)))
      return -EFAULT;
    if (copy_from_user(times, (void *)times_uptr, sizeof(times)) < 0)
      return -EFAULT;
    if (times[1].tv_nsec == UTIME_OMIT)
      return 0;
    if (times[1].tv_nsec == UTIME_NOW)
      mtime_sec = rtc_get_epoch();
    else {
      mtime_sec = times[1].tv_sec;
      ut_explicit = 1;
    }
  } else {
    mtime_sec = rtc_get_epoch();
  }

  // [4.2] futimens(fd, times) → utimensat(fd, NULL, times, 0).
  // BusyBox touch abre el fichero con O_CREAT y luego aplica futimens.
  // Sin este path, dfd != AT_FDCWD → EINVAL → mtime se queda en 1980.
  if ((int)dfd != AT_FDCWD && path_uptr == 0) {
    int kfd = (int)dfd;
    if (kfd < 0 || kfd >= MAX_PROCESS_FDS || !proc->fds[kfd])
      return -EBADF;
    vfs_node_t *node = proc->fds[kfd]->node;
    if (!node)
      return -EBADF;
    {
      int prc = utimes_permitted(proc, node, ut_explicit);
      if (prc)
        return prc;
    }
    if (node->ops && node->ops->utimes)
      return node->ops->utimes(node, mtime_sec);
    return 0;
  }

  if (path_uptr == 0)
    return -EINVAL;

  char path[VFS_PATH_MAX];
  // [Plan_GCC] ruta relativa a dfd (tar/gnulib usan utimensat(dirfd, nombre)).
  int rc = resolve_at_path(proc, (int)dfd, (const char *)path_uptr, path,
                           sizeof(path));
  if (rc != 0) {
    return rc;
  }
  {
    vfs_node_t *un = vfs_lookup(path);
    if (un) {
      int prc = utimes_permitted(proc, un, ut_explicit);
      vfs_node_free(un);
      if (prc)
        return prc;
    }
  }
  return vfs_utimes(path, mtime_sec);
}

// ---------- utime / utimes / futimesat ----------
// Variantes antiguas de utimensat con segundos (utime) o microsegundos
// (utimes, futimesat). Solo se guarda el mtime, como en utimensat.
static int64_t set_mtime_path(process_t *proc, int dfd, uint64_t path_uptr, int64_t mtime,
                              int explicit_time) {
  char path[VFS_PATH_MAX];
  int rc = resolve_at_path(proc, dfd, (const char *)path_uptr, path, sizeof(path));
  if (rc != 0)
    return rc;
  vfs_node_t *un = vfs_lookup(path);
  if (un) {
    int prc = utimes_permitted(proc, un, explicit_time);
    vfs_node_free(un);
    if (prc)
      return prc;
  }
  return vfs_utimes(path, mtime);
}

static int64_t do_utimes_tv(int dfd, uint64_t path_uptr, uint64_t tv_uptr) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  int64_t mtime;
  int ex = 0;
  if (tv_uptr) {
    int64_t tv[4]; // {atime_s, atime_us, mtime_s, mtime_us}
    if (!access_ok((void *)tv_uptr, sizeof(tv)) ||
        copy_from_user(tv, (void *)tv_uptr, sizeof(tv)) < 0)
      return -EFAULT;
    if (tv[1] < 0 || tv[1] >= 1000000 || tv[3] < 0 || tv[3] >= 1000000)
      return -EINVAL;
    mtime = tv[2];
    ex = 1;
  } else {
    mtime = rtc_get_epoch();
  }
  if (!path_uptr)
    return -EFAULT;
  return set_mtime_path(proc, dfd, path_uptr, mtime, ex);
}

static int64_t k_utimes(uint64_t path, uint64_t tv, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  return do_utimes_tv(AT_FDCWD, path, tv);
}

static int64_t k_futimesat(uint64_t dfd, uint64_t path, uint64_t tv, uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  return do_utimes_tv((int)dfd, path, tv);
}

static int64_t k_utime(uint64_t path, uint64_t ut, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  process_t *proc = process_current();
  if (!proc || !path)
    return -EFAULT;
  int64_t mtime;
  int ex = 0;
  if (ut) {
    int64_t t[2]; // struct utimbuf {actime, modtime}
    if (!access_ok((void *)ut, sizeof(t)) || copy_from_user(t, (void *)ut, sizeof(t)) < 0)
      return -EFAULT;
    mtime = t[1];
    ex = 1;
  } else {
    mtime = rtc_get_epoch();
  }
  return set_mtime_path(proc, AT_FDCWD, path, mtime, ex);
}

// restart_syscall: Aurora no reinicia syscalls por si misma; si llegara aqui
// la espera se da por interrumpida.
static int64_t k_restart_syscall(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return -EINTR;
}

// vhangup(): agetty/login lo llaman al abrir la terminal; no hay nada que colgar.
static int64_t k_vhangup(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  process_t *proc = process_current();
  return (proc && proc->euid == 0) ? 0 : -EPERM;
}

// unshare(): los hilos comparten ya fs/ficheros segun CLONE_*; solo se admiten
// los flags que no cambian nada visible. Los espacios de nombres no existen.
// seccomp(op, flags, args)
static int64_t k_seccomp(uint64_t op, uint64_t flags, uint64_t uargs, uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  process_t *pp = process_current();
  if (!pp)
    return -EINVAL;
  switch (op) {
  case 0: /* SECCOMP_SET_MODE_STRICT */
    if (flags || uargs)
      return -EINVAL;
    return seccomp_install_strict(pp);
  case 1: /* SECCOMP_SET_MODE_FILTER */
    return seccomp_install_filter(pp, uargs, (uint32_t)flags);
  case 2: /* SECCOMP_GET_ACTION_AVAIL */ {
    uint32_t a;
    if (flags || copy_from_user(&a, (const void *)uargs, 4) != 0)
      return flags ? -EINVAL : -EFAULT;
    return seccomp_action_avail(a);
  }
  case 3: /* SECCOMP_GET_NOTIF_SIZES: sin USER_NOTIF */
    return -ENOSYS;
  }
  return -EINVAL;
}

static int64_t k_unshare(uint64_t flags, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  const uint64_t benign = 0x200ULL /*CLONE_FS*/ | 0x400ULL /*CLONE_FILES*/ |
                          0x40000ULL /*CLONE_SYSVSEM*/;
  if (flags & ~(benign | NS_FLAGS_CLONE | CLONE_NEWTIME_F))
    return -EINVAL;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  // unshare(CLONE_FS): deja de compartir raiz, cwd y umask.
  // Con un fs que no comparte nadie no hay nada que separar.
  if ((flags & CLONE_FS) && p->fs &&
      __atomic_load_n(&p->fs->refs, __ATOMIC_ACQUIRE) > 1) {
    fs_t *nfs = fs_dup(p->fs);
    if (!nfs)
      return -ENOMEM;
    process_fs_swap(p, nfs);
  }
  ns_saved_t sv;
  int rc = ns_enter(p, flags, &sv);
  if (rc < 0)
    return rc;
  ns_commit(p, &sv);
  return 0;
}

// chroot(2). Exige CAP_SYS_CHROOT en el espacio de usuario del proceso.
static int64_t k_chroot(uint64_t path_ptr, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if (!cap_in_ns(p, CAP_SYS_CHROOT))
    return -EPERM;
  char np[VFS_PATH_MAX];
  int rc = resolve_user_path(p, (const char *)path_ptr, np, sizeof(np));
  if (rc != 0)
    return rc;
  int lerr;
  vfs_node_t *node = vfs_lookup_err(np, 0, &lerr);
  if (!node)
    return lerr;
  int isdir = (node->flags & VFS_DIRECTORY) != 0;
  int acc = isdir ? vfs_check_access(node, VFS_X_OK) : 0;
  vfs_node_free(node);
  if (!isdir)
    return -ENOTDIR;
  if (acc != 0)
    return acc;
  char *nr = NULL;
  if (!(np[0] == '/' && np[1] == '\0')) {
    nr = kstrdup(np);
    if (!nr)
      return -ENOMEM;
  }
  fs_set_root(p->fs, nr);
  LOG_INFO("[SEC] chroot pid=%u -> %s", (unsigned)p->pid, nr ? nr : "/");
  return 0;
}

// NUMA: un solo nodo. libnuma/Mesa/jemalloc piden la politica y la ignoran.
static int64_t k_mbind(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return 0;
}
static int64_t k_set_mempolicy(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return 0;
}
// get_mempolicy(int *mode, ulong *nodemask, ulong maxnode, addr, flags)
static int64_t k_get_mempolicy(uint64_t mode_p, uint64_t mask_p, uint64_t maxnode, uint64_t addr,
                               uint64_t flags) {
  (void)addr; (void)flags;
  if (mode_p) {
    int32_t m = 0; // MPOL_DEFAULT
    if (!access_ok((void *)mode_p, sizeof(m)) || copy_to_user((void *)mode_p, &m, sizeof(m)) < 0)
      return -EFAULT;
  }
  if (mask_p && maxnode) {
    uint64_t one = 1; // nodo 0
    if (!access_ok((void *)mask_p, 8) || copy_to_user((void *)mask_p, &one, 8) < 0)
      return -EFAULT;
  }
  return 0;
}

// openat2(dfd, path, struct open_how *how, size): how = {flags, mode, resolve}.
// RESOLVE_* se acepta y no se aplica (las rutas ya se resuelven por proceso).
static int64_t k_openat2(uint64_t dfd, uint64_t path, uint64_t how_p, uint64_t size, uint64_t a5) {
  (void)a5;
  if (size < 24 || size > 4096)
    return -EINVAL;
  uint64_t how[3];
  if (!access_ok((void *)how_p, sizeof(how)) || copy_from_user(how, (void *)how_p, sizeof(how)) < 0)
    return -EFAULT;
  if (how[0] >> 32 || how[1] >> 32)
    return -EINVAL;
  return k_openat(dfd, path, how[0], how[1], 0);
}

// execveat(dirfd, path, argv, envp, flags): ruta absoluta o relativa al cwd.
// Con fd real (fexecve) se devuelve ENOSYS: glibc cae a /proc/self/fd/N.
static int64_t k_execveat(uint64_t dfd, uint64_t path, uint64_t argv, uint64_t envp,
                          uint64_t flags) {
  char c = 0;
  if (!path || copy_from_user(&c, (void *)path, 1) < 0)
    return -EFAULT;
  if ((int)dfd == AT_FDCWD || c == '/') {
    if (flags & 0x1000ULL && c == 0) // AT_EMPTY_PATH sobre el cwd: no es un fichero
      return -EACCES;
    return k_execve(path, argv, envp, 0, 0);
  }
  return -ENOSYS;
}

// ---------- [4.3] mprotect ----------
static int64_t k_mprotect(uint64_t addr, uint64_t length, uint64_t prot,
                          uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return sys_mprotect(proc, addr, length, prot);
}

// ---------- claves de proteccion de memoria (329..331) ----------
// Sin PKU activado (CR4.PKE) no hay claves que dar: es lo que responde Linux en una
// CPU sin ellas, y V8/glibc siguen con mprotect.
static int64_t k_pkey_alloc(uint64_t flags, uint64_t rights, uint64_t a3,
                            uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  return flags || (rights & ~3ULL) ? -EINVAL : -ENOSPC;
}
static int64_t k_pkey_free(uint64_t key, uint64_t a2, uint64_t a3, uint64_t a4,
                           uint64_t a5) {
  (void)key;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return -EINVAL; // ninguna esta dada
}
static int64_t k_pkey_mprotect(uint64_t addr, uint64_t length, uint64_t prot,
                               uint64_t key, uint64_t a5) {
  if ((int)key != -1) // -1 = sin clave: un mprotect normal
    return -EINVAL;
  return k_mprotect(addr, length, prot, 0, a5);
}

// ---------- io_uring (425..427) y Landlock (444..446) ----------
// No estan hechos. Responden como un Linux que los tiene desactivados
// (kernel.io_uring_disabled=2, Landlock fuera de lsm=): es el caso que los programas
// ya tratan, y pasan a epoll o a seguir sin ese aislamiento.
static int64_t k_io_uring_off(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                              uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return -EPERM;
}
static int64_t k_landlock_off(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                              uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return -EOPNOTSUPP;
}

// ---------- [4.4] mknod ----------
// name_to_handle_at(2): ningun FS soporta file handles. systemd/libudev lo
// tratan como "sin soporte" y usan fdinfo/statx para el mount id.
static int64_t k_name_to_handle_at(uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return -EOPNOTSUPP;
}

// truncate(2) / ftruncate(2). ftruncate opera sobre el nodo del fd (memfd,
// tmpfs, fat32...) y exige que este abierto para escritura.
static int64_t k_ftruncate(uint64_t fd, uint64_t length, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if ((int64_t)length < 0)
    return -EINVAL;
  file_descriptor_t *f = vfs_fd_get_ref(proc, (int)fd);
  if (!f)
    return -EBADF;
  int64_t rc;
  if ((f->flags & 3) == O_RDONLY)
    rc = -EINVAL;
  else if (!f->node || (f->node->flags & VFS_DIRECTORY))
    rc = -EISDIR;
  else if (!f->node->ops || !f->node->ops->truncate)
    rc = -EINVAL;
  else
    rc = f->node->ops->truncate(f->node, length);
  vfs_fd_put_ref(f);
  return rc;
}

// fallocate(2): solo mode 0 (reservar = crecer el fichero si hace falta) y
// FALLOC_FL_KEEP_SIZE (no-op). Lo usan memfd/tmpfs de Wayland (os_create_
// anonymous_file) y glibc en posix_fallocate. El resto -> EOPNOTSUPP.
static int64_t k_fallocate(uint64_t fd, uint64_t mode, uint64_t offset,
                           uint64_t len, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if ((int64_t)offset < 0 || (int64_t)len <= 0)
    return -EINVAL;
  if (mode & ~1ULL)
    return -EOPNOTSUPP;
  file_descriptor_t *f = vfs_fd_get_ref(proc, (int)fd);
  if (!f)
    return -EBADF;
  int64_t rc = 0;
  if ((f->flags & 3) == O_RDONLY)
    rc = -EBADF;
  else if (!f->node || (f->node->flags & VFS_DIRECTORY))
    rc = -ENODEV;
  else if (!(mode & 1) && offset + len > f->node->size) {
    if (!f->node->ops || !f->node->ops->truncate)
      rc = -EOPNOTSUPP;
    else
      rc = f->node->ops->truncate(f->node, offset + len);
  }
  vfs_fd_put_ref(f);
  return rc;
}

static int64_t k_truncate(uint64_t path_uptr, uint64_t length, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if ((int64_t)length < 0)
    return -EINVAL;
  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path_uptr, path, sizeof(path));
  if (rc != 0)
    return rc;
  return vfs_truncate(path, length);
}

// mknod / mknodat: ficheros regulares (como antes) y char devices bajo /dev
// (root). `dev` usa la codificacion de glibc (new_encode_dev); el kernel
// guarda (major << 8) | minor con ambos < 256.
static int64_t do_mknod(process_t *proc, int dfd, uint64_t path_uptr,
                        uint64_t mode, uint64_t dev) {
  int type = (int)(mode & S_IFMT);
  if (type != 0 && type != S_IFREG && type != S_IFCHR && type != S_IFIFO &&
      type != S_IFSOCK)
    return -EPERM;
  char path[VFS_PATH_MAX];
  int rc = resolve_at_path(proc, dfd, (const char *)path_uptr, path,
                           sizeof(path));
  if (rc != 0)
    return rc;
  uint32_t perm = ((uint32_t)mode & 0777) & ~process_umask(proc);

  if (type == S_IFCHR) {
    if (!cap_raised(proc, CAP_MKNOD))
      return -EPERM;
    uint64_t maj = ((dev >> 8) & 0xfff) | ((dev >> 32) & ~0xfffULL);
    uint64_t min = (dev & 0xff) | ((dev >> 12) & ~0xffULL);
    if (maj > 255 || min > 255)
      return -EINVAL;
    return vfs_mknod(path, perm, (uint32_t)((maj << 8) | min));
  }
  if (type == S_IFIFO || type == S_IFSOCK) // nodo sin datos (tar, cp -a, mkfifo)
    return vfs_mknod_raw(path, (uint32_t)type | perm, 0);
  // [3.4.c] mknod(PATH, mode) usa `mode & 0777` filtrado por umask.
  if (perm == 0)
    perm = 0666 & ~process_umask(proc);
  return vfs_create(path, perm);
}

static int64_t k_mknod(uint64_t path_uptr, uint64_t mode, uint64_t dev,
                       uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return do_mknod(proc, AT_FDCWD, path_uptr, mode, dev);
}

static int64_t k_mknodat(uint64_t dfd, uint64_t path_uptr, uint64_t mode,
                         uint64_t dev, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return do_mknod(proc, (int)dfd, path_uptr, mode, dev);
}

// ---------- [4.5] prlimit64 ----------
struct k_rlimit64 {
  uint64_t rlim_cur;
  uint64_t rlim_max;
};
#define RLIM_INFINITY 0xFFFFFFFFFFFFFFFFULL

// ---------- [4.5] prlimit64 / getrlimit / setrlimit ----------
//
// Linux x86_64: prlimit64(pid, resource, new_limit, old_limit).
//   pid == 0 → el actual.
//   resource >= RLIM_NLIMITS → EINVAL.
//   new_limit: si != NULL, escribir rlim_cur/rlim_max.
//   old_limit: si != NULL, copiar los actuales antes de cambiar.
//
// Reglas:
//   - new.rlim_cur > new.rlim_max → EINVAL.
//   - new.rlim_max > old.rlim_max → EPERM (solo CAP_SYS_RESOURCE).
//     Sin capabilities, todos somos root → permitido.
//   - RLIMIT_NOFILE: aplicar cambio si cur > MAX_PROCESS_FDS? No
//     podemos bajar fds abiertos. Linux permite poner cualquier
//     valor hasta rlim_max. Aquí, si cur > MAX_PROCESS_FDS, hay que
//     rechazar o clamp. Clampeamos a MAX_PROCESS_FDS.
static int64_t k_prlimit64(uint64_t pid, uint64_t resource, uint64_t new_uptr,
                           uint64_t old_uptr, uint64_t a5) {
  (void)a5;
  process_t *self = process_current();
  if (!self)
    return -EFAULT;

  if (resource >= RLIM_NLIMITS)
    return -EINVAL;

  process_t *target = self;
  if (pid != 0) {
    if ((uint32_t)pid != process_user_pid(self, self))
      return -ESRCH;
  }
  (void)target;

  // Copia de los actuales si el caller lo pide.
  if (old_uptr) {
    if (!access_ok((void *)old_uptr, sizeof(struct k_rlimit64)))
      return -EFAULT;
    struct k_rlimit64 o = {
        .rlim_cur = self->rlimits[resource].rlim_cur,
        .rlim_max = self->rlimits[resource].rlim_max,
    };
    if (copy_to_user((void *)old_uptr, &o, sizeof(o)) < 0)
      return -EFAULT;
  }

  // Aplicar nuevo valor.
  if (new_uptr) {
    if (!access_ok((void *)new_uptr, sizeof(struct k_rlimit64)))
      return -EFAULT;
    struct k_rlimit64 nr;
    if (copy_from_user(&nr, (void *)new_uptr, sizeof(nr)) < 0)
      return -EFAULT;
    if (nr.rlim_cur > nr.rlim_max)
      return -EINVAL;
    // NOFILE: clamp a MAX_PROCESS_FDS. Sin capabilities, no podemos
    // rechazar solo por bajar max; pero no podemos permitir cur >
    // MAX_PROCESS_FDS porque rompería vfs_open_for_proc.
    if (resource == RLIMIT_NOFILE) {
      if (nr.rlim_cur > MAX_PROCESS_FDS)
        nr.rlim_cur = MAX_PROCESS_FDS;
      if (nr.rlim_max > MAX_PROCESS_FDS)
        nr.rlim_max = MAX_PROCESS_FDS;
    }
    // [U6] subir el limite duro exige CAP_SYS_RESOURCE.
    if (nr.rlim_max > self->rlimits[resource].rlim_max &&
        !cap_raised(self, CAP_SYS_RESOURCE))
      return -EPERM;
    self->rlimits[resource].rlim_cur = nr.rlim_cur;
    self->rlimits[resource].rlim_max = nr.rlim_max;
  }
  return 0;
}

// Linux: getrlimit(resource, &rlim). rlim es 2x uint64 (16 bytes).
// Deprecado en x86_64 (musl usa prlimit64), pero algunos binarios
// viejos lo llaman directo.
static int64_t k_getrlimit(uint64_t resource, uint64_t rlim_ptr, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  return k_prlimit64(0, resource, 0, rlim_ptr, 0);
}

static int64_t k_setrlimit(uint64_t resource, uint64_t rlim_ptr, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  return k_prlimit64(0, resource, rlim_ptr, 0, 0);
}

// ---------- [4.6] sethostname / getrusage / times ----------
char g_hostname[64] = "aurora";

static int64_t k_sethostname(uint64_t name_uptr, uint64_t len, uint64_t a3,
                             uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *hp = process_current();
  if (hp && hp->uts_host ? !cap_in_ns(hp, CAP_SYS_ADMIN) : !capable(CAP_SYS_ADMIN))
    return -EPERM;
  if (len > sizeof(g_hostname) - 1)
    return -EINVAL;
  if (len == 0)
    return -EINVAL;
  if (!access_ok((void *)name_uptr, len))
    return -EFAULT;
  char buf[64];
  if (copy_from_user(buf, (void *)name_uptr, len) < 0)
    return -EFAULT;
  if (memchr(buf, '\0', len))
    return -EINVAL;
  if (hp && hp->uts_host) {
    char *nh = kstrndup(buf, len);
    if (!nh)
      return -ENOMEM;
    kfree(hp->uts_host);
    hp->uts_host = nh;
    return 0;
  }
  memcpy(g_hostname, buf, len);
  g_hostname[len] = '\0';
  return 0;
}

static int64_t k_getrusage(uint64_t who, uint64_t usage_ptr, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!access_ok((void *)usage_ptr, sizeof(struct k_rusage)))
    return -EFAULT;
  struct k_rusage ru;
  memset(&ru, 0, sizeof(ru));
  if (who == 0 || who == 1) {
    uint64_t mine, ut, st;
    task_t *self = sched_current();
    sched_self_run_ns(&mine, NULL);
    if (who == 1) // RUSAGE_THREAD
      cputime_split(mine, self->tick_user, self->tick_sys, &ut, &st);
    else
      process_cpu_times(proc, &ut, &st);
    ru.ru_utime = ns_to_tv(ut);
    ru.ru_stime = ns_to_tv(st);
    ru.ru_minflt = (int64_t)proc->ru_minflt;
    ru.ru_majflt = (int64_t)proc->ru_majflt;
    ru.ru_nvcsw = (int64_t)proc->ru_nvcsw;
    ru.ru_nivcsw = (int64_t)proc->ru_nivcsw;
    if (who == 0 && proc->pml4_phys) { // ru_maxrss (KB): RSS actual
      uint64_t pages = process_rss_pages(proc);
      ru.ru_maxrss = (int64_t)(pages * (PAGE_SIZE / 1024));
    }
  }
  if ((int)who == -1) { // RUSAGE_CHILDREN
    ru.ru_utime = ns_to_tv(proc->child_utime);
    ru.ru_stime = ns_to_tv(proc->child_stime);
  }
  if (copy_to_user((void *)usage_ptr, &ru, sizeof(ru)) < 0)
    return -EFAULT;
  return 0;
}

struct k_tms {
  int64_t tms_utime;
  int64_t tms_stime;
  int64_t tms_cutime;
  int64_t tms_cstime;
};

static int64_t k_times(uint64_t buf_uptr, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (buf_uptr) {
    if (!access_ok((void *)buf_uptr, sizeof(struct k_tms)))
      return -EFAULT;
    struct k_tms t = {0};
    uint64_t ut, st;
    sched_self_run_ns(NULL, NULL);
    process_cpu_times(proc, &ut, &st);
    t.tms_utime = (int64_t)(ut / USER_HZ_NS);
    t.tms_stime = (int64_t)(st / USER_HZ_NS);
    t.tms_cutime = (int64_t)(proc->child_utime / USER_HZ_NS);
    t.tms_cstime = (int64_t)(proc->child_stime / USER_HZ_NS);
    if (copy_to_user((void *)buf_uptr, &t, sizeof(t)) < 0)
      return -EFAULT;
  }
  return (int64_t)(ktime_ns() / USER_HZ_NS);
}

// ---------- klogctl / syslog (103) ----------
//
// Es la syscall que busybox `dmesg` usa para leer el ring de klog.
// Tipos (Linux <sys/klog.h>):
//   0 CLOSE            no-op
//   1 OPEN             no-op
//   2 READ             destructivo, lee y consume hasta len bytes
//   3 READ_ALL         no destructivo, copia todo el ring (hasta len)
//   4 READ_CLEAR       destructivo
//   5 CLEAR            vacía el ring
//   6 CONSOLE_OFF      no-op
//   7 CONSOLE_ON       no-op
//   8 CONSOLE_LEVEL    no-op
//   9 SIZE_UNREAD      bytes pendientes
//  10 SIZE_BUFFER      capacidad total del ring
#define SYSLOG_ACTION_CLOSE 0
#define SYSLOG_ACTION_OPEN 1
#define SYSLOG_ACTION_READ 2
#define SYSLOG_ACTION_READ_ALL 3
#define SYSLOG_ACTION_READ_CLEAR 4
#define SYSLOG_ACTION_CLEAR 5
#define SYSLOG_ACTION_CONSOLE_OFF 6
#define SYSLOG_ACTION_CONSOLE_ON 7
#define SYSLOG_ACTION_CONSOLE_LEVEL 8
#define SYSLOG_ACTION_SIZE_UNREAD 9
#define SYSLOG_ACTION_SIZE_BUFFER 10

static int64_t k_klogctl(uint64_t type, uint64_t buf, uint64_t len, uint64_t a4,
                         uint64_t a5) {
  (void)a4;
  (void)a5;

  switch ((int)type) {
  case SYSLOG_ACTION_CLOSE:
  case SYSLOG_ACTION_OPEN:
  case SYSLOG_ACTION_CONSOLE_OFF:
  case SYSLOG_ACTION_CONSOLE_ON:
  case SYSLOG_ACTION_CONSOLE_LEVEL:
    return 0;

  case SYSLOG_ACTION_READ:
  case SYSLOG_ACTION_READ_ALL:
  case SYSLOG_ACTION_READ_CLEAR: {
    if (g_dmesg_restrict && !capable(CAP_SYSLOG))
      return -EPERM;
    if (len == 0) {
      return 0;
    }
    if (!buf) {
      return -EINVAL;
    }
    if (!access_ok((void *)buf, (size_t)len)) {
      return -EFAULT;
    }
    size_t n = (size_t)len;
    if (n > 16384)
      n = 16384;
    char *tmp = (char *)kmalloc(n);
    if (!tmp) {
      return -ENOMEM;
    }
    size_t got;
    if ((int)type == SYSLOG_ACTION_READ_ALL)
      got = klog_peek(tmp, n);
    else
      got = klog_read(tmp, n);
    int rc = 0;
    if (got > 0 && copy_to_user((void *)buf, tmp, got) < 0)
      rc = -EFAULT;
    kfree(tmp);
    return rc ? rc : (int64_t)got;
  }

  case SYSLOG_ACTION_CLEAR:
    if (g_dmesg_restrict && !capable(CAP_SYSLOG))
      return -EPERM;
    klog_clear();
    return 0;

  case SYSLOG_ACTION_SIZE_UNREAD:
    return (int64_t)klog_available();

  case SYSLOG_ACTION_SIZE_BUFFER:
    return (int64_t)klog_size();

  default:
    return -EINVAL;
  }
}

// ---------- setdomainname (171) ----------
//
// Cosmético. Guardamos el valor para que uname lo devuelva; nada más
// depende de él. Si len == 0, limpia el dominio.
static int64_t k_setdomainname(uint64_t name_uptr, uint64_t len, uint64_t a3,
                               uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!capable(CAP_SYS_ADMIN))
    return -EPERM;
  if (len >= sizeof(g_domainname))
    return -EINVAL;
  if (len == 0) {
    g_domainname[0] = '\0';
    return 0;
  }
  if (!access_ok((void *)name_uptr, (size_t)len))
    return -EFAULT;
  if (copy_from_user(g_domainname, (void *)name_uptr, (size_t)len) < 0)
    return -EFAULT;
  g_domainname[len] = '\0';
  return 0;
}

// ---------- waitid (247) ----------
//
// Traducción directa a process_waitpid + relleno de siginfo_t.
// idtype:  0=P_ALL, 1=P_PID, 2=P_PGID
// options: WNOHANG(1) | WSTOPPED(2) | WEXITED(4) | WCONTINUED(8) |
//          WNOWAIT(0x01000000, no soportado → ignorado)
//
// siginfo_t Linux x86_64 (128 bytes):
//   0  si_signo   (int)
//   4  si_errno   (int)
//   8  si_code    (int)
//  12  __pad0
//  16  si_pid     (_sigchld)
//  20  si_uid
//  24  si_status
//  28  (pad)
//  32  si_utime
//  40  si_stime
//  48..127 relleno
#define P_ALL_ 0
#define P_PID_ 1
#define P_PGID_ 2

#define CLD_EXITED 1
#define CLD_KILLED 2
#define CLD_DUMPED 3
#define CLD_TRAPPED 4
#define CLD_STOPPED 5
#define CLD_CONTINUED 6

#define WNOHANG_ 0x00000001
#define WSTOPPED_ 0x00000002
#define WEXITED_ 0x00000004
#define WCONTINUED_ 0x00000008
#define WNOWAIT_ 0x01000000

static int64_t k_waitid(uint64_t idtype, uint64_t id, uint64_t infop,
                        uint64_t options, uint64_t a5) {
  (void)a5;
  process_t *self = process_current();
  if (!self)
    return -EFAULT;
  if (!infop)
    return -EINVAL;

  // Linux x86_64: waitid exige (options & (WEXITED|WSTOPPED|WCONTINUED))
  // != 0, salvo que WNOHANG solo no cuenta. BusyBox pasa WEXITED|WNOWAIT.
  // Somos laxos: si no hay ningún bit de evento, asumimos WEXITED.
  if ((options & (WEXITED_ | WSTOPPED_ | WCONTINUED_)) == 0)
    options |= WEXITED_;

  int32_t pid_filter;
  switch ((int)idtype) {
  case P_ALL_:
    pid_filter = -1;
    break;
  case P_PID_:
    pid_filter = (int32_t)id;
    break;
  case P_PGID_:
    pid_filter = -(int32_t)id;
    break;
  case 3: { // P_PIDFD: GLib (flatpak) espera asi a sus hijos
    if (id >= MAX_PROCESS_FDS || !self->fds[id])
      return -EBADF;
    uint32_t gpid = pidfd_target(self->fds[id]->node);
    if (!gpid)
      return -EBADF;
    // process_waitpid espera el pid tal como lo ve quien llama.
    pid_filter = (int32_t)gpid_to_user(gpid);
    if (pid_filter <= 0)
      return -ECHILD;
    break;
  }
  default:
    return -EINVAL;
  }

  int woptions = 0;
  if (options & WNOHANG_)
    woptions |= WNOHANG;
  if (options & WSTOPPED_)
    woptions |= WUNTRACED;
  if (options & WCONTINUED_)
    woptions |= WCONTINUED;
  // WNOWAIT: no soportado. Ignoramos (reapamos igual). Documentado.

  int status = 0;
  proc_rusage_t ru = {0};
  int r = process_waitpid(self, pid_filter, &status, &ru, woptions);
  if (r < 0)
    return r;
  if (r == 0) { // WNOHANG sin hijos listos: Linux deja siginfo a cero
    uint8_t zero[128];
    memset(zero, 0, sizeof(zero));
    if (!access_ok((void *)infop, sizeof(zero)) ||
        copy_to_user((void *)infop, zero, sizeof(zero)) < 0)
      return -EFAULT;
    return 0;
  }

  // r es el pid del hijo. Decodificar status Linux.
  int si_code, si_status;
  if (status == 0xffff) {
    si_code = CLD_CONTINUED;
    si_status = SIGCONT;
  } else if ((status & 0xff) == 0x7f) {
    si_code = CLD_STOPPED;
    si_status = (status >> 8) & 0xff;
  } else if ((status & 0x7f) == 0) {
    si_code = CLD_EXITED;
    si_status = (status >> 8) & 0xff;
  } else {
    si_code = CLD_KILLED;
    si_status = status & 0x7f;
  }

  // Construir siginfo en buffer local y copiar. Escribir campo a campo
  // en userland directamente se rompe con SMAP.
  uint8_t info[128];
  memset(info, 0, sizeof(info));
  *(int32_t *)(info + 0) = SIGCHLD;
  *(int32_t *)(info + 4) = 0;
  *(int32_t *)(info + 8) = si_code;
  *(int32_t *)(info + 16) = (int32_t)r; // si_pid
  *(int32_t *)(info + 20) = 0;          // si_uid
  *(int32_t *)(info + 24) = si_status;
  *(int64_t *)(info + 32) = (int64_t)(ru.utime_ns / USER_HZ_NS); // si_utime
  *(int64_t *)(info + 40) = (int64_t)(ru.stime_ns / USER_HZ_NS); // si_stime

  if (!access_ok((void *)infop, sizeof(info)))
    return -EFAULT;
  if (copy_to_user((void *)infop, info, sizeof(info)) < 0)
    return -EFAULT;
  return 0;
}

// ---------- flock (73) ----------
//
// Advisory lock por fd. NO es fcntl(F_SETLK): flock es un lock entero
// sobre el inode, no byte-range, y no es POSIX.
//
// Implementación: el modo vive en file_descriptor_t.flock_mode (0/1/2).
// Para detectar conflictos escaneamos los fds de TODOS los procesos
// vía process_for_each() y comparamos (node->fs, node->inode). No hay
// tabla global aparte — el coste del scan es despreciable con <100 fds.
//
// Semántica soportada:
//   LOCK_SH        compartido. Coexiste con otros SH. Bloquea EX.
//   LOCK_EX        exclusivo. Bloquea SH y EX de otros.
//   LOCK_UN        libera.
//   LOCK_NB        falla con EWOULDBLOCK si hay conflicto.
//
// No soportado (documentado):
//   - No hay wake-up dirigido: si un flock sin NB encuentra conflicto,
//     hace polling cada 10 ms. Funciona pero es menos elegante que
//     una wait queue por inode. Aceptable para scripts.
//   - No se limpia al cerrar el fd: un fd cerrado con flock_mode != 0
//     seguirá apareciendo como lockholder. Mitigación: cerrar con
//     flock(fd, LOCK_UN) explícito o dejar morir al proceso. Pendiente
//     un cleanup en vfs_close_for_proc si se necesita.
#define LINUX_LOCK_SH 1
#define LINUX_LOCK_EX 2
#define LINUX_LOCK_NB 4
#define LINUX_LOCK_UN 8

struct flock_scan_ctx {
  vfs_node_t *node;
  int want_mode; // 1=SH, 2=EX
  process_t *self;
  file_descriptor_t *self_fd;
  int conflict;
};

static int flock_scan_cb(process_t *p, void *arg) {
  struct flock_scan_ctx *ctx = (struct flock_scan_ctx *)arg;
  for (int i = 0; i < MAX_PROCESS_FDS; i++) {
    file_descriptor_t *f = p->fds[i];
    if (!f || !f->node || f->flock_mode == 0)
      continue;
    if (p == ctx->self && f == ctx->self_fd)
      continue;
    if (f->node->inode != ctx->node->inode)
      continue;
    if (vfs_node_sb(f->node) != vfs_node_sb(ctx->node))
      continue;
    // Mismo inodo, otro fd con lock.
    if (f->flock_mode == 2) { // EX ajeno
      ctx->conflict = 1;
      return 1;
    }
    if (ctx->want_mode == 2 && f->flock_mode == 1) { // quiero EX, hay SH
      ctx->conflict = 1;
      return 1;
    }
  }
  return 0;
}

static int flock_has_conflict(process_t *proc, file_descriptor_t *fd,
                              vfs_node_t *node, int want_mode) {
  struct flock_scan_ctx ctx = {
      .node = node,
      .want_mode = want_mode,
      .self = proc,
      .self_fd = fd,
      .conflict = 0,
  };
  process_for_each(flock_scan_cb, &ctx);
  return ctx.conflict;
}

static int64_t k_flock(uint64_t fd, uint64_t operation, uint64_t a3,
                       uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  int kfd = (int)fd;
  if (kfd < 0 || kfd >= MAX_PROCESS_FDS || !proc->fds[kfd])
    return -EBADF;
  file_descriptor_t *f = proc->fds[kfd];
  if (!f->node)
    return -EBADF;

  int op = (int)operation;
  int want = op & (LINUX_LOCK_SH | LINUX_LOCK_EX);
  int nb = (op & LINUX_LOCK_NB) != 0;

  if (op & LINUX_LOCK_UN) {
    f->flock_mode = 0;
    return 0;
  }
  if (want != LINUX_LOCK_SH && want != LINUX_LOCK_EX)
    return -EINVAL;

  int want_mode = (want == LINUX_LOCK_EX) ? 2 : 1;

  // Soltar el lock previo antes de re-chequear. Si vamos a subir
  // SH→EX, esto libera momentáneamente el SH, pero es la única forma
  // sin mantener un estado de "upgrade pendiente".
  f->flock_mode = 0;

  for (;;) {
    if (!flock_has_conflict(proc, f, f->node, want_mode)) {
      f->flock_mode = want_mode;
      return 0;
    }
    if (nb)
      return -EAGAIN;      // == EWOULDBLOCK
    if (sleep_ms_interruptible(10) < 0)
      return -EINTR;
  }
}

// ---------------------------------------------------------------------------
// Familia de sockets (Fase 6b). Solo SOCK_DGRAM/UDP.
// ---------------------------------------------------------------------------

struct k_sockaddr_in {
  uint16_t sin_family;
  uint16_t sin_port; // big endian
  uint32_t sin_addr; // big endian
  uint8_t sin_zero[8];
};
_Static_assert(sizeof(struct k_sockaddr_in) == 16, "sockaddr_in x86_64");

// Copia un sockaddr_in del userland a (ip, port) en host order.
static int copy_sockaddr_in_from_user(uint64_t uptr, uint64_t ulen,
                                      uint32_t *ip_out, uint16_t *port_out) {
  if (!uptr)
    return -EFAULT;
  if (ulen < sizeof(struct k_sockaddr_in))
    return -EINVAL;
  if (!access_ok((void *)uptr, sizeof(struct k_sockaddr_in)))
    return -EFAULT;
  struct k_sockaddr_in sa;
  if (copy_from_user(&sa, (void *)uptr, sizeof(sa)) < 0)
    return -EFAULT;
  if (sa.sin_family != AF_INET)
    return -EAFNOSUPPORT;
  *ip_out = ntohl(sa.sin_addr);
  *port_out = ntohs(sa.sin_port);
  return 0;
}

static int64_t k_socket(uint64_t domain, uint64_t type, uint64_t protocol,
                        uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (domain == AF_UNIX_FAMILY)
    return unix_sys_socket(proc, type, protocol);
  if (domain == AF_NETLINK_FAMILY)
    return nl_sys_socket(proc, type, protocol);
  if (domain != AF_INET)
    return -EAFNOSUPPORT;
  if (proc->netns)
    return -EAFNOSUPPORT; // espacio de red aislado: sin red IP
  return inet_socket_create(proc, (int)type, (int)protocol);
}

static int64_t k_bind(uint64_t fd, uint64_t addr, uint64_t addrlen, uint64_t a4,
                      uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_bind(proc, (int)fd, addr, addrlen);
  if (nl_fd_is_socket(proc, (int)fd))
    return nl_sys_bind(proc, (int)fd, addr, addrlen);
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;
  uint32_t ip;
  uint16_t port;
  int rc = copy_sockaddr_in_from_user(addr, addrlen, &ip, &port);
  if (rc != 0)
    return rc;
  if (port != 0 && port < 1024 && !cap_raised(proc, CAP_NET_BIND_SERVICE))
    return -EACCES;
  return socket_bind(s, ip, port);
}

static int64_t k_connect(uint64_t fd, uint64_t addr, uint64_t addrlen,
                         uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd)) {
    int64_t r = unix_sys_connect(proc, (int)fd, addr, addrlen);
    if (r < 0 && r != -EINPROGRESS && addrlen > 2 && addrlen <= 110) {
      // Diagnostico: a que socket Unix no se pudo conectar (D-Bus, X11...).
      char sa[112];
      memset(sa, 0, sizeof(sa));
      if (copy_from_user(sa, (const void *)addr, addrlen) == 0) {
        const char *pth = sa + 2;
        char shown[110];
        size_t k = 0;
        if (!*pth)
          shown[k++] = '@', pth++;
        for (; k < sizeof(shown) - 1 && *pth; k++, pth++)
          shown[k] = *pth;
        shown[k] = 0;
        LOG_INFO("[CONNECT-ERR] pid=%u path=%s ret=%ld", proc->pid, shown,
                 (long)r);
      }
    }
    return r;
  }
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;
  uint32_t ip;
  uint16_t port;
  int rc = copy_sockaddr_in_from_user(addr, addrlen, &ip, &port);
  if (rc != 0)
    return rc;
  return socket_connect(s, ip, port);
}

static int64_t k_sendto(uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags,
                        uint64_t addr) {
  // El dispatcher solo propaga 5 args (rdi..r8), pero sendto tiene 6.
  // addrlen va en r9. Leemos del trap frame.
  registers_t *regs = syscall_current_regs();
  uint64_t addrlen = regs ? regs->r9 : 0;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_sendto(proc, (int)fd, buf, len, flags, addr, addrlen);
  if (nl_fd_is_socket(proc, (int)fd))
    return nl_sys_sendto(proc, (int)fd, buf, len);
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;
  if (!access_ok((void *)buf, (size_t)len))
    return -EFAULT;
  void *k = kmalloc(len);
  if (!k)
    return -ENOMEM;
  if (copy_from_user(k, (void *)buf, len) < 0) {
    kfree(k);
    return -EFAULT;
  }

  if (socket_type(s) == SOCK_STREAM) {
    if (addr) {
      kfree(k);
      return -EISCONN;
    }
    int rc = socket_send(s, k, len);
    kfree(k);
    return rc < 0 ? rc : (int64_t)rc;
  }

  uint32_t dip = 0;
  uint16_t dport = 0;
  if (addr) {
    int rc = copy_sockaddr_in_from_user(addr, addrlen, &dip, &dport);
    if (rc != 0) {
      kfree(k);
      return rc;
    }
  } else {
    dip = socket_remote_ip(s);
    dport = socket_remote_port(s);
  }

  int rc = socket_sendto(s, k, len, dip, dport);
  kfree(k);
  return rc < 0 ? rc : (int64_t)len;
}

static int64_t k_recvfrom(uint64_t fd, uint64_t buf, uint64_t len,
                          uint64_t flags, uint64_t addr) {
  registers_t *regs = syscall_current_regs();
  uint64_t addrlen_ptr = regs ? regs->r9 : 0;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_recvfrom(proc, (int)fd, buf, len, flags, addr, addrlen_ptr);
  if (nl_fd_is_socket(proc, (int)fd))
    return nl_sys_recvfrom(proc, (int)fd, buf, len, flags);
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;
  if (!access_ok((void *)buf, (size_t)len))
    return -EFAULT;

  // [FIX-PERF] Buffer en pila para reads pequeños (<= 512 B), kmalloc
  // para el resto. Antes era una pila fija de 4 KB que rompía
  // -Wframe-larger-than y no aportaba nada en reads grandes de TLS.
  uint8_t stack_buf[512];
  void *k = (len <= sizeof(stack_buf)) ? (void *)stack_buf : kmalloc(len);
  if (!k)
    return -ENOMEM;

  uint32_t sip = 0;
  uint16_t sp = 0;
  int wb = 0;
  int n = socket_recvfrom_flags(s, k, len, flags, &sip, &sp, &wb);
  if (n < 0) {
    if (k != stack_buf)
      kfree(k);
    return (wb && socket_is_nonblock(s)) ? -EAGAIN : n;
  }

  if (copy_to_user((void *)buf, k, n) < 0) {
    if (k != stack_buf)
      kfree(k);
    return -EFAULT;
  }
  if (k != stack_buf)
    kfree(k);

  if (addr) {
    struct k_sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(sp);
    sa.sin_addr = htonl(sip);
    if (access_ok((void *)addr, sizeof(sa)))
      (void)copy_to_user((void *)addr, &sa, sizeof(sa));
  }
  if (addrlen_ptr) {
    uint32_t alen = sizeof(struct k_sockaddr_in);
    if (access_ok((void *)addrlen_ptr, sizeof(alen)))
      (void)copy_to_user((void *)addrlen_ptr, &alen, sizeof(alen));
  }
  return n;
}

// struct timeval de Linux x86_64 = 16 bytes.
struct k_timeval_sopt {
  int64_t tv_sec;
  int64_t tv_usec;
};

// SO_RCVTIMEO = 20, SO_SNDTIMEO = 21, SOL_SOCKET = 1.
#define SOL_SOCKET_ 1
#define SO_RCVTIMEO_ 20
#define SO_SNDTIMEO_ 21

static int64_t k_setsockopt(uint64_t fd, uint64_t level, uint64_t optname,
                            uint64_t optval, uint64_t optlen) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_setsockopt(proc, (int)fd, level, optname, optval, optlen);
  if (nl_fd_is_socket(proc, (int)fd))
    return nl_sys_setsockopt(proc, (int)fd, level, optname, optval, optlen);
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;

  if (level == SOL_SOCKET_ &&
      (optname == SO_RCVTIMEO_ || optname == SO_SNDTIMEO_)) {
    if (!optval || optlen < sizeof(struct k_timeval_sopt))
      return -EINVAL;
    struct k_timeval_sopt tv;
    if (copy_from_user(&tv, (void *)optval, sizeof(tv)) < 0)
      return -EFAULT;
    if (tv.tv_sec < 0 || tv.tv_usec < 0)
      return -EINVAL;
    uint64_t ms =
        (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)tv.tv_usec / 1000ULL;
    if (optname == SO_RCVTIMEO_)
      socket_set_rcvtimeo(s, ms);
    // SO_SNDTIMEO: no aplica a UDP síncrono. Ignorar.
    return 0;
  }

  // Otras opciones: aceptar como no-op (SO_REUSEADDR, SO_BROADCAST, ...).
  return 0;
}

// Opciones de socket que iputils/dig/coreutils consultan. Devolvemos
// valores "razonables" aunque no las implementemos, para que el caller
// no se queje. Números de Linux:
//   SOL_SOCKET=1: SO_REUSEADDR=2, SO_TYPE=3, SO_ERROR=4,
//                 SO_SNDBUF=7, SO_RCVBUF=8
//   IPPROTO_IP=0: IP_TTL=2
#define SOL_SOCKET_ 1
#define SO_REUSEADDR_ 2
#define SO_TYPE_ 3
#define SO_ERROR_ 4
#define SO_SNDBUF_ 7
#define SO_RCVBUF_ 8
#define IPPROTO_IP_ 0
#define IP_TTL_ 2

static int64_t k_getsockopt(uint64_t fd, uint64_t level, uint64_t optname,
                            uint64_t optval, uint64_t optlen) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_getsockopt(proc, (int)fd, level, optname, optval, optlen);
  if (nl_fd_is_socket(proc, (int)fd))
    return nl_sys_getsockopt(proc, (int)fd, level, optname, optval, optlen);
  if (!inet_socket_from_fd(proc, (int)fd))
    return -ENOTSOCK;
  if (!optval || !optlen)
    return -EFAULT;

  uint32_t val = 0;
  if (level == SOL_SOCKET_) {
    switch (optname) {
    case SO_TYPE_:
      val = (uint32_t)socket_type(inet_socket_from_fd(proc, (int)fd));
      break;
    case SO_ERROR_:
      val = (uint32_t)socket_take_error(inet_socket_from_fd(proc, (int)fd));
      break;
    case SO_SNDBUF_:
    case SO_RCVBUF_:
      val = 212992;
      break; // default Linux
    case SO_REUSEADDR_:
      val = 1;
      break;
    default:
      val = 0;
      break;
    }
  } else if (level == IPPROTO_IP_ && optname == IP_TTL_) {
    val = 64;
  }

  if (access_ok((void *)optval, 4)) {
    if (copy_to_user((void *)optval, &val, 4) < 0)
      return -EFAULT;
  }
  if (access_ok((void *)optlen, 4)) {
    uint32_t l = 4;
    if (copy_to_user((void *)optlen, &l, 4) < 0)
      return -EFAULT;
  }
  return 0;
}

static int64_t k_getsockname(uint64_t fd, uint64_t addr, uint64_t addrlen_ptr,
                             uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_getsockname(proc, (int)fd, addr, addrlen_ptr, false);
  if (nl_fd_is_socket(proc, (int)fd))
    return nl_sys_getsockname(proc, (int)fd, addr, addrlen_ptr);
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;
  if (!addr)
    return -EFAULT;
  struct k_sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(socket_local_port(s));
  sa.sin_addr = htonl(socket_local_ip(s));
  if (!access_ok((void *)addr, sizeof(sa)))
    return -EFAULT;
  if (copy_to_user((void *)addr, &sa, sizeof(sa)) < 0)
    return -EFAULT;
  if (addrlen_ptr && access_ok((void *)addrlen_ptr, 4)) {
    uint32_t l = sizeof(sa);
    (void)copy_to_user((void *)addrlen_ptr, &l, 4);
  }
  return 0;
}

static int64_t k_getpeername(uint64_t fd, uint64_t addr, uint64_t addrlen_ptr,
                             uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_getsockname(proc, (int)fd, addr, addrlen_ptr, true);
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;
  if (!socket_is_connected(s))
    return -ENOTCONN;
  if (!addr)
    return -EFAULT;
  struct k_sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(socket_remote_port(s));
  sa.sin_addr = htonl(socket_remote_ip(s));
  if (!access_ok((void *)addr, sizeof(sa)))
    return -EFAULT;
  if (copy_to_user((void *)addr, &sa, sizeof(sa)) < 0)
    return -EFAULT;
  if (addrlen_ptr && access_ok((void *)addrlen_ptr, 4)) {
    uint32_t l = sizeof(sa);
    (void)copy_to_user((void *)addrlen_ptr, &l, 4);
  }
  return 0;
}

static int64_t k_listen(uint64_t fd, uint64_t backlog, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_listen(proc, (int)fd, (int)backlog);
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;
  return socket_listen(s, (int)backlog);
}

static int64_t do_accept(process_t *proc, int fd, uint64_t addr,
                         uint64_t addrlen_ptr) {
  if (unix_fd_is_socket(proc, fd))
    return unix_sys_accept(proc, fd, addr, addrlen_ptr, 0);
  socket_t *listener = inet_socket_from_fd(proc, fd);
  if (!listener)
    return -ENOTSOCK;

  // accept: sin O_NONBLOCK espera a que llegue una conexion (antes volvia
  // con EAGAIN en el acto y un servidor bloqueante fallaba al arrancar).
  int nonblock = proc->fds[fd] && (proc->fds[fd]->flags & LINUX_O_NONBLOCK);
  socket_t *child = socket_accept(listener, 0);
  while (!child) {
    if (nonblock)
      return -EAGAIN;
    child = socket_accept(listener, 5000);
    // Solo para saber si una senal corta la espera.
    if (!child && sleep_ms_interruptible(1) < 0)
      return -EINTR;
  }

  int64_t newfd = inet_socket_wrap(proc, child);
  if (newfd < 0)
    return newfd; // ya ha soltado `child`

  if (addr) {
    struct k_sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(socket_remote_port(child));
    sa.sin_addr = htonl(socket_remote_ip(child));
    if (access_ok((void *)addr, sizeof(sa)))
      (void)copy_to_user((void *)addr, &sa, sizeof(sa));
  }
  if (addrlen_ptr && access_ok((void *)addrlen_ptr, 4)) {
    uint32_t l = sizeof(struct k_sockaddr_in);
    (void)copy_to_user((void *)addrlen_ptr, &l, 4);
  }
  return newfd;
}

static int64_t k_accept(uint64_t fd, uint64_t addr, uint64_t addrlen,
                        uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  return do_accept(proc, (int)fd, addr, addrlen);
}

static int64_t k_accept4(uint64_t fd, uint64_t addr, uint64_t addrlen,
                         uint64_t flags, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_accept(proc, (int)fd, addr, addrlen, flags);
  int64_t r = do_accept(proc, (int)fd, addr, addrlen);
  if (r < 0)
    return r;
  if (flags & 0x80000ULL) // SOCK_CLOEXEC
    fd_cloexec_set(proc, (int)r);
  if (flags & LINUX_O_NONBLOCK) { // SOCK_NONBLOCK
    socket_t *ns = inet_socket_from_fd(proc, (int)r);
    if (ns) {
      socket_set_nonblock(ns, 1);
      proc->fds[r]->flags |= LINUX_O_NONBLOCK;
    }
  }
  return r;
}

static int64_t k_sendmsg(uint64_t fd, uint64_t msg_uptr, uint64_t flags,
                         uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_sendmsg(proc, (int)fd, msg_uptr, flags);
  if (nl_fd_is_socket(proc, (int)fd))
    return nl_sys_sendmsg(proc, (int)fd, msg_uptr, flags);
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;
  if (!msg_uptr || !access_ok((void *)msg_uptr, sizeof(struct k_msghdr)))
    return -EFAULT;

  struct k_msghdr mh;
  if (copy_from_user(&mh, (void *)msg_uptr, sizeof(mh)) < 0)
    return -EFAULT;

  uint64_t iovcnt = mh.msg_iovlen;
  if (iovcnt == 0)
    return 0;
  if (iovcnt > 1024)
    return -EMSGSIZE;

  // Calcular total y copiar a un buffer del kernel.
  struct k_iovec iovs[16];
  size_t total = 0;
  for (uint64_t done = 0; done < iovcnt;) {
    uint64_t batch = iovcnt - done;
    if (batch > 16)
      batch = 16;
    if (copy_from_user(iovs,
                       (void *)(mh.msg_iov + done * sizeof(struct k_iovec)),
                       batch * sizeof(struct k_iovec)) < 0)
      return -EFAULT;
    for (uint64_t i = 0; i < batch; i++) {
      if (iovs[i].iov_len > MSG_BUFFER_MAX - total)
        return -EMSGSIZE;
      total += iovs[i].iov_len;
    }
    done += batch;
  }
  if (total == 0)
    return 0;

  void *kbuf = kmalloc(total);
  if (!kbuf)
    return -ENOMEM;

  size_t off = 0;
  for (uint64_t done = 0; done < iovcnt;) {
    uint64_t batch = iovcnt - done;
    if (batch > 16)
      batch = 16;
    if (copy_from_user(iovs,
                       (void *)(mh.msg_iov + done * sizeof(struct k_iovec)),
                       batch * sizeof(struct k_iovec)) < 0) {
      kfree(kbuf);
      return -EFAULT;
    }
    for (uint64_t i = 0; i < batch; i++) {
      if (iovs[i].iov_len == 0)
        continue;
      if (!access_ok((void *)iovs[i].iov_base, iovs[i].iov_len)) {
        kfree(kbuf);
        return -EFAULT;
      }
      if (copy_from_user((char *)kbuf + off, (void *)iovs[i].iov_base,
                         iovs[i].iov_len) < 0) {
        kfree(kbuf);
        return -EFAULT;
      }
      off += iovs[i].iov_len;
    }
    done += batch;
  }

  if (socket_type(s) == SOCK_STREAM) {
    if (mh.msg_name) {
      kfree(kbuf);
      return -EISCONN;
    }
    int rc = socket_send(s, kbuf, total);
    kfree(kbuf);
    return rc < 0 ? rc : (int64_t)rc;
  }

  uint32_t dip = 0;
  uint16_t dport = 0;
  if (mh.msg_name) {
    int rc =
        copy_sockaddr_in_from_user(mh.msg_name, mh.msg_namelen, &dip, &dport);
    if (rc != 0) {
      kfree(kbuf);
      return rc;
    }
  } else {
    dip = socket_remote_ip(s);
    dport = socket_remote_port(s);
  }

  int rc = socket_sendto(s, kbuf, total, dip, dport);
  kfree(kbuf);
  return rc < 0 ? rc : (int64_t)total;
}

static int64_t k_recvmsg(uint64_t fd, uint64_t msg_uptr, uint64_t flags,
                         uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (unix_fd_is_socket(proc, (int)fd))
    return unix_sys_recvmsg(proc, (int)fd, msg_uptr, flags);
  if (nl_fd_is_socket(proc, (int)fd))
    return nl_sys_recvmsg(proc, (int)fd, msg_uptr, flags);
  socket_t *s = inet_socket_from_fd(proc, (int)fd);
  if (!s)
    return -ENOTSOCK;
  if (!msg_uptr || !access_ok((void *)msg_uptr, sizeof(struct k_msghdr)))
    return -EFAULT;

  struct k_msghdr mh;
  if (copy_from_user(&mh, (void *)msg_uptr, sizeof(mh)) < 0)
    return -EFAULT;

  // [FIX] Calcular primero cuánto necesitamos realmente. Antes era
  // kmalloc(65536) en cada llamada, lo cual fragmenta el heap y añade
  // latencia en handshakes TLS (decenas de recvmsg seguidos).
  size_t want = 0;
  struct k_iovec iovs[16];
  uint64_t iovcnt = mh.msg_iovlen;
  for (uint64_t done = 0; done < iovcnt;) {
    uint64_t batch = iovcnt - done;
    if (batch > 16)
      batch = 16;
    if (copy_from_user(iovs,
                       (void *)(mh.msg_iov + done * sizeof(struct k_iovec)),
                       batch * sizeof(struct k_iovec)) < 0)
      return -EFAULT;
    for (uint64_t i = 0; i < batch; i++) {
      if (iovs[i].iov_len > MSG_BUFFER_MAX - want)
        return -EMSGSIZE;
      want += iovs[i].iov_len;
    }
    done += batch;
  }
  if (want == 0)
    want = 1;
  if (want > MSG_BUFFER_MAX)
    want = MSG_BUFFER_MAX;

  void *kbuf = kmalloc(want);
  if (!kbuf)
    return -ENOMEM;

  uint32_t sip = 0;
  uint16_t sp = 0;
  int wb = 0;
  int n = socket_recvfrom_flags(s, kbuf, want, flags, &sip, &sp, &wb);
  if (n < 0) {
    kfree(kbuf);
    return (wb && socket_is_nonblock(s)) ? -EAGAIN : n;
  }

  size_t left = (size_t)n;
  size_t off = 0;
  for (uint64_t done = 0; done < iovcnt && left > 0;) {
    uint64_t batch = iovcnt - done;
    if (batch > 16)
      batch = 16;
    if (copy_from_user(iovs,
                       (void *)(mh.msg_iov + done * sizeof(struct k_iovec)),
                       batch * sizeof(struct k_iovec)) < 0) {
      kfree(kbuf);
      return -EFAULT;
    }
    for (uint64_t i = 0; i < batch && left > 0; i++) {
      size_t to_copy = iovs[i].iov_len;
      if (to_copy > left)
        to_copy = left;
      if (to_copy == 0)
        continue;
      if (!access_ok((void *)iovs[i].iov_base, to_copy)) {
        kfree(kbuf);
        return -EFAULT;
      }
      if (copy_to_user((void *)iovs[i].iov_base, (char *)kbuf + off, to_copy) <
          0) {
        kfree(kbuf);
        return -EFAULT;
      }
      off += to_copy;
      left -= to_copy;
    }
    done += batch;
  }
  kfree(kbuf);

  int wrote_cmsg = 0;
  if (mh.msg_control && mh.msg_controllen >= 24) {
    uint8_t cmsg[24];
    memset(cmsg, 0, sizeof(cmsg));
    *(uint64_t *)(cmsg + 0) = 20;
    *(int32_t *)(cmsg + 8) = 0;
    *(int32_t *)(cmsg + 12) = 2;
    int32_t ttl = (int32_t)socket_get_last_ttl(s);
    *(int32_t *)(cmsg + 16) = ttl;
    if (access_ok((void *)mh.msg_control, 24)) {
      if (copy_to_user((void *)mh.msg_control, cmsg, 24) == 0)
        wrote_cmsg = 1;
    }
  }

  struct k_msghdr out = mh;
  if (mh.msg_name) {
    struct k_sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(sp);
    sa.sin_addr = htonl(sip);
    if (access_ok((void *)mh.msg_name, sizeof(sa)))
      (void)copy_to_user((void *)mh.msg_name, &sa, sizeof(sa));
    out.msg_namelen = sizeof(sa);
  }
  out.msg_controllen = wrote_cmsg ? 24 : 0;
  out.msg_flags = 0;
  (void)copy_to_user((void *)msg_uptr, &out, sizeof(out));

  return n;
}

// struct mmsghdr de Linux x86_64: msghdr (56 B) + msg_len (4 B) + padding.
struct k_mmsghdr {
  struct k_msghdr msg_hdr; // 56 B
  uint32_t msg_len;        // escrito por el kernel
  uint32_t _pad;
};
_Static_assert(sizeof(struct k_mmsghdr) == 64, "mmsghdr x86_64");

// sendmmsg(fd, msgvec, vlen, flags): envía vlen mensajes de golpe.
// Para DNS basta con iterar k_sendmsg; el coste del loop es despreciable
// comparado con la latencia de red.
static int64_t k_sendmmsg(uint64_t fd, uint64_t msgvec, uint64_t vlen,
                          uint64_t flags, uint64_t a5) {
  (void)a5;
  if (vlen == 0)
    return 0;
  if (vlen > 1024)
    return -EINVAL;
  if (!access_ok((void *)msgvec, vlen * sizeof(struct k_mmsghdr)))
    return -EFAULT;

  uint64_t sent = 0;
  for (uint64_t i = 0; i < vlen; i++) {
    uint64_t addr = msgvec + i * sizeof(struct k_mmsghdr);

    // k_sendmsg lee el msghdr directamente del user pointer (que es
    // el inicio del mmsghdr), así que podemos pasar addr tal cual.
    int64_t r = k_sendmsg(fd, addr, flags, 0, 0);
    if (r < 0) {
      if (sent > 0)
        return (int64_t)sent;
      return r;
    }
    // Escribir solo el campo msg_len al userland.
    uint32_t mlen = (uint32_t)r;
    uint64_t off = addr + offsetof(struct k_mmsghdr, msg_len);
    if (copy_to_user((void *)off, &mlen, sizeof(mlen)) < 0)
      return sent > 0 ? (int64_t)sent : -EFAULT;
    sent++;
  }
  return (int64_t)sent;
}

// recvmmsg(fd, msgvec, vlen, flags, timeout): recibe hasta vlen mensajes.
// El timeout_ptr lo ignoramos: para DNS con vlen=1 el bloqueo normal
// del recvmsg ya cubre el caso real.
static int64_t k_recvmmsg(uint64_t fd, uint64_t msgvec, uint64_t vlen,
                          uint64_t flags, uint64_t timeout_ptr) {
  (void)timeout_ptr;
  if (vlen == 0)
    return 0;
  if (vlen > 1024)
    return -EINVAL;
  if (!access_ok((void *)msgvec, vlen * sizeof(struct k_mmsghdr)))
    return -EFAULT;

  uint64_t got = 0;
  for (uint64_t i = 0; i < vlen; i++) {
    uint64_t addr = msgvec + i * sizeof(struct k_mmsghdr);

    int64_t r = k_recvmsg(fd, addr, flags, 0, 0);
    if (r < 0) {
      // EAGAIN tras haber recibido algo → devolvemos lo que llevamos.
      if (got > 0)
        return (int64_t)got;
      return r;
    }
    uint32_t mlen = (uint32_t)r;
    uint64_t off = addr + offsetof(struct k_mmsghdr, msg_len);
    if (copy_to_user((void *)off, &mlen, sizeof(mlen)) < 0)
      return got > 0 ? (int64_t)got : -EFAULT;
    got++;
    // Con sockets bloqueantes, si el primero devuelve 0 bytes no
    // seguimos: evita colgar en el siguiente si el peer cerró.
    if (r == 0)
      break;
  }
  return (int64_t)got;
}

// rmdir(path): unlinkat(AT_FDCWD, path, AT_REMOVEDIR).
// Trivial, ya tienes k_unlinkat.
static int64_t k_rmdir(uint64_t path, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return k_unlinkat((uint64_t)AT_FDCWD, path, AT_REMOVEDIR, 0, 0);
}

static int64_t k_shutdown(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (proc && unix_fd_is_socket(proc, (int)a1))
    return unix_sys_shutdown(proc, (int)a1, (int)a2);
  return -EOPNOTSUPP;
}
static int64_t k_socketpair(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                            uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (a1 != AF_UNIX_FAMILY)
    return -EAFNOSUPPORT;
  return unix_sys_socketpair(proc, a2, a3, a4);
}

// capget (125). iputils lo llama al arrancar. Devolvemos 0 con todo
// a cero: el proceso no tiene capabilities efectivas. Eso basta para
// que ping no aborte con "Function not implemented".
struct k_cap_hdr {
  uint32_t version;
  int32_t pid;
};
struct k_cap_data {
  uint32_t effective, permitted, inheritable; // 12 bytes, como Linux
};
#define _LINUX_CAPABILITY_VERSION_3 0x20080522u
static void cap_split(uint64_t v, uint32_t out[2]) {
  out[0] = (uint32_t)v;
  out[1] = (uint32_t)(v >> 32);
}
static int64_t k_capget(uint64_t hdr, uint64_t data, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!hdr)
    return -EFAULT;
  if (!access_ok((void *)hdr, sizeof(struct k_cap_hdr)))
    return -EFAULT;
  struct k_cap_hdr h;
  if (copy_from_user(&h, (void *)hdr, sizeof(h)) < 0)
    return -EFAULT;
  if (h.version != _LINUX_CAPABILITY_VERSION_3) {
    h.version = _LINUX_CAPABILITY_VERSION_3;
    if (copy_to_user((void *)hdr, &h, sizeof(h)) < 0)
      return -EFAULT;
    return -EINVAL;
  }
  process_t *self = process_current();
  process_t *t = self;
  if (h.pid < 0)
    return -EINVAL;
  if (h.pid != 0 && self && (uint32_t)h.pid != process_user_pid(self, self))
    t = find_user_pid((uint32_t)h.pid);
  if (!t)
    return -ESRCH;
  if (data) {
    if (!access_ok((void *)data, 2 * sizeof(struct k_cap_data)))
      return -EFAULT;
    struct k_cap_data d[2];
    uint32_t e[2], p2[2], i2[2];
    cap_split(t->cap_eff, e);
    cap_split(t->cap_prm, p2);
    cap_split(t->cap_inh, i2);
    for (int k = 0; k < 2; k++) {
      d[k].effective = e[k];
      d[k].permitted = p2[k];
      d[k].inheritable = i2[k];
    }
    if (copy_to_user((void *)data, d, sizeof(d)) < 0)
      return -EFAULT;
  }
  return 0;
}

// capset: solo el propio proceso. Reglas de Linux: eff ⊆ prm, prm nuevo ⊆
// prm actual, inh nuevo ⊆ (inh | prm) salvo con CAP_SETPCAP y ⊆ bounding.
static int64_t k_capset(uint64_t hdr, uint64_t data, uint64_t a3, uint64_t a4,
                        uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!hdr)
    return -EFAULT;
  if (!access_ok((void *)hdr, sizeof(struct k_cap_hdr)))
    return -EFAULT;
  struct k_cap_hdr h;
  if (copy_from_user(&h, (void *)hdr, sizeof(h)) < 0)
    return -EFAULT;
  if (h.version != _LINUX_CAPABILITY_VERSION_3) {
    h.version = _LINUX_CAPABILITY_VERSION_3;
    (void)copy_to_user((void *)hdr, &h, sizeof(h));
    return -EINVAL;
  }
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if (h.pid != 0 && (uint32_t)h.pid != p->pid)
    return -EPERM;
  if (!data || !access_ok((void *)data, 2 * sizeof(struct k_cap_data)))
    return -EFAULT;
  struct k_cap_data d[2];
  if (copy_from_user(d, (void *)data, sizeof(d)) < 0)
    return -EFAULT;
  uint64_t ne = (uint64_t)d[0].effective | ((uint64_t)d[1].effective << 32);
  uint64_t np = (uint64_t)d[0].permitted | ((uint64_t)d[1].permitted << 32);
  uint64_t ni = (uint64_t)d[0].inheritable | ((uint64_t)d[1].inheritable << 32);
  ne &= CAP_FULL_MASK;
  np &= CAP_FULL_MASK;
  ni &= CAP_FULL_MASK;
  if (np & ~p->cap_prm)
    return -EPERM;
  if (ne & ~np)
    return -EPERM;
  if (!cap_raised(p, CAP_SETPCAP) && (ni & ~(p->cap_inh | p->cap_prm)))
    return -EPERM;
  if (ni & ~(p->cap_inh | p->cap_bnd))
    return -EPERM;
  p->cap_eff = ne;
  p->cap_prm = np;
  p->cap_inh = ni;
  p->cap_amb &= (np & ni);
  return 0;
}

// getitimer (36) / setitimer (38) / alarm (37) y timer_* (222-226): ptimer.c

static int64_t k_futex(uint64_t uaddr, uint64_t op, uint64_t val,
                       uint64_t timeout, uint64_t uaddr2) {
  registers_t *regs = syscall_current_regs();
  uint64_t val3 = regs ? regs->r9 : 0;
  return sys_futex(uaddr, op, val, timeout, uaddr2, val3);
}

static int64_t k_futex_waitv(uint64_t waiters, uint64_t nr, uint64_t flags,
                             uint64_t timeout, uint64_t clockid) {
  return sys_futex_waitv(waiters, nr, flags, timeout, clockid);
}

static int64_t k_sync(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                      uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  etc_persist_flush(); // [U2.3] passwd/group/shadow -> /data/etc
  // Vuelca todos los FS con caché propia (FAT32 difiere las escrituras; ext2
  // también lo hará). tarfs/procfs/sysfs/devfs/tmpfs no tienen ops->sync.
  vfs_sync_all();
  return 0;
}

// ---------- mount(2) / umount2(2) ----------
// Valores MS_* de Linux (coinciden con VFS_MS_* en los bits que usamos).
#define K_MS_REMOUNT 32
#define K_MS_BIND 4096
#define K_MS_KNOWN_FLAGS                                                       \
  (VFS_MS_RDONLY | VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC |              \
   VFS_MS_SYNCHRONOUS | VFS_MS_NOATIME | K_MS_REMOUNT | K_MS_BIND)

// mount(source, target, fstype, flags, data). Solo root.
// Tipos: vfat/msdos (FAT32), iso9660, tmpfs; MS_BIND; MS_REMOUNT (solo flags).
static int64_t k_mount(uint64_t src_ptr, uint64_t tgt_ptr, uint64_t type_ptr,
                       uint64_t mflags, uint64_t data_ptr) {
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!may_mount(proc))
    return -EPERM;
  // Cambios de propagacion (MS_PRIVATE/SLAVE/SHARED/UNBINDABLE): los montajes
  // no se propagan entre espacios, asi que no hay nada que hacer.
  if (!type_ptr && !(mflags & (K_MS_BIND | K_MS_REMOUNT)) &&
      (mflags & ((1UL << 17) | (1UL << 18) | (1UL << 19) | (1UL << 20))))
    return 0;
  long tmp_mode = -1;
  // data "cow": ext2 en lectura-escritura con las escrituras desviadas a RAM.
  int want_cow = 0;
  long own_uid = -1, own_gid = -1; // vfat: uid=N,gid=N (dueño de los ficheros)
  if (data_ptr) {
    char dat[64];
    long dn = strncpy_from_user(dat, (const char *)data_ptr, sizeof(dat));
    if (dn > 0 && (size_t)dn < sizeof(dat)) {
      want_cow = strcmp(dat, "cow") == 0;
      for (const char *md = dat; *md; md++)
        if (!strncmp(md, "mode=", 5) && (md == dat || md[-1] == ',')) {
          for (md += 5, tmp_mode = 0; *md >= '0' && *md <= '7'; md++)
            tmp_mode = tmp_mode * 8 + (*md - '0');
          break;
        }
      for (const char *q = dat; *q;) {
        long *dst = !strncmp(q, "uid=", 4) ? &own_uid : !strncmp(q, "gid=", 4) ? &own_gid : NULL;
        if (dst) {
          long v = 0;
          q += 4;
          while (*q >= '0' && *q <= '9')
            v = v * 10 + (*q++ - '0');
          *dst = v;
        }
        while (*q && *q != ',')
          q++;
        if (*q == ',')
          q++;
      }
    }
  }

  char target[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)tgt_ptr, target, sizeof(target));
  if (rc != 0)
    return rc;

  unsigned long fl = (unsigned long)mflags & K_MS_KNOWN_FLAGS;

  if (fl & K_MS_REMOUNT) {
    if (!vfs_get_mount_ops(target))
      return -EINVAL;
    unsigned long nf = fl & ~(unsigned long)(K_MS_REMOUNT | K_MS_BIND);
    {
      uint32_t locked = 0;
      vfs_mount_info(target, &locked, NULL, NULL);
      if (proc->userns)
        nf |= locked;
    }
    // Un remount de un bind (o en un espacio privado) solo cambia las banderas.
    if ((fl & K_MS_BIND) || proc->mntns)
      return vfs_set_mount_flags(target, nf);
    {
      struct vfs_fs_ops *ro_ops = vfs_get_mount_ops(target);
      if (ro_ops && ro_ops->name && strcmp(ro_ops->name, "ext2") == 0) {
        int erc = ext2_remount(vfs_get_mount_priv(target), !(nf & VFS_MS_RDONLY));
        if (erc != 0)
          return erc;
      }
    }
    if (nf & VFS_MS_RDONLY) { // rw -> ro: volcar antes de cerrar la puerta
      struct vfs_fs_ops *o = vfs_get_mount_ops(target);
      void *pv = vfs_get_mount_priv(target);
      if (o && o->sync && pv)
        o->sync(pv);
    }
    return vfs_set_mount_flags(target, nf);
  }

  char src[VFS_PATH_MAX];
  src[0] = '\0';
  if (src_ptr) {
    long n = strncpy_from_user(src, (const char *)src_ptr, sizeof(src));
    if (n < 0)
      return -EFAULT;
    if ((size_t)n >= sizeof(src))
      return -ENAMETOOLONG;
  }

  if (fl & K_MS_BIND) {
    char sp[VFS_PATH_MAX];
    rc = resolve_user_path(proc, (const char *)src_ptr, sp, sizeof(sp));
    if (rc != 0)
      return rc;
    rc = vfs_mount_bind(target, sp);
    return rc;
  }

  char type[16];
  long tn = strncpy_from_user(type, (const char *)type_ptr, sizeof(type));
  if (tn < 0)
    return -EFAULT;
  if ((size_t)tn >= sizeof(type))
    return -ENODEV;

  // Debe existir el punto de montaje y ser un directorio.
  int lerr;
  vfs_node_t *mp = vfs_lookup_err(target, 0, &lerr);
  if (!mp)
    return lerr;
  int is_dir = (mp->flags & VFS_DIRECTORY) != 0;
  vfs_node_free(mp);
  if (!is_dir)
    return -ENOTDIR;

  unsigned long keep = fl & ~(unsigned long)(K_MS_REMOUNT | K_MS_BIND);

  // Sistemas de ficheros del sistema: la misma vista que el resto.
  const char *from = NULL, *sub = "";
  if (strcmp(type, "proc") == 0)
    from = "/proc";
  else if (strcmp(type, "sysfs") == 0)
    from = "/sys";
  else if (strcmp(type, "devtmpfs") == 0)
    from = "/dev";
  else if (strcmp(type, "devpts") == 0)
    from = "/dev", sub = "/pts";
  if (from) {
    rc = vfs_mount_system(target, from, sub);
    if (rc == 0)
      vfs_set_mount_flags(target, keep);
    return rc;
  }

  // "fuse" o "fuse.<subtipo>" (fusermount3, libfuse).
  if (strcmp(type, "fuse") == 0 || strncmp(type, "fuse.", 5) == 0) {
    char opts[256] = "";
    if (data_ptr &&
        strncpy_from_user(opts, (const char *)data_ptr, sizeof(opts) - 1) < 0)
      return -EFAULT;
    long fd = -1;
    for (const char *q = opts; *q; q++)
      if ((q == opts || q[-1] == ',') && !strncmp(q, "fd=", 3)) {
        for (q += 3, fd = 0; *q >= '0' && *q <= '9' && fd < MAX_PROCESS_FDS; q++)
          fd = fd * 10 + (*q - '0');
        break;
      }
    if (fd < 0 || fd >= MAX_PROCESS_FDS || !proc->fds[fd])
      return -EINVAL;
    void *priv;
    char source[64] = "";
    if (src_ptr &&
        strncpy_from_user(source, (const char *)src_ptr, sizeof(source) - 1) < 0)
      return -EFAULT;
    rc = fuse_new(proc->fds[fd]->node, type, source, opts, &priv);
    if (rc != 0)
      return rc;
    rc = vfs_mount(target, fuse_get_vfs_ops(), priv);
    if (rc != 0) {
      fuse_discard(priv);
      return rc;
    }
    vfs_set_mount_private(target);
    vfs_set_mount_flags(target, keep);
    return 0;
  }

  if (strcmp(type, "tmpfs") == 0 || strcmp(type, "mqueue") == 0) {
    // Como Linux: media RAM salvo size=N[kmg%]. Las paginas se piden al usar.
    uint64_t ram = pmm_total_usable_pages() * 4096ULL, size = ram / 2;
    if (data_ptr) {
      char dat[128] = "";
      if (strncpy_from_user(dat, (const char *)data_ptr, sizeof(dat) - 1) < 0)
        return -EFAULT;
      for (const char *q = dat; *q; q++)
        if (!strncmp(q, "size=", 5) && (q == dat || q[-1] == ',')) {
          uint64_t v = 0;
          for (q += 5; *q >= '0' && *q <= '9' && v < (1ULL << 40); q++)
            v = v * 10 + (uint64_t)(*q - '0');
          if (*q == 'k' || *q == 'K')
            v <<= 10;
          else if (*q == 'm' || *q == 'M')
            v <<= 20;
          else if (*q == 'g' || *q == 'G')
            v <<= 30;
          else if (*q == '%')
            v = ram / 100 * (v > 100 ? 100 : v);
          if (v)
            size = v;
          break;
        }
    }
    void *priv = tmpfs_new((size_t)size);
    if (!priv)
      return -ENOMEM;
    if (tmp_mode >= 0)
      tmpfs_set_root_mode(priv, (uint32_t)tmp_mode);
    if (proc->mntns) // como Linux: la raiz es de quien lo monta
      tmpfs_set_root_owner(priv, proc->fsuid, proc->fsgid);
    rc = vfs_mount(target, tmpfs_get_vfs_ops(), priv);
    if (rc == 0)
      vfs_set_mount_flags(target, keep);
    else
      tmpfs_destroy(priv);
    return rc;
  }

  int is_vfat = strcmp(type, "vfat") == 0 || strcmp(type, "msdos") == 0;
  int is_iso = strcmp(type, "iso9660") == 0;
  // ext3/ext4 se aceptan como nombre: el driver rechaza lo que no soporta.
  int is_ext2 = strcmp(type, "ext2") == 0 || strcmp(type, "ext3") == 0 ||
                strcmp(type, "ext4") == 0;
  if (!is_vfat && !is_iso && !is_ext2)
    return -ENODEV;
  if (proc->userns)
    return -EPERM; // un userns no monta dispositivos

  // "/dev/sda1" -> "sda1"
  const char *bn = src;
  for (const char *c = src; *c; c++)
    if (*c == '/')
      bn = c + 1;
  if (!*bn)
    return -EINVAL;

  char cowname[16];
  if (want_cow && is_ext2 && !(keep & VFS_MS_RDONLY)) {
    block_device_t *sb = blk_lookup(bn);
    block_device_t *cb = sb ? blkcow_create(sb) : NULL;
    if (!cb)
      return -ENOMEM;
    strncpy(cowname, cb->name, sizeof(cowname) - 1);
    cowname[sizeof(cowname) - 1] = '\0';
    bn = cowname;
  }
  rc = is_vfat  ? fat32_mount_bdev(bn, target)
       : is_ext2 ? ext2_mount_bdev_rw(bn, target, !(keep & VFS_MS_RDONLY))
                 : iso9660_mount_bdev(bn, target);
  if (rc == 0) {
    if (is_iso)
      keep |= VFS_MS_RDONLY;
    vfs_set_mount_flags(target, keep);
    if (is_vfat && (own_uid >= 0 || own_gid >= 0))
      fat32_set_owner(target, (uint32_t)(own_uid < 0 ? 0 : own_uid),
                      (uint32_t)(own_gid < 0 ? 0 : own_gid));
  }
  return rc;
}

#define K_MNT_FORCE 1
#define K_MNT_DETACH 2
static int64_t k_umount2(uint64_t path_ptr, uint64_t uflags, uint64_t a3,
                         uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!may_mount(proc))
    return -EPERM;
  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path_ptr, path, sizeof(path));
  if (rc != 0)
    return rc;
  if (proc->mntns) {
    if (uflags & K_MNT_DETACH) {
      // La raiz descartada en pivot_root(".", ".") ya no esta.
      if (path[0] == '/' && !path[1])
        return 0;
      return vfs_umount_detach(path);
    }
    int inherited = 0;
    if (proc->userns && vfs_mount_info(path, NULL, &inherited, NULL) == 0 && inherited)
      return -EINVAL;
  }
  return vfs_umount_fs(path);
}

#define LINUX_REBOOT_MAGIC1 0xfee1dead
#define LINUX_REBOOT_MAGIC2 672274793
#define LINUX_REBOOT_CMD_RESTART 0x01234567
#define LINUX_REBOOT_CMD_HALT 0xcdef0123
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321fedc
#define LINUX_REBOOT_CMD_RESTART2 0xa1b2c3d4
#define LINUX_REBOOT_CMD_CAD_ON 0x89abcdef
#define LINUX_REBOOT_CMD_CAD_OFF 0x00000000

static int64_t k_reboot(uint64_t m1, uint64_t m2, uint64_t cmd, uint64_t arg,
                        uint64_t a5) {
  (void)arg;
  (void)a5;
  if (m1 != LINUX_REBOOT_MAGIC1 ||
      (m2 != LINUX_REBOOT_MAGIC2 && m2 != 85072278 && m2 != 369367448 &&
       m2 != 537993216))
    return -EINVAL;
  process_t *proc = process_current();
  if (!proc || !cap_raised(proc, CAP_SYS_BOOT))
    return -EPERM;
  switch ((uint32_t)cmd) {
  case LINUX_REBOOT_CMD_RESTART:
  case LINUX_REBOOT_CMD_RESTART2:
    power_request(POWER_ACTION_RESTART, "reboot(2)");
  case LINUX_REBOOT_CMD_HALT:
    power_request(POWER_ACTION_HALT, "reboot(2)");
  case LINUX_REBOOT_CMD_POWER_OFF:
    power_request(POWER_ACTION_OFF, "reboot(2)");
  case LINUX_REBOOT_CMD_CAD_ON:
    power_cad_set(1); // Ctrl-Alt-Supr reinicia directamente
    return 0;
  case LINUX_REBOOT_CMD_CAD_OFF:
    power_cad_set(0); // Ctrl-Alt-Supr manda SIGINT a init
    return 0;
  default:
    return -EINVAL;
  }
}

static int64_t k_swapon(uint64_t path_uptr, uint64_t flags, uint64_t a3,
                        uint64_t a4, uint64_t a5) {
  (void)flags;
  (void)a3;
  (void)a4;
  (void)a5;
  if (!capable(CAP_SYS_ADMIN))
    return -EPERM;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path_uptr, path, sizeof(path));
  if (rc != 0)
    return rc;

  return swap_on(path);
}

static int64_t k_swapoff(uint64_t path_uptr, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path_uptr, path, sizeof(path));
  if (rc != 0)
    return rc;

  return swap_off(path);
}

// ---------- getcpu (309) ----------
static int64_t k_getcpu(uint64_t cpu_ptr, uint64_t node_ptr, uint64_t a3,
                        uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  int cpu = smp_processor_id();
  if (cpu_ptr && access_ok((void *)cpu_ptr, sizeof(uint32_t))) {
    if (copy_to_user((void *)cpu_ptr, &cpu, sizeof(uint32_t)) < 0)
      return -EFAULT;
  }
  if (node_ptr) {
    uint32_t node = 0;
    if (access_ok((void *)node_ptr, sizeof(uint32_t)))
      copy_to_user((void *)node_ptr, &node, sizeof(uint32_t));
  }
  return 0;
}

// ---------- membarrier (324) ----------
// Solo soportamos QUERY (0) y PRIVATE_EXPEDITED (1). El resto EINVAL.
static int64_t k_membarrier(uint64_t cmd, uint64_t flags, uint64_t a3,
                            uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (flags != 0)
    return -EINVAL;
  switch (cmd) {
  case 0:       // MEMBARRIER_CMD_QUERY
    return 0x1; // soportamos PRIVATE_EXPEDITED
  case 1:       // MEMBARRIER_CMD_PRIVATE_EXPEDITED
    __asm__ volatile("mfence" ::: "memory");
    return 0;
  default:
    return -EINVAL;
  }
}

// ---------- sched_getaffinity (204) / setaffinity (203) ----------
static int64_t k_sched_getaffinity(uint64_t pid, uint64_t cpusetsize,
                                   uint64_t mask_ptr, uint64_t a4,
                                   uint64_t a5) {
  (void)pid;
  (void)a4;
  (void)a5;
  if (cpusetsize < 8)
    return -EINVAL;
  if (!access_ok((void *)mask_ptr, 8))
    return -EFAULT;
  // Solo las CPUs en linea: las apps dimensionan sus pools de hilos con esto
  // (p. ej. foot crea un hilo de render por CPU).
  int ncpu = smp_online_cpus();
  if (ncpu < 1)
    ncpu = 1;
  if (ncpu > 64)
    ncpu = 64;
  uint64_t mask = (ncpu >= 64) ? ~0ULL : ((1ULL << ncpu) - 1);
  if (copy_to_user((void *)mask_ptr, &mask, 8) < 0)
    return -EFAULT;
  return 8;
}

static int64_t k_sched_setaffinity(uint64_t pid, uint64_t cpusetsize,
                                   uint64_t mask_ptr, uint64_t a4,
                                   uint64_t a5) {
  (void)pid;
  (void)cpusetsize;
  (void)mask_ptr;
  (void)a4;
  (void)a5;
  // No-op: aceptamos cualquier máscara. El scheduler ignora afinidad.
  return 0;
}

// ---------- sched_getparam (143) / getscheduler (145) ----------
struct k_sched_param {
  int32_t sched_priority;
};
static int64_t k_sched_getparam(uint64_t pid, uint64_t param_ptr, uint64_t a3,
                                uint64_t a4, uint64_t a5) {
  (void)pid;
  (void)a3;
  (void)a4;
  (void)a5;
  struct k_sched_param p = {0};
  if (!access_ok((void *)param_ptr, sizeof(p)))
    return -EFAULT;
  if (copy_to_user((void *)param_ptr, &p, sizeof(p)) < 0)
    return -EFAULT;
  return 0;
}
static int64_t k_sched_getscheduler(uint64_t pid, uint64_t a2, uint64_t a3,
                                    uint64_t a4, uint64_t a5) {
  (void)pid;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  return 0; // SCHED_OTHER
}

// ---------- getpriority (140) / setpriority (141) ----------
static int64_t k_getpriority(uint64_t which, uint64_t who, uint64_t a3,
                             uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *me = process_current();
  process_t *t = me;
  if (which == 0 && who && me && who != process_user_pid(me, me)) { // PRIO_PROCESS
    t = find_user_pid((uint32_t)who);
    if (!t)
      return -ESRCH;
  }
  // Se devuelve 20 - nice (nice 0 => 20, como Linux).
  return t ? 20 - (int64_t)t->nice_val : 20;
}
static int64_t k_setpriority(uint64_t which, uint64_t who, uint64_t prio,
                             uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *me = process_current();
  process_t *t = me;
  if (which == 0 && who && me && who != process_user_pid(me, me)) { // PRIO_PROCESS
    t = find_user_pid((uint32_t)who);
    if (!t)
      return -ESRCH;
  }
  int64_t n = (int64_t)prio;
  if (n < -20) n = -20;
  if (n > 19) n = 19;
  if (t) {
    // Como Linux: subir prioridad (bajar el nice) o tocar un proceso de otro
    // usuario exige CAP_SYS_NICE.
    if (me && ((n < t->nice_val) || (t != me && me->euid != t->uid && me->euid != t->euid)) &&
        !capable(CAP_SYS_NICE))
      return (n < t->nice_val) ? -EACCES : -EPERM;
    t->nice_val = (int8_t)n; // el planificador lo usa como quantum (sched_quantum)
  }
  return 0;
}

// ---------- clock_nanosleep (230) ----------
static int64_t k_clock_nanosleep(uint64_t clockid, uint64_t flags,
                                 uint64_t req_ptr, uint64_t rem_ptr,
                                 uint64_t a5) {
  (void)a5;
  // 0 REALTIME, 1 MONOTONIC, 7 BOOTTIME, 9 TAI(~realtime). Los relojes de CPU
  // de proceso/hilo no admiten clock_nanosleep (Linux: ENOTSUP).
  if (clockid == 2 || clockid == 3)
    return -95; // EOPNOTSUPP
  if (clockid != 0 && clockid != 1 && clockid != 7 && clockid != 11)
    return -EINVAL;
  if (flags & ~1ULL) // TIMER_ABSTIME=1
    return -EINVAL;
  if (!(flags & 1ULL))
    return k_nanosleep(req_ptr, rem_ptr, 0, 0, 0);

  // TIMER_ABSTIME: req es un instante absoluto del reloj; no se toca rem.
  uint64_t target;
  int64_t r = read_timespec(req_ptr, &target);
  if (r < 0)
    return r;
  if (clockid == 1 || clockid == 7)
    return target ? sleep_until_interruptible(target) : 0;
  // Reloj de pared: si alguien lo cambia mientras tanto, se vuelve a calcular
  // al despertar (y como mucho cada segundo).
  for (;;) {
    int64_t left = (int64_t)target - ktime_real_ns();
    if (left <= 0)
      return 0;
    uint64_t step = left > 1000000000LL ? 1000000000ULL : (uint64_t)left;
    if (sleep_until_interruptible(ktime_after(step)) < 0)
      return -EINTR;
  }
}

static int64_t k_fadvise64(uint64_t fd, uint64_t offset, uint64_t len,
                           uint64_t advice, uint64_t a5) {
  (void)fd;
  (void)offset;
  (void)len;
  (void)advice;
  (void)a5;
  return 0; // no-op: somos un FS en RAM
}

// ---------- xattr family ----------
// Linux's xattr API. Aurora no tiene xattrs en ningún FS. Devolvemos
// -EOPNOTSUPP (95) para que glibc/coreutils lo interpreten como
// "no soportado por el FS" y sigan sin quejarse. Si devolviéramos
// -ENOSYS, ls -l imprimiría "Function not implemented".
static int64_t k_xattr_notsup(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                              uint64_t e) {
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  (void)e;
  return -EOPNOTSUPP;
}

// ===========================================================================
//  AURORA-ONLY HANDLERS  (rango 0x1000+)
// ===========================================================================

static int64_t a_print(uint64_t arg1, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  char buffer[256];
  long n = strncpy_from_user(buffer, (const char *)arg1, sizeof(buffer));
  if (n < 0)
    return -EFAULT;
  serial_puts(buffer);
  return 0;
}

// [FASE 4.2] Introspección de capabilities .aur.
//   aur_info(pid, buf) → 0
//   pid=0 → el proceso actual. pid>0 → target (solo root).
//   `buf` recibe struct aur_info_user.
struct aur_info_user {
  uint32_t magic;              // "AURI"
  uint32_t pid;
  char     name[AUR_MAX_NAME];
  uint32_t caps;
  uint32_t ring_per_cpu;
  int32_t  devfd_count;
  int32_t  ipc_count;
  int32_t  bus_match_count;
};

static int64_t a_aur_info(uint64_t pid, uint64_t buf, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *self = process_current();
  if (!self)
    return -EFAULT;
  if (!buf)
    return -EINVAL;

  process_t *target = self;
  if (pid != 0 && (uint32_t)pid != process_user_pid(self, self)) {
    if (!cap_raised(self, CAP_SYS_PTRACE))
      return -EPERM;
    target = find_user_pid((uint32_t)pid);
    if (!target)
      return -ESRCH;
  }

  struct aur_info_user info;
  memset(&info, 0, sizeof(info));
  info.magic = 0x41555249u; // "AURI"
  info.pid = target->pid;
  size_t nlen = strlen(target->aur.name);
  if (nlen >= sizeof(info.name))
    nlen = sizeof(info.name) - 1;
  memcpy(info.name, target->aur.name, nlen);
  info.caps = target->aur.caps;
  info.ring_per_cpu = target->aur.ring_per_cpu;
  info.devfd_count = target->aur.devfd_count;
  info.ipc_count = target->aur.ipc_count;
  info.bus_match_count = target->aur.bus_match_count;

  if (!access_ok((void *)buf, sizeof(info)))
    return -EFAULT;
  if (copy_to_user((void *)buf, &info, sizeof(info)) < 0)
    return -EFAULT;
  return 0;
}

static int64_t a_get_task_id(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                             uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  task_t *cur = sched_current();
  return cur ? (int64_t)cur->id : -EFAULT;
}

static int64_t a_spawn(uint64_t path, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char p[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path, p, sizeof(p));
  if (rc == 0)
    rc = process_may_create_child(proc);
  if (rc != 0)
    return rc;
  process_t *child = process_spawn_child(proc, p);
  return child ? (int64_t)child->pid : -ENOENT;
}

static int64_t a_spawn_args(uint64_t path, uint64_t argv, uint64_t argc,
                            uint64_t envp_ptr, uint64_t a5) {
  (void)a5;
  process_t *proc = process_current();
  if (!proc || !path)
    return -EFAULT;

  char p[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path, p, sizeof(p));
  if (rc == 0)
    rc = process_may_create_child(proc);
  if (rc != 0)
    return rc;

  int ac = (int)argc;
  if (ac < 0 || ac > SPAWN_ARGS_MAX)
    return -EINVAL;

  enum {
    ARGV_BYTES = SPAWN_ARGS_MAX * SPAWN_ARG_STR_MAX,
    ENVP_BYTES = SPAWN_ENVP_MAX * SPAWN_ENV_STR_MAX
  };
  char *buf = (char *)kmalloc(ARGV_BYTES + ENVP_BYTES);
  if (!buf)
    return -ENOMEM;
  char *argv_storage = buf;
  char *env_storage = buf + ARGV_BYTES;

  const char *kargv[SPAWN_ARGS_MAX];
  if (ac > 0) {
    if (!argv) {
      kfree(buf);
      return -EINVAL;
    }
    if (!access_ok((void *)argv, (size_t)ac * sizeof(uint64_t))) {
      kfree(buf);
      return -EFAULT;
    }
    uint64_t uargv[SPAWN_ARGS_MAX];
    if (copy_from_user(uargv, (void *)argv, (size_t)ac * sizeof(uint64_t)) <
        0) {
      kfree(buf);
      return -EFAULT;
    }
    for (int i = 0; i < ac; i++) {
      if (!uargv[i]) {
        kfree(buf);
        return -EINVAL;
      }
      long m = strncpy_from_user(&argv_storage[i * SPAWN_ARG_STR_MAX],
                                 (const char *)uargv[i], SPAWN_ARG_STR_MAX);
      if (m < 0) {
        kfree(buf);
        return -EFAULT;
      }
      kargv[i] = &argv_storage[i * SPAWN_ARG_STR_MAX];
    }
  }

  const char *kenvp[SPAWN_ENVP_MAX];
  int envc = 0;
  if (envp_ptr) {
    for (int i = 0; i < SPAWN_ENVP_MAX; i++) {
      uint64_t uptr;
      if (get_user_u64(&uptr, (const uint64_t *)(envp_ptr + (uint64_t)i * 8)) <
          0) {
        kfree(buf);
        return -EFAULT;
      }
      if (uptr == 0)
        break;
      long m = strncpy_from_user(&env_storage[i * SPAWN_ENV_STR_MAX],
                                 (const char *)uptr, SPAWN_ENV_STR_MAX);
      if (m < 0) {
        kfree(buf);
        return -EFAULT;
      }
      kenvp[i] = &env_storage[i * SPAWN_ENV_STR_MAX];
      envc++;
    }
  }

  process_t *child =
      process_spawn_child_args_env(proc, p, ac, kargv, envc, kenvp);
  kfree(buf);
  return child ? (int64_t)child->pid : -ENOENT;
}

static int64_t a_spawn_args_fds(uint64_t path, uint64_t argv, uint64_t argc,
                                uint64_t fds_ptr, uint64_t envp_ptr) {
  process_t *proc = process_current();
  if (!proc || !path)
    return -EFAULT;

  char p[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path, p, sizeof(p));
  if (rc == 0)
    rc = process_may_create_child(proc);
  if (rc != 0)
    return rc;

  int ac = (int)argc;
  if (ac < 0 || ac > SPAWN_ARGS_MAX)
    return -EINVAL;

  spawn_fds_t kfds = {-1, -1, -1};
  if (fds_ptr) {
    if (!access_ok((void *)fds_ptr, sizeof(spawn_fds_t)))
      return -EFAULT;
    if (copy_from_user(&kfds, (void *)fds_ptr, sizeof(kfds)) < 0)
      return -EFAULT;
  }

  if (kfds.fd_in != -1 && (kfds.fd_in < 0 || kfds.fd_in >= MAX_PROCESS_FDS ||
                           !proc->fds[kfds.fd_in]))
    return -EBADF;
  if (kfds.fd_out != -1 && (kfds.fd_out < 0 || kfds.fd_out >= MAX_PROCESS_FDS ||
                            !proc->fds[kfds.fd_out]))
    return -EBADF;
  if (kfds.fd_err != -1 && (kfds.fd_err < 0 || kfds.fd_err >= MAX_PROCESS_FDS ||
                            !proc->fds[kfds.fd_err]))
    return -EBADF;

  enum {
    ARGV_BYTES = SPAWN_ARGS_MAX * SPAWN_ARG_STR_MAX,
    ENVP_BYTES = SPAWN_ENVP_MAX * SPAWN_ENV_STR_MAX
  };
  char *buf = (char *)kmalloc(ARGV_BYTES + ENVP_BYTES);
  if (!buf)
    return -ENOMEM;
  char *argv_storage = buf;
  char *env_storage = buf + ARGV_BYTES;

  const char *kargv[SPAWN_ARGS_MAX];
  if (ac > 0) {
    if (!argv) {
      kfree(buf);
      return -EINVAL;
    }
    if (!access_ok((void *)argv, (size_t)ac * sizeof(uint64_t))) {
      kfree(buf);
      return -EFAULT;
    }
    uint64_t uargv[SPAWN_ARGS_MAX];
    if (copy_from_user(uargv, (void *)argv, (size_t)ac * sizeof(uint64_t)) <
        0) {
      kfree(buf);
      return -EFAULT;
    }
    for (int i = 0; i < ac; i++) {
      if (!uargv[i]) {
        kfree(buf);
        return -EINVAL;
      }
      long m = strncpy_from_user(&argv_storage[i * SPAWN_ARG_STR_MAX],
                                 (const char *)uargv[i], SPAWN_ARG_STR_MAX);
      if (m < 0) {
        kfree(buf);
        return -EFAULT;
      }
      kargv[i] = &argv_storage[i * SPAWN_ARG_STR_MAX];
    }
  }

  const char *kenvp[SPAWN_ENVP_MAX];
  int envc = 0;
  if (envp_ptr) {
    for (int i = 0; i < SPAWN_ENVP_MAX; i++) {
      uint64_t uptr;
      if (get_user_u64(&uptr, (const uint64_t *)(envp_ptr + (uint64_t)i * 8)) <
          0) {
        kfree(buf);
        return -EFAULT;
      }
      if (uptr == 0)
        break;
      long m = strncpy_from_user(&env_storage[i * SPAWN_ENV_STR_MAX],
                                 (const char *)uptr, SPAWN_ENV_STR_MAX);
      if (m < 0) {
        kfree(buf);
        return -EFAULT;
      }
      kenvp[i] = &env_storage[i * SPAWN_ENV_STR_MAX];
      envc++;
    }
  }

  process_t *child =
      process_spawn_child_args_fds_env(proc, p, ac, kargv, envc, kenvp, &kfds);
  kfree(buf);
  return child ? (int64_t)child->pid : -ENOENT;
}

static int64_t a_waitpid(uint64_t pid, uint64_t status, uint64_t options,
                         uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  int32_t kstatus = 0;
  int res = process_waitpid(proc, (int32_t)pid, &kstatus, NULL, (int)options);
  if (res < 0)
    return res;
  if (status != 0) {
    if (!access_ok((void *)status, sizeof(int32_t)))
      return -EFAULT;
    if (put_user_u32((uint32_t *)status, (uint32_t)kstatus) < 0)
      return -EFAULT;
  }
  return res;
}

// [LEGACY] readdir con API Aurora. Se mantiene para no reescribir todo
// el userland. Migrará a getdents64 cuando se porte musl.
static int64_t a_readdir_legacy(uint64_t path, uint64_t index, uint64_t out,
                                uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  if (!path || !out)
    return -EINVAL;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  char p[VFS_PATH_MAX];
  int prc = resolve_user_path(proc, (const char *)path, p, sizeof(p));
  if (prc != 0)
    return prc;
  if (!access_ok((void *)out, sizeof(user_dirent_t)))
    return -EFAULT;

  vfs_dirent_t kout;
  int rc = vfs_readdir(p, index, &kout);
  if (rc != 0)
    return rc;

  user_dirent_t uout;
  size_t l = strlen(kout.name);
  if (l >= sizeof(uout.name))
    l = sizeof(uout.name) - 1;
  for (size_t i = 0; i < l; i++)
    uout.name[i] = kout.name[i];
  uout.name[l] = '\0';
  uout.type = kout.type;
  uout._pad = 0;
  uout.size = kout.size;
  if (copy_to_user((void *)out, &uout, sizeof(uout)) < 0)
    return -EFAULT;
  return kout.name[0] ? 1 : 0;
}

// ---------- winsrv ----------
static int64_t a_win_create(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                            uint64_t a5) {
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  return winsrv_create_window(proc->task, (int)a1, (int)a2, (int)a3, (int)a4,
                              (const char *)a5);
}
static int64_t a_win_destroy(uint64_t id, uint64_t a2, uint64_t a3, uint64_t a4,
                             uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  return winsrv_destroy_window(proc->task, (int)id);
}
static int64_t a_win_blit(uint64_t args_ptr, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  if (!access_ok((const void *)args_ptr, sizeof(winsrv_blit_args_t)))
    return -EFAULT;
  winsrv_blit_args_t args;
  if (copy_from_user(&args, (const void *)args_ptr, sizeof(args)) < 0)
    return -EFAULT;
  if (args.w <= 0 || args.h <= 0 || args.src_stride <= 0)
    return -EINVAL;
  if (args.src_x < 0 || args.src_y < 0)
    return -EINVAL;
  if (args.src_x + args.w > args.src_stride)
    return -EINVAL;

  uint64_t rows = (uint64_t)args.src_y + (uint64_t)args.h;
  if (rows == 0)
    return -EINVAL;
  uint64_t last_row_start;
  if (__builtin_mul_overflow(rows - 1, (uint64_t)args.src_stride,
                             &last_row_start))
    return -EINVAL;
  uint64_t last_pixel_offset;
  if (__builtin_add_overflow(last_row_start, (uint64_t)args.src_x,
                             &last_pixel_offset))
    return -EINVAL;
  if (__builtin_add_overflow(last_pixel_offset, (uint64_t)args.w,
                             &last_pixel_offset))
    return -EINVAL;
  uint64_t size_bytes;
  if (__builtin_mul_overflow(last_pixel_offset, sizeof(uint32_t), &size_bytes))
    return -EINVAL;
  if (!access_ok(args.pixels, (size_t)size_bytes))
    return -EFAULT;

  int rc = winsrv_blit(proc->task, args.win_id, args.x, args.y, args.w, args.h,
                       args.src_x, args.src_y, args.src_stride, args.pixels);
  return (uint64_t)rc;
}
static int64_t a_win_poll_event(uint64_t win_id, uint64_t ev_ptr,
                                uint64_t blocking, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  if (!access_ok((void *)ev_ptr, sizeof(winsrv_event_t)))
    return -EFAULT;
  winsrv_event_t ev;
  int rc = winsrv_poll_event(proc->task, (int)win_id, &ev, (int)blocking);
  if (rc <= 0)
    return rc;
  if (copy_to_user((void *)ev_ptr, &ev, sizeof(ev)) < 0)
    return -EFAULT;
  return 1;
}
static int64_t a_win_register_console(uint64_t win_id, uint64_t a2, uint64_t a3,
                                      uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  return winsrv_register_console(proc->task, (int)win_id);
}
static int64_t a_theme_get(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                           uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return (int64_t)(((uint64_t)theme_generation() << 1) |
                   (uint64_t)theme_is_light());
}

static int64_t a_theme_set(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                           uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  if (a1 > 1)
    return -EINVAL;
  compositor_request_theme((int)a1);
  return 0;
}

static int64_t a_wallpaper_set(uint64_t a1, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  char path[192];
  path[0] = 0;
  if (a1) {
    long n = strncpy_from_user(path, (const char *)a1, sizeof(path));
    if (n < 0)
      return -EFAULT;
    if (n >= (long)sizeof(path))
      return -ENAMETOOLONG;
    if (path[0] && path[0] != '/')
      return -EINVAL;
  }
  return compositor_set_wallpaper(path);
}

static int64_t a_lock_release(uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  process_t *p = process_current();
  if (!p || p->euid != 0)
    return -EPERM;
  compositor_lock_release();
  return 0;
}

static int64_t a_wallpaper_get(uint64_t a1, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  char path[192];
  if (!a2)
    return -EINVAL;
  compositor_get_wallpaper(path, sizeof(path));
  size_t n = strlen(path) + 1;
  if (n > a2)
    return -ERANGE;
  if (!access_ok((void *)a1, n) || copy_to_user((void *)a1, path, n) < 0)
    return -EFAULT;
  return (int64_t)(n - 1);
}

extern uint32_t fb_width, fb_height;
static int64_t a_screen_size(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                             uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return (int64_t)(((uint64_t)fb_width << 16) | (fb_height & 0xFFFF));
}

static int64_t a_sysinfo(uint64_t uptr, uint64_t a2, uint64_t a3, uint64_t a4,
                         uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  static aurora_sysinfo_t si; // ~1 KB: fuera de la pila del kernel
  memset(&si, 0, sizeof(si));
  int n = smp_online_cpus();
  if (n < 1)
    n = 1;
  if (n > AURORA_SYSINFO_MAX_CPUS)
    n = AURORA_SYSINFO_MAX_CPUS;
  si.ncpu = (uint32_t)n;
  for (int i = 0; i < n; i++) {
    si.cpu_busy[i] = sched_cpu_busy_ticks(i);
    si.cpu_idle[i] = sched_cpu_idle_ticks(i);
  }
  si.mem_total_kb = pmm_total_usable_pages() * (PAGE_SIZE / 1024);
  si.mem_free_kb = pmm_free_pages_count() * (PAGE_SIZE / 1024);
  si.uptime_ms = sched_get_ticks();
  if (copy_to_user((void *)uptr, &si, sizeof(si)) < 0)
    return -EFAULT;
  return 0;
}

typedef struct {
  aurora_procinfo_t *out;
  int max;
  int n;
} proclist_ctx_t;

static int proclist_cb(process_t *p, void *arg) {
  proclist_ctx_t *c = (proclist_ctx_t *)arg;
  if (c->n >= c->max)
    return 1;
  aurora_procinfo_t *e = &c->out[c->n++];
  memset(e, 0, sizeof(*e));
  e->pid = p->pid;
  e->ppid = p->ppid;
  if (p->is_zombie)
    e->state = 'Z';
  else if (p->stopped)
    e->state = 'T';
  else if (p->task && p->task->state == TASK_BLOCKED)
    e->state = 'S';
  else
    e->state = 'R';
  strncpy(e->name, p->name, sizeof(e->name) - 1);
  e->cpu_ticks = __atomic_load_n(&p->run_ns, __ATOMIC_RELAXED) / 1000000; // ms
  uint64_t vs = 0;
  unsigned long vf = vma_readers_lock(p);
  for (vma_t *v = p->vma_list; v; v = v->next)
    vs += v->end - v->start;
  vma_readers_unlock(p, vf);
  e->vsize_kb = vs / 1024;
  return 0;
}

#define PROCLIST_MAX 256
static int64_t a_proclist(uint64_t uptr, uint64_t max, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if (max > PROCLIST_MAX)
    max = PROCLIST_MAX;
  aurora_procinfo_t *buf =
      (aurora_procinfo_t *)kmalloc(sizeof(aurora_procinfo_t) * PROCLIST_MAX);
  if (!buf)
    return -ENOMEM;
  proclist_ctx_t c = {buf, (int)max, 0};
  process_for_each(proclist_cb, &c);
  int64_t rc = c.n;
  if (c.n > 0 &&
      copy_to_user((void *)uptr, buf, sizeof(aurora_procinfo_t) * c.n) < 0)
    rc = -EFAULT;
  kfree(buf);
  return rc;
}

static int64_t a_win_set_icon(uint64_t win_id, uint64_t path, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  if (path == 0)
    return -EINVAL;
  char p[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path, p, sizeof(p));
  if (rc != 0)
    return rc;
  return winsrv_set_icon(proc->task, (int)win_id, p);
}

static int64_t a_win_set_raw_input(uint64_t win_id, uint64_t enable,
                                   uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  return winsrv_set_raw_input(proc->task, (int)win_id, (int)enable);
}

static int64_t a_win_set_title(uint64_t win_id, uint64_t title, uint64_t a3,
                               uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  char t[64];
  long n = strncpy_from_user(t, (const char *)title, sizeof(t));
  if (n < 0)
    return -EFAULT;
  t[sizeof(t) - 1] = 0;
  return winsrv_set_title(proc->task, (int)win_id, t);
}

static int64_t a_win_set_state(uint64_t win_id, uint64_t state, uint64_t a3,
                               uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  return winsrv_set_state(proc->task, (int)win_id, (int)state);
}

// Fija un lanzador en el Dock. a1 -> { uint32_t launch_id, color; char name[32],
// symbol[8], app_id[48], icon[64]; }
static int64_t a_dock_pin(uint64_t req, uint64_t a2, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  struct {
    uint32_t launch_id, color;
    char name[32], symbol[8], app_id[48], icon[64];
  } r;
  if (!process_current())
    return -EFAULT;
  if (copy_from_user(&r, (const void *)req, sizeof(r)) < 0)
    return -EFAULT;
  r.name[sizeof(r.name) - 1] = 0;
  r.symbol[sizeof(r.symbol) - 1] = 0;
  r.app_id[sizeof(r.app_id) - 1] = 0;
  r.icon[sizeof(r.icon) - 1] = 0;
  if (!r.app_id[0] || !r.launch_id)
    return -EINVAL;
  // Icono real (BMP del VFS, p. ej. /system/icons/app-foot.bmp); si no existe
  // el Dock usa una baldosa con el simbolo.
  tar_node_t *icon = r.icon[0] ? winsrv_load_icon_node(r.icon) : NULL;
  compositor_dock_pin(r.name, r.app_id, r.symbol, r.color, r.launch_id, icon);
  return 0;
}

// Capa de iconos del escritorio: a1 = ARGB pantalla completa, a2 = (ancho<<16)|alto,
// a3 = (x<<16)|y y a4 = (ancho<<16)|alto del rectangulo cambiado.
static int64_t a_desktop_set(uint64_t buf, uint64_t wh, uint64_t xy, uint64_t rwh, uint64_t a5) {
  (void)a5;
  return compositor_desktop_update((const uint32_t *)buf, (int)(wh >> 16), (int)(wh & 0xFFFF),
                                   (int)(xy >> 16), (int)(xy & 0xFFFF), (int)(rwh >> 16),
                                   (int)(rwh & 0xFFFF));
}

// Siguiente clic sobre el fondo vacio (0 = ninguno): kind<<28 | x<<14 | y.
static int64_t a_desktop_poll(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return (int64_t)compositor_desktop_poll();
}

// Siguiente peticion de lanzamiento del Dock (0 = ninguna).
static int64_t a_dock_poll_launch(uint64_t a1, uint64_t a2, uint64_t a3,
                                  uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  return (int64_t)compositor_pop_launch();
}

static int64_t a_win_set_app_id(uint64_t win_id, uint64_t app_id, uint64_t a3,
                                uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  char t[48];
  long n = strncpy_from_user(t, (const char *)app_id, sizeof(t));
  if (n < 0)
    return -EFAULT;
  t[sizeof(t) - 1] = 0;
  return winsrv_set_app_id(proc->task, (int)win_id, t);
}

static int64_t a_win_set_menu(uint64_t win_id, uint64_t caps, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  return winsrv_set_menu(proc->task, (int)win_id, (uint32_t)caps);
}

/* Portapapeles de texto del escritorio (apps nativas y aurora-wayland). */
#define CLIP_MAX (4 * 1024 * 1024)
/* El texto no cambia una vez puesto: quien pega coge una referencia con el
 * cerrojo y copia fuera de él, con las interrupciones abiertas. */
struct clip_text {
  int refs;
  size_t len;
  char data[];
};
static struct clip_text *g_clip;
static uint32_t g_clip_gen; /* sube con cada copia: aurora-wayland lo vigila */
static spinlock_t g_clip_lock = {.locked = 0};

static void clip_put(struct clip_text *c) {
  if (c && __atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0)
    kfree(c);
}

static int64_t a_clip_set(uint64_t buf, uint64_t len, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if (len > CLIP_MAX)
    return -E2BIG;
  struct clip_text *n = NULL;
  if (len) {
    n = (struct clip_text *)kmalloc(sizeof(*n) + len);
    if (!n)
      return -ENOMEM;
    n->refs = 1;
    n->len = len;
    if (!access_ok((void *)buf, len) || copy_from_user(n->data, (const void *)buf, len) < 0) {
      kfree(n);
      return -EFAULT;
    }
  }
  unsigned long f = spin_lock_irqsave(&g_clip_lock);
  struct clip_text *old = g_clip;
  g_clip = n;
  uint32_t gen = ++g_clip_gen;
  spin_unlock_irqrestore(&g_clip_lock, f);
  clip_put(old);
  return (int64_t)gen;
}

/* a3 (opcional): puntero a uint32_t donde se deja la generación actual. */
static int64_t a_clip_get(uint64_t buf, uint64_t cap, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a4; (void)a5;
  unsigned long f = spin_lock_irqsave(&g_clip_lock);
  struct clip_text *c = g_clip;
  if (c)
    __atomic_add_fetch(&c->refs, 1, __ATOMIC_RELAXED);
  uint32_t gen = g_clip_gen;
  spin_unlock_irqrestore(&g_clip_lock, f);
  size_t total = c ? c->len : 0, n = total < cap ? total : cap;
  int64_t r = (int64_t)total;
  if (a3 && (!access_ok((void *)a3, sizeof(gen)) ||
             copy_to_user((void *)a3, &gen, sizeof(gen)) < 0))
    r = -EFAULT;
  if (n && (!access_ok((void *)buf, n) || copy_to_user((void *)buf, c->data, n) < 0))
    r = -EFAULT;
  clip_put(c);
  return r;
}

/* Notificación del escritorio. El nombre de la app es el del ejecutable. */
static int64_t a_notify(uint64_t title, uint64_t body, uint64_t icon, uint64_t app,
                        uint64_t a5) {
  (void)a5;
  char t[64], b[128], ic[VFS_PATH_MAX], an[32];
  if (!title || strncpy_from_user(t, (const char *)title, sizeof(t)) < 0)
    return -EFAULT;
  t[sizeof(t) - 1] = 0;
  b[0] = 0;
  if (body && strncpy_from_user(b, (const char *)body, sizeof(b)) < 0)
    return -EFAULT;
  b[sizeof(b) - 1] = 0;
  ic[0] = 0;
  if (icon && resolve_user_path(process_current(), (const char *)icon, ic,
                                sizeof(ic)) != 0)
    ic[0] = 0; /* icono que no existe: el genérico */
  an[0] = 0;
  if (app && strncpy_from_user(an, (const char *)app, sizeof(an)) < 0)
    return -EFAULT;
  an[sizeof(an) - 1] = 0;
  if (!an[0]) {
    process_t *p = process_current();
    const char *e = p ? p->exe_path : "";
    const char *base = e;
    for (const char *q = e; *q; q++)
      if (*q == '/')
        base = q + 1;
    size_t k = 0;
    while (base[k] && k + 1 < sizeof(an)) {
      an[k] = base[k];
      k++;
    }
    an[k] = 0;
    if (an[0] >= 'a' && an[0] <= 'z')
      an[0] = (char)(an[0] - 'a' + 'A');
  }
  notify_post(an, t, b, ic[0] ? ic : NULL);
  return 0;
}

// Cursor (cursor_shape_t) sobre el area de cliente de la ventana propia.
static int64_t a_win_set_cursor(uint64_t win_id, uint64_t shape, uint64_t a3,
                                uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  return winsrv_set_cursor(proc->task, (int)win_id, (int)shape);
}

// Pide un tamano exterior (con barra de titulo) para la ventana propia.
static int64_t a_win_resize(uint64_t win_id, uint64_t w, uint64_t h,
                            uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  return winsrv_request_resize(proc->task, (int)win_id, (int)w, (int)h);
}

// xdg_toplevel.move / resize: a2 = 0 mover, o bits RESIZE_EDGE_*.
static int64_t a_win_begin_grab(uint64_t win_id, uint64_t edges, uint64_t a3,
                                uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  return winsrv_begin_grab(proc->task, (int)win_id, (int)edges);
}

// a5 -> { uint32_t flags; char title[64]; }
static int64_t a_win_create_ex(uint64_t a1, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5) {
  process_t *proc = process_current();
  if (!proc || !proc->task)
    return -EFAULT;
  struct {
    uint32_t flags;
    char title[64];
  } req;
  if (copy_from_user(&req, (const void *)a5, sizeof(req)) < 0)
    return -EFAULT;
  req.title[sizeof(req.title) - 1] = 0;
  // winsrv copia el titulo con strncpy_from_user: se le pasa un puntero de
  // usuario valido (el mismo del cliente, a 4 bytes del inicio).
  return winsrv_create_window_ex(proc->task, (int)a1, (int)a2, (int)a3,
                                 (int)a4, (const char *)(a5 + 4), req.flags);
}

// ---------- IPC ----------
static int64_t a_ipc_send(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a5;
  uint8_t kbuf[IPC_MAX_PAYLOAD];
  size_t size = (size_t)a4;
  size_t copy_len = size > IPC_MAX_PAYLOAD ? IPC_MAX_PAYLOAD : size;
  if (a3 != 0 && copy_len > 0) {
    if (copy_from_user(kbuf, (const void *)a3, copy_len) < 0)
      return -EFAULT;
  } else {
    copy_len = 0;
  }
  return ipc_send((uint32_t)a1, (uint32_t)a2, kbuf, copy_len);
}
static int64_t a_ipc_recv(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  if (!access_ok((void *)a1, sizeof(ipc_msg_t)))
    return -EFAULT;
  ipc_msg_t kmsg;
  int rc = ipc_recv(&kmsg, (int)a2);
  if (rc != 0)
    return rc;
  if (copy_to_user((void *)a1, &kmsg, sizeof(kmsg)) < 0)
    return -EFAULT;
  return 0;
}
static int64_t a_get_service_id(uint64_t name, uint64_t a2, uint64_t a3,
                                uint64_t a4, uint64_t a5) {
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  if (name == 0)
    return -EINVAL;
  char n[32];
  long m = strncpy_from_user(n, (const char *)name, sizeof(n));
  if (m < 0)
    return -EFAULT;
  if (m == 0)
    return -EINVAL;
  uint32_t id = syscall_lookup_service(n);
  return id ? (int64_t)id : -ENOENT;
}

// ---------- debug ----------
static int64_t a_vm_debug_info(uint64_t virt, uint64_t info_ptr, uint64_t a3,
                               uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc || proc->pml4_phys == 0)
    return -EFAULT;
  if (virt >= USER_LIMIT ||
      !access_ok((const void *)info_ptr, sizeof(vm_debug_info_t)))
    return -EFAULT;

  uint64_t phys =
      paging_get_phys_in((uint64_t *)phys_to_virt(proc->pml4_phys), virt);
  if (phys == 0)
    return -EFAULT;

  vm_debug_info_t info = {
      .cr3_phys = proc->pml4_phys,
      .virt = virt,
      .phys = phys,
  };
  if (copy_to_user((void *)info_ptr, &info, sizeof(info)) < 0)
    return -EFAULT;
  return 0;
}

// [2.4] Scan activo de un FS montado. Por ahora solo FAT32 lo
// implementa. Resultado en struct fat32_check_result (definido en
// fat32.h; el binario aurora-fsck replica el mismo layout).
static int64_t a_fs_check(uint64_t path_ptr, uint64_t result_ptr, uint64_t a3,
                          uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  if (!result_ptr)
    return -EINVAL;

  char path[VFS_PATH_MAX];
  int rc = resolve_user_path(proc, (const char *)path_ptr, path, sizeof(path));
  if (rc != 0)
    return rc;

  struct vfs_fs_ops *ops = vfs_get_mount_ops(path);
  void *priv = vfs_get_mount_priv(path);
  if (!ops || !priv)
    return -ENOENT;
  if (!ops->name || strcmp(ops->name, "fat32") != 0)
    return -ENOTSUP;

  struct fat32_check_result res;
  rc = fat32_check(priv, &res);
  if (rc != 0)
    return rc;

  if (copy_to_user((void *)result_ptr, &res, sizeof(res)) < 0)
    return -EFAULT;
  return 0;
}

// ---------- getdents (78): formato antiguo linux_dirent ----------
// glibc usa getdents64, pero binarios estaticos antiguos, Go y algunos
// sandboxes llaman a getdents. linux_dirent = {ino u64, off u64, reclen u16,
// name[], d_type en el ultimo byte del registro}: igual de largo que
// linux_dirent64 (el nombre empieza un byte antes), asi que se convierte en
// su sitio lo que ha escrito k_getdents64.
static int64_t k_getdents_old(uint64_t fd, uint64_t dirp, uint64_t count,
                              uint64_t a4, uint64_t a5) {
  if (count > 65536)
    count = 65536;
  int64_t n = k_getdents64(fd, dirp, count, a4, a5);
  if (n <= 0)
    return n;
  uint8_t *kb = (uint8_t *)kmalloc((size_t)n);
  if (!kb)
    return -ENOMEM;
  if (copy_from_user(kb, (void *)dirp, (size_t)n) < 0) {
    kfree(kb);
    return -EFAULT;
  }
  int64_t pos = 0;
  while (pos + 19 <= n) {
    uint8_t *r = kb + pos;
    uint16_t reclen = *(uint16_t *)(r + 16);
    if (reclen < 20 || pos + reclen > n)
      break;
    uint8_t type = r[18];
    size_t namelen = 0;
    while (namelen < (size_t)reclen - 19 && r[19 + namelen])
      namelen++;
    memmove(r + 18, r + 19, namelen);
    r[18 + namelen] = '\0';
    r[reclen - 1] = type;
    pos += reclen;
  }
  int rc = copy_to_user((void *)dirp, kb, (size_t)n);
  kfree(kb);
  return rc < 0 ? -EFAULT : n;
}

// ---------- sched_getattr (315) / sched_setattr (314) ----------
// Mismo modelo que sched_setscheduler: todo SCHED_OTHER; las politicas de
// tiempo real se aceptan sin efecto (como k_sched_setscheduler).
static int64_t sched_attr_check_pid(uint64_t pid) {
  if ((int64_t)pid < 0)
    return -EINVAL;
  if (pid && !find_user_pid((uint32_t)pid)) {
    task_t *t = sched_find_tid_get(user_tid_to_global((uint32_t)pid));
    if (!t)
      return -ESRCH;
    task_put(t);
  }
  return 0;
}
static int64_t k_sched_getattr(uint64_t pid, uint64_t attr, uint64_t size,
                               uint64_t flags, uint64_t a5) {
  (void)a5;
  if (flags || size < 48 || size > 4096)
    return -EINVAL;
  int64_t r = sched_attr_check_pid(pid);
  if (r < 0)
    return r;
  uint8_t a[56];
  memset(a, 0, sizeof(a));
  *(uint32_t *)(a + 0) = 56; // size
  // policy = SCHED_OTHER (0), nice 0, prioridad 0: todo a cero
  size_t n = size < sizeof(a) ? (size_t)size : sizeof(a);
  if (!access_ok((void *)attr, n) || copy_to_user((void *)attr, a, n) < 0)
    return -EFAULT;
  return 0;
}
static int64_t k_sched_setattr(uint64_t pid, uint64_t attr, uint64_t flags,
                               uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  if (flags || !attr)
    return -EINVAL;
  int64_t r = sched_attr_check_pid(pid);
  if (r < 0)
    return r;
  uint8_t a[24];
  if (copy_from_user(a, (void *)attr, sizeof(a)) < 0)
    return -EFAULT;
  uint32_t sz = *(uint32_t *)(a + 0);
  uint32_t pol = *(uint32_t *)(a + 4) & ~0x40000000u;
  uint32_t prio = *(uint32_t *)(a + 20);
  if (sz < 48)
    return -EINVAL;
  if (pol == K_SCHED_FIFO || pol == K_SCHED_RR)
    return (prio >= 1 && prio <= 99) ? 0 : -EINVAL;
  if (pol == K_SCHED_OTHER || pol == K_SCHED_BATCH || pol == K_SCHED_IDLE)
    return prio == 0 ? 0 : -EINVAL;
  return -EINVAL; // SCHED_DEADLINE y desconocidas
}

// ---------- get_robust_list (274) ----------
static int64_t k_get_robust_list(uint64_t pid, uint64_t head_pp, uint64_t len_p,
                                 uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  int64_t r = sched_attr_check_pid(pid);
  if (r < 0)
    return r;
  uint64_t head = 0;
  task_t *self = sched_current();
  if (pid == 0 || (uint32_t)pid == task_tid(self)) {
    head = self->robust_list;
  } else {
    task_t *t = sched_find_tid_get(user_tid_to_global((uint32_t)pid));
    if (t) {
      head = t->robust_list;
      task_put(t);
    }
  }
  uint64_t len = 24;
  if (copy_to_user((void *)head_pp, &head, sizeof(head)) < 0 ||
      copy_to_user((void *)len_p, &len, sizeof(len)) < 0)
    return -EFAULT;
  return 0;
}

// ---------- process_vm_readv (310) / process_vm_writev (311) ----------
// Copia entre el espacio del proceso actual y el de otro (gdb, strace,
// Chromium crashpad, perf). Conservador: solo paginas presentes (si no, EFAULT
// con lo copiado hasta ahi), y al escribir solo en paginas ya privadas y
// escribibles (nunca en un frame compartido por COW). Permiso: mismo uid o
// CAP_SYS_PTRACE. Limite del proceso destino: no se retiene una referencia, asi
// que un destino que muera justo durante la llamada es una carrera residual.
static int64_t pvm_copy(process_t *tp, uint64_t rva, uint8_t *kbuf, size_t len,
                        int write) {
  size_t done = 0;
  mm_lock(tp);
  uint64_t *pml4 = tp->pml4_phys ? (uint64_t *)phys_to_virt(tp->pml4_phys) : NULL;
  while (pml4 && done < len) {
    uint64_t va = rva + done;
    if (va >= 0x0000800000000000ULL)
      break;
    uint64_t pte = 0;
    if (!paging_get_pte_in(pml4, va & ~0xFFFULL, &pte) || !(pte & PTE_PRESENT) ||
        !(pte & PTE_USER))
      break;
    if (write && (!(pte & PTE_WRITABLE) || (pte & PTE_COW) ||
                  pmm_page_is_shared(pte & 0x000FFFFFFFFFF000ULL)))
      break;
    size_t off = (size_t)(va & 0xFFF);
    size_t n = 4096 - off;
    if (n > len - done)
      n = len - done;
    uint8_t *src = (uint8_t *)phys_to_virt(pte & 0x000FFFFFFFFFF000ULL) + off;
    if (write)
      memcpy(src, kbuf + done, n);
    else
      memcpy(kbuf + done, src, n);
    done += n;
  }
  mm_unlock(tp);
  return (int64_t)done;
}
static int64_t do_process_vm(uint64_t pid, uint64_t lvec, uint64_t liovcnt,
                             uint64_t rvec, uint64_t riovcnt, uint64_t flags,
                             int write) {
  process_t *me = process_current();
  if (!me)
    return -EFAULT;
  if (flags || liovcnt > 1024 || riovcnt > 1024)
    return -EINVAL;
  if (liovcnt == 0 || riovcnt == 0)
    return 0;
  process_t *tp = find_user_pid((uint32_t)pid);
  if (!tp || tp->is_zombie)
    return -ESRCH;
  if (tp != me && me->euid != tp->uid && me->euid != tp->euid &&
      !capable(CAP_SYS_PTRACE))
    return -EPERM;
  if (!access_ok((void *)lvec, liovcnt * sizeof(struct k_iovec)) ||
      !access_ok((void *)rvec, riovcnt * sizeof(struct k_iovec)))
    return -EFAULT;
  uint8_t *kb = (uint8_t *)kmalloc(4096);
  if (!kb)
    return -ENOMEM;
  int64_t total = 0;
  int64_t rc = 0;
  uint64_t li = 0, lo = 0; // indice y desplazamiento dentro del iovec local
  struct k_iovec lv = {0, 0};
  int have_l = 0;
  for (uint64_t ri = 0; ri < riovcnt && rc == 0; ri++) {
    struct k_iovec rv;
    if (copy_from_user(&rv, (void *)(rvec + ri * sizeof(rv)), sizeof(rv)) < 0) {
      rc = -EFAULT;
      break;
    }
    uint64_t roff = 0;
    while (roff < rv.iov_len && rc == 0) {
      while (!have_l || lo >= lv.iov_len) {
        if (li >= liovcnt) {
          have_l = -1;
          break;
        }
        if (copy_from_user(&lv, (void *)(lvec + li * sizeof(lv)), sizeof(lv)) < 0) {
          rc = -EFAULT;
          break;
        }
        li++;
        lo = 0;
        have_l = 1;
      }
      if (have_l < 0 || rc)
        goto out;
      size_t n = 4096;
      if (n > lv.iov_len - lo) n = (size_t)(lv.iov_len - lo);
      if (n > rv.iov_len - roff) n = (size_t)(rv.iov_len - roff);
      if (!access_ok((void *)(lv.iov_base + lo), n)) {
        rc = -EFAULT;
        break;
      }
      if (write) {
        if (copy_from_user(kb, (void *)(lv.iov_base + lo), n) < 0) { rc = -EFAULT; break; }
        int64_t d = pvm_copy(tp, rv.iov_base + roff, kb, n, 1);
        total += d;
        if ((size_t)d < n) { rc = -EFAULT; break; }
      } else {
        int64_t d = pvm_copy(tp, rv.iov_base + roff, kb, n, 0);
        if (d > 0 && copy_to_user((void *)(lv.iov_base + lo), kb, (size_t)d) < 0) {
          rc = -EFAULT;
          break;
        }
        total += d;
        if ((size_t)d < n) { rc = -EFAULT; break; }
      }
      lo += n;
      roff += n;
    }
  }
out:
  kfree(kb);
  return total > 0 ? total : rc;
}
// process_vm_*(pid, lvec, liovcnt, rvec, riovcnt, flags): flags viaja en r9.
static int64_t k_process_vm_readv(uint64_t pid, uint64_t lv, uint64_t lc,
                                  uint64_t rv, uint64_t rc_) {
  registers_t *regs = syscall_current_regs();
  return do_process_vm(pid, lv, lc, rv, rc_, regs ? regs->r9 : 0, 0);
}
static int64_t k_process_vm_writev(uint64_t pid, uint64_t lv, uint64_t lc,
                                   uint64_t rv, uint64_t rc_) {
  registers_t *regs = syscall_current_regs();
  return do_process_vm(pid, lv, lc, rv, rc_, regs ? regs->r9 : 0, 1);
}

// ---------- AIO del kernel de Linux: io_setup/destroy/submit/getevents/cancel ----------
// Implementacion SINCRONA: io_submit ejecuta cada operacion en el momento
// (pread/pwrite/preadv/pwritev/fsync/fdsync/noop) y deja el resultado en la
// cola de eventos del contexto; io_getevents los entrega sin bloquear. Es
// suficiente para libaio (SQLite, QEMU, MariaDB, fio en modo basico).
struct k_iocb {
  uint64_t aio_data;
  uint32_t aio_key;
  uint32_t aio_rw_flags;
  uint16_t aio_lio_opcode;
  int16_t aio_reqprio;
  uint32_t aio_fildes;
  uint64_t aio_buf;
  uint64_t aio_nbytes;
  int64_t aio_offset;
  uint64_t aio_reserved2;
  uint32_t aio_flags;
  uint32_t aio_resfd;
};
struct k_io_event {
  uint64_t data, obj;
  int64_t res, res2;
};
_Static_assert(sizeof(struct k_iocb) == 64, "iocb");
_Static_assert(sizeof(struct k_io_event) == 32, "io_event");

#define AIO_MAX_CTX 32
#define AIO_MAX_NR 4096
typedef struct {
  uint32_t pid;      // 0 = libre
  uint64_t id;
  uint32_t cap;      // eventos maximos
  uint32_t head, count;
  struct k_io_event *ev;
} aio_ctx_t;
static aio_ctx_t g_aio[AIO_MAX_CTX];
static spinlock_t g_aio_lock;
static uint64_t g_aio_next_id = 0x4155520000ULL;

// Libera los contextos de procesos que ya no existen (sin io_destroy).
static void aio_reap_dead_locked(void) {
  for (int i = 0; i < AIO_MAX_CTX; i++)
    if (g_aio[i].pid && !process_find_by_pid(g_aio[i].pid)) {
      kfree(g_aio[i].ev);
      memset(&g_aio[i], 0, sizeof(g_aio[i]));
    }
}
static aio_ctx_t *aio_find_locked(uint32_t pid, uint64_t id) {
  for (int i = 0; i < AIO_MAX_CTX; i++)
    if (g_aio[i].pid == pid && g_aio[i].id == id)
      return &g_aio[i];
  return NULL;
}
static int64_t k_io_setup(uint64_t nr, uint64_t ctxp, uint64_t a3, uint64_t a4,
                          uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if (nr == 0 || nr > AIO_MAX_NR)
    return -EINVAL;
  uint64_t cur = 0;
  if (copy_from_user(&cur, (void *)ctxp, sizeof(cur)) < 0)
    return -EFAULT;
  if (cur != 0)
    return -EINVAL;
  struct k_io_event *ev = (struct k_io_event *)kzalloc(nr * sizeof(*ev));
  if (!ev)
    return -ENOMEM;
  unsigned long fl = spin_lock_irqsave(&g_aio_lock);
  aio_reap_dead_locked();
  int slot = -1;
  for (int i = 0; i < AIO_MAX_CTX; i++)
    if (!g_aio[i].pid) { slot = i; break; }
  if (slot < 0) {
    spin_unlock_irqrestore(&g_aio_lock, fl);
    kfree(ev);
    return -EAGAIN;
  }
  uint64_t id = g_aio_next_id += 0x1000;
  g_aio[slot].pid = p->pid;
  g_aio[slot].id = id;
  g_aio[slot].cap = (uint32_t)nr;
  g_aio[slot].head = g_aio[slot].count = 0;
  g_aio[slot].ev = ev;
  spin_unlock_irqrestore(&g_aio_lock, fl);
  if (copy_to_user((void *)ctxp, &id, sizeof(id)) < 0) {
    fl = spin_lock_irqsave(&g_aio_lock);
    aio_ctx_t *c = aio_find_locked(p->pid, id);
    if (c) { kfree(c->ev); memset(c, 0, sizeof(*c)); }
    spin_unlock_irqrestore(&g_aio_lock, fl);
    return -EFAULT;
  }
  return 0;
}
static int64_t k_io_destroy(uint64_t id, uint64_t a2, uint64_t a3, uint64_t a4,
                            uint64_t a5) {
  (void)a2; (void)a3; (void)a4; (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  unsigned long fl = spin_lock_irqsave(&g_aio_lock);
  aio_ctx_t *c = aio_find_locked(p->pid, id);
  if (!c) {
    spin_unlock_irqrestore(&g_aio_lock, fl);
    return -EINVAL;
  }
  struct k_io_event *ev = c->ev;
  memset(c, 0, sizeof(*c));
  spin_unlock_irqrestore(&g_aio_lock, fl);
  kfree(ev);
  return 0;
}
static int64_t k_io_submit(uint64_t id, uint64_t nr, uint64_t iocbpp,
                           uint64_t a4, uint64_t a5) {
  (void)a4; (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if ((int64_t)nr < 0)
    return -EINVAL;
  unsigned long fl = spin_lock_irqsave(&g_aio_lock);
  aio_ctx_t *c = aio_find_locked(p->pid, id);
  uint32_t room = c ? c->cap - c->count : 0;
  spin_unlock_irqrestore(&g_aio_lock, fl);
  if (!c)
    return -EINVAL;
  if (nr == 0)
    return 0;
  int64_t done = 0;
  for (uint64_t i = 0; i < nr; i++) {
    if ((uint32_t)done >= room)
      return done > 0 ? done : -EAGAIN;
    uint64_t ptr;
    struct k_iocb cb;
    if (copy_from_user(&ptr, (void *)(iocbpp + i * 8), 8) < 0 ||
        copy_from_user(&cb, (void *)ptr, sizeof(cb)) < 0)
      return done > 0 ? done : -EFAULT;
    int64_t res;
    switch (cb.aio_lio_opcode) {
    case 0: // PREAD
      res = k_pread64(cb.aio_fildes, cb.aio_buf, cb.aio_nbytes, (uint64_t)cb.aio_offset, 0);
      break;
    case 1: // PWRITE
      res = k_pwrite64(cb.aio_fildes, cb.aio_buf, cb.aio_nbytes, (uint64_t)cb.aio_offset, 0);
      break;
    case 2: // FSYNC
    case 3: // FDSYNC
      res = k_fsync(cb.aio_fildes, 0, 0, 0, 0);
      break;
    case 6: // NOOP
      res = 0;
      break;
    case 7: // PREADV
      res = do_prwv(cb.aio_fildes, cb.aio_buf, cb.aio_nbytes, (uint64_t)cb.aio_offset, 0);
      break;
    case 8: // PWRITEV
      res = do_prwv(cb.aio_fildes, cb.aio_buf, cb.aio_nbytes, (uint64_t)cb.aio_offset, 1);
      break;
    default:
      return done > 0 ? done : -EINVAL;
    }
    fl = spin_lock_irqsave(&g_aio_lock);
    c = aio_find_locked(p->pid, id);
    if (!c) { // destruido por otro hilo durante la operacion
      spin_unlock_irqrestore(&g_aio_lock, fl);
      return done > 0 ? done : -EINVAL;
    }
    struct k_io_event *e = &c->ev[(c->head + c->count) % c->cap];
    e->data = cb.aio_data;
    e->obj = ptr;
    e->res = res;
    e->res2 = 0;
    c->count++;
    spin_unlock_irqrestore(&g_aio_lock, fl);
    done++;
  }
  return done;
}
static int64_t k_io_getevents(uint64_t id, uint64_t min_nr, uint64_t nr,
                              uint64_t events, uint64_t timeout) {
  (void)timeout; // todo esta ya completado: nunca hay nada que esperar
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if ((int64_t)nr < 0 || (int64_t)min_nr < 0 || min_nr > nr)
    return -EINVAL;
  uint64_t got = 0;
  while (got < nr) {
    struct k_io_event e;
    unsigned long fl = spin_lock_irqsave(&g_aio_lock);
    aio_ctx_t *c = aio_find_locked(p->pid, id);
    if (!c) {
      spin_unlock_irqrestore(&g_aio_lock, fl);
      return got ? (int64_t)got : -EINVAL;
    }
    if (c->count == 0) {
      spin_unlock_irqrestore(&g_aio_lock, fl);
      break;
    }
    e = c->ev[c->head];
    c->head = (c->head + 1) % c->cap;
    c->count--;
    spin_unlock_irqrestore(&g_aio_lock, fl);
    if (copy_to_user((void *)(events + got * sizeof(e)), &e, sizeof(e)) < 0)
      return got ? (int64_t)got : -EFAULT;
    got++;
  }
  return (int64_t)got;
}
static int64_t k_io_cancel(uint64_t id, uint64_t iocb, uint64_t result,
                           uint64_t a4, uint64_t a5) {
  (void)id; (void)iocb; (void)result; (void)a4; (void)a5;
  return -EINVAL; // las operaciones ya terminaron (EAGAIN/EINVAL segun Linux)
}

// ===========================================================================
// Tablas y dispatcher
// ===========================================================================
static const syscall_entry_t linux_table[] = {
    [SYS_READ] = {k_read, "read"},
    [78] = {k_getdents_old, "getdents"},
    [206] = {k_io_setup, "io_setup"},
    [207] = {k_io_destroy, "io_destroy"},
    [208] = {k_io_getevents, "io_getevents"},
    [209] = {k_io_submit, "io_submit"},
    [210] = {k_io_cancel, "io_cancel"},
    [310] = {k_process_vm_readv, "process_vm_readv"},
    [311] = {k_process_vm_writev, "process_vm_writev"},
    [274] = {k_get_robust_list, "get_robust_list"},
    [314] = {k_sched_setattr, "sched_setattr"},
    [315] = {k_sched_getattr, "sched_getattr"},
    [SYS_WRITE] = {k_write, "write"},
    [SYS_PREAD64] = {k_pread64, "pread64"},
    [SYS_PWRITE64] = {k_pwrite64, "pwrite64"},
    [SYS_OPEN] = {k_open, "open"},
    [SYS_CREAT] = {k_creat, "creat"},
    [SYS_CLOSE] = {k_close, "close"},
    [SYS_STAT] = {k_stat, "stat"},
    [SYS_FSTAT] = {k_fstat, "fstat"},
    [SYS_FCHMODAT] = {k_fchmodat, "fchmodat"},
    [SYS_FCHOWNAT] = {k_fchownat, "fchownat"},
    [SYS_LSTAT] = {k_lstat, "lstat"},
    [SYS_LSEEK] = {k_lseek, "lseek"},
    [SYS_MMAP] = {k_mmap, "mmap"},
    [SYS_MREMAP] = {k_mremap, "mremap"},
    [SYS_MPROTECT] = {k_mprotect, "mprotect"},
    [SYS_MSYNC] = {k_msync, "msync"},
    [SYS_MADVISE] = {k_madvise, "madvise"},
    [64] = {k_semget, "semget"},
    [65] = {k_semop, "semop"},
    [66] = {k_semctl, "semctl"},
    [68] = {k_msgget, "msgget"},
    [69] = {k_msgsnd, "msgsnd"},
    [70] = {k_msgrcv, "msgrcv"},
    [71] = {k_msgctl, "msgctl"},
    [220] = {k_semtimedop, "semtimedop"},
    [132] = {k_utime, "utime"},
    [235] = {k_utimes, "utimes"},
    [261] = {k_futimesat, "futimesat"},
    [275] = {k_splice, "splice"},
    [276] = {k_tee, "tee"},
    [277] = {k_sync_file_range, "sync_file_range"},
    [278] = {k_vmsplice, "vmsplice"},
    [326] = {k_copy_file_range, "copy_file_range"},
    [219] = {k_restart_syscall, "restart_syscall"},
    [153] = {k_vhangup, "vhangup"},
    [272] = {k_unshare, "unshare"},
    [161] = {k_chroot, "chroot"},
    [317] = {k_seccomp, "seccomp"},
    [237] = {k_mbind, "mbind"},
    [238] = {k_set_mempolicy, "set_mempolicy"},
    [239] = {k_get_mempolicy, "get_mempolicy"},
    [322] = {k_execveat, "execveat"},
    [437] = {k_openat2, "openat2"},
    [449] = {k_futex_waitv, "futex_waitv"},
    [SYS_FSTATFS] = {k_fstatfs, "fstatfs"},
    [SYS_STATFS] = {k_statfs, "statfs"},
    [SYS_FSYNC] = {k_fsync, "fsync"},
    [SYS_CHMOD] = {k_chmod, "chmod"},
    [SYS_FCHMOD] = {k_fchmod, "fchmod"},
    [SYS_CHOWN] = {k_chown, "chown"},
    [SYS_FCHOWN] = {k_fchown, "fchown"},
    [SYS_LCHOWN] = {k_lchown, "lchown"},
    [SYS_GETRUSAGE] = {k_getrusage, "getrusage"},
    [SYS_TIMES] = {k_times, "times"},
    [SYS_MKNOD] = {k_mknod, "mknod"},
    [SYS_MKNODAT] = {k_mknodat, "mknodat"},
    [SYS_SETHOSTNAME] = {k_sethostname, "sethostname"},
    [SYS_UTIMENSAT] = {k_utimensat, "utimensat"},
    [SYS_SOCKET] = {k_socket, "socket"},
    [SYS_BIND] = {k_bind, "bind"},
    [SYS_CONNECT] = {k_connect, "connect"},
    [SYS_LISTEN] = {k_listen, "listen"},
    [SYS_ACCEPT] = {k_accept, "accept"},
    [SYS_ACCEPT4] = {k_accept4, "accept4"},
    [SYS_SENDTO] = {k_sendto, "sendto"},
    [SYS_RECVFROM] = {k_recvfrom, "recvfrom"},
    [SYS_SENDMSG] = {k_sendmsg, "sendmsg"},
    [SYS_RECVMSG] = {k_recvmsg, "recvmsg"},
    [SYS_RECVMMSG] = {k_recvmmsg, "recvmmsg"},
    [SYS_SENDMMSG] = {k_sendmmsg, "sendmmsg"},
    [SYS_SHUTDOWN] = {k_shutdown, "shutdown"},
    [SYS_GETSOCKNAME] = {k_getsockname, "getsockname"},
    [SYS_GETPEERNAME] = {k_getpeername, "getpeername"},
    [SYS_SOCKETPAIR] = {k_socketpair, "socketpair"},
    [SYS_SETSOCKOPT] = {k_setsockopt, "setsockopt"},
    [SYS_GETSOCKOPT] = {k_getsockopt, "getsockopt"},
    [SYS_CAPGET] = {k_capget, "capget"},
    [SYS_CAPSET] = {k_capset, "capset"},
    [SYS_MUNMAP] = {k_munmap, "munmap"},
    [SYS_BRK] = {k_brk, "brk"},
    [SYS_RT_SIGACTION] = {k_rt_sigaction, "rt_sigaction"},
    [SYS_RT_SIGRETURN] = {k_rt_sigreturn, "rt_sigreturn"},
    [SYS_RT_SIGPROCMASK] = {k_rt_sigprocmask, "rt_sigprocmask"},
    [SYS_PAUSE] = {k_pause, "pause"},
    [SYS_RT_SIGPENDING] = {k_rt_sigpending, "rt_sigpending"},
    [SYS_RT_SIGTIMEDWAIT] = {k_rt_sigtimedwait, "rt_sigtimedwait"},
    [SYS_RT_SIGSUSPEND] = {k_rt_sigsuspend, "rt_sigsuspend"},
    [SYS_IOCTL] = {k_ioctl, "ioctl"},
    [SYS_POLL] = {k_poll, "poll"},
    [SYS_SELECT] = {k_select, "select"},
    [SYS_NANOSLEEP] = {k_nanosleep, "nanosleep"},
    [SYS_PSELECT6] = {k_pselect6, "pselect6"},
    [SYS_PPOLL] = {k_ppoll, "ppoll"},
    [SYS_FCNTL] = {k_fcntl, "fcntl"},
    [SYS_RENAME] = {k_rename, "rename"},
    [SYS_RMDIR] = {k_rmdir, "rmdir"},
    [SYS_MKDIR] = {k_mkdir, "mkdir"},
    [SYS_UNLINK] = {k_unlink, "unlink"},
    [SYS_READV] = {k_readv, "readv"},
    [SYS_WRITEV] = {k_writev, "writev"},
    [SYS_ACCESS] = {k_access, "access"},
    [SYS_PIPE] = {k_pipe, "pipe"},
    [SYS_SCHED_YIELD] = {k_sched_yield, "sched_yield"},
    [SYS_DUP2] = {k_dup2, "dup2"},
    [SYS_DUP] = {k_dup, "dup"},
    [SYS_DUP3] = {k_dup3, "dup3"},
    [SYS_GETPID] = {k_getpid, "getpid"},
    [SYS_SENDFILE] = {k_sendfile, "sendfile"},
    [SYS_SYSINFO] = {k_sysinfo, "sysinfo"},
    [SYS_GETUID] = {k_getuid, "getuid"},
    [SYS_GETGID] = {k_getgid, "getgid"},
    [SYS_GETEUID] = {k_geteuid, "geteuid"},
    [SYS_GETEGID] = {k_getegid, "getegid"},
    [SYS_GETPPID] = {k_getppid, "getppid"},
    [SYS_SETPGID] = {k_setpgid, "setpgid"},
    [SYS_GETPGID] = {k_getpgid, "getpgid"},
    [SYS_GETPGRP] = {k_getpgrp, "getpgrp"},
    [SYS_GETSID] = {k_getsid, "getsid"},
    [SYS_SETSID] = {k_setsid, "setsid"},
    [SYS_SIGALTSTACK] = {k_sigaltstack, "sigaltstack"}, // 131
    [SYS_UMASK] = {k_umask, "umask"},
    [SYS_SETUID] = {k_setuid, "setuid"},
    [SYS_SETGID] = {k_setgid, "setgid"},
    [SYS_SETREUID] = {k_setreuid, "setreuid"},
    [SYS_SETREGID] = {k_setregid, "setregid"},
    [SYS_GETGROUPS] = {k_getgroups, "getgroups"},
    [SYS_SETGROUPS] = {k_setgroups, "setgroups"},
    [SYS_SETRESUID] = {k_setresuid, "setresuid"},
    [SYS_GETRESUID] = {k_getresuid, "getresuid"},
    [SYS_SETRESGID] = {k_setresgid, "setresgid"},
    [SYS_GETRESGID] = {k_getresgid, "getresgid"},
    [SYS_SETFSUID] = {k_setfsuid, "setfsuid"},
    [SYS_SETFSGID] = {k_setfsgid, "setfsgid"},
    [SYS_PRCTL] = {k_prctl, "prctl"},
    [SYS_KILL] = {k_kill, "kill"},
    [SYS_UNAME] = {k_uname, "uname"},
    [SYS_GETCWD] = {k_getcwd, "getcwd"},
    [SYS_CHDIR] = {k_chdir, "chdir"},
    [SYS_FCHDIR] = {k_fchdir, "fchdir"},
    [SYS_LINK] = {k_link, "link"},
    [SYS_LINKAT] = {k_linkat, "linkat"},
    [SYS_SYMLINK] = {k_symlink, "symlink"},
    [SYS_SYMLINKAT] = {k_symlinkat, "symlinkat"},
    [SYS_READLINK] = {k_readlink, "readlink"},
    [SYS_TKILL] = {k_tkill, "tkill"},
    [SYS_READLINKAT] = {k_readlinkat, "readlinkat"},
    [SYS_FACCESSAT] = {k_faccessat, "faccessat"},
    [SYS_PIPE2] = {k_pipe2, "pipe2"},
    [SYS_ARCH_PRCTL] = {k_arch_prctl, "arch_prctl"},
    [SYS_GETDENTS64] = {k_getdents64, "getdents64"},
    [SYS_SET_TID_ADDRESS] = {k_set_tid_address, "set_tid_address"},
    [SYS_CLOCK_GETTIME] = {k_clock_gettime, "clock_gettime"},
    [SYS_GETTIMEOFDAY] = {k_gettimeofday, "gettimeofday"},
    [SYS_CLOCK_GETRES] = {k_clock_getres, "clock_getres"},
    [SYS_GETITIMER] = {k_getitimer, "getitimer"},
    [SYS_ALARM] = {k_alarm, "alarm"},
    [SYS_SETITIMER] = {k_setitimer, "setitimer"},
    [222] = {k_timer_create, "timer_create"},
    [223] = {k_timer_settime, "timer_settime"},
    [224] = {k_timer_gettime, "timer_gettime"},
    [225] = {k_timer_getoverrun, "timer_getoverrun"},
    [226] = {k_timer_delete, "timer_delete"},
    [SYS_TIME] = {k_time, "time"},
    [SYS_CLOCK_SETTIME] = {k_clock_settime, "clock_settime"},
    [SYS_SETTIMEOFDAY] = {k_settimeofday, "settimeofday"},
    [SYS_ADJTIMEX] = {k_adjtimex, "adjtimex"},
    [SYS_EXIT] = {k_exit, "exit"},
    [SYS_EXIT_GROUP] = {k_exit_group, "exit_group"},
    [SYS_OPENAT] = {k_openat, "openat"},
    [SYS_MKDIRAT] = {k_mkdirat, "mkdirat"},
    [SYS_FSTATAT] = {k_fstatat, "fstatat"},
    [SYS_STATX] = {k_statx, "statx"}, // 332
    [SYS_UNLINKAT] = {k_unlinkat, "unlinkat"},
    [SYS_RENAMEAT] = {k_renameat, "renameat"},
    [27] = {k_mincore, "mincore"},
    [29] = {k_shmget, "shmget"},
    [30] = {k_shmat, "shmat"},
    [31] = {k_shmctl, "shmctl"},
    [67] = {k_shmdt, "shmdt"},
    [75] = {k_fdatasync, "fdatasync"},
    [129] = {k_rt_sigqueueinfo, "rt_sigqueueinfo"},
    [135] = {k_personality, "personality"},
    [142] = {k_sched_setparam, "sched_setparam"},
    [144] = {k_sched_setscheduler, "sched_setscheduler"},
    [146] = {k_sched_get_priority_max, "sched_get_priority_max"},
    [147] = {k_sched_get_priority_min, "sched_get_priority_min"},
    [148] = {k_sched_rr_get_interval, "sched_rr_get_interval"},
    [149] = {k_mlock, "mlock"},
    [150] = {k_mlock, "munlock"},
    [151] = {k_mlockall, "mlockall"},
    [152] = {k_munlockall, "munlockall"},
    [187] = {k_readahead, "readahead"},
    [251] = {k_ioprio_set, "ioprio_set"},
    [252] = {k_ioprio_get, "ioprio_get"},
    [295] = {k_preadv, "preadv"},
    [296] = {k_pwritev, "pwritev"},
    [297] = {k_rt_tgsigqueueinfo, "rt_tgsigqueueinfo"},
    [306] = {k_syncfs, "syncfs"},
    [316] = {k_renameat2, "renameat2"},
    [325] = {k_mlock, "mlock2"},
    [327] = {k_preadv2, "preadv2"},
    [328] = {k_pwritev2, "pwritev2"},
    [329] = {k_pkey_mprotect, "pkey_mprotect"},
    [330] = {k_pkey_alloc, "pkey_alloc"},
    [331] = {k_pkey_free, "pkey_free"},
    [425] = {k_io_uring_off, "io_uring_setup"},
    [426] = {k_io_uring_off, "io_uring_enter"},
    [427] = {k_io_uring_off, "io_uring_register"},
    [436] = {k_close_range, "close_range"},
    [444] = {k_landlock_off, "landlock_create_ruleset"},
    [445] = {k_landlock_off, "landlock_add_rule"},
    [446] = {k_landlock_off, "landlock_restrict_self"},
    [SYS_SET_ROBUST_LIST] = {k_set_robust_list, "set_robust_list"},
    [SYS_PRLIMIT64] = {k_prlimit64, "prlimit64"},
    [SYS_GETRLIMIT] = {k_getrlimit, "getrlimit"},
    [SYS_SETRLIMIT] = {k_setrlimit, "setrlimit"},
    [SYS_GETRANDOM] = {k_getrandom, "getrandom"},
    [SYS_INIT_MODULE] = {k_init_module, "init_module"},
    [SYS_DELETE_MODULE] = {k_delete_module, "delete_module"},
    [SYS_FINIT_MODULE] = {k_finit_module, "finit_module"},
    [SYS_MEMFD_CREATE] = {k_memfd_create, "memfd_create"}, // 319
    [SYS_RSEQ] = {k_rseq, "rseq"},
    [SYS_CLONE] = {k_clone, "clone"},
    [SYS_CLONE3] = {k_clone3, "clone3"},
    [SYS_FORK] = {k_fork, "fork"},
    [SYS_VFORK] = {k_vfork, "vfork"},
    [SYS_PIVOT_ROOT] = {k_pivot_root, "pivot_root"},
    [SYS_EXECVE] = {k_execve, "execve"},
    [SYS_GETTID] = {k_gettid, "gettid"},
    [SYS_WAIT4] = {k_wait4, "wait4"},
    [SYS_FLOCK] = {k_flock, "flock"},
    [SYS_KLOGCTL] = {k_klogctl, "klogctl"},
    [SYS_SETDOMAINNAME] = {k_setdomainname, "setdomainname"},
    [SYS_WAITID] = {k_waitid, "waitid"},
    [SYS_FUTEX] = {k_futex, "futex"},
    [SYS_EPOLL_WAIT] = {k_epoll_wait, "epoll_wait"},
    [SYS_EPOLL_CTL] = {k_epoll_ctl, "epoll_ctl"},
    [SYS_EPOLL_CREATE] = {k_epoll_create, "epoll_create"},
    [SYS_EPOLL_CREATE1] = {k_epoll_create1, "epoll_create1"},
    [SYS_EPOLL_PWAIT] = {k_epoll_pwait, "epoll_pwait"},
    [SYS_EPOLL_PWAIT2] = {k_epoll_pwait2, "epoll_pwait2"},
    [SYS_EVENTFD] = {k_eventfd, "eventfd"},
    [SYS_EVENTFD2] = {k_eventfd2, "eventfd2"},
    [SYS_SYNC] = {k_sync, "sync"},
    [SYS_MOUNT] = {k_mount, "mount"},
    [SYS_UMOUNT2] = {k_umount2, "umount2"},
    [SYS_REBOOT] = {k_reboot, "reboot"},
    [SYS_SWAPON] = {k_swapon, "swapon"},
    [SYS_SWAPOFF] = {k_swapoff, "swapoff"},
    [SYS_GETCPU] = {k_getcpu, "getcpu"},                                  // 309
    [SYS_MEMBARRIER] = {k_membarrier, "membarrier"},                      // 324
    [SYS_SCHED_GETAFFINITY] = {k_sched_getaffinity, "sched_getaffinity"}, // 204
    [SYS_SCHED_SETAFFINITY] = {k_sched_setaffinity, "sched_setaffinity"}, // 203
    [SYS_SCHED_GETPARAM] = {k_sched_getparam, "sched_getparam"},          // 143
    [SYS_SCHED_GETSCHEDULER] = {k_sched_getscheduler,
                                "sched_getscheduler"},              // 145
    [SYS_GETPRIORITY] = {k_getpriority, "getpriority"},             // 140
    [SYS_SETPRIORITY] = {k_setpriority, "setpriority"},             // 141
    [SYS_CLOCK_NANOSLEEP] = {k_clock_nanosleep, "clock_nanosleep"}, // 230
    [SYS_FADVISE64] = {k_fadvise64, "fadvise64"},                   // 291
    [SYS_TGKILL] = {k_tgkill, "tgkill"},                            // 234
    [SYS_SIGNALFD] = {k_signalfd, "signalfd"},
    [SYS_SIGNALFD4] = {k_signalfd4, "signalfd4"},
    [303] = {k_name_to_handle_at, "name_to_handle_at"},
    [439] = {k_faccessat, "faccessat2"},
    [452] = {k_fchmodat2, "fchmodat2"},
    [SYS_TRUNCATE] = {k_truncate, "truncate"},
    [SYS_FTRUNCATE] = {k_ftruncate, "ftruncate"},
    [SYS_FALLOCATE] = {k_fallocate, "fallocate"},
    [SYS_INOTIFY_INIT] = {k_inotify_init, "inotify_init"},
    [SYS_INOTIFY_ADD_WATCH] = {k_inotify_add_watch, "inotify_add_watch"},
    [SYS_INOTIFY_RM_WATCH] = {k_inotify_rm_watch, "inotify_rm_watch"},
    [SYS_INOTIFY_INIT1] = {k_inotify_init1, "inotify_init1"},
    [SYS_PIDFD_OPEN] = {k_pidfd_open, "pidfd_open"},
    [SYS_TIMERFD_CREATE] = {k_timerfd_create, "timerfd_create"},
    [SYS_TIMERFD_SETTIME] = {k_timerfd_settime, "timerfd_settime"},
    [SYS_TIMERFD_GETTIME] = {k_timerfd_gettime, "timerfd_gettime"},
    [SYS_SETXATTR] = {k_xattr_notsup, "setxattr"},
    [SYS_LSETXATTR] = {k_xattr_notsup, "lsetxattr"},
    [SYS_FSETXATTR] = {k_xattr_notsup, "fsetxattr"},
    [SYS_GETXATTR] = {k_xattr_notsup, "getxattr"},
    [SYS_LGETXATTR] = {k_xattr_notsup, "lgetxattr"},
    [SYS_FGETXATTR] = {k_xattr_notsup, "fgetxattr"},
    [SYS_LISTXATTR] = {k_xattr_notsup, "listxattr"},
    [SYS_LLISTXATTR] = {k_xattr_notsup, "llistxattr"},
    [SYS_FLISTXATTR] = {k_xattr_notsup, "flistxattr"},
    [SYS_REMOVEXATTR] = {k_xattr_notsup, "removexattr"},
    [SYS_LREMOVEXATTR] = {k_xattr_notsup, "lremovexattr"},
    [SYS_FREMOVXATTR] = {k_xattr_notsup, "fremovexattr"},
};
#define LINUX_TABLE_N ((int)ARRAY_SIZE(linux_table))

static const syscall_entry_t aurora_table[] = {
    [ASYS_SPAWN - ASYS_BASE] = {a_spawn, "asys_spawn"},
    [ASYS_WAITPID - ASYS_BASE] = {a_waitpid, "asys_waitpid"},
    [ASYS_SPAWN_ARGS - ASYS_BASE] = {a_spawn_args, "asys_spawn_args"},
    [ASYS_SPAWN_ARGS_FDS -
        ASYS_BASE] = {a_spawn_args_fds, "asys_spawn_args_fds"},
    [ASYS_GET_TASK_ID - ASYS_BASE] = {a_get_task_id, "asys_get_task_id"},
    [ASYS_READDIR_LEGACY - ASYS_BASE] = {a_readdir_legacy, "asys_readdir"},

    [ASYS_WIN_CREATE - ASYS_BASE] = {a_win_create, "asys_win_create"},
    [ASYS_WIN_DESTROY - ASYS_BASE] = {a_win_destroy, "asys_win_destroy"},
    [ASYS_WIN_BLIT - ASYS_BASE] = {a_win_blit, "asys_win_blit"},
    [ASYS_WIN_POLL_EVENT -
        ASYS_BASE] = {a_win_poll_event, "asys_win_poll_event"},
    [ASYS_WIN_REGISTER_CONSOLE -
        ASYS_BASE] = {a_win_register_console, "asys_win_register_console"},
    [ASYS_WIN_SET_ICON - ASYS_BASE] = {a_win_set_icon, "asys_win_set_icon"},
    [ASYS_THEME_GET - ASYS_BASE] = {a_theme_get, "asys_theme_get"},
    [ASYS_THEME_SET - ASYS_BASE] = {a_theme_set, "asys_theme_set"},
    [ASYS_WALLPAPER_SET - ASYS_BASE] = {a_wallpaper_set, "asys_wallpaper_set"},
    [ASYS_WALLPAPER_GET - ASYS_BASE] = {a_wallpaper_get, "asys_wallpaper_get"},
    [ASYS_LOCK_RELEASE - ASYS_BASE] = {a_lock_release, "asys_lock_release"},
    [ASYS_WIN_SET_MENU - ASYS_BASE] = {a_win_set_menu, "asys_win_set_menu"},
    [ASYS_CLIP_SET - ASYS_BASE] = {a_clip_set, "asys_clip_set"},
    [ASYS_DESKTOP_SET - ASYS_BASE] = {a_desktop_set, "asys_desktop_set"},
    [ASYS_DESKTOP_POLL - ASYS_BASE] = {a_desktop_poll, "asys_desktop_poll"},
    [ASYS_CLIP_GET - ASYS_BASE] = {a_clip_get, "asys_clip_get"},
    [ASYS_NOTIFY - ASYS_BASE] = {a_notify, "asys_notify"},
    [ASYS_SYSINFO - ASYS_BASE] = {a_sysinfo, "asys_sysinfo"},
    [ASYS_PROCLIST - ASYS_BASE] = {a_proclist, "asys_proclist"},
    [ASYS_SCREEN_SIZE - ASYS_BASE] = {a_screen_size, "asys_screen_size"},
    [ASYS_WIN_SET_RAW_INPUT -
        ASYS_BASE] = {a_win_set_raw_input, "asys_win_set_raw_input"},
    [ASYS_WIN_CREATE_EX - ASYS_BASE] = {a_win_create_ex, "asys_win_create_ex"},
    [ASYS_WIN_SET_TITLE - ASYS_BASE] = {a_win_set_title, "asys_win_set_title"},
    [ASYS_WIN_SET_STATE - ASYS_BASE] = {a_win_set_state, "asys_win_set_state"},
    [ASYS_DOCK_PIN - ASYS_BASE] = {a_dock_pin, "asys_dock_pin"},
    [ASYS_DOCK_POLL_LAUNCH - ASYS_BASE] = {a_dock_poll_launch,
                                           "asys_dock_poll_launch"},
    [ASYS_WIN_SET_APP_ID - ASYS_BASE] = {a_win_set_app_id,
                                         "asys_win_set_app_id"},
    [ASYS_WIN_BEGIN_GRAB - ASYS_BASE] = {a_win_begin_grab,
                                         "asys_win_begin_grab"},
    [ASYS_WIN_RESIZE - ASYS_BASE] = {a_win_resize, "asys_win_resize"},
    [ASYS_WIN_SET_CURSOR - ASYS_BASE] = {a_win_set_cursor,
                                         "asys_win_set_cursor"},
    [ASYS_IPC_SEND - ASYS_BASE] = {a_ipc_send, "asys_ipc_send"},
    [ASYS_IPC_RECV - ASYS_BASE] = {a_ipc_recv, "asys_ipc_recv"},
    [ASYS_GET_SERVICE_ID -
        ASYS_BASE] = {a_get_service_id, "asys_get_service_id"},
    [ASYS_VM_DEBUG_INFO - ASYS_BASE] = {a_vm_debug_info, "asys_vm_debug_info"},
    [ASYS_FS_CHECK - ASYS_BASE] = {a_fs_check, "asys_fs_check"},
    [ASYS_PRINT - ASYS_BASE] = {a_print, "asys_print"},
    [ASYS_AUR_INFO - ASYS_BASE] = {a_aur_info, "asys_aur_info"},
};
#define AURORA_TABLE_N ((int)ARRAY_SIZE(aurora_table))

// Traza de syscalls por nombre de proceso (depuracion). Se activa escribiendo
// "strace=NOMBRE" en /dev/kmsg y se desactiva con "strace=".
char g_strace_comm[32];

// Anillo de las ultimas syscalls por proceso (indexado por pid, 64
// anillos; sin ruido: epoll/futex/gettid/reloj): diagnostico de caidas, se vuelca con [LASTSYS].
#define SYSRING_N 160
typedef struct {
  uint32_t owner; // pid
  uint32_t pos;
  struct {
    uint16_t num;
    uint16_t tid;
    uint64_t a1, a2, a3;
    int64_t ret;
    char path[40];
  } e[SYSRING_N];
} sysring_t;
static sysring_t g_sysring[64];

static void strace_path(uint64_t num, uint64_t a1, uint64_t a2, char *out,
                        size_t n) {
  out[0] = 0;
  uint64_t p = 0;
  switch (num) {
  case 2: case 4: case 6: case 21: case 89: case 80: case 82: case 83:
  case 84: case 87: case 76:
    p = a1;
    break;
  case 257: case 262: case 267: case 269: case 332: case 258: case 259:
    p = a2;
    break;
  default:
    return;
  }
  if (p && p < USER_LIMIT)
    (void)strncpy_from_user(out, (const char *)p, n);
  out[n - 1] = 0;
}

// Vuelca las ultimas syscalls del hilo actual y la linea de comandos de su
// proceso (se llama desde el fallo de pagina fatal).
void sysring_dump_current(void) {
  task_t *t = sched_current();
  process_t *p = process_current();
  if (!t || !p)
    return;
  char cl[200];
  size_t o = 0;
  for (int i = 0; i < p->argc && i < PROCESS_ARGV_MAX && p->argv[i]; i++) {
    size_t n = strlen(p->argv[i]);
    if (o + n + 2 >= sizeof(cl))
      break;
    memcpy(cl + o, p->argv[i], n);
    o += n;
    cl[o++] = ' ';
  }
  cl[o] = 0;
  LOG_ERR("[LASTSYS] pid=%u tid=%u cmd: %s", p->pid, t->id, cl);
  sysring_t *r = &g_sysring[p->pid & 63];
  if (r->owner != p->pid)
    return;
  for (uint32_t k = 0; k < SYSRING_N; k++) {
    uint32_t i = (r->pos + k) % SYSRING_N;
    if (r->pos < SYSRING_N && i >= r->pos)
      continue;
    uint16_t n = r->e[i].num;
    LOG_ERR("[LASTSYS] t%u %s(%u) a=%lx,%lx,%lx -> %ld %s", r->e[i].tid,
            n < (uint64_t)LINUX_TABLE_N && linux_table[n].name ? linux_table[n].name : "?",
            n, (unsigned long)r->e[i].a1, (unsigned long)r->e[i].a2,
            (unsigned long)r->e[i].a3, (long)r->e[i].ret, r->e[i].path);
  }
}

// Volcado de los primeros bytes de un sendmsg/recvmsg trazado: con Wayland son
// las cabeceras (id de objeto, tam<<16|opcode) de los primeros mensajes.
static void strace_msg_dump(const char *what, uint64_t msg, int64_t ret) {
  static int budget = 600;
  if (budget <= 0 || ret <= 0 || !msg || msg >= USER_LIMIT)
    return;
  uint64_t hdr[7];
  if (copy_from_user(hdr, (const void *)msg, sizeof(hdr)) < 0)
    return;
  uint64_t iov = hdr[2], iovlen = hdr[3];
  if (!iovlen || !iov || iov >= USER_LIMIT)
    return;
  uint64_t ent[2];
  if (copy_from_user(ent, (const void *)iov, sizeof(ent)) < 0 || !ent[0] || ent[0] >= USER_LIMIT)
    return;
  uint32_t w[12] = {0};
  size_t n = ent[1] < sizeof(w) ? ent[1] : sizeof(w);
  if ((int64_t)n > ret)
    n = (size_t)ret;
  if (copy_from_user(w, (const void *)ent[0], n) < 0)
    return;
  budget--;
  LOG_INFO("[STRACE-MSG] %s ret=%ld iov=%lu ctl=%lu: %x %x %x %x %x %x %x %x", what, (long)ret,
           (unsigned long)iovlen, (unsigned long)hdr[5], w[0], w[1], w[2], w[3], w[4], w[5],
           w[6], w[7]);
}

// Perfil de syscalls (/proc/aurora-prof): ciclos TSC y llamadas por numero.
// Incluye el tiempo bloqueado (read de un pipe vacio, futex...).
#define PROF_NSYS 512
// Por CPU: con contadores comunes, dos CPUs en syscalls a la vez se quitaban la
// linea de cache la una a la otra en cada llamada.
struct prof_sys {
  uint64_t cyc, cnt;
};
static struct prof_sys *g_prof_sys[MAX_CPUS];

static void prof_sys_init(int cpu) {
  if (!g_prof_sys[cpu])
    g_prof_sys[cpu] = kzalloc(PROF_NSYS * sizeof(struct prof_sys));
}

uint64_t prof_sys_read(int n, uint64_t *cyc) {
  uint64_t cnt = 0, c = 0;
  for (int i = 0; i < MAX_CPUS && n >= 0 && n < PROF_NSYS; i++) {
    if (!g_prof_sys[i])
      continue;
    cnt += g_prof_sys[i][n].cnt;
    c += g_prof_sys[i][n].cyc;
  }
  if (cyc)
    *cyc = c;
  return cnt;
}

static inline uint64_t prof_rdtsc(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}

// [flight] Anota en el registrador de vuelo las syscalls que importan al
// diagnosticar la GPU: ioctls DRM, y en procesos que ya usaron la GPU, su
// mmap/munmap/mprotect/close, ademas de fork/exec/exit de cualquiera.
// Devuelve 1 si hay que anotar tambien el retorno.
static int flight_sys_enter(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3) {
  process_t *p = process_current();
  int pid = p ? (int)p->pid : 0;
  switch ((int)num) {
  case SYS_IOCTL:
    if (((a2 >> 8) & 0xff) == 'd') {
      flight_mark_gpu_pid(pid);
      flight_rec("ioctl-drm", a1, a2, a3);
      return 1;
    }
    return 0;
  case SYS_MMAP:
  case SYS_MUNMAP:
  case SYS_MPROTECT:
  case SYS_CLOSE:
    if (flight_is_gpu_pid(pid)) {
      flight_rec(num == SYS_MMAP ? "mmap" : num == SYS_MUNMAP ? "munmap" : num == SYS_CLOSE ? "close" : "mprotect", a1, a2, a3);
      return num == SYS_MMAP;
    }
    return 0;
  case SYS_FORK:
  case SYS_VFORK:
  case SYS_CLONE:
  case SYS_EXECVE:
  case SYS_EXIT:
  case SYS_EXIT_GROUP:
    flight_rec(num == SYS_EXECVE ? "execve" : num == SYS_EXIT || num == SYS_EXIT_GROUP ? "exit" : "fork/clone", a1, a2, a3);
    return 1;
  default:
    return 0;
  }
}

uint64_t syscall_handler_c(registers_t *regs) {
  uint64_t num = regs->rax;
  uint64_t arg1 = regs->rdi;
  uint64_t arg2 = regs->rsi;
  uint64_t arg3 = regs->rdx;
  uint64_t arg4 = regs->r10;
  uint64_t arg5 = regs->r8;

  task_t *cur = sched_current();

  // [S7] seccomp: antes de nada, incluso para syscalls que no existen.
  {
    process_t *sp = cur ? (process_t *)cur->proc : NULL;
    if (sp && sp->seccomp_mode) {
      uint64_t sa[6] = {arg1, arg2, arg3, arg4, arg5, regs->r9};
      int trap = 0;
      uint32_t sdata = 0;
      int64_t sr = seccomp_check(sp, regs, num, sa, &trap, &sdata);
      if (sr != 0) {
        if (sr == INT64_MIN) {
          LOG_WARN("[SECCOMP] PID=%u (%s) syscall %lu no permitida: proceso terminado",
                   sp->pid, sp->name, (unsigned long)num);
          sp->term_signal = 31; // SIGSYS
          process_exit_group_current(128 + 31);
        }
        registers_t *sv = cur->syscall_regs;
        cur->syscall_regs = regs;
        // SECCOMP_RET_TRAP: como Linux (syscall_rollback), el contexto que ve el
        // manejador lleva el numero de la syscall en rax; Chromium comprueba que
        // coincide con si_syscall. El manejador pone ahi el resultado.
        regs->rax = trap ? num : (uint64_t)sr;
        if (trap)
          signal_raise_sigsys(regs->rip, (int)num, sdata);
        signal_check_pending();
        cur->syscall_regs = sv;
        return regs->rax;
      }
    }
  }

  syscall_fn_t fn = NULL;
  if (num < (uint64_t)LINUX_TABLE_N) {
    fn = linux_table[num].fn;
  } else if (num >= ASYS_BASE && num < ASYS_MAX) {
    int idx = (int)(num - ASYS_BASE);
    if (idx < AURORA_TABLE_N)
      fn = aurora_table[idx].fn;
  }

  if (!fn) {
    // [DEBUG] Loguear solo en el primer hit por syscall.
    static uint8_t seen[512] = {0};
    if (num < 512 && !seen[num]) {
      seen[num] = 1;
      LOG_ERR("[SYSCALL-GAP] num=%lu (0x%lx) pid=%u comm=%s",
              (unsigned long)num, (unsigned long)num,
              process_current() ? process_current()->pid : 0,
              process_current() ? process_current()->name : "?");
    }
    return err(ENOSYS);
  }

  registers_t *saved = cur ? cur->syscall_regs : NULL;
  if (cur)
    cur->syscall_regs = regs;

  char tr_path[160];
  int tracing = 0;
  if (g_strace_comm[0] && process_current() &&
      strcmp(process_current()->name, g_strace_comm) == 0) {
    tracing = 1;
    strace_path(num, arg1, arg2, tr_path, sizeof(tr_path));
    if (num == 1 && (arg1 == 1 || arg1 == 2) && arg2 && arg2 < USER_LIMIT) {
      // write a stdout/stderr: texto (para ver los mensajes de error antes
      // de que el proceso aborte).
      size_t wn = arg3 < sizeof(tr_path) - 1 ? (size_t)arg3 : sizeof(tr_path) - 1;
      if (copy_from_user(tr_path, (const void *)arg2, wn) == 0) {
        for (size_t i = 0; i < wn; i++)
          if (tr_path[i] < 32 || tr_path[i] > 126)
            tr_path[i] = ' ';
        tr_path[wn] = 0;
      } else {
        tr_path[0] = 0;
      }
    }
  }

  int pc_entry = cur ? cur->preempt_count : 0;
  uint64_t prof_t0 = prof_rdtsc();
  int fl = flight_sys_enter(num, arg1, arg2, arg3);
  uint64_t ret = (uint64_t)fn(arg1, arg2, arg3, arg4, arg5);
  if (fl)
    flight_rec("sys-ret", num, ret, 0);
  if (num < PROF_NSYS) {
    struct prof_sys *ps = g_prof_sys[smp_processor_id()];
    if (ps) {
      ps[num].cyc += prof_rdtsc() - prof_t0;
      ps[num].cnt++;
    }
  }
  if (cur && cur->preempt_count != pc_entry) {
    // Una syscall no puede volver con la expulsion cambiada: lo corregimos y
    // decimos cual es (solo la primera vez por numero).
    static uint8_t pc_seen[512];
    if (num < 512 && !pc_seen[num]) {
      pc_seen[num] = 1;
      LOG_WARN("[PREEMPT] syscall %lu dejo preempt_count %d -> %d",
               (unsigned long)num, pc_entry, cur->preempt_count);
    }
    sched_preempt_fix(pc_entry, "syscall");
  }

  if (cur && cur->proc && num != 232 && num != 186 && num != 202 &&
      num != 228 && num != 230 && num != 7 && num != 23 && num != 35) {
    // Anillo de las ultimas syscalls (se vuelca si el proceso muere con SIGSEGV).
    uint32_t rpid = ((process_t *)cur->proc)->pid;
    sysring_t *r = &g_sysring[rpid & 63];
    if (r->owner != rpid) {
      r->owner = rpid;
      r->pos = 0;
    }
    uint32_t sp = r->pos++ % SYSRING_N;
    r->e[sp].num = (uint16_t)num;
    r->e[sp].tid = (uint16_t)cur->id;
    r->e[sp].a1 = arg1;
    r->e[sp].a2 = arg2;
    r->e[sp].a3 = arg3;
    r->e[sp].ret = (int64_t)ret;
    r->e[sp].path[0] = 0;
    switch (num) {
    case 2: case 4: case 6: case 21: case 89: case 59: case 257: case 262:
    case 267: case 332: {
      uint64_t pp = (num == 257 || num == 262 || num == 267 || num == 332)
                        ? arg2
                        : arg1;
      char tmp[128];
      if (pp && pp < USER_LIMIT &&
          strncpy_from_user(tmp, (const char *)pp, sizeof(tmp)) >= 0) {
        tmp[sizeof(tmp) - 1] = 0;
        size_t l = strlen(tmp);
        size_t off = l > 39 ? l - 39 : 0;
        memcpy(r->e[sp].path, tmp + off, l - off + 1);
      }
      break;
    }
    default:
      break;
    }
  }

  if (tracing && (num == 46 || num == 47))
    strace_msg_dump(num == 46 ? "sendmsg" : "recvmsg", arg2, (int64_t)ret);
  if (tracing)
    LOG_INFO("[STRACE] %s(%lu) a=%lx,%lx,%lx '%s' -> %ld", linux_table[num < (uint64_t)LINUX_TABLE_N ? num : 0].name ? linux_table[num < (uint64_t)LINUX_TABLE_N ? num : 0].name : "?", (unsigned long)num, (unsigned long)arg1, (unsigned long)arg2, (unsigned long)arg3, tr_path, (long)ret);

  // Publicar el valor de retorno en el trap frame ANTES de la entrega
  // de señales, para que el ucontext que construyamos capture el rax
  // correcto (valor de retorno de la syscall).
  regs->rax = ret;

  if (cur)
    rseq_exit_to_user(cur, regs);
  signal_check_pending();

  if (cur)
    cur->syscall_regs = saved;

  // [DIAG] Retornos negativos: solo logueamos los "interesantes".
  // openat/stat/readlink ENOENT son sondas normales de git/coreutils
  // (buscan loose objects, dotfiles opcionales, ...). Los EAGAIN de
  // lecturas no bloqueantes también son resultados normales del polling.
  // Evitamos ambos en el log caliente: LOG_INFO coge el spinlock global de
  // klog con IRQs off y puede retrasar el procesamiento RX de la NIC.
  int boring_enoent = 0;
  if ((int64_t)ret == -2 /* ENOENT */) {
    switch ((int)num) {
    case SYS_OPENAT:
    case SYS_OPEN:
    case SYS_FSTATAT:
    case SYS_STATX:
    case SYS_READLINK:
    case SYS_READLINKAT:
    case SYS_ACCESS:
    case SYS_FACCESSAT:
      boring_enoent = 1;
      break;
    }
  }
  // Errores que Linux tambien devuelve a diario y que los programas
  // esperan (Wine los provoca a miles al arrancar): readlink de algo que no
  // es enlace (EINVAL), xattr sin soporte (EOPNOTSUPP/ENODATA), ioctl de
  // terminal sobre lo que no lo es (ENOTTY), close(-1) (EBADF), kill a un
  // pid que ya no existe (ESRCH). Cada linea por serie cuesta ~3 ms: con
  // ellas Wine tardaba decenas de segundos mas en abrir una ventana.
  {
    int64_t r = (int64_t)ret;
    if (((num == SYS_READLINK || num == SYS_READLINKAT) && r == -22) ||
        (num >= 188 && num <= 199 && (r == -95 || r == -61)) ||
        (num == SYS_IOCTL && r == -25) || (num == SYS_CLOSE && r == -9) ||
        (num == SYS_KILL && r == -3) ||
        // rt_sigreturn devuelve el rax restaurado del contexto: no es error.
        num == SYS_RT_SIGRETURN ||
        // futex: plazo vencido / valor cambiado son resultados normales.
        (num == SYS_FUTEX && (r == -110 || r == -11)) ||
        // mmap con pista alta: Wine sondea el tope del espacio de usuario.
        (num == SYS_MMAP && r == -22 && arg1 >= 0x800000000000ULL) ||
        // pread/read sobre un directorio (EISDIR): sondas de existencia.
        ((num == SYS_PREAD64 || num == SYS_READ) && r == -21) ||
        // read de /dev/kmsg adelantado por el registro (EPIPE): anotarlo escribe
        // en el propio registro y dmesg no terminaba nunca.
        (num == SYS_READ && r == -32))
      boring_enoent = 1;
  }
  int expected_would_block = 0;
  if ((int64_t)ret == -11 /* EAGAIN */) {
    switch ((int)num) {
    case SYS_READ:
    case SYS_READV:
    case SYS_RECVFROM:
    case SYS_RECVMSG:
      expected_would_block = 1;
      break;
    }
  }
  if (num == SYS_PIPE || num == SYS_PIPE2) {
    LOG_TRACE("[SYSCALL-PIPE] num=%lu a1=%p a2=%lx ret=%ld", (unsigned long)num,
              (void *)arg1, (unsigned long)arg2, (long)ret);
  } else if (!boring_enoent && !expected_would_block && (int64_t)ret < 0 &&
             (int64_t)ret > -4096 && (int64_t)ret != -4 /* EINTR: ruido */) {
    LOG_INFO("[SYSCALL-ERR] num=%lu ret=%ld a1=%lx a2=%lx a3=%lx a4=%lx",
             (unsigned long)num, (long)ret, (unsigned long)arg1,
             (unsigned long)arg2, (unsigned long)arg3, (unsigned long)arg4);
  }

  // Devolvemos regs->rax (que pudo cambiar si k_rt_sigreturn restauró
  // un rax distinto). El asm lo escribirá en [frame+0x70].
  return regs->rax;
}