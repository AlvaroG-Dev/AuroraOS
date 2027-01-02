// kernel/process.h
#ifndef PROCESS_H
#define PROCESS_H

#include "mutex.h"
#include "sched.h"
#include "signal.h"
#include "vfs.h"
#include "wait.h"
#include "aur_loader.h"
#include <stddef.h>
#include <stdint.h>

#define WNOHANG 1
#define WUNTRACED 2
#define WCONTINUED 8

// [Plan_GCC] 16 argumentos truncaban en silencio las lineas de cc1/ld/collect2.
#define PROCESS_ARGV_MAX 256
// Tope del conjunto argv+envp copiado en execve (Linux: ARG_MAX >= 128 KiB).
#define PROCESS_ARGENV_POOL (256 * 1024)
// Longitud maxima de cada argumento de execve/spawn (p. ej. el "sh -c <orden>"
// que usa Xwayland para lanzar xkbcomp tiene ~250 bytes).
#define PROCESS_ARG_STR_MAX 4096

#define PROCESS_ENVP_MAX 256 /* make/configure heredan entornos grandes; +NULL */
#define PROCESS_ENV_STR_MAX 4096

#define NGROUPS_MAX 32

// [4.5] Índices de resource limits, Linux x86_64.
#define RLIMIT_CPU 0
#define RLIMIT_FSIZE 1
#define RLIMIT_DATA 2
#define RLIMIT_STACK 3
#define RLIMIT_CORE 4
#define RLIMIT_RSS 5
#define RLIMIT_NPROC 6
#define RLIMIT_NOFILE 7
#define RLIMIT_MEMLOCK 8
#define RLIMIT_AS 9
#define RLIMIT_LOCKS 10
#define RLIMIT_SIGPENDING 11
#define RLIMIT_MSGQUEUE 12
#define RLIMIT_NICE 13
#define RLIMIT_RTPRIO 14
#define RLIMIT_RTTIME 15
#define RLIM_NLIMITS 16

#define RLIM_INFINITY 0xFFFFFFFFFFFFFFFFULL

struct tty;

// [pipe] Fds que el shell quiere asignar al hijo. -1 significa
// "usar el stdio por defecto" (stdin/stdout/stderr del kernel).
typedef struct {
  int fd_in;
  int fd_out;
  int fd_err;
} spawn_fds_t;

// ---------------------------------------------------------------------------
// [RUSAGE] Contadores de recursos por proceso. Los llena process_waitpid
// al reapear un zombie; k_wait4 los traduce al struct rusage de Linux.
// maxrss_kb es el RSS en el momento de reapear (aproxima el pico).
// ---------------------------------------------------------------------------
typedef struct {
  uint64_t utime_ns; // tiempo CPU en userland
  uint64_t stime_ns; // tiempo CPU en kernel
  uint64_t minflt;      // page faults resueltos sin I/O
  uint64_t majflt;      // page faults con I/O (swap-in)
  uint64_t nvcsw;       // context switches voluntarios
  uint64_t nivcsw;      // context switches involuntarios
  int64_t maxrss_kb;    // RSS en KB al terminar
} proc_rusage_t;

// Bitmap de close-on-exec por fd (un bit por entrada de fds[]).
typedef struct {
  uint64_t w[(MAX_PROCESS_FDS + 63) / 64];
} fdmask_t;

#define FDMASK_OK(fd) ((fd) >= 0 && (fd) < MAX_PROCESS_FDS)
#define fd_cloexec_set(p, fd)                                                  \
  do {                                                                         \
    int _fd = (int)(fd);                                                       \
    if (FDMASK_OK(_fd))                                                        \
      (p)->fd_cloexec_mask.w[_fd >> 6] |= 1ULL << (_fd & 63);                  \
  } while (0)
#define fd_cloexec_clr(p, fd)                                                  \
  do {                                                                         \
    int _fd = (int)(fd);                                                       \
    if (FDMASK_OK(_fd))                                                        \
      (p)->fd_cloexec_mask.w[_fd >> 6] &= ~(1ULL << (_fd & 63));               \
  } while (0)
#define fd_cloexec_test(p, fd)                                                 \
  (FDMASK_OK((int)(fd)) &&                                                     \
   ((p)->fd_cloexec_mask.w[((int)(fd)) >> 6] >> (((int)(fd)) & 63)) & 1ULL)
#define fd_cloexec_clear_all(p)                                                \
  do {                                                                         \
    for (unsigned _i = 0; _i < sizeof((p)->fd_cloexec_mask.w) / 8; _i++)       \
      (p)->fd_cloexec_mask.w[_i] = 0;                                          \
  } while (0)

// Espacio de nombres de PID (CLONE_NEWPID). Cada proceso tiene un pid global
// (process_t.pid, el que usa el kernel por dentro) y, por cada espacio de la
// cadena hasta el suyo, un pid propio (nspid[nivel]). Las syscalls traducen
// en la frontera con el usuario: ver process_user_pid().
#define PIDNS_MAX_LEVEL 7
typedef struct pidns {
  struct pidns *parent;
  uint32_t id;        // id de /proc/N/ns/pid
  uint8_t dead;       // su init salio: no se pueden crear mas procesos
  uint32_t level;     // 0 = espacio inicial
  uint32_t next_pid;  // ultimo pid dado en este espacio
  uint32_t init_gpid; // pid global del "init" (pid 1) del espacio; 0 = nadie
  int refs;
} pidns_t;

// Raiz (chroot), directorio actual y umask de un proceso. Es una estructura
// con contador de referencias para que clone(CLONE_FS) comparta de verdad lo
// que uno cambie con chdir/chroot/umask, y unshare(CLONE_FS) o execve la
// separen. Lo protege g_fs_lock: se lee copiando bajo el cerrojo.
typedef struct fs_struct {
  int refs;
  char *root;           // chroot (NULL = "/")
  uint32_t umask;
  char cwd[VFS_PATH_MAX];
} fs_t;

typedef struct process {
  uint32_t pid;
  uint32_t ppid;

  // [JOB CONTROL] Process group ID. Un proceso con pgid == pid es
  // líder de su grupo. Los hijos heredan el pgid del padre y pueden
  // cambiarlo con setpgid() mientras el padre lo permita (misma sesión).
  uint32_t pgid;

  // [JOB CONTROL] Session ID. Un proceso con sid == pid es líder de
  // sesión. Un terminal tiene una sesión asociada (fg_pgid la gestiona
  // en tty.c), y los procesos que abren un terminal pasan a pertenecer
  // a su sesión vía setsid() + TIOCSCTTY.
  uint32_t sid;

  // [CTTY] Terminal de control del proceso. NULL si no tiene.
  // Lo setea TIOCSCTTY, lo limpia setsid/TIOCNOTTY, y process_clear_ctty_for
  // cuando el tty subyacente se libera. Todos los procesos de una misma
  // sesión comparten ctty.
  struct tty *ctty;

  int exit_code;
  int term_signal; // != 0: murio por esa senal (wait4 la informa como WIFSIGNALED)
  int is_zombie;

  // [clone] Número de tareas vivas en este team (hilos). 1 para
  // procesos sin hilos. Cuando llega a 0, el proceso se marca zombie
  // y se envía SIGCHLD al padre. Mientras sea > 1, la muerte de una
  // tarea solo la marca DEAD.
  int team_size;

  // exit_group() o senal mortal: el resto de hilos tiene que salir con
  // este codigo (process_exit_group_current).
  int group_exiting;
  int group_exit_code;
  // Hilo que esta haciendo execve y ha mandado salir a los demas
  // (exec_de_thread): sus SIGKILL solo terminan el hilo, no el proceso.
  struct task *exec_task;
  // Tarea que ejecuto process_exit() (el ultimo hilo en salir, no siempre
  // el principal). free_reaped_zombie() espera a que termine antes de
  // liberar el espacio de direcciones. Con referencia.
  struct task *exit_task;
  // Referencias cortas que impiden liberar el process_t (p. ej. el hijo que
  // sale y va a despertar la child_wq de este padre).
  int pin_count;

  // [JOB CONTROL] Estado de parada por SIGSTOP/SIGTSTP/SIGTTIN/SIGTTOU.
  //   stopped            1 si el proceso está parado ahora mismo.
  //   stop_signal        señal que lo paró (para WIFSTOPPED).
  //   stop_event_pending 1 si hay un evento "stopped" aún no reportado
  //                      al padre vía waitpid(WUNTRACED).
  //   cont_event_pending 1 si hay un evento "continued" aún no reportado
  //                      al padre vía waitpid(WCONTINUED).
  int stopped;
  int stop_signal;
  int stop_event_pending;
  int cont_event_pending;

  char name[64];
  task_t *task;
  uint64_t pml4_phys;
  uint64_t load_base;
  uint64_t heap_start;
  uint64_t heap_end;
  uint64_t heap_max;

  // [MMAP] Próxima dirección sugerida para mmap(NULL, ...) y para el
  // fallback cuando un hint no se puede satisfacer. Per-process: el
  // espacio virtual es privado, así que no tiene sentido un contador
  // global.
  uint64_t next_mmap_addr;

  struct vma *vma_list;
  struct vma *vma_cache; // ultimo VMA encontrado por vma_find (bajo mm_lock)
  struct vma *vma_root;  // arbol por direccion (vma.c)
  struct vma *vma_spare; // VMA libres para reutilizar (pf.c)
  int vma_spares;
  int prot_frag; // el ultimo trozo de mprotect esta sin juntar con sus vecinos
  uint64_t prot_lo, prot_hi;
  uint8_t prof_wc; // su entrada en g_prof_wc + 1 (vfs.c)
  spinlock_t vma_lock;   // para quien mira el espacio de otro proceso (pf.h)
  mutex_t mm_lock;
  uint64_t stack_base;
  uint64_t stack_low;
  uint64_t stack_top;
  uint64_t stack_guard;
  mutex_t fd_lock;
  file_descriptor_t *fds[MAX_PROCESS_FDS];
  struct process *next;
  wait_queue_t child_wq;
  fs_t *fs;             // raiz, cwd y umask (compartidos con CLONE_FS)

  // -------------------------------------------------------------------------
  // [3.4.b] Credenciales POSIX.
  //
  // Sin usuarios reales (arranca todo root), pero con la semántica
  // correcta: root bypasea comprobaciones, no-root solo puede cambiar
  // a valores que ya tenga.
  //
  // uid/euid/suid/fsuid, gid/egid/sgid/fsgid: ver setresuid(2).
  // umask: se aplica en create/mkdir (3.4.c).
  // groups: grupos suplementarios. Por ahora 0 (nadie los usa).
  // -------------------------------------------------------------------------
  uint32_t uid;
  uint32_t persona; // personality(2): ADDR_NO_RANDOMIZE (0x0040000)
  uint32_t euid;
  uint32_t suid;
  uint32_t fsuid;
  uint32_t gid;
  uint32_t egid;
  uint32_t sgid;
  uint32_t fsgid;
  // [U1.4] prctl(PR_SET_NO_NEW_PRIVS): execve ya no concede setuid/setgid.
  uint8_t no_new_privs;
  // [S7] seccomp: modo (0 sin, 1 estricto, 2 filtro) y cadena de filtros BPF.
  uint8_t seccomp_mode;
  struct seccomp_filter *seccomp;
  struct user_ns *userns; // [S7] NULL = espacio de usuario inicial
  void *mntns;            // espacio de montaje (vfs.c); NULL = el inicial
  char *uts_host;         // [S7] hostname del espacio UTS propio (NULL = global)
  uint32_t ipcns;         // [S7] espacio IPC (0 = inicial)
  uint8_t netns;          // [S7] espacio de red aislado (sin AF_INET*/PACKET)
  uint8_t in_pidns;       // [S7] dentro de un espacio PID propio (nivel > 0)
  pidns_t *pidns;         // espacio PID en el que vive (NULL = el inicial)
  // Grupo y sesion tal como los ven los espacios de PID (por nivel); 0 = no visible.
  uint32_t pgid_ns[PIDNS_MAX_LEVEL + 1], sid_ns[PIDNS_MAX_LEVEL + 1];
  uint8_t ns_killed;      // ya se le mando SIGKILL por salir el init de su espacio
  pidns_t *pidns_kids;    // espacio de sus futuros hijos (unshare NEWPID); NULL = el suyo
  uint32_t nspid[PIDNS_MAX_LEVEL + 1]; // pid en cada nivel (nspid[0] = pid global)
  struct { uint8_t valid; uint32_t data; int32_t nr; uint64_t addr; } sigsys; // siginfo del SIGSYS de seccomp
  // [U6] Capabilities (Linux): root las tiene todas; el resto, solo las que reciba.
  uint64_t cap_eff, cap_prm, cap_inh, cap_bnd, cap_amb;
  uint8_t keepcaps; // prctl(PR_SET_KEEPCAPS)
  // prctl(PR_SET_NAME) del hilo principal: nombre visible (comm de Linux,
  // /proc/PID/comm y stat). Vacio = el del binario (name). No sustituye a
  // name, que el kernel usa para identificar (p. ej. los drivers .aur).
  char comm[16];
  // prctl(PR_SET_PDEATHSIG): senal al morir el padre (0 = ninguna).
  int pdeath_sig;
  uint32_t groups[NGROUPS_MAX];
  int ngroups;

  // [4.5] Resource limits por proceso. Heredados en fork, conservados
  // en execve (como Linux). Default en process_init_creds.
  struct {
    uint64_t rlim_cur;
    uint64_t rlim_max;
  } rlimits[RLIM_NLIMITS];

  // Pendientes del proceso (las de un hilo concreto van en task_t). La
  // mascara y el estado de sigsuspend son de cada hilo (task_t).
  uint64_t pending_signals;
  k_sigaction_t sigactions[SIG_MAX];

  // [SIGALTSTACK] Pila alternativa para handlers con SA_ONSTACK.
  // Solo guardamos el valor; el kernel todavía no la usa al entregar
  // señales (para eso hay que tocar deliver() en signal.c y dispatch
  // el SP al construir el frame). faulthandler la consulta; con que
  // devolvamos 0 y persistamos el valor es suficiente por ahora.
  //
  //   sigaltstack_sp     ss_sp del user
  //   sigaltstack_size   ss_size
  //   sigaltstack_flags  SS_DISABLE (2) | SS_AUTODISARM (1<<31)
  //                      o 0 si está activa.
  uint64_t sigaltstack_sp;
  uint64_t sigaltstack_size;
  int32_t sigaltstack_flags;
  int32_t _sigaltstack_pad;

  // [musl] FS segment base (TLS). Se guarda también en task_t para que
  // switch.asm lo restaure al cambiar de tarea.
  uint64_t fs_base;
  // [RUSAGE] Tiempo de CPU acumulado en ticks (1000 Hz). Lo incrementa
  // sched_tick() cada vez que la tarea de este proceso corre. Al reapear
  // el proceso, process_waitpid lo vuelca a proc_rusage_t.
  uint64_t cpu_ticks_user;
  // [RUSAGE] Ticks dentro de syscalls (stime) y contadores de fallos de
  // pagina / cambios de contexto. Varios hilos del proceso los pueden tocar
  // a la vez: siempre con __atomic_fetch_add.
  uint64_t cpu_ticks_sys;
  uint8_t autoreap; // el padre ignora SIGCHLD / SA_NOCLDWAIT, o lo lanzo el kernel y
                    // no lo espera nadie: lo recoge zombie_reaper
  uint64_t exit_rss; // paginas residentes al salir (ru_maxrss de wait4)
  int8_t nice_val; // setpriority/getpriority (-20..19); el planificador no lo usa aun
  uint64_t ru_minflt, ru_majflt, ru_nvcsw, ru_nivcsw;

  // setitimer(ITIMER_VIRTUAL/ITIMER_PROF): ticks hasta vencer (0 = desarmado)
  // y recarga. Los descuenta ptimer_account_tick() en el tick. ITIMER_REAL y
  // los temporizadores POSIX viven en ptimer.c. fork no los hereda (kzalloc).
  uint64_t itimer_virt_value, itimer_virt_interval;
  uint64_t itimer_prof_value, itimer_prof_interval;

  // [ENV] Variables de entorno. Array NULL-terminated de strings
  // "KEY=VALUE" kmalloc'd. Cada uno liberado por process_clear_envp.
  // Los hereda fork y los reemplaza execve.
  char *envp[PROCESS_ENVP_MAX];

  // [3.3.d] argv del proceso. Array de argc strings kmalloc'd. Los llena
  // process_set_argv() en spawn y execve; los libera process_clear_argv()
  // en exit y antes de sobrescribirlos en execve. El cmdline de
  // /proc/<pid> los lee tal cual (formato Linux: strings NUL-separated,
  // terminados en NUL extra).
  char *argv[PROCESS_ARGV_MAX];
  int argc;

  // [FD_CLOEXEC] Bitmap (un bit por fd) de fds marcados close-on-exec.
  // execve() cerrará los fds cuyo bit esté a 1.
  //
  // POSIX: el flag es POR FD, no por file_descriptor_t compartido.
  // Dos procesos que comparten el mismo file_descriptor_t (vía fork)
  // tienen bitmaps independientes. Por eso vive en process_t, no en fd.
  fdmask_t fd_cloexec_mask;

  // En struct process_t:
  char exe_path[VFS_PATH_MAX]; // path completo del binario en execve

  // [2.4] Nodo VFS del binario en ejecución, con ref extra. Lo pone
  // execve/spawn, lo suelta process_exit. Mantiene el inode vivo
  // aunque el path se haga unlink.
  vfs_node_t *exe_file;

  // [2.3] Campos para /proc/<pid>/stat (formato Linux, 52 campos).
  // Se rellenan en spawn/execve; en fork se heredan.
  uint64_t start_tick; // campo 22: starttime (ticks desde boot)
  uint64_t start_code; // campo 26: inicio de .text
  uint64_t end_code;   // campo 27: fin de .text
  uint64_t start_data; // campo 45
  uint64_t end_data;   // campo 46
  uint64_t arg_start;
  uint64_t arg_end;
  uint64_t env_start;
  uint64_t env_end;

  // [FASE 4.2] Metadatos AUR. Si `aur.name[0] == '\0'`, el binario
  // no tiene sección .aur (no es un driver userland). Los chequeos
  // de capabilities viven en 4.3+; aquí solo parseamos y guardamos.
  struct aur_module_info aur;

  // Dueño actual de mm_lock (tarea) y profundidad: mm_lock es reentrante
  // para la misma tarea (sys_mmap -> ops->mmap -> fallo de página, etc.).
  task_t *mm_owner;
  int mm_depth;

  // CPU consumida por todos sus hilos, en ns (CLOCK_PROCESS_CPUTIME_ID).
  uint64_t run_ns;
  uint64_t utime_max, stime_max;   // lo ultimo que se dijo: no puede menguar
  uint64_t child_utime, child_stime; // de los hijos ya recogidos (y los suyos)
  // Bytes leidos/escritos en disco por el proceso (/proc/<pid>/io).
  uint64_t io_rbytes, io_wbytes;
  // Hijo de vfork (o de posix_spawn) que aun no ha hecho exec: usa la memoria de
  // `mm_from`, que no desaparece mientras tanto (mm_users), y no tiene pml4_phys ni VMA
  // propios. Ver mm_return() en process.c.
  struct process *mm_from;
  uint32_t mm_users;    // cuantos hijos usan la nuestra; mas MM_ORPHAN y MM_REAPED
  int vfork_done;       // el padre puede seguir
  wait_queue_t mm_wq;   // mm_users o el vfork_done de un hijo han cambiado
} process_t;

#define MM_ORPHAN 0x80000000u // ya hemos salido: la memoria la suelta el ultimo hijo
#define MM_REAPED 0x40000000u // y nos han recogido: process_t tambien

// El proceso cuyo espacio de direcciones usa `p`.
static inline process_t *mm_proc(process_t *p) {
  process_t *o = p ? p->mm_from : (process_t *)0;
  return o ? o : p;
}

// Serializa los cambios del espacio de direcciones (VMAs, next_mmap_addr,
// PTEs de demanda) entre los hilos de un proceso. Reentrante por tarea.
static inline void mm_lock(process_t *p) {
  task_t *me = sched_current();
  if (me && __atomic_load_n(&p->mm_owner, __ATOMIC_ACQUIRE) == me) {
    p->mm_depth++;
    return;
  }
  mutex_lock(&p->mm_lock);
  __atomic_store_n(&p->mm_owner, me, __ATOMIC_RELEASE);
  p->mm_depth = 1;
}

static inline void mm_unlock(process_t *p) {
  if (--p->mm_depth > 0)
    return;
  __atomic_store_n(&p->mm_owner, (task_t *)0, __ATOMIC_RELEASE);
  mutex_unlock(&p->mm_lock);
}

void process_init(void);

process_t *process_spawn(const char *name, const void *elf_data,
                         size_t elf_size);
process_t *process_load(const char *path);
// Carga init con el pid 1 (reservado): es quien adopta y recoge huérfanos.
process_t *process_load_init(const char *path);
process_t *process_load_args(const char *path, int argc,
                             const char *const *argv);
// RLIMIT_NPROC y PID namespace muerto: 0 o errno. Lo comprueban fork y spawn.
int process_may_create_child(process_t *parent);
process_t *process_spawn_child(process_t *parent, const char *path);

int process_waitpid(process_t *parent, int32_t pid, int *status_out,
                    proc_rusage_t *rusage_out, int options);

// [Fase 6.2] Envía `sig` al proceso `pid` desde el kernel (como kill(2) sin
// comprobación de permisos). -ESRCH si no existe.
int process_kill(uint32_t pid, int sig);

// [Fase 6.3] Recoge un proceso huérfano (ppid 0, p.ej. un .aur lanzado por el
// kernel) si ya es zombi. 0 = recogido (exit_code_out relleno), -EBUSY = sigue
// vivo, -ESRCH = no existe o tiene padre (lo recoge su waitpid).
int process_reap_orphan(uint32_t pid, int *exit_code_out);
// Lanza un programa que el kernel no va a esperar (Dock, menus): al salir lo
// recoge zombie_reaper.
process_t *process_launch(const char *path, int argc, const char *const *argv);

// [Fase A] Marca el proceso como zombie, cierra fds y ventanas, y
// despierta al padre. NO mata la tarea. Es la parte "lógica".
void process_exit(process_t *proc, int exit_code);

// [JOB CONTROL] Para el proceso actual: marca stopped=1, notifica al
// padre (child_wq), y cede la CPU en bucle hasta que SIGCONT la
// reactive (stopped=0). Se llama desde signal.c (deliver) cuando
// SIGTSTP/SIGSTOP/SIGTTIN/SIGTTOU tienen acción por defecto.
// No es noreturn: retorna cuando el proceso es continuado.
void process_stop_current(int sig);

// [JOB CONTROL] Despierta al padre (por PID) para que su child_wq
// re-evalúe la condición (stop/cont nuevos). No-op si no espera.
void process_wake_parent(uint32_t parent_pid);

// [Fase A] Marca el proceso como zombie, cierra fds/ventanas, despierta
// al padre, mata la tarea actual y NO retorna. Unifica SYS_EXIT y
// kill_current_process.
__attribute__((noreturn)) void process_exit_current(int exit_code);
// exit_group() y senales mortales: marca SIGKILL en el resto de hilos del
// proceso (salen con el mismo codigo) y sale el actual.
__attribute__((noreturn)) void process_exit_group_current(int exit_code);

process_t *process_current(void);

// [U6] Capacidades (numeros de Linux).
#define CAP_CHOWN 0
#define CAP_DAC_OVERRIDE 1
#define CAP_DAC_READ_SEARCH 2
#define CAP_FOWNER 3
#define CAP_FSETID 4
#define CAP_KILL 5
#define CAP_SETGID 6
#define CAP_SETUID 7
#define CAP_SETPCAP 8
#define CAP_NET_BIND_SERVICE 10
#define CAP_NET_ADMIN 12
#define CAP_NET_RAW 13
#define CAP_SYS_MODULE 16
#define CAP_SYS_RAWIO 17
#define CAP_SYS_CHROOT 18
#define CAP_SYS_PTRACE 19
#define CAP_SYS_ADMIN 21
#define CAP_SYS_BOOT 22
#define CAP_SYS_NICE 23
#define CAP_SYS_RESOURCE 24
#define CAP_SYS_TIME 25
#define CAP_MKNOD 27
#define CAP_SYSLOG 34
#define CAP_LAST_CAP 40
#define CAP_FULL_MASK ((1ULL << (CAP_LAST_CAP + 1)) - 1)
// Capacidad con efecto GLOBAL: dentro de un espacio de usuario no vale
// (ver userns.h; para operaciones acotadas al espacio, cap_in_ns()).
static inline int cap_raised(const process_t *p, int cap) {
  return p && !p->userns && ((p->cap_eff >> cap) & 1);
}
// ¿El proceso actual tiene la capacidad? Contexto kernel (sin proceso): si.
int capable(int cap);
// uid "root" en el espacio de usuario del proceso (no solo kuid 0).
int uid_rootlike(const process_t *p, uint32_t kuid);
// Ajusta las caps tras un cambio de uid/euid/suid (reglas de setuid de Linux).
void process_caps_after_setuid(process_t *p, uint32_t ouid, uint32_t oeuid,
                               uint32_t osuid);
void *process_sbrk(process_t *proc, int64_t increment);

process_t *process_spawn_child_args(process_t *parent, const char *path,
                                    int argc, const char *const *argv);

// [SIG] Busca un proceso por PID. Devuelve NULL si no existe o es zombie.
// El puntero devuelto NO tiene refcount propio: el llamante debe usarlo
// con cuidado (procesos solo se liberan desde waitpid).
process_t *process_find_by_pid(uint32_t pid);

// Espacios de PID.
fs_t *fs_alloc(void);
fs_t *fs_dup(const fs_t *src);
fs_t *fs_get(fs_t *fs);
void fs_put(fs_t *fs);
void fs_set_root(fs_t *fs, char *newroot); // toma la propiedad de newroot
// Todo acceso a proc->fs desde fuera del propio hilo pasa por g_fs_lock: se
// copia bajo el cerrojo y se usa la copia (nunca se retiene el puntero).
// Devuelve 1 si hay chroot (y copia la raiz en root).
int process_fs_snapshot(process_t *p, char *cwd, size_t cn, char *root, size_t rn);
int process_fs_has_root(process_t *p);
int process_fs_set_cwd(process_t *p, const char *path); // -ENAMETOOLONG
uint32_t process_umask(process_t *p);
uint32_t process_umask_set(process_t *p, uint32_t m);   // devuelve el anterior
void process_fs_swap(process_t *p, fs_t *nfs);          // cambia p->fs y suelta el viejo
unsigned long process_fs_lock(void);                    // para recorridos que reescriben cwd
void process_fs_unlock(unsigned long flags);
pidns_t *pidns_of(process_t *p);
pidns_t *pidns_new(pidns_t *parent);
void pidns_get(pidns_t *ns);
void pidns_put(pidns_t *ns);
// Pid que `viewer` ve de `target`; 0 si `target` no es visible desde su espacio.
uint32_t process_user_pid(process_t *target, process_t *viewer);
// Pid global del proceso que `viewer` llama `upid` (0 si no existe/no es visible).
uint32_t process_gpid_from_user(process_t *viewer, uint32_t upid, int with_zombies);
// Pid que `viewer` ve del proceso de pid global `gpid` (0 si no lo ve).
uint32_t process_gpid_to_user(process_t *viewer, uint32_t gpid);
// Igual, desde un callback de process_for_each (process_lock ya tomado).
uint32_t process_gpid_to_user_locked(process_t *viewer, uint32_t gpid);
void pidns_unassign(process_t *child);
uint32_t process_pgid_user(process_t *p, process_t *viewer);
uint32_t process_sid_user(process_t *p, process_t *viewer);
// Pgid global del grupo que `viewer` llama `upgid` (lider ya recogido incluido).
uint32_t process_pgid_from_user(process_t *viewer, uint32_t upgid);
void process_set_sid_ns(process_t *p);                   // setsid
void process_set_pgid_ns(process_t *p, uint32_t gpgid);  // setpgid
int pidns_init_drops(const process_t *sender, process_t *tp, int sig);
int process_signal_all_visible(process_t *sender, int sig); // kill(-1)

// [SIG] Envía una señal a un PID manteniendo process_lock durante la
// publicación y devuelve una referencia propia a la tarea destino.
task_t *process_signal_pid(uint32_t pid, uint64_t signal_mask);

// [pipe] Variante de process_spawn_child_args que asigna fds concretos
// (heredados del padre, compartiendo file_descriptor_t) a stdin/stdout/
// stderr del hijo. Los fds del struct deben ser válidos en `parent`.
process_t *process_spawn_child_args_fds(process_t *parent, const char *path,
                                        int argc, const char *const *argv,
                                        const spawn_fds_t *fds);

// [fork] Duplica el proceso actual. Devuelve el pid del hijo al padre,
// 0 al hijo (vía frame de iretq), o negativo en error.
int64_t sys_fork(void);
int64_t sys_fork_ex(uint64_t child_rsp);
// fork con los punteros de clone(2): PARENT_SETTID (en el padre), CHILD_SETTID y
// CHILD_CLEARTID (en el hijo). NULL = sin el.
// vfork: el hijo usa la memoria del padre, que no sigue hasta su exec o su salida.
int64_t sys_vfork_process(uint64_t child_rsp, uint32_t *ptid,
                          uint32_t *ctid_set, uint32_t *ctid_clear,
                          int share_fs);
int64_t sys_clone_process_fs(uint64_t child_rsp, uint32_t *ptid,
                             uint32_t *ctid_set, uint32_t *ctid_clear,
                             int share_fs);
int64_t sys_clone_process(uint64_t child_rsp, uint32_t *ptid, uint32_t *ctid_set,
                          uint32_t *ctid_clear);

// [clone] Crea un thread del proceso actual. Comparte process_t,
// mm, fds, cwd, signal actions y credenciales con el padre.
//
// ptid_out       → CLONE_PARENT_SETTID: se escribe el tid aquí
// ctid_set_out   → CLONE_CHILD_SETTID:  se escribe el tid aquí
// ctid_clear_out → CLONE_CHILD_CLEARTID: se limpia a 0 al morir el hijo
//                  (+ futex wake)
task_t *process_clone_thread(process_t *parent, registers_t *regs,
                             uint64_t stack, uint64_t tls, uint64_t *ptid_out,
                             uint64_t *ctid_set_out, uint64_t *ctid_clear_out);
// [execve] Reemplaza el espacio de usuario del proceso actual con el
// binario `path`. En éxito devuelve 0 y rellena *new_entry / *new_rsp
// con el punto de entrada del nuevo ELF y el RSP inicial con argv
// ya construido. El llamante (syscall.c) es quien reescribe los regs
// del trap frame para aterrizar en ese (rip, rsp).
//
// NO crea proceso nuevo: muta el actual in-place. Conserva PID, fds,
// cwd, y cierra... (FD_CLOEXEC no soportado aún; todos los fds
// sobreviven, que es lo correcto para busybox sh → applet).
//
// En error devuelve un errno negativo y NO toca el proceso.
int process_execve_prepare(const char *path, int argc, const char *const *argv,
                           int envc, const char *const *envp,
                           uint64_t *new_entry, uint64_t *new_rsp);

// [JOB CONTROL] Devuelve 1 si el proceso `pid` pertenece al grupo
// `pgid`. Un pid 0 o pgid 0 se interpretan como "el proceso actual".
// No toma locks internamente: el llamante debe tener cuidado si los
// campos pueden cambiar concurrentemente.
int process_is_in_pgrp(process_t *p, uint32_t pgid);

// [JOB CONTROL] Envía señal a todos los procesos vivos (no zombie) con
// pgid == pgid_arg. Ignora a zombies. Devuelve el número de procesos
// señalados, o -ESRCH si no existe ningún proceso en ese grupo.
int process_signal_pgrp(uint32_t pgid_arg, uint64_t signal_mask);
// [U1.3] kill(2): permisos de Linux entre procesos.
int process_may_signal(const process_t *sender, const process_t *target);
int process_signal_pgrp_checked(uint32_t pgid_arg, uint64_t signal_mask,
                                const process_t *sender);

// true si `sig` esta pendiente en el proceso `pid` (que existe y no es zombi).
bool process_signal_is_pending(uint32_t pid, int sig);
task_t *process_signal_pid_ex(uint32_t pid, uint64_t signal_mask,
                              int *need_interrupt);

// Devuelve 1 si existe algún proceso vivo en el grupo `pgid`. 0 si no.
int process_pgrp_exists(uint32_t pgid);

// [CTTY] Recorre process_list y pone a NULL el ctty de cualquier proceso
// que apunte a `t`. Se llama desde pty_free cuando un PTY se libera.
void process_clear_ctty_for(struct tty *t);

// [RUSAGE] Contabiliza un tick de CPU (1 ms) al proceso de la tarea
// indicada. La llama sched_tick() en cada tick del LAPIC. No hace nada
// si `t` es NULL o si la tarea no pertenece a un proceso (idle, kmain).
void process_account_tick(task_t *t);
// CPU en usuario y en sistema, en ns.
void process_cpu_times(process_t *p, uint64_t *user, uint64_t *sys);

// [3.3.d] argv del proceso.
int process_set_argv(process_t *proc, int argc, const char *const *argv);
void process_clear_argv(process_t *proc);
int process_inherit_argv(const process_t *parent, process_t *child);

// [3.3.d] Iterador de process_list. cb corre bajo process_lock: no
// debe dormir, ni llamar a ninguna función que tome process_lock.
// Devolver != 0 desde cb detiene la iteración.
typedef int (*process_iter_cb_t)(process_t *p, void *arg);
void process_for_each(process_iter_cb_t cb, void *arg);

// Variantes con envp explícito.
process_t *process_spawn_child_args_env(process_t *parent, const char *path,
                                        int argc, const char *const *argv,
                                        int envc, const char *const *envp);
process_t *process_spawn_child_args_fds_env(process_t *parent, const char *path,
                                            int argc, const char *const *argv,
                                            int envc, const char *const *envp,
                                            const spawn_fds_t *fds);

process_t *process_find_by_pml4(uint64_t pml4_phys);
process_t *process_pin_by_pml4(uint64_t pml4_phys);
void process_unpin(process_t *p);
uint64_t process_rss_pages(process_t *p); // paginas presentes en sus VMA

void process_set_exe_path(process_t *p, const char *path);

// [FASE 4.2] Log de diagnóstico: imprime nombre + caps + counts.
// No-op si el proceso no es un .aur.
void process_aur_dump(const process_t *proc);

// [LinuxKPI L4] Identidad de una tarea (task_struct de la capa): tid, pid
// del proceso (o el tid en hilos del kernel), credenciales y nombre corto.
typedef struct task_info {
  uint32_t tid, tgid, uid, euid;
  struct process *proc; // NULL en hilos del kernel
  int is_kernel;
  char comm[16];
} task_info_t;
int task_info_get(task_t *t, task_info_t *out);

#endif // PROCESS_H