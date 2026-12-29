// kernel/syscall.h
#ifndef SYSCALL_H
#define SYSCALL_H

#include "idt.h"
#include <stdint.h>

// ===========================================================================
// ABI doble.
//
//  - Rango 0..500       : números exactos de Linux x86_64. Toda syscall
//                         que musl/los programas de Linux esperan va aquí.
//  - Rango 0x1000..     : Aurora-only. Window server, IPC, service registry
//                         y spawn (no hay clone todavía).
//
// El dispatcher en syscall.c decide por rango.
// ===========================================================================

// ---- Linux ABI (no tocar los números) ----
#define SYS_READ 0
#define SYS_WRITE 1
#define SYS_OPEN 2
#define SYS_CLOSE 3
#define SYS_STAT 4
#define SYS_FSTAT 5
#define SYS_LSTAT 6
#define SYS_POLL 7
#define SYS_LSEEK 8
#define SYS_MMAP 9
#define SYS_MPROTECT 10
#define SYS_MUNMAP 11
#define SYS_BRK 12
#define SYS_RT_SIGACTION 13
#define SYS_RT_SIGPROCMASK 14
#define SYS_PAUSE 34
#define SYS_RT_SIGPENDING 127
#define SYS_RT_SIGTIMEDWAIT 128
#define SYS_RT_SIGSUSPEND 130
#define SYS_RT_SIGRETURN 15
#define SYS_IOCTL 16
#define SYS_PREAD64 17
#define SYS_PWRITE64 18
#define SYS_READV 19
#define SYS_WRITEV 20
#define SYS_ACCESS 21
#define SYS_PIPE 22
#define SYS_SELECT 23
#define SYS_SCHED_YIELD 24
#define SYS_MREMAP 25
#define SYS_MSYNC 26
#define SYS_MADVISE 28
#define SYS_DUP 32
#define SYS_DUP2 33
#define SYS_NANOSLEEP 35
#define SYS_GETITIMER 36
#define SYS_ALARM 37
#define SYS_SETITIMER 38
#define SYS_GETPID 39
#define SYS_SENDFILE 40
#define SYS_SOCKET 41
#define SYS_CONNECT 42
#define SYS_ACCEPT 43
#define SYS_SENDTO 44
#define SYS_RECVFROM 45
#define SYS_SENDMSG 46
#define SYS_RECVMSG 47
#define SYS_SHUTDOWN 48
#define SYS_BIND 49
#define SYS_LISTEN 50
#define SYS_GETSOCKNAME 51
#define SYS_GETPEERNAME 52
#define SYS_SOCKETPAIR 53
#define SYS_SETSOCKOPT 54
#define SYS_GETSOCKOPT 55
#define SYS_CLONE 56
#define SYS_FORK 57
#define SYS_VFORK 58
#define SYS_EXECVE 59
#define SYS_EXIT 60
#define SYS_WAIT4 61
#define SYS_KILL 62
#define SYS_UNAME 63
#define SYS_FCNTL 72
#define SYS_FLOCK 73
#define SYS_FSYNC 74
#define SYS_GETCWD 79
#define SYS_CHDIR 80
#define SYS_FCHDIR 81
#define SYS_RENAME 82
#define SYS_CREAT 85
#define SYS_MKDIR 83
#define SYS_RMDIR 84
#define SYS_LINK 86
#define SYS_UNLINK 87
#define SYS_SYMLINK 88
#define SYS_READLINK 89
#define SYS_CHMOD 90
#define SYS_FCHMOD 91
#define SYS_CHOWN 92
#define SYS_FCHOWNAT 260
#define SYS_FCHOWN 93
#define SYS_LCHOWN 94
#define SYS_UMASK 95
#define SYS_GETTIMEOFDAY 96
#define SYS_GETRLIMIT 97
#define SYS_GETRUSAGE 98
#define SYS_SYSINFO 99
#define SYS_TIMES 100
#define SYS_GETUID 102
#define SYS_KLOGCTL 103
#define SYS_GETGID 104
#define SYS_SETUID 105
#define SYS_SETGID 106
#define SYS_GETEUID 107
#define SYS_GETEGID 108
#define SYS_SETPGID 109
#define SYS_GETPPID 110
#define SYS_GETPGRP 111
#define SYS_SETSID 112
#define SYS_SETREUID 113
#define SYS_SETREGID 114
#define SYS_GETGROUPS 115
#define SYS_SETGROUPS 116
#define SYS_SETRESUID 117
#define SYS_GETRESUID 118
#define SYS_SETRESGID 119
#define SYS_GETRESGID 120
#define SYS_GETPGID 121
#define SYS_SETFSUID 122
#define SYS_SETFSGID 123
#define SYS_GETSID 124
#define SYS_CAPGET 125
#define SYS_CAPSET 126
#define SYS_SIGALTSTACK 131
#define SYS_MKNOD 133
#define SYS_STATFS 137
#define SYS_FSTATFS 138
#define SYS_GETPRIORITY 140
#define SYS_SETPRIORITY 141
#define SYS_SCHED_GETPARAM 143
#define SYS_SCHED_GETSCHEDULER 145
#define SYS_PIVOT_ROOT 155
#define SYS_PRCTL 157
#define SYS_ARCH_PRCTL 158
#define SYS_ADJTIMEX 159
#define SYS_SETRLIMIT 160
#define SYS_SYNC 162
#define SYS_MOUNT 165
#define SYS_UMOUNT2 166
#define SYS_SETTIMEOFDAY 164
#define SYS_SWAPON 167
#define SYS_SWAPOFF 168
#define SYS_REBOOT 169
#define SYS_SETHOSTNAME 170
#define SYS_SETDOMAINNAME 171
#define SYS_GETTID 186
#define SYS_SETXATTR 188
#define SYS_LSETXATTR 189
#define SYS_FSETXATTR 190
#define SYS_GETXATTR 191
#define SYS_LGETXATTR 192
#define SYS_FGETXATTR 193
#define SYS_LISTXATTR 194
#define SYS_LLISTXATTR 195
#define SYS_FLISTXATTR 196
#define SYS_REMOVEXATTR 197
#define SYS_LREMOVEXATTR 198
#define SYS_FREMOVXATTR 199
#define SYS_TKILL 200
#define SYS_TIME 201
#define SYS_FUTEX 202
#define SYS_SCHED_SETAFFINITY 203
#define SYS_SCHED_GETAFFINITY 204
#define SYS_EPOLL_CREATE 213
#define SYS_GETDENTS64 217
#define SYS_SET_TID_ADDRESS 218
#define SYS_FADVISE64 221
#define SYS_CLOCK_SETTIME 227
#define SYS_CLOCK_GETTIME 228
#define SYS_CLOCK_GETRES 229
#define SYS_CLOCK_NANOSLEEP 230
#define SYS_EXIT_GROUP 231
#define SYS_EPOLL_WAIT 232
#define SYS_EPOLL_CTL 233
#define SYS_TGKILL 234
#define SYS_WAITID 247
#define SYS_OPENAT 257
#define SYS_MKDIRAT 258
#define SYS_MKNODAT 259
#define SYS_FSTATAT 262
#define SYS_UNLINKAT 263
#define SYS_RENAMEAT 264
#define SYS_LINKAT 265
#define SYS_SYMLINKAT 266
#define SYS_READLINKAT 267
#define SYS_FCHOWNAT 260
#define SYS_FCHMODAT 268
#define SYS_FACCESSAT 269
#define SYS_PSELECT6 270
#define SYS_PPOLL 271
#define SYS_SET_ROBUST_LIST 273
#define SYS_UTIMENSAT 280
#define SYS_EPOLL_PWAIT 281
#define SYS_SIGNALFD 282
#define SYS_EVENTFD 284
#define SYS_ACCEPT4 288
#define SYS_SIGNALFD4 289
#define SYS_TRUNCATE 76
#define SYS_FTRUNCATE 77
#define SYS_FALLOCATE 285
#define SYS_INOTIFY_INIT 253
#define SYS_INOTIFY_ADD_WATCH 254
#define SYS_INOTIFY_RM_WATCH 255
#define SYS_INOTIFY_INIT1 294
#define SYS_PIDFD_OPEN 434
#define SYS_TIMERFD_CREATE 283
#define SYS_TIMERFD_SETTIME 286
#define SYS_TIMERFD_GETTIME 287
#define SYS_EVENTFD2 290
#define SYS_EPOLL_CREATE1 291
#define SYS_DUP3 292
#define SYS_PIPE2 293
#define SYS_RECVMMSG 299
#define SYS_PRLIMIT64 302
#define SYS_SENDMMSG 307
#define SYS_GETCPU 309
#define SYS_GETRANDOM 318
#define SYS_INIT_MODULE 175
#define SYS_DELETE_MODULE 176
#define SYS_FINIT_MODULE 313
#define SYS_MEMFD_CREATE 319
#define SYS_MEMBARRIER 324
#define SYS_STATX 332
#define SYS_RSEQ 334
#define SYS_CLONE3 435
#define SYS_EPOLL_PWAIT2 441

#define FD_CLOEXEC 1
#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_DUPFD_CLOEXEC 1030

#define CLONE_PIDFD 0x00001000ULL
#define CLONE_INTO_CGROUP 0x200000000ULL

// ---- Aurora-only ----
#define ASYS_BASE 0x1000

#define ASYS_SPAWN (ASYS_BASE + 0x00)
#define ASYS_WAITPID (ASYS_BASE + 0x01)
#define ASYS_SPAWN_ARGS (ASYS_BASE + 0x02)
#define ASYS_SPAWN_ARGS_FDS (ASYS_BASE + 0x03)
#define ASYS_GET_TASK_ID (ASYS_BASE + 0x04)
#define ASYS_READDIR_LEGACY (ASYS_BASE + 0x05)
#define ASYS_WIN_CREATE (ASYS_BASE + 0x10)
#define ASYS_WIN_DESTROY (ASYS_BASE + 0x11)
#define ASYS_WIN_BLIT (ASYS_BASE + 0x12)
#define ASYS_WIN_POLL_EVENT (ASYS_BASE + 0x13)
#define ASYS_WIN_REGISTER_CONSOLE (ASYS_BASE + 0x14)
#define ASYS_WIN_SET_ICON (ASYS_BASE + 0x15)
#define ASYS_THEME_GET (ASYS_BASE + 0x70)
#define ASYS_SYSINFO (ASYS_BASE + 0x71)
#define ASYS_PROCLIST (ASYS_BASE + 0x72)
#define ASYS_SCREEN_SIZE (ASYS_BASE + 0x73) /* (ancho << 16) | alto */
#define ASYS_THEME_SET (ASYS_BASE + 0x74)   /* a1: 1 = claro, 0 = oscuro */
#define ASYS_WALLPAPER_SET (ASYS_BASE + 0x75) /* a1: ruta BMP o 0 = del modo */
#define ASYS_WALLPAPER_GET (ASYS_BASE + 0x76) /* a1: buf, a2: tam -> ruta o "" */
#define ASYS_WIN_SET_MENU (ASYS_BASE + 0x77) /* a1: win, a2: MENU_CAP_* */
#define ASYS_CLIP_SET (ASYS_BASE + 0x78) /* a1: texto, a2: bytes -> generación */
#define ASYS_NOTIFY (ASYS_BASE + 0x7A) /* a1: título, a2: cuerpo, a3: icono BMP o 0 */
#define ASYS_DESKTOP_SET (ASYS_BASE + 0x7C)  /* capa ARGB de iconos del escritorio */
#define ASYS_DESKTOP_POLL (ASYS_BASE + 0x7D) /* clic sobre el fondo: kind<<28|x<<14|y */
#define ASYS_LOCK_RELEASE (ASYS_BASE + 0x7B) /* init: no habra pantalla de bloqueo */
#define ASYS_CLIP_GET (ASYS_BASE + 0x79) /* a1: buf, a2: tam, a3: &gen -> bytes totales */
#define ASYS_WIN_SET_RAW_INPUT (ASYS_BASE + 0x16)
#define ASYS_WIN_CREATE_EX (ASYS_BASE + 0x17)
#define ASYS_WIN_SET_TITLE (ASYS_BASE + 0x18)
#define ASYS_WIN_SET_STATE (ASYS_BASE + 0x19)
#define ASYS_DOCK_PIN (ASYS_BASE + 0x1A)
#define ASYS_DOCK_POLL_LAUNCH (ASYS_BASE + 0x1B)
#define ASYS_WIN_SET_APP_ID (ASYS_BASE + 0x1C)
#define ASYS_WIN_BEGIN_GRAB (ASYS_BASE + 0x1D)
#define ASYS_WIN_RESIZE (ASYS_BASE + 0x1E)
#define ASYS_WIN_SET_CURSOR (ASYS_BASE + 0x1F)
#define ASYS_IPC_SEND (ASYS_BASE + 0x20)
#define ASYS_IPC_RECV (ASYS_BASE + 0x21)
#define ASYS_GET_SERVICE_ID (ASYS_BASE + 0x22)
#define ASYS_VM_DEBUG_INFO (ASYS_BASE + 0x30)
#define ASYS_PRINT (ASYS_BASE + 0x40)
#define ASYS_FS_CHECK (ASYS_BASE + 0x50)
#define ASYS_AUR_INFO (ASYS_BASE + 0x60)
#define ASYS_MAX (ASYS_BASE + 0x100)

// ---------------------------------------------------------------------------
// Constantes Linux que el kernel necesita.
// ---------------------------------------------------------------------------
#define AT_FDCWD (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR 0x200

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

#define LINUX_O_ACCMODE 0x0003
#define LINUX_O_NONBLOCK 0x00000800
#define LINUX_O_ASYNC 0x00002000 // [LinuxKPI L4] FASYNC
#define LINUX_O_CLOEXEC 0x80000
#define LINUX_O_RDONLY 0x0000
#define LINUX_O_WRONLY 0x0001
#define LINUX_O_RDWR 0x0002
#define LINUX_O_CREAT 0x0040
#define LINUX_O_TRUNC 0x0200
#define LINUX_O_APPEND 0x0400
#define LINUX_O_EXCL 0x0080
#define LINUX_O_TMPFILE 0x410000

// ---------------------------------------------------------------------------
// struct stat de Linux x86_64, layout byte a byte.
// ---------------------------------------------------------------------------
typedef struct {
  int64_t st_dev;
  uint64_t st_ino;
  uint64_t st_nlink;
  uint32_t st_mode;
  uint32_t st_uid;
  uint32_t st_gid;
  uint32_t __pad0;
  int64_t st_rdev;
  int64_t st_size;
  int64_t st_blksize;
  int64_t st_blocks;
  int64_t st_atime_sec;
  int64_t st_atime_nsec;
  int64_t st_mtime_sec;
  int64_t st_mtime_nsec;
  int64_t st_ctime_sec;
  int64_t st_ctime_nsec;
  int64_t __unused[3];
} linux_stat_t;

typedef struct {
  uint64_t d_ino;
  int64_t d_off;
  uint16_t d_reclen;
  uint8_t d_type;
  char d_name[];
} linux_dirent64_t;

#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12

// ---------------------------------------------------------------------------
// Tipos auxiliares varios.
// ---------------------------------------------------------------------------
typedef struct {
  uint64_t cr3_phys;
  uint64_t virt;
  uint64_t phys;
} vm_debug_info_t;

#define SYSCALL_INT_NUM 0xFFFFFFFFFFFFFFFFULL

void syscall_init(void);
uint64_t syscall_handler_c(registers_t *regs);
void syscall_init_ap(void);

#define KERNEL_SERVICES_MAX 8
void syscall_register_service(const char *name, uint32_t task_id);

// [df] Device id estable por filesystem montado. Lo usan vfs_to_linux_stat
// (st_dev) y procfs (columna maj:min de mountinfo). Deben coincidir para
// que coreutils df no deduplique todos los mounts a uno solo.
uint64_t fs_dev_id(const void *fs);


// Monitor de rendimiento (ASYS_SYSINFO / ASYS_PROCLIST). Mismo layout en
// user/syscall.h.
#define AURORA_SYSINFO_MAX_CPUS 64
typedef struct {
  uint32_t ncpu;
  uint32_t nprocs;
  uint64_t mem_total_kb;
  uint64_t mem_free_kb;
  uint64_t uptime_ms;
  uint64_t cpu_busy[AURORA_SYSINFO_MAX_CPUS]; // ticks de 1 ms
  uint64_t cpu_idle[AURORA_SYSINFO_MAX_CPUS];
} aurora_sysinfo_t;

typedef struct {
  uint32_t pid;
  uint32_t ppid;
  char state; // R S T Z
  char name[16];
  uint64_t cpu_ticks;
  uint64_t vsize_kb;
} aurora_procinfo_t;

// Registros con los que entro la syscall en curso (sexto argumento: r9).
registers_t *syscall_current_regs(void);

// /proc/aurora-prof: llamadas (y ciclos) de la syscall n en todas las CPUs.
uint64_t prof_sys_read(int n, uint64_t *cyc);

#endif