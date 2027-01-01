// user/syscall.h
#ifndef USER_SYSCALL_H
#define USER_SYSCALL_H

#include <stddef.h>
#include <stdint.h>

// ===========================================================================
// ABI doble (coherente con kernel/syscall.h).
//
//   - Rango 0..500       : Linux x86_64 ABI.
//   - Rango 0x1000..     : Aurora-only.
//
// Los wrappers de abajo mantienen la API histórica (sys_open, sys_read...)
// pero internamente usan ABI Linux. Así el userland existente sigue
// funcionando sin reescribir cada app.
// ===========================================================================

// ---- Linux ABI ----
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
#define SYS_IOCTL 16
#define SYS_READV 19
#define SYS_WRITEV 20
#define SYS_ACCESS 21
#define SYS_PIPE 22
#define SYS_SELECT 23
#define SYS_SCHED_YIELD 24
#define SYS_DUP2 33
#define SYS_NANOSLEEP 35
#define SYS_GETPID 39
#define SYS_SENDFILE 40
#define SYS_CLONE 56
#define SYS_FORK 57
#define SYS_VFORK 58
#define SYS_EXECVE 59
#define SYS_WAIT4 61
#define SYS_KILL 62
#define SYS_UNAME 63
#define SYS_FCNTL 72
#define SYS_GETCWD 79
#define SYS_CHDIR 80
#define SYS_RENAME 82
#define SYS_MKDIR 83
#define SYS_UNLINK 87
#define SYS_READLINK 89
#define SYS_GETUID 102
#define SYS_GETGID 104
#define SYS_GETEUID 107
#define SYS_GETEGID 108
#define SYS_SETPGID 109
#define SYS_GETPPID 110
#define SYS_SETSID 112
#define SYS_GETGROUPS 115
#define SYS_GETPGID 121
#define SYS_GETSID 124
#define SYS_PRCTL 157
#define SYS_ARCH_PRCTL 158
#define SYS_GETTID 186
#define SYS_GETDENTS64 217
#define SYS_SET_TID_ADDRESS 218
#define SYS_CLOCK_GETTIME 228
#define SYS_EXIT_GROUP 231
#define SYS_OPENAT 257
#define SYS_MKDIRAT 258
#define SYS_FSTATAT 262
#define SYS_UNLINKAT 263
#define SYS_RENAMEAT 264
#define SYS_PSELECT6 270
#define SYS_PPOLL 271
#define SYS_SET_ROBUST_LIST 273
#define SYS_PRLIMIT64 302
#define SYS_GETRANDOM 318
#define SYS_RSEQ 334

// Alias de compatibilidad con el código viejo que decía SYS_EXIT.
// El kernel solo tiene exit_group; salir del proceso equivale.
#define SYS_EXIT SYS_EXIT_GROUP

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
#define ASYS_WIN_SET_RAW_INPUT (ASYS_BASE + 0x16)
#define ASYS_WIN_CREATE_EX (ASYS_BASE + 0x17)
#define ASYS_WIN_SET_TITLE (ASYS_BASE + 0x18)
#define ASYS_WIN_SET_STATE (ASYS_BASE + 0x19)
#define WINSRV_STATE_MINIMIZE 1
#define WINSRV_STATE_MAXIMIZE 2
#define WINSRV_STATE_RESTORE 3
#define ASYS_IPC_SEND (ASYS_BASE + 0x20)
#define ASYS_IPC_RECV (ASYS_BASE + 0x21)
#define ASYS_GET_SERVICE_ID (ASYS_BASE + 0x22)
#define ASYS_VM_DEBUG_INFO (ASYS_BASE + 0x30)
#define ASYS_PRINT (ASYS_BASE + 0x40)

// ---- Constantes de userland ----
#define AT_FDCWD (-100)

#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR 0x0002
#define O_CREAT 0x0040
#define O_TRUNC 0x0200
#define O_APPEND 0x0400

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define SIGHUP 1
#define SIGINT 2
#define SIGKILL 9
#define SIGTERM 15
#define SIGWINCH 28

#define WNOHANG 1

#define IPC_MAX_PAYLOAD 64
#define IPC_TYPE_RAW 0
#define IPC_TYPE_TEXT 1
#define IPC_TYPE_EVENT 2
#define IPC_TYPE_RESPONSE 3

// ---- Tipos ----
typedef struct ipc_msg {
  uint32_t sender;
  uint32_t receiver;
  uint32_t type;
  uint32_t size;
  uint8_t data[IPC_MAX_PAYLOAD];
} ipc_msg_t;

// struct stat Linux x86_64. Layout exacto.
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
} stat_t;

typedef struct {
  uint64_t cr3_phys;
  uint64_t virt;
  uint64_t phys;
} vm_debug_info_t;

typedef struct {
  char name[128];
  uint32_t type;
  uint32_t _pad;
  uint64_t size;
} dirent_t;

typedef struct {
  int fd_in;
  int fd_out;
  int fd_err;
} spawn_fds_t;

#define WINSRV_EV_NONE 0
#define WINSRV_EV_CLOSE 1
#define WINSRV_EV_FOCUS 2
#define WINSRV_EV_BLUR 3
#define WINSRV_EV_MOVE 4
#define WINSRV_EV_KEY 5
#define WINSRV_EV_MOUSE 6
#define WINSRV_EV_OUTPUT 7
#define WINSRV_EV_TTY_INPUT 8
#define WINSRV_EV_RESIZE 9
#define WINSRV_EV_MENU 13 /* x = MENU_CMD_*: orden de la barra de menús */

/* Órdenes de los menús Archivo/Edición (kernel/gfx/menubar.h). La app declara
 * con sys_win_set_menu() cuáles entiende; el resto salen deshabilitadas. */
#define MENU_CMD_UNDO 1
#define MENU_CMD_CUT 2
#define MENU_CMD_COPY 3
#define MENU_CMD_PASTE 4
#define MENU_CMD_SELALL 5
#define MENU_CMD_SAVE 6
#define MENU_CMD_NEW 7    /* Nuevo (documento / carpeta) */
#define MENU_CMD_OPEN 8
#define MENU_CMD_SAVEAS 9
#define MENU_CMD_RENAME 10
#define MENU_CMD_DELETE 11
#define MENU_CMD_REFRESH 12
#define MENU_CAP(cmd) (1u << (cmd))

typedef struct winsrv_event {
  uint32_t type;
  int32_t x;
  int32_t y;
  uint32_t data;
} winsrv_event_t;

typedef struct {
  int32_t win_id;
  int32_t x, y, w, h;
  int32_t src_x, src_y, src_stride;
  uint32_t *pixels;
} winsrv_blit_args_t;

// ---- poll / ioctl / fcntl ----
struct pollfd {
  int fd;
  short events;
  short revents;
};

#define POLLIN 0x0001
#define POLLPRI 0x0002
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010
#define POLLNVAL 0x0020

// fcntl commands (Linux x86_64).
#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_DUPFD_CLOEXEC 1030

// Extra open flag (Linux).
#define O_NONBLOCK 0x0800

// ---------------------------------------------------------------------------
// Primitiva de syscall
// ---------------------------------------------------------------------------
static inline long syscall(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5) {
  long ret;
  register uint64_t r10 __asm__("r10") = a4;
  register uint64_t r8 __asm__("r8") = a5;
  register uint64_t r9 __asm__("r9") = 0;
  __asm__ volatile("syscall"
                   : "=a"(ret), "+D"(a1), "+S"(a2), "+d"(a3), "+r"(r10),
                     "+r"(r8), "+r"(r9)
                   : "a"(num)
                   : "rcx", "r11", "memory");
  return ret;
}

// ===========================================================================
// Wrappers Linux-style (mantienen la API vieja).
// ===========================================================================

static inline long sys_print(const char *msg) {
  return syscall(ASYS_PRINT, (uint64_t)msg, 0, 0, 0, 0);
}
static inline void sys_yield(void) { syscall(SYS_SCHED_YIELD, 0, 0, 0, 0, 0); }

static inline int sys_open(const char *path, int flags) {
  return (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                      (uint64_t)flags, 0644, 0);
}
static inline int sys_close(int fd) {
  return (int)syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
}
static inline int64_t sys_read(int fd, void *buf, size_t count) {
  return (int64_t)syscall(SYS_READ, (uint64_t)fd, (uint64_t)buf,
                          (uint64_t)count, 0, 0);
}
static inline int64_t sys_write(int fd, const void *buf, size_t count) {
  return (int64_t)syscall(SYS_WRITE, (uint64_t)fd, (uint64_t)buf,
                          (uint64_t)count, 0, 0);
}
static inline int64_t sys_seek(int fd, int64_t offset, int whence) {
  return (int64_t)syscall(SYS_LSEEK, (uint64_t)fd, (uint64_t)offset,
                          (uint64_t)whence, 0, 0);
}
static inline int sys_fstat(int fd, stat_t *st) {
  return (int)syscall(SYS_FSTAT, (uint64_t)fd, (uint64_t)st, 0, 0, 0);
}
static inline int sys_create(const char *path) {
  return (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                      (uint64_t)(O_CREAT | O_WRONLY), 0644, 0);
}
static inline int sys_mkdir(const char *path) {
  return (int)syscall(SYS_MKDIRAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                      0755, 0, 0);
}
static inline int sys_unlink(const char *path) {
  return (int)syscall(SYS_UNLINKAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                      0, 0, 0);
}
static inline int sys_rename(const char *oldp, const char *newp) {
  return (int)syscall(SYS_RENAMEAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)oldp,
                      (uint64_t)(int64_t)AT_FDCWD, (uint64_t)newp, 0);
}
static inline int sys_chdir(const char *path) {
  return (int)syscall(SYS_CHDIR, (uint64_t)path, 0, 0, 0, 0);
}
static inline int sys_getcwd(char *buf, size_t size) {
  return (int)syscall(SYS_GETCWD, (uint64_t)buf, (uint64_t)size, 0, 0, 0);
}
static inline int sys_kill(int pid, int sig) {
  return (int)syscall(SYS_KILL, (uint64_t)(int64_t)pid, (uint64_t)sig, 0, 0, 0);
}
static inline int sys_pipe(int fds[2]) {
  return (int)syscall(SYS_PIPE, (uint64_t)fds, 0, 0, 0, 0);
}
static inline int sys_dup2(int oldfd, int newfd) {
  return (int)syscall(SYS_DUP2, (uint64_t)oldfd, (uint64_t)newfd, 0, 0, 0);
}
static inline int sys_getpid(void) {
  return (int)syscall(SYS_GETPID, 0, 0, 0, 0, 0);
}

static inline void *sys_mmap(uint64_t addr, uint64_t length, uint64_t prot,
                             uint64_t flags, int fd, uint64_t offset) {
  (void)fd;
  (void)offset;
  return (void *)syscall(SYS_MMAP, addr, length, prot, flags, 0);
}
static inline int sys_munmap(uint64_t addr, uint64_t length) {
  return (int)syscall(SYS_MUNMAP, addr, length, 0, 0, 0);
}

// [LEGACY] readdir con API Aurora. Se enruta por ASYS_READDIR_LEGACY.
static inline int sys_readdir(const char *path, uint64_t index, dirent_t *out) {
  return (int)syscall(ASYS_READDIR_LEGACY, (uint64_t)path, index, (uint64_t)out,
                      0, 0);
}

static inline int sys_vm_debug_info(uint64_t virt, vm_debug_info_t *info) {
  return (int)syscall(ASYS_VM_DEBUG_INFO, virt, (uint64_t)info, 0, 0, 0);
}

// ---- winsrv (Aurora-only) ----
static inline int sys_win_create(int x, int y, int w, int h,
                                 const char *title) {
  return (int)syscall(ASYS_WIN_CREATE, (uint64_t)x, (uint64_t)y, (uint64_t)w,
                      (uint64_t)h, (uint64_t)title);
}
static inline int sys_win_destroy(int win_id) {
  return (int)syscall(ASYS_WIN_DESTROY, (uint64_t)win_id, 0, 0, 0, 0);
}
static inline int sys_win_blit(int win_id, int x, int y, int w, int h,
                               int src_x, int src_y, int src_stride,
                               const uint32_t *pixels) {
  winsrv_blit_args_t args;
  args.win_id = win_id;
  args.x = x;
  args.y = y;
  args.w = w;
  args.h = h;
  args.src_x = src_x;
  args.src_y = src_y;
  args.src_stride = src_stride;
  args.pixels = (uint32_t *)pixels;
  return (int)syscall(ASYS_WIN_BLIT, (uint64_t)&args, 0, 0, 0, 0);
}
static inline int sys_win_poll_event(int win_id, winsrv_event_t *ev,
                                     int blocking) {
  return (int)syscall(ASYS_WIN_POLL_EVENT, (uint64_t)win_id, (uint64_t)ev,
                      (uint64_t)blocking, 0, 0);
}
static inline int sys_win_register_console(int win_id) {
  return (int)syscall(ASYS_WIN_REGISTER_CONSOLE, (uint64_t)win_id, 0, 0, 0, 0);
}
// Modo del escritorio: bit 0 = claro, resto = contador de cambios.
// Monitor de rendimiento: mismo layout que kernel/syscall.h.
#define AURORA_SYSINFO_MAX_CPUS 64
typedef struct {
  uint32_t ncpu;
  uint32_t nprocs;
  uint64_t mem_total_kb;
  uint64_t mem_free_kb;
  uint64_t uptime_ms;
  uint64_t cpu_busy[AURORA_SYSINFO_MAX_CPUS];
  uint64_t cpu_idle[AURORA_SYSINFO_MAX_CPUS];
} aurora_sysinfo_t;
typedef struct {
  uint32_t pid;
  uint32_t ppid;
  char state;
  char name[16];
  uint64_t cpu_ticks;
  uint64_t vsize_kb;
} aurora_procinfo_t;
#define ASYS_SYSINFO (ASYS_BASE + 0x71)
#define ASYS_PROCLIST (ASYS_BASE + 0x72)
#define ASYS_SCREEN_SIZE (ASYS_BASE + 0x73)
#define ASYS_THEME_SET (ASYS_BASE + 0x74)
#define ASYS_WIN_SET_APP_ID (ASYS_BASE + 0x1C) /* agrupa la ventana en el icono del Dock de esa app */
#define ASYS_WALLPAPER_SET (ASYS_BASE + 0x75)
#define ASYS_WALLPAPER_GET (ASYS_BASE + 0x76)
#define ASYS_WIN_SET_MENU (ASYS_BASE + 0x77)
#define ASYS_CLIP_SET (ASYS_BASE + 0x78)
#define ASYS_DESKTOP_SET (ASYS_BASE + 0x7C)  /* capa ARGB de iconos del escritorio */
#define ASYS_DESKTOP_POLL (ASYS_BASE + 0x7D) /* clic sobre el fondo: kind<<28|x<<14|y */
#define ASYS_CLIP_GET (ASYS_BASE + 0x79)
/* Forma del cursor sobre la ventana: 0 flecha, 5 mano, 7 texto (I-beam). */
#define ASYS_WIN_SET_CURSOR (ASYS_BASE + 0x1F)
static inline int sys_win_set_cursor(int win_id, int shape) {
  return (int)syscall(ASYS_WIN_SET_CURSOR, (uint64_t)win_id, (uint64_t)shape, 0, 0, 0);
}
static inline int sys_win_set_menu(int win_id, unsigned caps) {
  return (int)syscall(ASYS_WIN_SET_MENU, (uint64_t)win_id, (uint64_t)caps, 0, 0, 0);
}
#define ASYS_NOTIFY (ASYS_BASE + 0x7A)
// Notificación del escritorio. icon: BMP (o NULL = genérico); app: nombre que
// se muestra (NULL = el del ejecutable). No sale con "No molestar".
static inline int sys_notify(const char *title, const char *body, const char *icon,
                             const char *app) {
  return (int)syscall(ASYS_NOTIFY, (uint64_t)title, (uint64_t)body, (uint64_t)icon,
                      (uint64_t)app, 0);
}
// Portapapeles de texto del escritorio (devuelve la generación nueva).
static inline int sys_clip_set(const char *s, int len) {
  return (int)syscall(ASYS_CLIP_SET, (uint64_t)s, (uint64_t)len, 0, 0, 0);
}
// Copia hasta `cap` bytes; devuelve el tamaño total del contenido.
static inline int sys_clip_get(char *buf, int cap) {
  return (int)syscall(ASYS_CLIP_GET, (uint64_t)buf, (uint64_t)cap, 0, 0, 0);
}
static inline int sys_sysinfo(aurora_sysinfo_t *si) {
  return (int)syscall(ASYS_SYSINFO, (uint64_t)si, 0, 0, 0, 0);
}
static inline int sys_proclist(aurora_procinfo_t *out, int max) {
  return (int)syscall(ASYS_PROCLIST, (uint64_t)out, (uint64_t)max, 0, 0, 0);
}

static inline uint32_t sys_screen_size(void) {
  return (uint32_t)syscall(ASYS_SCREEN_SIZE, 0, 0, 0, 0, 0);
}
// Cambia el modo del escritorio (1 = claro, 0 = oscuro) y lo recuerda.
static inline int sys_theme_set(int light) {
  return (int)syscall(ASYS_THEME_SET, (uint64_t)light, 0, 0, 0, 0);
}
// Fondo de escritorio: ruta absoluta de un BMP de 24/32 bits, o NULL / ""
// para el del modo claro/oscuro. Se recuerda entre arranques.
static inline int sys_wallpaper_set(const char *path) {
  return (int)syscall(ASYS_WALLPAPER_SET, (uint64_t)path, 0, 0, 0, 0);
}
// Ruta del fondo elegido ("" si es el del modo). Devuelve su longitud.
static inline int sys_wallpaper_get(char *buf, int cap) {
  return (int)syscall(ASYS_WALLPAPER_GET, (uint64_t)buf, (uint64_t)cap, 0, 0, 0);
}
static inline uint32_t sys_theme_get(void) {
  return (uint32_t)syscall(ASYS_THEME_GET, 0, 0, 0, 0, 0);
}
static inline int sys_win_set_icon(int win_id, const char *path) {
  return (int)syscall(ASYS_WIN_SET_ICON, (uint64_t)win_id, (uint64_t)path, 0, 0,
                      0);
}
static inline int sys_win_set_raw_input(int win_id, int enable) {
  return (int)syscall(ASYS_WIN_SET_RAW_INPUT, (uint64_t)win_id,
                      (uint64_t)enable, 0, 0, 0);
}
static inline int sys_win_set_title(int win_id, const char *title) {
  return (int)syscall(ASYS_WIN_SET_TITLE, (uint64_t)win_id, (uint64_t)title, 0,
                      0, 0);
}
static inline int sys_win_set_state(int win_id, int state) {
  return (int)syscall(ASYS_WIN_SET_STATE, (uint64_t)win_id, (uint64_t)state, 0,
                      0, 0);
}
// Tamaño mínimo del contenido: por debajo no se deja encoger la ventana.
static inline int sys_win_set_min_size(int win_id, int w, int h) {
  return sys_win_set_state(win_id, (1 << 28) | (w << 14) | h);
}
// `win_id` es un diálogo de la ventana `parent_id` del mismo proceso: siempre encima
// de ella y juntas en el Dock. Con `modal`, la de debajo no recibe clics hasta que
// se cierre. WIN_PARENT_AUTO = la ventana del proceso que esté delante.
// WIN_PARENT_FRONT = la que esté delante, de cualquier proceso (sin bloquearla).
#define WIN_PARENT_AUTO 0xFE
#define WIN_PARENT_FRONT 0xFD
#define WIN_PARENT_NONE 0xFF
static inline int sys_win_set_parent(int win_id, int parent_id, int modal) {
  return sys_win_set_state(win_id, (1 << 27) | (modal ? 1 << 8 : 0) | (parent_id & 0xFF));
}
// Zona del contenido que nunca se vuelve cristal translúcido (una foto). Vale para
// lo que se pinte después; con w o h 0, ninguna.
static inline void sys_win_set_solid(int win_id, int x, int y, int w, int h) {
  sys_win_set_state(win_id, (1 << 29) | (y << 14) | (y + h));
  sys_win_set_state(win_id, (1 << 30) | (x << 14) | (x + w));
}
static inline int sys_get_service_id(const char *name) {
  return (int)syscall(ASYS_GET_SERVICE_ID, (uint64_t)name, 0, 0, 0, 0);
}

// ---- spawn / wait (Aurora-only) ----
static inline int sys_spawn(const char *path) {
  return (int)syscall(ASYS_SPAWN, (uint64_t)path, 0, 0, 0, 0);
}

// [ENV] 4º argumento (a4 → r10) es el envp del hijo. Pasar NULL es válido.
static inline int sys_spawn_args(const char *path, char *const argv[], int argc,
                                 char *const envp[]) {
  return (int)syscall(ASYS_SPAWN_ARGS, (uint64_t)path, (uint64_t)argv,
                      (uint64_t)argc, (uint64_t)envp, 0);
}

// [ENV] 5º argumento (a5 → r8) es el envp del hijo. Pasar NULL es válido.
static inline int sys_spawn_args_fds(const char *path, char *const argv[],
                                     int argc, const spawn_fds_t *fds,
                                     char *const envp[]) {
  return (int)syscall(ASYS_SPAWN_ARGS_FDS, (uint64_t)path, (uint64_t)argv,
                      (uint64_t)argc, (uint64_t)fds, (uint64_t)envp);
}

static inline int sys_waitpid(int pid, int *status, int options) {
  return (int)syscall(ASYS_WAITPID, (uint64_t)pid, (uint64_t)status,
                      (uint64_t)options, 0, 0);
}

static inline uint32_t sys_get_task_id(void) {
  return (uint32_t)syscall(ASYS_GET_TASK_ID, 0, 0, 0, 0, 0);
}
static inline void *sys_sbrk(intptr_t increment) {
  // Emulado sobre brk: lee la actual, suma, y llama brk.
  long cur = syscall(SYS_BRK, 0, 0, 0, 0, 0);
  if (cur < 0)
    return (void *)-1;
  long next = syscall(SYS_BRK, (uint64_t)(cur + increment), 0, 0, 0, 0);
  if (next < 0)
    return (void *)-1;
  return (void *)cur;
}

// ---- IPC (Aurora-only) ----
static inline int sys_ipc_send(uint32_t target_id, uint32_t type,
                               const void *data, size_t size) {
  return (int)syscall(ASYS_IPC_SEND, (uint64_t)target_id, (uint64_t)type,
                      (uint64_t)data, (uint64_t)size, 0);
}
static inline int sys_ipc_recv(ipc_msg_t *msg, int non_blocking) {
  return (int)syscall(ASYS_IPC_RECV, (uint64_t)msg, (uint64_t)non_blocking, 0,
                      0, 0);
}

static inline int sys_poll(struct pollfd *fds, unsigned int nfds,
                           int timeout_ms) {
  return (int)syscall(SYS_POLL, (uint64_t)fds, (uint64_t)nfds,
                      (uint64_t)(int64_t)timeout_ms, 0, 0);
}
static inline int sys_ioctl(int fd, unsigned long req, void *arg) {
  return (int)syscall(SYS_IOCTL, (uint64_t)fd, (uint64_t)req, (uint64_t)arg, 0,
                      0);
}
static inline int sys_fcntl(int fd, int cmd, int arg) {
  return (int)syscall(SYS_FCNTL, (uint64_t)fd, (uint64_t)cmd, (uint64_t)arg, 0,
                      0);
}

void sys_exit(int code);

#endif