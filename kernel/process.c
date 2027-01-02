// kernel/process.c
#include "random.h"
#include "seccomp.h"
#include "userns.h"
#include "sysctl.h"
#include "flight.h"
#include "process.h"
#include "ext2.h"
#include "aur_loader.h"   // [FASE 4.2] struct aur_module_info + parse
#include "cpu.h"
#include "gdt.h"
#include "elf.h"
#include "futex.h"
#include "gfx/winsrv.h"
#include "heap.h"
#include "ipi.h"
#include "kthread.h"
#include "signal.h"
#include "klog.h"
#include "mutex.h"
#include "paging.h"
#include "pf.h"
#include "pmm.h"
#include "pty.h"
#include "pidfd_inotify.h"
#include "sched.h"
#include "serial.h"
#include "signalfd.h"
#include "string.h"
#include "swap.h"
#include "tarfs.h"
#include "uaccess.h"
#include "vdso.h"
#include "ptimer.h"
#include "vfs.h"
#include "wait.h"
#include <stddef.h>

// Paginas presentes en los VMA de `p` (cualquier proceso).
uint64_t process_rss_pages(process_t *p) {
  uint64_t n = 0;
  unsigned long f = vma_readers_lock(p);
  if (p->pml4_phys)
    for (vma_t *v = p->vma_list; v; v = v->next)
      n += paging_count_present_in((uint64_t *)phys_to_virt(p->pml4_phys),
                                   v->start, v->end);
  vma_readers_unlock(p, f);
  return n;
}

// Diagnostico de memoria agotada: quien tiene las paginas (RSS por proceso).
static int mem_hog_cb(process_t *p, void *arg) {
  (void)arg;
  if (!p->pml4_phys)
    return 0;
  uint64_t rss = process_rss_pages(p);
  if (rss >= 5000) // >= 20 MiB
    LOG_WARN("[MEMHOG] pid=%u '%s' rss=%lu MiB", p->pid, p->comm,
             (unsigned long)(rss / 256));
  return 0;
}
void mem_hog_report(void) {
  LOG_WARN("[MEMHOG] libres=%lu MiB de %lu MiB", 
           (unsigned long)(pmm_free_pages_count() / 256),
           (unsigned long)(pmm_total_usable_pages() / 256));
  process_for_each(mem_hog_cb, NULL);
}


#define USER_STACK_BASE 0x00007FFFF0000000ULL
#define USER_STACK_PAGES 4
#define USER_STACK_SIZE (USER_STACK_PAGES * PAGE_SIZE)

#define USER_HEAP_BASE 0x0000000040000000ULL
#define USER_HEAP_MAX 0x0000000048000000ULL // 128 MB max
#define USER_MMAP_BASE 0x00007e0000000000ULL

// El pid 1 queda reservado para init (process_load_init): los huerfanos pasan al
// pid 1, y los drivers .aur, que se cargan antes que init, no llaman a wait().
static uint32_t next_pid = 2;
static task_t *pid1_loader; // tarea que esta cargando init

static uint32_t pid_alloc(void) {
  task_t *me = sched_current();
  if (me && __atomic_load_n(&pid1_loader, __ATOMIC_ACQUIRE) == me) {
    __atomic_store_n(&pid1_loader, NULL, __ATOMIC_RELEASE);
    return 1;
  }
  return __sync_fetch_and_add(&next_pid, 1);
}
static process_t *process_list = NULL;
static spinlock_t process_lock;
static uint64_t next_user_vaddr = 0x0000000000400000ULL;

// [SEC] ASLR de usuario (Plan_Seguridad M1). kernel.randomize_va_space (0 = sin
// ASLR) y personality(ADDR_NO_RANDOMIZE) lo desactivan; sec.aslr=0 en cmdline.
#define ADDR_NO_RANDOMIZE 0x0040000u
static uint64_t aslr_pages(const process_t *p, int bits) {
  if (g_aslr_mode == 0 || (p && (p->persona & ADDR_NO_RANDOMIZE)))
    return 0;
  return (random_u64() & ((1ULL << bits) - 1)) << 12;
}

// Reader ELF sobre un vfs_node_t ya resuelto. No toca fds ni offset de
// fichero: usa directamente node->ops->read(node, offset, ...). El nodo
// se mantiene vivo por el llamante durante toda la carga.
struct elf_vfs_ctx {
  vfs_node_t *node;
};

// [4.5] Defaults POSIX. NOFILE limitado a MAX_PROCESS_FDS; NPROC
// acotado para que un fork bomb no llene la tabla. El resto infinito.
static void process_init_rlimits(process_t *proc) {
  if (!proc)
    return;
  for (int i = 0; i < RLIM_NLIMITS; i++) {
    proc->rlimits[i].rlim_cur = RLIM_INFINITY;
    proc->rlimits[i].rlim_max = RLIM_INFINITY;
  }
  proc->rlimits[RLIMIT_NOFILE].rlim_cur = MAX_PROCESS_FDS;
  proc->rlimits[RLIMIT_NOFILE].rlim_max = MAX_PROCESS_FDS;
  proc->rlimits[RLIMIT_NPROC].rlim_cur = 256;
  proc->rlimits[RLIMIT_NPROC].rlim_max = 256;
  proc->rlimits[RLIMIT_STACK].rlim_cur = 8 * 1024 * 1024;
  proc->rlimits[RLIMIT_STACK].rlim_max = RLIM_INFINITY;
}

static void set_proc_name_from_path(process_t *proc, const char *path) {
  const char *base = path;
  for (const char *p = path; *p; p++)
    if (*p == '/')
      base = p + 1;
  size_t n = 0;
  while (base[n] && n < sizeof(proc->name) - 1) {
    proc->name[n] = base[n];
    n++;
  }
  proc->name[n] = '\0';
}

void process_init(void) { spin_init(&process_lock); }

// ---------------------------------------------------------------------------
// [ENV] Helpers de entorno por proceso.
// ---------------------------------------------------------------------------
void process_clear_envp(process_t *proc) {
  if (!proc)
    return;
  for (int i = 0; i < PROCESS_ENVP_MAX; i++) {
    if (proc->envp[i]) {
      kfree(proc->envp[i]);
      proc->envp[i] = NULL;
    }
  }
}

int process_set_envp(process_t *proc, int envc, const char *const *envp) {
  if (!proc)
    return -EINVAL;
  if (envc < 0 || envc >= PROCESS_ENVP_MAX)
    return -EINVAL;

  process_clear_envp(proc);
  if (!envp || envc == 0)
    return 0;

  for (int i = 0; i < envc; i++) {
    if (!envp[i]) {
      process_clear_envp(proc);
      return -EINVAL;
    }
    size_t n = strlen(envp[i]);
    if (n == 0 || n >= PROCESS_ENV_STR_MAX) {
      process_clear_envp(proc);
      return -E2BIG;
    }
    char *copy = (char *)kmalloc(n + 1);
    if (!copy) {
      process_clear_envp(proc);
      return -ENOMEM;
    }
    memcpy(copy, envp[i], n + 1);
    proc->envp[i] = copy;
  }
  return 0;
}

int process_inherit_envp(const process_t *parent, process_t *child) {
  if (!parent || !child)
    return -EINVAL;
  process_clear_envp(child);
  for (int i = 0; i < PROCESS_ENVP_MAX && parent->envp[i]; i++) {
    size_t n = strlen(parent->envp[i]);
    char *copy = (char *)kmalloc(n + 1);
    if (!copy) {
      process_clear_envp(child);
      return -ENOMEM;
    }
    memcpy(copy, parent->envp[i], n + 1);
    child->envp[i] = copy;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// [3.3.d] argv del proceso.
// ---------------------------------------------------------------------------
void process_clear_argv(process_t *proc) {
  if (!proc)
    return;
  for (int i = 0; i < PROCESS_ARGV_MAX; i++) {
    if (proc->argv[i]) {
      kfree(proc->argv[i]);
      proc->argv[i] = NULL;
    }
  }
  proc->argc = 0;
}

int process_set_argv(process_t *proc, int argc, const char *const *argv) {
  if (!proc)
    return -EINVAL;
  if (argc < 0 || argc > PROCESS_ARGV_MAX)
    return -EINVAL;

  process_clear_argv(proc);
  if (!argv || argc == 0)
    return 0;

  for (int i = 0; i < argc; i++) {
    if (!argv[i]) {
      process_clear_argv(proc);
      return -EINVAL;
    }
    // [FIX] argv[i] puede ser "" (string vacío). Linux lo permite:
    // `grep "" fichero`, `awk '...' ""`, etc. Solo rechazamos si
    // excede el límite o es NULL (ya filtrado arriba).
    size_t n = strlen(argv[i]);
    if (n >= PROCESS_ARG_STR_MAX) {
      process_clear_argv(proc);
      return -E2BIG;
    }
    char *copy = (char *)kmalloc(n + 1);
    if (!copy) {
      process_clear_argv(proc);
      return -ENOMEM;
    }
    memcpy(copy, argv[i], n + 1);
    proc->argv[i] = copy;
  }
  proc->argc = argc;
  return 0;
}

int process_inherit_argv(const process_t *parent, process_t *child) {
  if (!parent || !child)
    return -EINVAL;
  process_clear_argv(child);
  for (int i = 0; i < parent->argc && i < PROCESS_ARGV_MAX; i++) {
    if (!parent->argv[i])
      break;
    size_t n = strlen(parent->argv[i]);
    char *copy = (char *)kmalloc(n + 1);
    if (!copy) {
      process_clear_argv(child);
      return -ENOMEM;
    }
    memcpy(copy, parent->argv[i], n + 1);
    child->argv[i] = copy;
  }
  child->argc = parent->argc;
  return 0;
}

// [3.3.d] Iterador de process_list. cb bajo process_lock.
void process_for_each(process_iter_cb_t cb, void *arg) {
  if (!cb)
    return;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t *p = process_list;
  while (p) {
    process_t *next = p->next; // por si cb alterase algo (no debería)
    if (cb(p, arg) != 0)
      break;
    p = next;
  }
  spin_unlock_irqrestore(&process_lock, flags);
}

// ---------------------------------------------------------------------------
// [RUSAGE] Contabilidad de CPU por proceso.
//
// La tarea solo corre en una CPU a la vez (garantizado por on_cpu y
// el scheduler), así que un `++` sin lock sobre proc->cpu_ticks_user
// es correcto: nadie más escribe este campo concurrentemente.
//
// Solo cuentan tareas con proc != NULL. Las idle y kmain_task no son
// procesos y no aparecen en wait4.
// ---------------------------------------------------------------------------
void process_account_tick(task_t *t) {
  if (t && t->proc) {
    // Un tick dentro de una syscall es tiempo de sistema (stime); fuera, de
    // usuario. Mismo criterio que sched_prof_tick().
    if (t->syscall_regs)
      __atomic_fetch_add(&t->proc->cpu_ticks_sys, 1, __ATOMIC_RELAXED);
    else
      t->proc->cpu_ticks_user++;
    ptimer_account_tick(t); // ITIMER_VIRTUAL / ITIMER_PROF
  }
}

void process_cpu_times(process_t *p, uint64_t *user, uint64_t *sys) {
  uint64_t total = __atomic_load_n(&p->run_ns, __ATOMIC_RELAXED), u, s;
  cputime_split(total, p->cpu_ticks_user, p->cpu_ticks_sys, &u, &s);
  // Como Linux: al cambiar la proporcion, ninguno de los dos retrocede.
  if (s < p->stime_max)
    s = p->stime_max;
  u = total > s ? total - s : 0;
  if (u < p->utime_max) {
    u = p->utime_max;
    s = total - u > p->stime_max && total > u ? total - u : p->stime_max;
  }
  *user = p->utime_max = u;
  *sys = p->stime_max = s;
}

bool process_signal_is_pending(uint32_t pid, int sig) {
  bool r = false;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  for (process_t *p = process_list; p; p = p->next) {
    if (p->pid == pid) {
      r = !p->is_zombie &&
          (__atomic_load_n(&p->pending_signals, __ATOMIC_ACQUIRE) &
           (1ULL << sig)) != 0;
      break;
    }
  }
  spin_unlock_irqrestore(&process_lock, flags);
  return r;
}

process_t *process_current(void) {
  task_t *t = sched_current();
  return t ? t->proc : NULL;
}

static int64_t elf_read_vfs(void *ctx, uint64_t offset, size_t size,
                            void *buf) {
  struct elf_vfs_ctx *c = (struct elf_vfs_ctx *)ctx;
  if (!c->node || !c->node->ops || !c->node->ops->read)
    return -1;
  return c->node->ops->read(c->node, offset, size, buf);
}

// ---------------------------------------------------------------------------
// [2.4] Traduce PF_* de un segmento ELF a flags de PTE.
//   - Siempre PTE_USER (el kernel no necesita mapear estas páginas).
//   - PF_W → PTE_WRITABLE.
//   - PF_X ausente → PTE_NX.
// x86 no tiene bit "no read": un segmento r--p y otro rw-p comparten
// PTE_USER; la única diferencia es PTE_WRITABLE.
// ---------------------------------------------------------------------------
static uint64_t elf_seg_to_pte_flags(uint32_t pf) {
  uint64_t fl = PTE_USER;
  if (pf & PF_W)
    fl |= PTE_WRITABLE;
  if (!(pf & PF_X))
    fl |= PTE_NX;
  return fl;
}

// ---------------------------------------------------------------------------
// [cwd] Inicializa proc->cwd a partir de `src`. Si `src` es NULL o vacío,
// usa "/". Trunca si hace falta.
// ---------------------------------------------------------------------------
static spinlock_t g_fs_lock;

unsigned long process_fs_lock(void) { return spin_lock_irqsave(&g_fs_lock); }
void process_fs_unlock(unsigned long f) { spin_unlock_irqrestore(&g_fs_lock, f); }

static void process_set_cwd(process_t *proc, const char *src) {
  if (!proc || !proc->fs)
    return;
  const char *s = (src && src[0]) ? src : "/";
  size_t n = strlen(s);
  if (n >= sizeof(proc->fs->cwd))
    n = sizeof(proc->fs->cwd) - 1;
  unsigned long fl = spin_lock_irqsave(&g_fs_lock);
  memcpy(proc->fs->cwd, s, n);
  proc->fs->cwd[n] = '\0';
  spin_unlock_irqrestore(&g_fs_lock, fl);
}

int process_fs_set_cwd(process_t *p, const char *path) {
  size_t n = strlen(path);
  if (n >= sizeof(p->fs->cwd))
    return -ENAMETOOLONG;
  unsigned long fl = spin_lock_irqsave(&g_fs_lock);
  memcpy(p->fs->cwd, path, n + 1);
  spin_unlock_irqrestore(&g_fs_lock, fl);
  return 0;
}

int process_fs_snapshot(process_t *p, char *cwd, size_t cn, char *root, size_t rn) {
  int has = 0;
  unsigned long fl = spin_lock_irqsave(&g_fs_lock);
  fs_t *f = p->fs;
  if (cwd && cn) {
    const char *c = f && f->cwd[0] ? f->cwd : "/";
    size_t n = strlen(c);
    if (n >= cn)
      n = cn - 1;
    memcpy(cwd, c, n);
    cwd[n] = '\0';
  }
  if (f && f->root) {
    has = 1;
    if (root && rn) {
      size_t n = strlen(f->root);
      if (n >= rn)
        n = rn - 1;
      memcpy(root, f->root, n);
      root[n] = '\0';
    }
  }
  spin_unlock_irqrestore(&g_fs_lock, fl);
  return has;
}

int process_fs_has_root(process_t *p) {
  return process_fs_snapshot(p, NULL, 0, NULL, 0);
}

uint32_t process_umask(process_t *p) {
  unsigned long fl = spin_lock_irqsave(&g_fs_lock);
  uint32_t m = p->fs ? p->fs->umask : 022;
  spin_unlock_irqrestore(&g_fs_lock, fl);
  return m;
}

uint32_t process_umask_set(process_t *p, uint32_t m) {
  unsigned long fl = spin_lock_irqsave(&g_fs_lock);
  uint32_t old = p->fs->umask;
  p->fs->umask = m;
  spin_unlock_irqrestore(&g_fs_lock, fl);
  return old;
}

void process_fs_swap(process_t *p, fs_t *nfs) {
  unsigned long fl = spin_lock_irqsave(&g_fs_lock);
  fs_t *old = p->fs;
  p->fs = nfs;
  spin_unlock_irqrestore(&g_fs_lock, fl);
  fs_put(old); // quien lo leia lo copio bajo el cerrojo: ya nadie lo usa
}

fs_t *fs_alloc(void) {
  fs_t *f = (fs_t *)kzalloc(sizeof(*f));
  if (!f)
    return NULL;
  f->refs = 1;
  f->umask = 022;
  f->cwd[0] = '/';
  return f;
}

fs_t *fs_dup(const fs_t *src) {
  fs_t *f = fs_alloc();
  if (!f)
    return NULL;
  if (src) {
    // El origen puede cambiar mientras se copia (otro hilo con CLONE_FS).
    char *root = NULL;
    for (int tries = 0; tries < 4; tries++) {
      size_t need = 0;
      unsigned long fl = spin_lock_irqsave(&g_fs_lock);
      if (src->root)
        need = strlen(src->root) + 1;
      spin_unlock_irqrestore(&g_fs_lock, fl);
      char *nr = need ? (char *)kmalloc(need) : NULL;
      if (need && !nr) {
        kfree(f);
        return NULL;
      }
      fl = spin_lock_irqsave(&g_fs_lock);
      size_t now = src->root ? strlen(src->root) + 1 : 0;
      if (now == need) {
        if (need)
          memcpy(nr, src->root, need);
        f->umask = src->umask;
        memcpy(f->cwd, src->cwd, sizeof(f->cwd));
        spin_unlock_irqrestore(&g_fs_lock, fl);
        root = nr;
        goto copied;
      }
      spin_unlock_irqrestore(&g_fs_lock, fl);
      if (nr)
        kfree(nr);
    }
    kfree(f);
    return NULL;
  copied:
    f->root = root;
  }
  return f;
}

fs_t *fs_get(fs_t *fs) {
  if (fs)
    __atomic_fetch_add(&fs->refs, 1, __ATOMIC_ACQ_REL);
  return fs;
}

void fs_put(fs_t *fs) {
  if (!fs || __atomic_sub_fetch(&fs->refs, 1, __ATOMIC_ACQ_REL) != 0)
    return;
  if (fs->root)
    kfree(fs->root);
  kfree(fs);
}

void fs_set_root(fs_t *fs, char *newroot) {
  unsigned long fl = spin_lock_irqsave(&g_fs_lock);
  char *old = fs->root;
  fs->root = newroot;
  spin_unlock_irqrestore(&g_fs_lock, fl);
  if (old)
    kfree(old); // los lectores copian bajo el cerrojo
}

// ---------------------------------------------------------------------------
// [SIG] Inicializa el estado de señales de un proceso recién creado.
// ---------------------------------------------------------------------------
static void process_init_signals(process_t *proc) {
  if (!proc)
    return;
  proc->pending_signals = 0;
  for (int i = 0; i < SIG_MAX; i++) {
    proc->sigactions[i].handler = SIG_DFL;
    proc->sigactions[i].flags = 0;
    proc->sigactions[i].restorer = NULL;
    proc->sigactions[i].mask = 0;
  }
  // [SIGALTSTACK] Estado inicial: sin pila alternativa (SS_DISABLE=2).
  proc->sigaltstack_sp = 0;
  proc->sigaltstack_size = 0;
  proc->sigaltstack_flags = 2;
  proc->_sigaltstack_pad = 0;
}

// ---------------------------------------------------------------------------
// [musl] Info necesaria para construir el auxv. La rellena
// process_spawn_streaming_* justo después de elf_load_streaming.
// ---------------------------------------------------------------------------
typedef struct {
  uint64_t phdr_vaddr;
  uint64_t entry;
  uint16_t phnum;
  uint16_t phent;
  uint64_t vdso_base; // ← NUEVO
  // [U1.4] Credenciales que verá el proceso tras execve (AT_UID.. y AT_SECURE).
  uint32_t uid, euid, gid, egid;
  int secure;
} proc_auxv_info_t;

// ---------------------------------------------------------------------------
// [Fase 3.2 / musl] Construcción del arg block + envp + auxv en el stack.
//
// Layout al entrar al entry point (x86_64 SysV, Linux ABI):
//
//   [rsp + 0]                   = argc
//   [rsp + 8]                   = argv[0]
//   ...
//   [rsp + 8*(argc+1)]          = NULL                (terminador argv)
//   [rsp + 8*(argc+2)]          = envp[0]
//   ...
//   [rsp + 8*(argc+2+envc)]     = NULL                (terminador envp)
//   [rsp + 8*(argc+3+envc)]     = auxv[0].type
//   [rsp + 8*(argc+3+envc)+8]   = auxv[0].val
//   ...
//   [rsp + ...]                 = AT_NULL (0), 0
//   [rsp + ...]                 = "arg0\0arg1\0...\0execfn\0" + 16 bytes random
//
// El puntero de AT_RANDOM apunta a 16 bytes aleatorios en la zona de strings.
// El puntero de AT_EXECFN apunta al path del binario.
//
// Devuelve el nuevo RSP (16-byte aligned) o 0 en error.
// ---------------------------------------------------------------------------
static uint64_t setup_arg_block(uint64_t *pml4, uint64_t stack_top, int argc,
                                const char *const *argv, int envc,
                                const char *const *envp,
                                const proc_auxv_info_t *ai, const char *execfn,
                                uint64_t at_base) {
  if (argc < 0 || argc > PROCESS_ARGV_MAX)
    return 0;
  if (argc > 0 && !argv)
    return 0;
  if (envc < 0 || envc > PROCESS_ENVP_MAX)
    return 0;
  if (envc > 0 && !envp)
    return 0;

  // --- Medir strings ---
  uint64_t argv_strings = 0;
  for (int i = 0; i < argc; i++) {
    if (!argv[i])
      return 0;
    size_t n = strlen(argv[i]) + 1;
    if (n > 4096)
      return 0;
    argv_strings += n;
  }
  uint64_t envp_strings = 0;
  for (int i = 0; i < envc; i++) {
    if (!envp[i])
      return 0;
    size_t n = strlen(envp[i]) + 1;
    if (n > 4096)
      return 0;
    envp_strings += n;
  }
  uint64_t execfn_len = execfn ? (strlen(execfn) + 1) : 1;
  if (execfn_len > 4096)
    execfn_len = 4096;

  // --- Tamaños de cada zona ---
  const int N_AUXV_TOTAL = 19; // 18 entradas reales + AT_NULL

  uint64_t argc_sz = 8;
  uint64_t argv_sz = ((uint64_t)argc + 1) * 8;
  uint64_t envp_sz = ((uint64_t)envc + 1) * 8;
  uint64_t auxv_sz = (uint64_t)N_AUXV_TOTAL * 16;
  uint64_t strings_sz = argv_strings + envp_strings + execfn_len + 16;
  strings_sz = (strings_sz + 7) & ~7ULL;

  uint64_t total = argc_sz + argv_sz + envp_sz + auxv_sz + strings_sz;
  total = (total + 15) & ~15ULL;
  if (total > stack_top)
    return 0;
  uint64_t new_rsp = (stack_top - total) & ~0xFULL;

  uint8_t *scratch = (uint8_t *)kzalloc(total);
  if (!scratch)
    return 0;

  uint64_t off = 0;
  *(uint64_t *)(scratch + off) = (uint64_t)argc;
  off += 8;

  // La zona de strings empieza justo después del auxv.
  uint64_t str_off = argc_sz + argv_sz + envp_sz + auxv_sz;

  // --- argv[] ---
  for (int i = 0; i < argc; i++) {
    size_t n = strlen(argv[i]) + 1;
    memcpy(scratch + str_off, argv[i], n);
    *(uint64_t *)(scratch + off) = new_rsp + str_off;
    off += 8;
    str_off += n;
  }
  *(uint64_t *)(scratch + off) = 0; // argv terminator
  off += 8;

  // --- envp[] ---
  for (int i = 0; i < envc; i++) {
    size_t n = strlen(envp[i]) + 1;
    memcpy(scratch + str_off, envp[i], n);
    *(uint64_t *)(scratch + off) = new_rsp + str_off;
    off += 8;
    str_off += n;
  }
  *(uint64_t *)(scratch + off) = 0; // envp terminator
  off += 8;

  // --- 16 bytes random para AT_RANDOM ---
  uint64_t random_va = new_rsp + str_off;
  {
    random_bytes(scratch + str_off, 16);
  }
  str_off += 16;

  // --- AT_EXECFN string ---
  uint64_t execfn_va = new_rsp + str_off;
  if (execfn) {
    size_t n = strlen(execfn) + 1;
    memcpy(scratch + str_off, execfn, n);
    str_off += n;
  } else {
    scratch[str_off] = '\0';
    str_off += 1;
  }

// --- auxv ---
#define PUSH_AUXV(t, v)                                                        \
  do {                                                                         \
    *(uint64_t *)(scratch + off) = (uint64_t)(t);                              \
    off += 8;                                                                  \
    *(uint64_t *)(scratch + off) = (uint64_t)(v);                              \
    off += 8;                                                                  \
  } while (0)

  PUSH_AUXV(3, ai ? ai->phdr_vaddr : 0);      // AT_PHDR
  PUSH_AUXV(4, ai ? (uint64_t)ai->phent : 0); // AT_PHENT
  PUSH_AUXV(5, ai ? (uint64_t)ai->phnum : 0); // AT_PHNUM
  PUSH_AUXV(6, PAGE_SIZE);                    // AT_PAGESZ
  PUSH_AUXV(7, at_base);                      // AT_BASE
  PUSH_AUXV(33, ai ? ai->vdso_base : 0);      // AT_SYSINFO_EHDR ← NUEVO
  PUSH_AUXV(8, 0);                            // AT_FLAGS
  PUSH_AUXV(9, ai ? ai->entry : 0);           // AT_ENTRY
  PUSH_AUXV(11, ai ? (uint64_t)ai->uid : 0);   // AT_UID
  PUSH_AUXV(12, ai ? (uint64_t)ai->euid : 0);   // AT_EUID
  PUSH_AUXV(13, ai ? (uint64_t)ai->gid : 0);   // AT_GID
  PUSH_AUXV(14, ai ? (uint64_t)ai->egid : 0);   // AT_EGID
  PUSH_AUXV(16, 0);                           // AT_HWCAP
  PUSH_AUXV(17, 100);                         // AT_CLKTCK
  PUSH_AUXV(23, ai ? (uint64_t)(ai->secure != 0) : 0); // AT_SECURE
  PUSH_AUXV(25, random_va);                   // AT_RANDOM
  PUSH_AUXV(26, 0);                           // AT_HWCAP2
  PUSH_AUXV(31, execfn_va);                   // AT_EXECFN
  PUSH_AUXV(0, 0);                            // AT_NULL
#undef PUSH_AUXV

  // Los dos "carriles" (off = punteros, str_off = strings) son
  // independientes. off termina exactamente en
  // argc_sz+argv_sz+envp_sz+auxv_sz. str_off termina en eso + los bytes
  // reales de strings, que puede ser < strings_sz por el redondeo a 8.
  // Lo único que hay que garantizar es que str_off no se salga del buffer.
  if (off > total || str_off > total) {
    LOG_ERR("[PROC] setup_arg_block: overflow off=%llu str_off=%llu total=%llu",
            (unsigned long long)off, (unsigned long long)str_off,
            (unsigned long long)total);
    kfree(scratch);
    return 0;
  }

  // --- Copiar al stack del usuario ---
  uint64_t va = new_rsp;
  uint64_t src = 0;
  while (src < total) {
    uint64_t page_va = va & ~0xFFFULL;
    uint64_t page_off = va & 0xFFFULL;
    uint64_t avail = PAGE_SIZE - page_off;
    uint64_t chunk = total - src;
    if (chunk > avail)
      chunk = avail;

    uint64_t phys = paging_get_phys_in(pml4, page_va);
    if (!phys) { // argumentos y entorno de mas de USER_STACK_SIZE
      phys = pmm_alloc_page();
      if (phys)
        clear_page(phys_to_virt(phys));
      if (!phys ||
          paging_map_page_in(pml4, page_va, phys,
                             PTE_USER | PTE_WRITABLE | PTE_PRESENT | PTE_NX) != 0) {
        if (phys)
          pmm_free_page(phys);
        kfree(scratch);
        return 0;
      }
    }
    memcpy((uint8_t *)phys_to_virt(phys) + page_off, scratch + src, chunk);
    va += chunk;
    src += chunk;
  }

  kfree(scratch);
  return new_rsp;
}

// ---------------------------------------------------------------------------
// [3.4.b] Inicializa las credenciales de un proceso recién creado.
// Todo arranca como root con umask 022 (default POSIX).
// ---------------------------------------------------------------------------
static void process_init_creds(process_t *proc) {
  if (!proc)
    return;
  proc->uid = 0;
  proc->euid = 0;
  proc->suid = 0;
  proc->fsuid = 0;
  proc->gid = 0;
  proc->egid = 0;
  proc->sgid = 0;
  proc->fsgid = 0;
  if (proc->fs)
    process_umask_set(proc, 022);
  proc->cap_eff = proc->cap_prm = proc->cap_bnd = CAP_FULL_MASK;
  proc->cap_inh = proc->cap_amb = 0;
  proc->keepcaps = 0;
  // [5.1] Coherente con Linux: el proceso inicial arranca con el grupo
  // root como suplementario. Sin esto, `id` omite `groups=` y algunos
  // applets que iteran getgroups() ven una lista vacía.
  proc->ngroups = 1;
  proc->groups[0] = 0;
  for (int i = 1; i < NGROUPS_MAX; i++)
    proc->groups[i] = 0;

  process_init_rlimits(proc);
}

// VMA de los segmentos de un ELF cargado por elf_load_streaming*. 0 o -1.
static int map_elf_segs(process_t *proc, const elf_segment_t *segs, int n,
                        vfs_node_t *node) {
  file_descriptor_t *lf = NULL;
  int rc = 0;
  for (int i = 0; i < n && rc == 0; i++) {
    const elf_segment_t *g = &segs[i];
    uint64_t fl = elf_seg_to_pte_flags(g->flags);
    uint64_t file_end = elf_seg_file_end(g);
    if (!g->lazy) {
      if (!vma_create_elf(proc, g->vaddr_start, g->vaddr_end, fl, node))
        rc = -1;
      continue;
    }
    if (file_end > g->vaddr_start) {
      if (!lf && !(lf = vfs_kernel_fd_new(node, O_RDONLY))) {
        rc = -1;
        break;
      }
      vma_t *v = vma_create_file(proc, g->vaddr_start, file_end, fl, lf,
                                 g->file_off);
      if (!v) {
        rc = -1;
        break;
      }
      v->type = VMA_SHARED;
      v->pad = VMA_F_PRIVRO;
      uint64_t len = file_end - g->vaddr_start;
      if (len >= (256u << 10) && node->fs && node->fs->name &&
          strcmp(node->fs->name, "ext2") == 0)
        ext2_warm_mapping(node, g->file_off, len);
    }
    if (g->vaddr_end > file_end &&
        !vma_create(proc, file_end, g->vaddr_end, fl, VMA_ANON))
      rc = -1;
  }
  if (lf)
    vfs_fd_put_ref(lf);
  return rc;
}

// ---------------------------------------------------------------------------
// [2.3] Calcula start_code/end_code/start_data/end_data a partir de los
// segmentos PT_LOAD de un ELF (ya relocados y alineados a página).
//   start_code/end_code → rango de segmentos con PF_X (.text)
//   start_data/end_data → rango de segmentos con PF_W (.data/.bss)
// Si no hay ninguno, deja 0. Se usa para /proc/<pid>/stat campos 26/27
// y 45/46.
// ---------------------------------------------------------------------------
// Como Linux: el brk empieza justo detrás del ejecutable (antes era fijo en
// 0x40000000, dentro de los 4 GiB bajos que Wine reserva para Windows) y
// los mmap sin dirección van altos (USER_MMAP_BASE).
static void set_brk_after_exe(process_t *proc, const elf_segment_t *segs,
                              int n) {
  uint64_t end = 0;
  for (int i = 0; i < n; i++)
    if (segs[i].vaddr_end > end)
      end = segs[i].vaddr_end;
  if (!end)
    return;
  end = (end + 0xFFFULL) & ~0xFFFULL;
  end += aslr_pages(proc, 13); // brk aleatorio (hasta 32 MiB tras el ejecutable)
  proc->heap_start = end;
  proc->heap_end = end;
  proc->heap_max = end + (USER_HEAP_MAX - USER_HEAP_BASE);
}

static void calc_elf_code_data_ranges(const elf_segment_t *segs, int n,
                                      uint64_t *sc, uint64_t *ec, uint64_t *sd,
                                      uint64_t *ed) {
  *sc = *ec = *sd = *ed = 0;
  for (int i = 0; i < n; i++) {
    if (segs[i].flags & PF_X) {
      if (*sc == 0 || segs[i].vaddr_start < *sc)
        *sc = segs[i].vaddr_start;
      if (segs[i].vaddr_end > *ec)
        *ec = segs[i].vaddr_end;
    }
    if (segs[i].flags & PF_W) {
      if (*sd == 0 || segs[i].vaddr_start < *sd)
        *sd = segs[i].vaddr_start;
      if (segs[i].vaddr_end > *ed)
        *ed = segs[i].vaddr_end;
    }
  }
}

// ---------------------------------------------------------------------------
// [FASE 4.2] Log de diagnóstico de .aur. No-op si el proceso no es .aur.
// ---------------------------------------------------------------------------
void process_aur_dump(const process_t *proc) {
  if (!proc || !proc->aur.name[0])
    return;
  LOG_INFO("[AUR] pid=%u '%s' caps=0x%x ring=%u bus=%d devfd=%d ipc=%d",
           proc->pid, proc->aur.name, proc->aur.caps, proc->aur.ring_per_cpu,
           proc->aur.bus_match_count, proc->aur.devfd_count,
           proc->aur.ipc_count);
}

// ---------------------------------------------------------------------------
// Spawn desde un buffer ELF contiguo (path clásico, sin argv ni cwd
// heredado). Se mantiene para tests y para futuros exec().
// ---------------------------------------------------------------------------
static process_t *process_spawn_with_ppid(const char *name,
                                          const void *elf_data, size_t elf_size,
                                          uint32_t ppid) {
  if (!elf_data || elf_size < sizeof(Elf64_Ehdr)) {
    LOG_ERR("[PROC] Datos ELF inválidos");
    return NULL;
  }
  if (elf_validate(elf_data, elf_size) != 0) {
    LOG_ERR("[PROC] ELF no válido");
    return NULL;
  }

  uint64_t pml4_phys = paging_clone_kernel_space();
  if (!pml4_phys) {
    LOG_ERR("[PROC] Fallo al clonar PML4");
    return NULL;
  }
  uint64_t *pml4 = (uint64_t *)phys_to_virt(pml4_phys);

  uint64_t load_base = __sync_fetch_and_add(&next_user_vaddr, 0x200000ULL);

  uint64_t entry = 0;
  if (elf_load(elf_data, elf_size, pml4, load_base, &entry) != 0) {
    LOG_ERR("[PROC] Fallo al cargar ELF");
    paging_free_user_space(pml4_phys);
    return NULL;
  }

  uint64_t stack_base = USER_STACK_BASE;
  uint64_t stack_top = stack_base + USER_STACK_SIZE;
  LOG_INFO("[PROC] Mapeando stack de usuario en %p - %p", (void *)stack_base,
           (void *)stack_top);

  for (uint64_t off = 0; off < USER_STACK_SIZE; off += PAGE_SIZE) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) {
      LOG_ERR("[PROC] Fallo al asignar página física para stack");
      paging_free_user_space(pml4_phys);
      return NULL;
    }
    memset(phys_to_virt(phys), 0, PAGE_SIZE);
    if (paging_map_page_in(pml4, stack_base + off, phys,
                           PTE_USER | PTE_WRITABLE | PTE_PRESENT | PTE_NX) !=
        0) {
      pmm_free_page(phys);
      LOG_ERR("[PROC] Fallo al mapear página de stack");
      paging_free_user_space(pml4_phys);
      return NULL;
    }
  }

  task_t *task = sched_create_user_task_stopped((void (*)(void))entry,
                                                stack_top, pml4_phys);
  if (!task) {
    LOG_ERR("[PROC] Fallo al crear tarea");
    paging_free_user_space(pml4_phys);
    return NULL;
  }

  process_t *proc = (process_t *)kzalloc(sizeof(process_t));
  if (!proc) {
    task_put(task);
    paging_free_user_space(pml4_phys);
    LOG_ERR("[PROC] Error al asignar process_t");
    return NULL;
  }
  proc->fs = fs_alloc();
  if (!proc->fs) {
    kfree(proc);
    task_put(task);
    paging_free_user_space(pml4_phys);
    return NULL;
  }

  proc->pid = pid_alloc();
  proc->ppid = ppid;
  proc->exit_code = 0;
  proc->is_zombie = 0;
  proc->team_size = 1;
  proc->ctty = NULL;

  set_proc_name_from_path(proc, name);
  proc->task = task;
  task_get(task);
  proc->pml4_phys = pml4_phys;
  proc->load_base = load_base;
  proc->heap_start = USER_HEAP_BASE;
  proc->heap_end = USER_HEAP_BASE;
  proc->heap_max = USER_HEAP_MAX;

  proc->vma_list = NULL;
  proc->vma_cache = NULL;
  proc->vma_root = NULL;
  spin_init(&proc->vma_lock);
  proc->stack_base = stack_base;
  proc->stack_low = stack_base - MAX_STACK_GROWTH;
  proc->stack_top = stack_top;
  proc->stack_guard = proc->stack_low;
  proc->stack_low += PAGE_SIZE;

  proc->fs_base = 0;

  // [2.3] Campos para /proc/<pid>/stat.
  proc->start_tick = sched_get_ticks();
  proc->start_code = 0;
  proc->end_code = 0;
  proc->start_data = 0;
  proc->end_data = 0;
  proc->arg_start = 0;
  proc->arg_end = 0;
  proc->env_start = 0;
  proc->env_end = 0;

  // [cwd] Este path no hereda cwd. Arranca en "/".
  process_set_cwd(proc, "/");
  // [SIG] Estado de señales inicial.
  process_init_signals(proc);

  process_init_creds(proc);

  const Elf64_Ehdr *ehdr = (const Elf64_Ehdr *)elf_data;
  uint64_t elf_vma_start = ~0ULL;
  uint64_t elf_vma_end = 0;
  const Elf64_Phdr *phdrs =
      (const Elf64_Phdr *)((const uint8_t *)elf_data + ehdr->e_phoff);

  for (uint16_t pi = 0; pi < ehdr->e_phnum; pi++) {
    const Elf64_Phdr *ph = &phdrs[pi];
    if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
      continue;

    uint64_t seg_start = ph->p_vaddr;
    uint64_t seg_end = ph->p_vaddr + ph->p_memsz;
    if (seg_end < seg_start)
      continue;

    if (ehdr->e_type == ET_DYN) {
      uint64_t relocated_start = seg_start + load_base;
      uint64_t relocated_end = seg_end + load_base;
      if (relocated_start < seg_start || relocated_end < seg_end)
        continue;
      seg_start = relocated_start;
      seg_end = relocated_end;
    }

    seg_start &= ~0xFFFULL;
    if (seg_end > ~0xFFFULL)
      seg_end = ~0ULL;
    else
      seg_end = (seg_end + 0xFFFULL) & ~0xFFFULL;

    if (seg_end <= seg_start)
      continue;

    // [2.3] Rango de código y datos para /proc/<pid>/stat.
    if (ph->p_flags & PF_X) {
      if (proc->start_code == 0 || seg_start < proc->start_code)
        proc->start_code = seg_start;
      if (seg_end > proc->end_code)
        proc->end_code = seg_end;
    }
    if (ph->p_flags & PF_W) {
      if (proc->start_data == 0 || seg_start < proc->start_data)
        proc->start_data = seg_start;
      if (seg_end > proc->end_data)
        proc->end_data = seg_end;
    }

    if (seg_start < elf_vma_start)
      elf_vma_start = seg_start;
    if (seg_end > elf_vma_end)
      elf_vma_end = seg_end;
  }

  if (elf_vma_start == ~0ULL || elf_vma_start >= elf_vma_end ||
      !vma_create_elf(proc, elf_vma_start, elf_vma_end, PTE_USER | PTE_NX,
                      NULL)) {
    LOG_ERR("[PROC] No se pudo crear VMA ELF");
    task_put(task);
    task_put(task);
    paging_free_user_space(pml4_phys);
    kfree(proc);
    return NULL;
  }

  if (!vma_create(proc, proc->stack_low, proc->stack_top,
                  PTE_USER | PTE_WRITABLE | PTE_NX, VMA_STACK)) {
    LOG_ERR("[PROC] No se pudo crear VMA stack");
    vma_destroy_all(proc);
    task_put(task);
    task_put(task);
    paging_free_user_space(pml4_phys);
    kfree(proc);
    return NULL;
  }

  for (int f = 0; f < MAX_PROCESS_FDS; f++)
    proc->fds[f] = NULL;
  proc->fds[0] = vfs_create_stdio_fd(0);
  proc->fds[1] = vfs_create_stdio_fd(1);
  proc->fds[2] = vfs_create_stdio_fd(2);

  fd_cloexec_clear_all(proc);

  mutex_init(&proc->mm_lock);
  proc->mm_owner = NULL;
  proc->mm_depth = 0;
  mutex_init(&proc->fd_lock);
  wait_queue_init(&proc->child_wq);
  wait_queue_init(&proc->mm_wq);

  // Enlazar tarea ↔ proceso ANTES de publicar la tarea.
  task->proc = proc;

  // Publicar en process_list con lock.
  unsigned long flags = spin_lock_irqsave(&process_lock);
  proc->next = process_list;
  process_list = proc;
  spin_unlock_irqrestore(&process_lock, flags);

  // Lo ÚLTIMO: hacer la tarea runnable.
  sched_publish_task(task);

  LOG_INFO("[PROC] Proceso '%s' creado (PID=%u)", name, proc->pid);
  return proc;
}

process_t *process_spawn(const char *name, const void *elf_data,
                         size_t elf_size) {
  return process_spawn_with_ppid(name, elf_data, elf_size, 0);
}

// ---------------------------------------------------------------------------
// [Fase 3.2] Spawn con reader streaming + argv + cwd heredado.
// ---------------------------------------------------------------------------
// [U1.4] Ids efectivos que tendrá `p` al ejecutar `exe` (Linux): setuid/setgid
// fijan euid/egid al dueño del fichero. Devuelve AT_SECURE.
static int exec_ids(const process_t *p, const vfs_node_t *exe, const char *path,
                    uint32_t *euid, uint32_t *egid) {
  *euid = p->euid;
  *egid = p->egid;
  // [U2] nosuid: los volúmenes FAT32 (/data, USB) nunca conceden setuid/setgid.
  if (exe && !p->no_new_privs &&
      !p->userns && // en un userns (con montajes propios) nunca
      !(exe->fs && exe->fs->name && strcmp(exe->fs->name, "fat32") == 0) &&
      !((vfs_mount_flags(path) | exe->mflags) & VFS_MS_NOSUID)) { // mount -o nosuid
    if (exe->mode & S_ISUID)
      *euid = exe->uid;
    if (exe->mode & S_ISGID)
      *egid = exe->gid;
  }
  return (*euid != p->uid) || (*egid != p->gid) || (*euid != p->euid) ||
         (*egid != p->egid);
}

// [U6] Credenciales tras ejecutar un binario (Linux, sin caps de fichero): un
// proceso "root" (uid o euid 0) gana permitidas = bounding; el resto, solo
// ambient.
static void exec_apply_ids(process_t *p, uint32_t euid, uint32_t egid) {
  uint64_t fp = (uid_rootlike(p, p->uid) || uid_rootlike(p, euid)) ? CAP_FULL_MASK : 0;
  uint64_t fe = uid_rootlike(p, euid) ? CAP_FULL_MASK : 0;
  uint64_t amb = (euid != p->euid || egid != p->egid) ? 0 : p->cap_amb;
  uint64_t prm = (p->cap_inh & fp) | (fp & p->cap_bnd) | amb;
  p->cap_amb = amb;
  p->cap_prm = prm;
  p->cap_eff = fe ? prm : amb;
  p->keepcaps = 0;
  p->euid = p->suid = p->fsuid = euid;
  p->egid = p->sgid = p->fsgid = egid;
}

// Lo que exigen execve y spawn antes de ejecutar un fichero: montaje sin
// noexec, algún bit x y permiso de ejecución del que llama. Sin esto último se
// podría lanzar un setuid reservado a un grupo (4750).
static int exec_may(vfs_node_t *exe, const char *path) {
  if ((vfs_mount_flags(path) | exe->mflags) & VFS_MS_NOEXEC) // mount -o noexec
    return -EACCES;
  if ((exe->mode & 0111) == 0 || vfs_check_access(exe, VFS_X_OK) != 0)
    return -EACCES;
  return 0;
}

// Un hijo (fork o spawn) nace con las credenciales y el confinamiento del padre.
static void process_copy_creds(process_t *child, process_t *parent) {
  child->uid = parent->uid;
  child->euid = parent->euid;
  child->suid = parent->suid;
  child->fsuid = parent->fsuid;
  child->gid = parent->gid;
  child->egid = parent->egid;
  child->sgid = parent->sgid;
  child->fsgid = parent->fsgid;
  child->no_new_privs = parent->no_new_privs;
  seccomp_inherit(child, parent);
  child->userns = userns_get(parent->userns);
  child->mntns = vfs_mntns_get(parent->mntns);
  child->uts_host = parent->uts_host ? kstrdup(parent->uts_host) : NULL;
  child->ipcns = parent->ipcns;
  child->netns = parent->netns;
  child->cap_eff = parent->cap_eff;
  child->cap_prm = parent->cap_prm;
  child->cap_inh = parent->cap_inh;
  child->cap_bnd = parent->cap_bnd;
  child->cap_amb = parent->cap_amb;
  child->keepcaps = parent->keepcaps;
  child->ngroups = parent->ngroups;
  for (int i = 0; i < NGROUPS_MAX; i++)
    child->groups[i] = parent->groups[i];
  for (int i = 0; i < RLIM_NLIMITS; i++)
    child->rlimits[i] = parent->rlimits[i];
}

static void pidns_assign(process_t *child, pidns_t *ns);

static process_t *process_spawn_streaming_with_ppid_args_cwd_fds(
    const char *name, elf_read_fn read, void *read_ctx, uint64_t file_size,
    int argc, const char *const *argv, int envc, const char *const *envp,
    const char *inherited_cwd, const spawn_fds_t *fds, process_t *parent,
    vfs_node_t *exe_node, uint32_t ppid) {
  if (!read) {
    LOG_ERR("[PROC] reader ELF nulo");
    return NULL;
  }

  uint64_t pml4_phys = paging_clone_kernel_space();
  if (!pml4_phys) {
    LOG_ERR("[PROC] Fallo al clonar PML4");
    return NULL;
  }
  uint64_t *pml4 = (uint64_t *)phys_to_virt(pml4_phys);

  uint64_t load_base = __sync_fetch_and_add(&next_user_vaddr, 0x200000ULL);
  if (g_aslr_mode)
    load_base = 0x555555554000ULL + aslr_pages(NULL, 28);

  uint64_t entry = 0;
  uint64_t elf_vma_start = ~0ULL;
  uint64_t elf_vma_end = 0;
  uint64_t phdr_vaddr = 0;
  uint16_t phnum = 0, phent = 0;
  char interp_path[VFS_PATH_MAX];
  size_t interp_len = 0;
  elf_segment_t exe_segs[ELF_MAX_SEGMENTS];
  int n_exe_segs = 0;

  // Con el nodo delante, `read` es elf_read_vfs sobre el (process_load_*).
  if ((exe_node && exe_node->ops && exe_node->ops->get_page
           ? elf_load_streaming_lazy
           : elf_load_streaming)(read, read_ctx, file_size, pml4, load_base, &entry,
                         &elf_vma_start, &elf_vma_end, &phdr_vaddr, &phnum,
                         &phent, interp_path, sizeof(interp_path), &interp_len,
                         exe_segs, &n_exe_segs, ELF_MAX_SEGMENTS) != 0) {
    LOG_ERR("[PROC] Fallo al cargar ELF (streaming)");
    paging_free_user_space(pml4_phys);
    return NULL;
  }

  // [FASE 4.2] Parse .aur (best effort). Si el binario no tiene
  // sección .aur, aur_info queda zeroed y el proceso corre como ELF
  // normal. Si la sección existe pero está malformada, logueamos y
  // seguimos igual: 4.2 no rechaza, solo parsea.
  struct aur_module_info aur_info;
  memset(&aur_info, 0, sizeof(aur_info));
  int aur_rc =
      aur_loader_parse_streaming(read, read_ctx, file_size, &aur_info);
  if (aur_rc != 0 && aur_rc != -ENOENT) {
    LOG_WARN("[AUR] parse .aur falló (%d) en '%s'", aur_rc, name);
    memset(&aur_info, 0, sizeof(aur_info));
  }

  uint64_t at_base = 0;
  uint64_t final_entry = entry;
  uint64_t interp_vma_start = 0, interp_vma_end = 0;
  vfs_node_t *interp_inode = NULL;
  elf_segment_t interp_segs[ELF_MAX_SEGMENTS];
  int n_interp_segs = 0;

  if (interp_len > 0) {
    LOG_INFO("[PROC] Cargando intérprete '%s'", interp_path);

    interp_inode = vfs_lookup(interp_path);
    if (!interp_inode || !interp_inode->ops || !interp_inode->ops->read) {
      if (interp_inode)
        vfs_node_free(interp_inode);
      LOG_ERR("[PROC] Intérprete no accesible");
      paging_free_user_space(pml4_phys);
      return NULL;
    }

    struct elf_vfs_ctx ictx = {.node = interp_inode};
    uint64_t interp_load_base = 0x00007f0000000000ULL + aslr_pages(NULL, 24);
    uint64_t interp_entry = 0, interp_phdr = 0;
    uint16_t interp_phnum = 0, interp_phent = 0;

    int irc = (interp_inode->ops->get_page ? elf_load_streaming_lazy
                                           : elf_load_streaming)(
        elf_read_vfs, &ictx, interp_inode->size, pml4, interp_load_base,
        &interp_entry, &interp_vma_start, &interp_vma_end, &interp_phdr,
        &interp_phnum, &interp_phent, NULL, 0, NULL, interp_segs,
        &n_interp_segs, ELF_MAX_SEGMENTS);
    if (irc != 0) {
      vfs_node_free(interp_inode);
      LOG_ERR("[PROC] Fallo al cargar intérprete");
      paging_free_user_space(pml4_phys);
      return NULL;
    }

    at_base = interp_load_base;
    final_entry = interp_entry;
    LOG_INFO("[PROC] AT_BASE=%p, entry final=%p", (void *)at_base,
             (void *)final_entry);
  }

  uint64_t stack_base = USER_STACK_BASE - aslr_pages(NULL, 16);
  uint64_t stack_top = stack_base + USER_STACK_SIZE;
  for (uint64_t off = 0; off < USER_STACK_SIZE; off += PAGE_SIZE) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) {
      if (interp_inode)
        vfs_node_free(interp_inode);
      paging_free_user_space(pml4_phys);
      return NULL;
    }
    memset(phys_to_virt(phys), 0, PAGE_SIZE);
    if (paging_map_page_in(pml4, stack_base + off, phys,
                           PTE_USER | PTE_WRITABLE | PTE_PRESENT | PTE_NX) !=
        0) {
      pmm_free_page(phys);
      if (interp_inode)
        vfs_node_free(interp_inode);
      paging_free_user_space(pml4_phys);
      return NULL;
    }
  }

  // [C] vDSO. Mapeado en el nuevo pml4. Se hace DESPUES del ELF
  // para que no colisione con ningun segmento (VDSO_VMA_BASE esta
  // muy por encima del interp).
  uint64_t vdso_base = vdso_map_in(pml4);
  if (!vdso_base)
    LOG_WARN("[PROC] vdso_map_in fallo, AT_SYSINFO_EHDR=0");

  proc_auxv_info_t ai = {
      .phdr_vaddr = phdr_vaddr,
      .entry = entry,
      .phnum = phnum,
      .phent = phent,
      .vdso_base = vdso_base, // ← NUEVO
  };
  // Lanzado por el kernel (parent NULL): root. Lanzado por un programa: el hijo
  // es del mismo usuario que él, como en fork + execve.
  uint32_t x_euid = 0, x_egid = 0;
  if (parent) {
    ai.secure = exec_ids(parent, exe_node, name, &x_euid, &x_egid);
    ai.uid = parent->uid;
    ai.gid = parent->gid;
    ai.euid = x_euid;
    ai.egid = x_egid;
  }
  uint64_t user_rsp = setup_arg_block(pml4, stack_top, argc, argv, envc, envp,
                                      &ai, name, at_base);
  if (!user_rsp) {
    if (interp_inode)
      vfs_node_free(interp_inode);
    paging_free_user_space(pml4_phys);
    return NULL;
  }

  task_t *task = sched_create_user_task_stopped((void (*)(void))final_entry,
                                                user_rsp, pml4_phys);
  if (!task) {
    if (interp_inode)
      vfs_node_free(interp_inode);
    paging_free_user_space(pml4_phys);
    return NULL;
  }

  process_t *proc = (process_t *)kzalloc(sizeof(process_t));
  if (!proc) {
    task_put(task);
    if (interp_inode)
      vfs_node_free(interp_inode);
    paging_free_user_space(pml4_phys);
    return NULL;
  }
  proc->fs = parent ? fs_dup(parent->fs) : fs_alloc(); // umask y chroot
  if (!proc->fs) {
    kfree(proc);
    task_put(task);
    if (interp_inode)
      vfs_node_free(interp_inode);
    paging_free_user_space(pml4_phys);
    return NULL;
  }

  proc->pid = pid_alloc();
  proc->ppid = ppid;
  proc->pgid = proc->pid;
  proc->sid = proc->pid;
  proc->team_size = 1;
  proc->ctty = NULL;
  proc->exe_file = NULL; // [2.4]
  proc->exe_path[0] = '\0';
  proc->start_tick = sched_get_ticks();
  proc->start_code = 0;
  proc->end_code = 0;
  proc->start_data = 0;
  proc->end_data = 0;
  proc->arg_start = 0;
  proc->arg_end = 0;
  proc->env_start = 0;
  proc->env_end = 0;
  set_proc_name_from_path(proc, name);
  proc->task = task;
  task_get(task);
  proc->pml4_phys = pml4_phys;
  proc->load_base = load_base;
  proc->heap_start = USER_HEAP_BASE;
  proc->heap_end = USER_HEAP_BASE;
  proc->heap_max = USER_HEAP_MAX;
  proc->next_mmap_addr = USER_MMAP_BASE + aslr_pages(NULL, 28);

  proc->vma_list = NULL;
  proc->vma_cache = NULL;
  proc->vma_root = NULL;
  spin_init(&proc->vma_lock);
  proc->stack_base = stack_base;
  proc->stack_low = stack_base - MAX_STACK_GROWTH;
  proc->stack_top = stack_top;
  proc->stack_guard = proc->stack_low;
  proc->stack_low += PAGE_SIZE;
  proc->fs_base = 0;
  process_set_cwd(proc, inherited_cwd);
  process_init_signals(proc);

  uint32_t umask = proc->fs->umask; // process_init_creds la pone a 022
  process_init_creds(proc);
  if (parent)
    process_umask_set(proc, umask);

  if (process_set_envp(proc, envc, envp) != 0 ||
      process_set_argv(proc, argc, argv) != 0) {
    process_clear_envp(proc);
    process_clear_argv(proc);
    task_put(task);
    task_put(task);
    if (interp_inode)
      vfs_node_free(interp_inode);
    paging_free_user_space(pml4_phys);
    fs_put(proc->fs);
    kfree(proc);
    return NULL;
  }

  // [2.4] Un VMA_ELF por cada PT_LOAD del binario.
  if (n_exe_segs == 0) {
    LOG_ERR("[PROC] ELF sin PT_LOAD");
    process_clear_envp(proc);
    process_clear_argv(proc);
    task_put(task);
    task_put(task);
    if (interp_inode)
      vfs_node_free(interp_inode);
    paging_free_user_space(pml4_phys);
    fs_put(proc->fs);
    kfree(proc);
    return NULL;
  }
  if (map_elf_segs(proc, exe_segs, n_exe_segs, exe_node) != 0 ||
      map_elf_segs(proc, interp_segs, n_interp_segs, interp_inode) != 0) {
    LOG_ERR("[PROC] No se pudieron crear los VMA del ELF");
    vma_destroy_all(proc);
    process_clear_envp(proc);
    process_clear_argv(proc);
    task_put(task);
    task_put(task);
    if (interp_inode)
      vfs_node_free(interp_inode);
    paging_free_user_space(pml4_phys);
    fs_put(proc->fs);
    kfree(proc);
    return NULL;
  }
  if (interp_inode)
    vfs_node_free(interp_inode);

  if (!vma_create(proc, proc->stack_low, proc->stack_top,
                  PTE_USER | PTE_WRITABLE | PTE_NX, VMA_STACK)) {
    LOG_ERR("[PROC] No se pudo crear VMA stack");
    vma_destroy_all(proc);
    task_put(task);
    task_put(task);
    paging_free_user_space(pml4_phys);
    fs_put(proc->fs);
    kfree(proc);
    return NULL;
  }

  for (int f = 0; f < MAX_PROCESS_FDS; f++)
    proc->fds[f] = NULL;

  fd_cloexec_clear_all(proc);

  if (fds && parent) {
    if (fds->fd_in != -1) {
      file_descriptor_t *fd = parent->fds[fds->fd_in];
      __atomic_fetch_add(&fd->ref_count, 1, __ATOMIC_ACQ_REL);
      proc->fds[0] = fd;
      struct tty_pty *pty = pty_slave_from_fd(fd);
      if (pty) {
        pty_set_fg_pgid(pty, proc->pid);
        if (pty->slave.session_leader_pid == 0) {
          pty->slave.session_leader_pid = proc->pid;
          proc->ctty = &pty->slave;
        }
      }
    } else {
      proc->fds[0] = vfs_create_stdio_fd(0);
    }
    if (fds->fd_out != -1) {
      file_descriptor_t *fd = parent->fds[fds->fd_out];
      __atomic_fetch_add(&fd->ref_count, 1, __ATOMIC_ACQ_REL);
      proc->fds[1] = fd;
    } else {
      proc->fds[1] = vfs_create_stdio_fd(1);
    }
    if (fds->fd_err != -1) {
      file_descriptor_t *fd = parent->fds[fds->fd_err];
      __atomic_fetch_add(&fd->ref_count, 1, __ATOMIC_ACQ_REL);
      proc->fds[2] = fd;
    } else {
      proc->fds[2] = vfs_create_stdio_fd(2);
    }
  } else {
    proc->fds[0] = vfs_create_stdio_fd(0);
    proc->fds[1] = vfs_create_stdio_fd(1);
    proc->fds[2] = vfs_create_stdio_fd(2);
  }

  mutex_init(&proc->mm_lock);
  proc->mm_owner = NULL;
  proc->mm_depth = 0;
  mutex_init(&proc->fd_lock);
  wait_queue_init(&proc->child_wq);
  wait_queue_init(&proc->mm_wq);

  if (exe_node) {
    proc->exe_file = exe_node;
    vfs_node_ref(exe_node);
  }
  process_set_exe_path(proc, name);
  // [2.3] Rangos de código/datos del exe para /proc/<pid>/stat.
  calc_elf_code_data_ranges(exe_segs, n_exe_segs, &proc->start_code,
                            &proc->end_code, &proc->start_data,
                            &proc->end_data);
  set_brk_after_exe(proc, exe_segs, n_exe_segs);

  // [2.3] arg/env en el stack: layout de setup_arg_block.
  //   +0                    argc
  //   +8                    argv[0]
  //   +8+8*argc             NULL (terminador argv)
  //   +16+8*argc            envp[0]
  //   +16+8*argc+8*envc     NULL (terminador envp)
  proc->arg_start = user_rsp + 8;
  proc->arg_end = user_rsp + 8 + 8ULL * (uint64_t)(argc + 1);
  proc->env_start = proc->arg_end;
  proc->env_end = proc->env_start + 8ULL * (uint64_t)(envc + 1);

  // [FASE 4.2] Publicar el .aur (si lo hay).
  proc->aur = aur_info;
  if (proc->aur.name[0])
    process_aur_dump(proc);

  task->proc = proc;

  // Credenciales y confinamiento del padre. Van al final: ninguna salida de
  // error posterior tiene que soltar esas referencias. En un PID namespace
  // (sandbox) el hijo nace dentro de él.
  if (parent) {
    process_copy_creds(proc, parent);
    exec_apply_ids(proc, x_euid, x_egid);
    pidns_assign(proc, parent->pidns_kids ? parent->pidns_kids : pidns_of(parent));
  }

  unsigned long flags = spin_lock_irqsave(&process_lock);
  proc->next = process_list;
  process_list = proc;
  spin_unlock_irqrestore(&process_lock, flags);

  sched_publish_task(task);

  LOG_INFO("[PROC] Proceso '%s' creado (PID=%u, at_base=%p)", name, proc->pid,
           (void *)at_base);
  return proc;
}

// ---------------------------------------------------------------------------
// Carga desde VFS con/sin argv, y con/sin cwd heredado.
// ---------------------------------------------------------------------------
static process_t *process_load_with_ppid_args_cwd_fds(
    const char *path, int argc, const char *const *argv, int envc,
    const char *const *envp, const char *inherited_cwd, const spawn_fds_t *fds,
    process_t *parent, uint32_t ppid) {
  vfs_node_t *node = vfs_lookup(path);
  if (!node) {
    LOG_TRACE("[PROC] No se pudo abrir '%s'", path);
    return NULL;
  }
  if (node->flags & VFS_DIRECTORY) {
    vfs_node_free(node);
    LOG_ERR("[PROC] '%s' es un directorio", path);
    return NULL;
  }
  if (!node->ops || !node->ops->read) {
    vfs_node_free(node);
    LOG_ERR("[PROC] '%s' no es legible", path);
    return NULL;
  }

  static const char *const no_args[] = {""};
  if (parent) { // lanzado por un programa: mismas reglas que execve
    if (exec_may(node, path) != 0) {
      vfs_node_free(node);
      return NULL;
    }
    if (argc == 0) {
      argv = no_args;
      argc = 1;
    }
  }

  struct elf_vfs_ctx ctx = {.node = node};
  uint64_t file_size = node->size;

  LOG_INFO("[PROC] Cargando '%s' (%llu bytes, argc=%d, envc=%d, streaming)",
           path, (unsigned long long)file_size, argc, envc);

  process_t *p = process_spawn_streaming_with_ppid_args_cwd_fds(
      path, elf_read_vfs, &ctx, file_size, argc, argv, envc, envp,
      inherited_cwd, fds, parent, node, ppid);

  vfs_node_free(node);
  return p;
}

static process_t *process_load_with_ppid_args_cwd(
    const char *path, int argc, const char *const *argv, int envc,
    const char *const *envp, const char *inherited_cwd, uint32_t ppid) {
  return process_load_with_ppid_args_cwd_fds(path, argc, argv, envc, envp,
                                             inherited_cwd, NULL, NULL, ppid);
}

static process_t *process_load_with_ppid_args(const char *path, int argc,
                                              const char *const *argv, int envc,
                                              const char *const *envp,
                                              uint32_t ppid) {
  return process_load_with_ppid_args_cwd(path, argc, argv, envc, envp, "/",
                                         ppid);
}

static process_t *process_load_with_ppid(const char *path, uint32_t ppid) {
  return process_load_with_ppid_args(path, 0, NULL, 0, NULL, ppid);
}

process_t *process_spawn_child(process_t *parent, const char *path) {
  char cwd[VFS_PATH_MAX];
  if (parent)
    process_fs_snapshot(parent, cwd, sizeof(cwd), NULL, 0);
  else
    strcpy(cwd, "/");
  return process_load_with_ppid_args_cwd_fds(path, 0, NULL, 0, NULL, cwd, NULL,
                                             parent, parent ? parent->pid : 0);
}

process_t *process_spawn_child_args(process_t *parent, const char *path,
                                    int argc, const char *const *argv) {
  return process_spawn_child_args_env(parent, path, argc, argv, 0, NULL);
}

process_t *process_spawn_child_args_env(process_t *parent, const char *path,
                                        int argc, const char *const *argv,
                                        int envc, const char *const *envp) {
  char cwd[VFS_PATH_MAX];
  if (parent)
    process_fs_snapshot(parent, cwd, sizeof(cwd), NULL, 0);
  else
    strcpy(cwd, "/");
  return process_load_with_ppid_args_cwd_fds(path, argc, argv, envc, envp, cwd,
                                             NULL, parent,
                                             parent ? parent->pid : 0);
}

process_t *process_spawn_child_args_fds(process_t *parent, const char *path,
                                        int argc, const char *const *argv,
                                        const spawn_fds_t *fds) {
  return process_spawn_child_args_fds_env(parent, path, argc, argv, 0, NULL,
                                          fds);
}

process_t *process_spawn_child_args_fds_env(process_t *parent, const char *path,
                                            int argc, const char *const *argv,
                                            int envc, const char *const *envp,
                                            const spawn_fds_t *fds) {
  char cwd[VFS_PATH_MAX];
  if (parent)
    process_fs_snapshot(parent, cwd, sizeof(cwd), NULL, 0);
  else
    strcpy(cwd, "/");
  return process_load_with_ppid_args_cwd_fds(
      path, argc, argv, envc, envp, cwd, fds, parent, parent ? parent->pid : 0);
}

process_t *process_load(const char *path) {
  return process_load_with_ppid(path, 0);
}

// ---------------------------------------------------------------------------
// Espacios de PID. El kernel trabaja siempre con el pid global; cada proceso
// ademas tiene un pid por cada espacio de su cadena (nspid[nivel]) y las
// syscalls traducen en la frontera con el usuario.
// ---------------------------------------------------------------------------
static pidns_t g_pidns_root = {.parent = NULL, .level = 0, .refs = 1};

pidns_t *pidns_of(process_t *p) { return (p && p->pidns) ? p->pidns : &g_pidns_root; }

pidns_t *pidns_new(pidns_t *parent) {
  if (!parent)
    parent = &g_pidns_root;
  if (parent->level >= PIDNS_MAX_LEVEL)
    return NULL;
  pidns_t *ns = (pidns_t *)kzalloc(sizeof(*ns));
  if (!ns)
    return NULL;
  ns->parent = parent;
  ns->level = parent->level + 1;
  ns->refs = 1;
  static uint32_t g_pidns_ids = 4026532000u;
  ns->id = __atomic_add_fetch(&g_pidns_ids, 1, __ATOMIC_RELAXED);
  pidns_get(parent);
  return ns;
}

void pidns_get(pidns_t *ns) {
  if (ns && ns != &g_pidns_root)
    __atomic_fetch_add(&ns->refs, 1, __ATOMIC_ACQ_REL);
}

void pidns_put(pidns_t *ns) {
  while (ns && ns != &g_pidns_root) {
    if (__atomic_sub_fetch(&ns->refs, 1, __ATOMIC_ACQ_REL) != 0)
      return;
    pidns_t *up = ns->parent;
    kfree(ns);
    ns = up;
  }
}

// El espacio `ns` es `anc` o descendiente suyo.
static int pidns_within(pidns_t *ns, pidns_t *anc) {
  while (ns && ns->level > anc->level)
    ns = ns->parent;
  return ns == anc;
}

// Un espacio de PID esta muerto si su init salio o si murio el de cualquier
// espacio que lo contiene: nada nuevo puede nacer en el.
static int pidns_chain_dead(pidns_t *ns) {
  for (; ns && ns->level > 0; ns = ns->parent)
    if (__atomic_load_n(&ns->dead, __ATOMIC_ACQUIRE))
      return 1;
  return 0;
}

static uint32_t pid_at_level(process_t *p, uint32_t level) {
  return level == 0 ? p->pid : p->nspid[level];
}

uint32_t process_user_pid(process_t *target, process_t *viewer) {
  pidns_t *vns = pidns_of(viewer);
  if (vns->level == 0)
    return target->pid;
  if (!pidns_within(pidns_of(target), vns))
    return 0;
  return pid_at_level(target, vns->level);
}

uint32_t process_gpid_from_user(process_t *viewer, uint32_t upid, int with_zombies) {
  pidns_t *vns = pidns_of(viewer);
  if (vns->level == 0)
    return upid;
  uint32_t found = 0;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  for (process_t *p = process_list; p; p = p->next) {
    if (p->is_zombie && !with_zombies)
      continue;
    if (pidns_within(pidns_of(p), vns) && p->nspid[vns->level] == upid) {
      found = p->pid;
      break;
    }
  }
  spin_unlock_irqrestore(&process_lock, flags);
  return found;
}

uint32_t process_gpid_to_user_locked(process_t *viewer, uint32_t gpid) {
  pidns_t *vns = pidns_of(viewer);
  if (vns->level == 0)
    return gpid;
  for (process_t *p = process_list; p; p = p->next)
    if (p->pid == gpid)
      return process_user_pid(p, viewer);
  return 0;
}

uint32_t process_gpid_to_user(process_t *viewer, uint32_t gpid) {
  if (pidns_of(viewer)->level == 0)
    return gpid;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  uint32_t r = process_gpid_to_user_locked(viewer, gpid);
  spin_unlock_irqrestore(&process_lock, flags);
  return r;
}

uint32_t process_pgid_user(process_t *p, process_t *viewer) {
  uint32_t l = pidns_of(viewer)->level;
  return l ? p->pgid_ns[l] : p->pgid;
}

uint32_t process_sid_user(process_t *p, process_t *viewer) {
  uint32_t l = pidns_of(viewer)->level;
  return l ? p->sid_ns[l] : p->sid;
}

uint32_t process_pgid_from_user(process_t *viewer, uint32_t upgid) {
  pidns_t *vns = pidns_of(viewer);
  if (vns->level == 0)
    return upgid;
  uint32_t r = 0;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  for (process_t *q = process_list; q; q = q->next)
    if (q->pgid_ns[vns->level] == upgid && pidns_within(pidns_of(q), vns)) {
      r = q->pgid;
      break;
    }
  spin_unlock_irqrestore(&process_lock, flags);
  return r;
}

void process_set_sid_ns(process_t *p) {
  for (uint32_t l = 1; l <= pidns_of(p)->level; l++)
    p->sid_ns[l] = p->pgid_ns[l] = p->nspid[l];
}

void process_set_pgid_ns(process_t *p, uint32_t gpgid) {
  if (gpgid == p->pid) {
    for (uint32_t l = 1; l <= pidns_of(p)->level; l++)
      p->pgid_ns[l] = p->nspid[l];
    return;
  }
  unsigned long flags = spin_lock_irqsave(&process_lock);
  for (process_t *q = process_list; q; q = q->next)
    if (q->pgid == gpgid && q != p) {
      for (uint32_t l = 1; l <= PIDNS_MAX_LEVEL; l++)
        p->pgid_ns[l] = q->pgid_ns[l];
      break;
    }
  spin_unlock_irqrestore(&process_lock, flags);
}

// Como Linux, el init de un espacio de PID ignora lo que no tiene manejador:
// desde dentro del espacio, todo (tambien KILL/STOP); desde un espacio padre,
// todo salvo KILL/STOP. 1 = descartar la senal.
int pidns_init_drops(const process_t *sender, process_t *tp, int sig) {
  pidns_t *tns = pidns_of(tp);
  uint32_t init = tns->level > 0 ? tns->init_gpid : 1; // init del sistema = pid 1
  if (!sender || init != tp->pid || sig <= 0 || sig >= SIG_MAX || sender == tp)
    return 0;
  int inside = pidns_within(pidns_of((process_t *)sender), tns);
  if (sig == SIGKILL || sig == SIGSTOP)
    return inside;
  // Una senal bloqueada nunca se ignora: queda pendiente (init con sigwait o
  // signalfd, como tini o dumb-init).
  if (tp->task && (tp->task->sig_blocked & (1ULL << sig)))
    return 0;
  return tp->sigactions[sig].handler == SIG_DFL;
}

// Deshace pidns_assign (el fork fallo despues de asignar pids).
void pidns_unassign(process_t *child) {
  pidns_t *ns = child->pidns;
  if (!ns)
    return;
  if (ns->level > 0) {
    uint32_t me = child->pid;
    __atomic_compare_exchange_n(&ns->init_gpid, &me, 0, 0, __ATOMIC_ACQ_REL,
                                __ATOMIC_ACQUIRE);
  }
  pidns_put(ns);
  child->pidns = NULL;
}

// Da al hijo un pid en cada espacio de la cadena de `ns` (el global ya esta).
static void pidns_assign(process_t *child, pidns_t *ns) {
  child->pidns = ns;
  pidns_get(ns);
  child->in_pidns = ns->level > 0;
  child->nspid[0] = child->pid;
  for (pidns_t *a = ns; a && a->level > 0; a = a->parent)
    child->nspid[a->level] = __atomic_add_fetch(&a->next_pid, 1, __ATOMIC_ACQ_REL);
  if (ns->level > 0) {
    uint32_t zero = 0;
    __atomic_compare_exchange_n(&ns->init_gpid, &zero, child->pid, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
}

// ---------------------------------------------------------------------------
// [SIG] Búsqueda de proceso por PID. Solo devuelve procesos vivos (no
// zombies). Se usa en sys_kill_k. El llamante no tiene refcount propio;
// el PID solo se recicla tras reaper, así que mientras exista este
// proceso en process_list, es válido.
// ---------------------------------------------------------------------------
process_t *process_find_by_pid(uint32_t pid) {
  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t *p = process_list;
  process_t *found = NULL;
  while (p) {
    if (p->pid == pid && !p->is_zombie) {
      found = p;
      break;
    }
    p = p->next;
  }
  spin_unlock_irqrestore(&process_lock, flags);
  return found;
}

// Publica una señal bajo process_lock y toma una referencia de la tarea
// antes de soltarlo. `*need_interrupt` (si no es NULL) vale 1 solo si quedó
// alguna señal realmente entregable, es decir, si hay que sacar a la tarea
// de un wait interrumpible.
task_t *process_signal_pid_ex(uint32_t pid, uint64_t signal_mask,
                              int *need_interrupt) {
  if (need_interrupt)
    *need_interrupt = 0;

  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t *p = process_list;
  while (p) {
    if (p->pid == pid && !p->is_zombie) {
      task_t *task = p->task;
      if (task)
        task_get(task);

      // [JOB] SIGCONT despierta a un proceso parado. Consumimos el
      // SIGCONT de la máscara: su efecto (reanudar) se aplica aquí.
      int notify_parent = 0;
      uint32_t ppid = p->ppid;
      if ((signal_mask & (1ULL << SIGCONT)) && p->stopped) {
        p->stopped = 0;
        p->stop_event_pending = 0;
        p->cont_event_pending = 1;
        notify_parent = 1;
        signal_mask &= ~(1ULL << SIGCONT);
      } else if ((signal_mask & (1ULL << SIGKILL)) && p->stopped) {
        // SIGKILL a un proceso parado lo despierta para que muera en
        // su próximo syscall. SIGKILL sigue pendiente.
        p->stopped = 0;
        p->stop_event_pending = 0;
        notify_parent = 1;
      }

      // [FIX] Las señales ignoradas se descartan aquí (como en Linux).
      uint64_t before = signal_mask;
      signal_mask = signal_filter_ignored(p, signal_mask);
      if (before != signal_mask)
        LOG_DEBUG("[SIG] pid=%u: descartadas señales ignoradas 0x%lx", p->pid,
                  (unsigned long)(before & ~signal_mask));

      if (signal_mask) {
        __atomic_fetch_or(&p->pending_signals, signal_mask, __ATOMIC_RELEASE);
        signalfd_notify(p, signal_mask);
      }
      spin_unlock_irqrestore(&process_lock, flags);

      if (need_interrupt)
        *need_interrupt = (signal_mask != 0);

      if (notify_parent) {
        if (task)
          sched_cont_task(task);
        process_wake_parent(ppid);
      }
      return task;
    }
    p = p->next;
  }
  spin_unlock_irqrestore(&process_lock, flags);
  return NULL;
}

// Wrapper de compatibilidad (misma firma que antes).
task_t *process_signal_pid(uint32_t pid, uint64_t signal_mask) {
  return process_signal_pid_ex(pid, signal_mask, NULL);
}

// ---------------------------------------------------------------------------
// Condición de despertar: ¿existe algún hijo zombie que satisfaga el filtro?
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// [JOB] Condición de despertar del padre: ¿hay un evento listo?
//   - zombie (siempre)
//   - stop    (solo si options & WUNTRACED)
//   - cont    (solo si options & WCONTINUED)
// ---------------------------------------------------------------------------
typedef struct {
  process_t *parent;
  int32_t pid;
  int options;
} waitpid_ctx_t;

// [JOB] Filter extendido: pid>0, pid==0, pid==-1, pid<-1.
static bool wait_pid_matches(process_t *p, process_t *parent, int32_t pid) {
  if (p->ppid != parent->pid)
    return false;
  if (pid > 0)
    return (uint32_t)pid == p->pid;
  if (pid == -1)
    return true;
  if (pid == 0)
    return p->pgid == parent->pgid;
  return p->pgid == (uint32_t)(-pid);
}

static bool has_matching_event(void *arg) {
  waitpid_ctx_t *ctx = (waitpid_ctx_t *)arg;
  process_t *parent = ctx->parent;
  int32_t pid = ctx->pid;
  int options = ctx->options;

  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t *p = process_list;
  bool found = false;
  while (p) {
    if (wait_pid_matches(p, parent, pid)) {
      if (p->is_zombie) {
        found = true;
        break;
      }
      if ((options & WUNTRACED) && p->stop_event_pending) {
        found = true;
        break;
      }
      if ((options & WCONTINUED) && p->cont_event_pending) {
        found = true;
        break;
      }
    }
    p = p->next;
  }
  spin_unlock_irqrestore(&process_lock, flags);
  return found;
}

// ---------------------------------------------------------------------------
// [JOB] process_waitpid.
//
// Devuelve:
//   >0  PID del hijo cuyo evento se reporta. status_out contiene el
//       código de estado YA en formato Linux:
//         exited:    (code & 0xff) << 8
//         stopped:   ((sig & 0xff) << 8) | 0x7f
//         continued: 0xffff
//    0  WNOHANG sin eventos listos.
//   -1  no hay hijos que cumplan el filtro.
// ---------------------------------------------------------------------------
// Libera un zombi ya desenlazado de process_list. `zombie_task` es la
// referencia tomada bajo process_lock (puede ser NULL).
static void free_reaped_rest(process_t *z);
static void free_reaped_zombie(process_t *z, task_t *zombie_task) {
  // [CONCURRENCIA] Esperar a que la tarea que ejecutó la salida (el último
  // hilo, que no siempre es el principal) haya terminado de salir
  // (TASK_DEAD, lo pone process_exit_current justo antes de ceder) y no
  // esté en ningún CPU: hasta entonces puede seguir corriendo con el CR3
  // que se libera abajo. on_cpu se limpia en task_switch. Se cede la CPU
  // en vez de girar porque la tarea puede estar READY esperando a esta.
  task_t *et = z->exit_task ? z->exit_task : zombie_task;
  if (et) {
    while (et->state != TASK_DEAD ||
           __atomic_load_n(&et->on_cpu, __ATOMIC_ACQUIRE))
      sched_yield();
  }
  if (z->exit_task) {
    task_put(z->exit_task);
    z->exit_task = NULL;
  }
  if (zombie_task) {

    zombie_task->proc = NULL;
    task_put(zombie_task);
  }
  // Un hijo de vfork puede usar nuestra memoria todo lo que quiera (murio el padre y el
  // no): quien recoge no le espera, lo acaba de soltar el (mm_return).
  if (__atomic_fetch_or(&z->mm_users, MM_REAPED, __ATOMIC_ACQ_REL) & ~MM_ORPHAN)
    return;
  free_reaped_rest(z);
}

static void free_reaped_rest(process_t *z) {
  // Un hijo que está saliendo puede estar despertando nuestra child_wq.
  while (__atomic_load_n(&z->pin_count, __ATOMIC_ACQUIRE))
    sched_yield();
  // Con mm_lock: swapoff puede estar trayendo una de sus paginas.
  mm_lock(z);
  uint64_t z_pml4 = z->pml4_phys;
  z->pml4_phys = 0;
  if (z_pml4)
    paging_free_user_space(z_pml4);
  vma_destroy_all(z);
  mm_unlock(z);
  seccomp_release(z);
  userns_put(z->userns);
  z->userns = NULL;
  vfs_mntns_put(z->mntns);
  z->mntns = NULL;
  fs_put(z->fs);
  z->fs = NULL;
  if (z->uts_host)
    kfree(z->uts_host);
  z->uts_host = NULL;
  pidns_put(z->pidns);
  pidns_put(z->pidns_kids);
  z->pidns = z->pidns_kids = NULL;
  if (z->task) {
    task_put(z->task);
    z->task = NULL;
  }
  kfree(z);
}

int process_kill(uint32_t pid, int sig) {
  if (sig <= 0 || sig > 63)
    return -EINVAL;
  int need_intr = 0;
  // La máscara de señales del kernel indexa por número de señal (bit sig).
  task_t *t = process_signal_pid_ex(pid, 1ULL << sig, &need_intr);
  if (!t)
    return -ESRCH;
  if (need_intr)
    signal_wake_process(t, 1ULL << sig); // un hilo que no la bloquee
  task_put(t);
  return 0;
}

int process_reap_orphan(uint32_t pid, int *exit_code_out) {
  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t **pp = &process_list;
  while (*pp && (*pp)->pid != pid)
    pp = &(*pp)->next;
  process_t *z = *pp;
  if (!z || z->ppid != 0) {
    spin_unlock_irqrestore(&process_lock, flags);
    return -ESRCH;
  }
  if (!z->is_zombie) {
    spin_unlock_irqrestore(&process_lock, flags);
    return -EBUSY;
  }
  *pp = z->next;
  task_t *zt = z->task;
  if (zt)
    task_get(zt);
  int code = z->exit_code;
  spin_unlock_irqrestore(&process_lock, flags);

  if (exit_code_out)
    *exit_code_out = code;
  free_reaped_zombie(z, zt);
  return 0;
}

// ---------------------------------------------------------------------------
// zombie_reaper: hilo del kernel que recoge zombis que nadie va a esperar:
//   - autoreap: el padre ignora SIGCHLD o puso SA_NOCLDWAIT (semantica de Linux);
//   - huerfanos: el padre ya no existe y el hijo no se reasigno a init.
// Antes esos procesos se quedaban en Z para siempre reteniendo su mm_struct y
// su pila de kernel. Revisa cada 300 ms; free_reaped_zombie() espera a que la
// tarea de salida este realmente muerta.
// ---------------------------------------------------------------------------
static bool reaper_never(void *arg) { (void)arg; return false; }
static process_t *zombie_pick_locked(task_t **task_out) {
  for (process_t *p = process_list; p; p = p->next) {
    if (!p->is_zombie || p->pid == 1)
      continue;
    int hit = __atomic_load_n(&p->autoreap, __ATOMIC_ACQUIRE);
    if (!hit && p->ppid == 0)
      continue; // lo espera aur_bus (process_reap_orphan)
    if (!hit) {
      int has_parent = 0;
      for (process_t *q = process_list; q; q = q->next)
        if (q->pid == p->ppid) { has_parent = 1; break; }
      hit = !has_parent;
    }
    if (!hit)
      continue;
    // Solo si la tarea de salida ya esta muerta y fuera de CPU: asi
    // free_reaped_zombie() no espera nunca (un hilo del kernel que girase
    // ahi atascaria a todos los demas zombis).
    task_t *et = p->exit_task ? p->exit_task : p->task;
    if (et && (et->state != TASK_DEAD ||
               __atomic_load_n(&et->on_cpu, __ATOMIC_ACQUIRE)))
      continue;
    process_t **pp = &process_list;
    while (*pp && *pp != p)
      pp = &(*pp)->next;
    if (*pp != p)
      continue;
    *pp = p->next;
    task_t *zt = p->task;
    if (zt)
      task_get(zt);
    *task_out = zt;
    return p;
  }
  return NULL;
}
void zombie_reaper_main(void) {
  wait_queue_t wq;
  wait_queue_init(&wq);
  for (;;) {
    for (;;) {
      task_t *zt = NULL;
      unsigned long fl = spin_lock_irqsave(&process_lock);
      process_t *z = zombie_pick_locked(&zt);
      spin_unlock_irqrestore(&process_lock, fl);
      if (!z)
        break;
      LOG_TRACE("[REAPER] pid=%u recogido (autoreap=%d)", z->pid, z->autoreap);
      free_reaped_zombie(z, zt);
      
    }
    wait_event_interruptible_timeout(&wq, reaper_never, &wq, 300);
  }
}

int process_waitpid(process_t *parent, int32_t pid, int *status_out,
                    proc_rusage_t *rusage_out, int options) {
  if (!parent)
    return -EINVAL;

  // `pid` viene en el espacio de PID del que espera: se pasa a pids globales.
  if (pidns_of(parent)->level > 0) {
    if (pid > 0) {
      uint32_t g = process_gpid_from_user(parent, (uint32_t)pid, 1);
      if (!g)
        return -ECHILD;
      pid = (int32_t)g;
    } else if (pid < -1) {
      uint32_t g = process_pgid_from_user(parent, (uint32_t)(-pid));
      if (!g)
        return -ECHILD;
      pid = -(int32_t)g;
    }
  }

  waitpid_ctx_t ctx = {.parent = parent, .pid = pid, .options = options};

  while (1) {
    process_t *found_zombie = NULL;
    process_t *found_stopped = NULL;
    process_t *found_continued = NULL;
    task_t *zombie_task = NULL;
    int has_matching_child = 0;
    int stopped_sig = 0;

    unsigned long flags = spin_lock_irqsave(&process_lock);
    process_t *p = process_list;
    while (p) {
      // [JOB] Antes: (pid == -1 && ...) || (pid >= 0 && ...) — no cubría
      // pid < -1. BusyBox ash usa wait4(-pgid, WUNTRACED) en fg, así que
      // ese caso es la norma, no la excepción.
      if (wait_pid_matches(p, parent, pid)) {
        has_matching_child = 1;

        if (p->is_zombie) {
          found_zombie = p;
          zombie_task = p->task;
          if (zombie_task)
            task_get(zombie_task);

          process_t **pp = &process_list;
          while (*pp && *pp != found_zombie)
            pp = &(*pp)->next;
          if (*pp == found_zombie)
            *pp = found_zombie->next;
          break;
        }

        if (!found_stopped && (options & WUNTRACED) && p->stop_event_pending) {
          found_stopped = p;
          stopped_sig = p->stop_signal;
          p->stop_event_pending = 0;
        }
        if (!found_stopped && !found_continued && (options & WCONTINUED) &&
            p->cont_event_pending) {
          found_continued = p;
          p->cont_event_pending = 0;
        }
      }
      p = p->next;
    }
    spin_unlock_irqrestore(&process_lock, flags);

    if (found_zombie) {
      uint32_t zpid = process_user_pid(found_zombie, parent);
      int exit_code = found_zombie->exit_code;
      LOG_TRACE("[WAITPID] reaping pid=%u exit_code=%d", zpid, exit_code);

      if (status_out) {
        stac();
        *status_out = found_zombie->term_signal ? (found_zombie->term_signal & 0x7f)
                                                : ((exit_code & 0xff) << 8); // WIFSIGNALED / WIFEXITED
        clac();
      }

      uint64_t zu, zs;
      process_cpu_times(found_zombie, &zu, &zs);
      {
        process_t *me = process_current();
        if (me) {
          __atomic_fetch_add(&me->child_utime, zu + found_zombie->child_utime,
                             __ATOMIC_RELAXED);
          __atomic_fetch_add(&me->child_stime, zs + found_zombie->child_stime,
                             __ATOMIC_RELAXED);
        }
      }
      if (rusage_out) {
        rusage_out->utime_ns = zu;
        rusage_out->stime_ns = zs;
        rusage_out->minflt = found_zombie->ru_minflt;
        rusage_out->majflt = found_zombie->ru_majflt;
        rusage_out->nvcsw = found_zombie->ru_nvcsw;
        rusage_out->nivcsw = found_zombie->ru_nivcsw;
        {
          // RSS al salir: la memoria ya se devolvio (process_exit_mm).
          rusage_out->maxrss_kb =
              (int64_t)(found_zombie->exit_rss * (PAGE_SIZE / 1024));
        }
      }

      free_reaped_zombie(found_zombie, zombie_task);
      return (int)zpid;
    }

    if (found_stopped) {
      uint32_t spid = process_user_pid(found_stopped, parent);
      if (status_out) {
        stac();
        *status_out = ((stopped_sig & 0xff) << 8) | 0x7f; // WIFSTOPPED
        clac();
      }
      if (rusage_out)
        memset(rusage_out, 0, sizeof(*rusage_out));
      return (int)spid;
    }

    if (found_continued) {
      uint32_t cpid = process_user_pid(found_continued, parent);
      if (status_out) {
        stac();
        *status_out = 0xffff; // WIFCONTINUED
        clac();
      }
      if (rusage_out)
        memset(rusage_out, 0, sizeof(*rusage_out));
      return (int)cpid;
    }

    if (!has_matching_child) {
      // [FIX ECHILD] Linux: wait4(-1) sin hijos vivos -> ECHILD sin
      // bloquear. Antes devolvíamos -1 (= EPERM), y init entraba en un
      // bucle de "waitpid: Operation not permitted" cada segundo.
      // El dump de process_list que había aquí era útil durante el
      // desarrollo de D; ahora solo genera ruido.
      return -ECHILD;
    }
    if (options & WNOHANG)
      return 0;

    int rc =
        wait_event_interruptible(&parent->child_wq, has_matching_event, &ctx);
    if (rc < 0)
      return -EINTR;
  }
}

// El ultimo hilo devuelve la memoria del proceso al salir, como exit_mm() de
// Linux. Antes la soltaba quien recogia al zombi: uno que nadie esperaba (todo lo
// lanzado desde el Dock) se la quedaba entera para siempre.
static void mm_teardown(process_t *proc, int self) {
  mm_lock(proc);
  vma_destroy_all(proc); // aun con las tablas: los VMA de dispositivo las usan
  // Con vma_lock: /proc o swap pueden estar recorriendolas.
  unsigned long f = vma_readers_lock(proc);
  uint64_t old = proc->pml4_phys;
  proc->pml4_phys = 0;
  vma_readers_unlock(proc, f);
  if (self)
    sched_drop_mm();
  paging_free_user_space(old);
  mm_unlock(proc);
}

// Un hijo de vfork deja la memoria de `owner` (ya con otro CR3): el padre sigue, y si
// el dueño salio mientras tanto, la libera el ultimo que la usaba.
static void mm_return(process_t *child, process_t *owner) {
  uint32_t left = __atomic_sub_fetch(&owner->mm_users, 1, __ATOMIC_ACQ_REL);
  int last = !(left & ~(MM_ORPHAN | MM_REAPED));
  if (last && (left & MM_ORPHAN))
    mm_teardown(owner, 0);
  __atomic_store_n(&child->vfork_done, 1, __ATOMIC_RELEASE);
  wake_up_all(&owner->mm_wq);
  process_unpin(owner);
  if (last && (left & MM_REAPED))
    free_reaped_rest(owner);
}

static void process_exit_mm(process_t *proc) {
  process_t *owner = proc->mm_from;
  if (owner) {
    sched_drop_mm();
    proc->mm_from = NULL;
    mm_return(proc, owner);
    return;
  }
  if (!proc->pml4_phys)
    return;
  proc->exit_rss = process_rss_pages(proc);
  if (__atomic_fetch_or(&proc->mm_users, MM_ORPHAN, __ATOMIC_ACQ_REL)) {
    sched_drop_mm(); // la usa aun un hijo de vfork: la libera el (mm_return)
    return;
  }
  mm_teardown(proc, 1);
}

void process_exit(process_t *proc, int exit_code) {
  if (!proc)
    return;

  if (proc->is_zombie)
    return;

  LOG_INFO(
      "[EXIT] pid=%u ppid=%u pgid=%u name='%s' code=%d pending=0x%lx "
      "blocked=0x%lx",
      proc->pid, proc->ppid, proc->pgid, proc->name, exit_code,
      (unsigned long)__atomic_load_n(&proc->pending_signals, __ATOMIC_ACQUIRE),
      (unsigned long)(sched_current() ? sched_current()->sig_blocked : 0));

  // [2.4] Soltar el nodo del binario. Si nadie más lo tenía
  // referenciado (los VMAs ya lo han soltado o se soltarán aquí), el
  // inode se libera. Un unlink previo no impide llegar aquí.
  if (proc->exe_file) {
    vfs_node_free(proc->exe_file);
    proc->exe_file = NULL;
  }

  signalfd_cleanup(proc);
  ptimer_exit(proc->pid);
  {
    extern void posix_lock_release_pid(uint32_t pid);
    posix_lock_release_pid(proc->pid); // [fcntl POSIX locks]
  }

  process_clear_envp(proc);
  process_clear_argv(proc);

  for (int f = 0; f < MAX_PROCESS_FDS; f++) {
    if (proc->fds[f])
      vfs_close_for_proc(proc, f);
  }

  // [CLONE] Limpiar ventanas del thread ACTUAL, no de proc->task.
  // Si el líder murió antes que otros threads del team, proc->task
  // apunta a una task ya DEAD; limpiar ahí sería un doble cleanup.
  // El último thread en salir es el que tiene ventanas vivas.
  //
  // [FIX] La tarea NO se marca TASK_DEAD aquí sino al final de
  // process_exit_current(), justo antes de ceder. Antes se marcaba aquí y,
  // si el tick la expulsaba antes de despertar al padre, el selector ya no
  // la volvía a elegir (y reap_dead_tasks podía liberarla): el padre se
  // quedaba para siempre en wait4() con el hijo ya zombi. Era el cuelgue de
  // bash/timeout/wl-copy de primary-icons.sh y clipboard-x11.sh.
  task_t *cur = sched_current();
  if (cur && cur->proc == proc) {
    winsrv_cleanup_task(cur);
    task_get(cur);
    proc->exit_task = cur;
    process_exit_mm(proc);
  }

  task_t *parent_task = NULL;
  process_t *parent_proc = NULL;
  task_t *init_task = NULL;

  unsigned long flags = spin_lock_irqsave(&process_lock);
  proc->exit_code = exit_code;
  proc->is_zombie = 1;

  const uint32_t my_pid = proc->pid;
  const uint32_t my_ppid = proc->ppid;

  int reparented = 0;
  // Los huerfanos pasan al "init" de su espacio de PID (el pid 1 de ese espacio),
  // o al pid 1 global si el espacio es el inicial o su init es quien sale.
  pidns_t *my_ns = pidns_of(proc);
  const int i_am_ns_init = my_ns->level > 0 && my_ns->init_gpid == my_pid;
  const uint32_t new_parent =
      (my_ns->level > 0 && !i_am_ns_init && my_ns->init_gpid) ? my_ns->init_gpid : 1;
  // prctl(PR_SET_PDEATHSIG): hijos a avisar, fuera del cerrojo.
  uint32_t pdeath_pid[16];
  int pdeath_sig[16], npdeath = 0;
  process_t *p = process_list;
  while (p) {
    if (p->pid == my_ppid) {
      parent_task = p->task;
      parent_proc = p;
      if (parent_task)
        task_get(parent_task);
      // Que no se libere mientras despertamos su child_wq (abajo).
      __atomic_fetch_add(&p->pin_count, 1, __ATOMIC_ACQ_REL);
    }
    if (my_pid != 1 && p->ppid == my_pid && p->pid != my_pid) {
      p->ppid = new_parent;
      reparented = 1;
      if (p->pdeath_sig > 0 && !p->is_zombie && npdeath < 16) {
        pdeath_pid[npdeath] = p->pid;
        pdeath_sig[npdeath++] = p->pdeath_sig;
      }
    }
    p = p->next;
  }

  if (my_pid == 1) {
    LOG_ERR("[INIT] PID 1 ha salido. El sistema queda sin reaper.");
  }

  if (reparented) {
    p = process_list;
    while (p) {
      if (p->pid == new_parent && p->task) {
        init_task = p->task;
        task_get(init_task);
        break;
      }
      p = p->next;
    }
  }

  spin_unlock_irqrestore(&process_lock, flags);

  for (int i = 0; i < npdeath; i++)
    signal_send_tid(pdeath_pid[i], pdeath_sig[i]);
  if (i_am_ns_init) {
    // Sale el init del espacio: nadie mas puede nacer en el y mueren todos los
    // que queden (como Linux). Se repite hasta que no quede ninguno sin avisar.
    __atomic_store_n(&my_ns->dead, 1, __ATOMIC_RELEASE);
    for (;;) {
      uint32_t victims[64];
      int nv = 0;
      unsigned long vf = spin_lock_irqsave(&process_lock);
      for (process_t *q = process_list; q && nv < 64; q = q->next) {
        if (q == proc || q->is_zombie || q->ns_killed || !pidns_within(pidns_of(q), my_ns))
          continue;
        q->ns_killed = 1;
        victims[nv++] = q->pid;
      }
      spin_unlock_irqrestore(&process_lock, vf);
      if (nv == 0)
        break;
      for (int i = 0; i < nv; i++)
        signal_send_tid(victims[i], SIGKILL);
    }
  }

  pidfd_notify_exit();

  if (parent_proc) {
    // Como Linux: si el padre ignora SIGCHLD o puso SA_NOCLDWAIT, el hijo no
    // queda zombi (nadie va a llamar a wait). Lo recoge zombie_reaper.
    if (parent_proc->sigactions[SIGCHLD].handler == SIG_IGN ||
        (parent_proc->sigactions[SIGCHLD].flags & SA_NOCLDWAIT))
      __atomic_store_n(&proc->autoreap, 1, __ATOMIC_RELEASE);
    // Con SIGCHLD ignorado Linux ni siquiera lo encola: dejarlo pendiente
    // cortaba con EINTR los sleep()/nanosleep() de un padre que lo ignora.
    if (parent_proc->sigactions[SIGCHLD].handler != SIG_IGN)
      __atomic_fetch_or(&parent_proc->pending_signals, 1ULL << SIGCHLD,
                        __ATOMIC_RELEASE);
    // waitpid() puede estar en cualquier hilo del padre: despertar a todos
    // los de su child_wq (antes solo al hilo principal).
    wake_up_all(&parent_proc->child_wq);
  }
  if (parent_task) {
    // Y al principal, este donde este esperando: con SIGCHLD pendiente su
    // espera vuelve con EINTR (bash lo usa para recoger hijos en read()).
    wait_queue_wake_task(parent_task);
    task_put(parent_task);
  }
  if (parent_proc)
    __atomic_fetch_sub(&parent_proc->pin_count, 1, __ATOMIC_ACQ_REL);
  if (init_task) {
    wait_queue_wake_task(init_task);
    task_put(init_task);
  }
}

__attribute__((noreturn)) void process_exit_group_current(int exit_code) {
  task_t *cur = sched_current();
  process_t *proc = cur ? cur->proc : NULL;
  if (proc) {
    unsigned long flags = spin_lock_irqsave(&process_lock);
    if (!proc->group_exiting) {
      proc->group_exiting = 1;
      proc->group_exit_code = exit_code;
    } else {
      exit_code = proc->group_exit_code;
    }
    spin_unlock_irqrestore(&process_lock, flags);

    // Como zap_other_threads() de Linux: SIGKILL a cada uno de los demas
    // hilos. Lo ven al volver a userland o en su proxima espera
    // interrumpible, y salen con group_exit_code (signal_check_pending).
    // Antes exit_group() solo terminaba el hilo que lo llamaba: el resto
    // seguia y el proceso no llegaba nunca a zombi.
    task_t *t;
    while ((t = sched_next_thread_get(proc, cur, 1ULL << SIGKILL)) != NULL) {
      __atomic_fetch_or(&t->sig_pending, 1ULL << SIGKILL, __ATOMIC_RELEASE);
      if (t->state == TASK_STOPPED)
        sched_cont_task(t);
      wait_queue_interrupt_task(t);
      task_put(t);
    }
  }
  process_exit_current(exit_code);
}

// El hilo actual deja su memoria (muere o hace exec): suelta los mutex robustos
// que tenga cogidos y, con CLONE_CHILD_CLEARTID, escribe 0 en *clear_child_tid y
// despierta a quien espere (pthread_join).
static void thread_release_mm(process_t *proc, task_t *cur) {
  if (!cur || !proc || !mm_proc(proc)->pml4_phys)
    return;
  futex_exit_robust();
  if (cur->clear_child_tid) {
    put_user_u32(cur->clear_child_tid, 0);
    futex_wake_user((uint64_t)cur->clear_child_tid, 1);
    cur->clear_child_tid = NULL;
  }
}

__attribute__((noreturn)) void process_exit_current(int exit_code) {
  process_t *proc = process_current();
  task_t *cur = sched_current();

  // ANTES de cualquier otra cosa: el joiner puede estar bloqueado en
  // futex_wait esperando justo esta escritura.
  thread_release_mm(proc, cur);

  if (proc) {
    // [CLONE_THREAD] ¿Somos el último thread del team?
    // Si no, decrementar y limpiar solo lo nuestro. Si sí, hacer
    // el exit "real" del proceso (fds, zombie, SIGCHLD al padre).
    // Las ventanas de este hilo, con la memoria del proceso aun puesta.
    if (cur)
      winsrv_cleanup_task(cur);
    int last;
    unsigned long flags = spin_lock_irqsave(&process_lock);
    if (proc->team_size > 1) {
      // Antes de dejar de contar: el ultimo libera las tablas sin esperarnos.
      sched_drop_mm();
      proc->team_size--;
      last = 0;
    } else {
      proc->team_size = 0;
      last = 1;
    }
    spin_unlock_irqrestore(&process_lock, flags);

    if (last) {
      if (proc->group_exiting)
        exit_code = proc->group_exit_code;
      process_exit(proc, exit_code);
    }
    // Un hilo que no es el ultimo NO toca fds/argv/envp.
  }

  // Releer cur — process_exit puede haber cambiado el current_task si
  // la tarea estaba siendo reemplazada por el scheduler.
  cur = sched_current();
  if (cur) {
    cur->state = TASK_DEAD;
  }

  while (1) {
    sched_yield();
    __asm__ volatile("sti; hlt");
  }
}

void *process_sbrk(process_t *proc, int64_t increment) {
  if (!proc)
    return (void *)-1;
  proc = mm_proc(proc);

  mm_lock(proc);
  uint64_t old_brk = proc->heap_end;
  if (increment == 0) {
    mm_unlock(proc);
    return (void *)old_brk;
  }

  if (increment > 0) {
    uint64_t new_brk = old_brk + (uint64_t)increment;
    uint64_t top = (old_brk + PAGE_SIZE - 1) & ~0xFFFULL;
    vma_t *above = vma_first(proc, top);
    if (new_brk > proc->heap_max || new_brk < old_brk ||
        (new_brk > top && above && above->start < new_brk)) {
      mm_unlock(proc);
      return (void *)-1;
    }

    // Las paginas nuevas se asignan al primer acceso (try_heap_demand en
    // pf.c): antes se reservaban y ponian a cero aqui, y cada brk de glibc o
    // Wine costaba decenas de ms aunque no se tocara la memoria.
    proc->heap_end = new_brk;
    mm_unlock(proc);
    return (void *)old_brk;
  }

  uint64_t decr = (uint64_t)(-(increment + 1)) + 1;
  if (decr > (old_brk - proc->heap_start)) {
    mm_unlock(proc);
    return (void *)-1;
  }

  uint64_t new_brk = old_brk - decr;
  uint64_t old_end_page = (old_brk + PAGE_SIZE - 1) & ~0xFFFULL;
  uint64_t new_end_page = (new_brk + PAGE_SIZE - 1) & ~0xFFFULL;
  mm_zap_heap(proc, new_end_page, old_end_page);

  proc->heap_end = new_brk;
  mm_unlock(proc);
  return (void *)old_brk;
}

// ---------------------------------------------------------------------------
// [fork] Clonar el espacio de usuario con copy-on-write: cada PTE presente
// del padre se comparte con el hijo (solo lectura + PTE_COW, refcount en el
// PMM). Las paginas de swap, MMIO y objetos compartidos siguen su regla propia.
//
// Va tabla a tabla y escribe la del hijo directamente (aun no la ve nadie).
// *degraded: algun PTE del padre ha perdido la escritura.
// ---------------------------------------------------------------------------
static int clone_user_space(process_t *parent, uint64_t *child_pml4,
                            int *degraded) {
  uint64_t *pml4 = (uint64_t *)phys_to_virt(parent->pml4_phys);
  flight_rec("clone_user_space", (uint64_t)pml4, (uint64_t)child_pml4, 0);
  uint64_t va = 0;
  uint64_t *src;
  vma_t *vma = parent->vma_list; // avanza con va
  while ((src = paging_pt_next(pml4, &va, USER_LIMIT)) != NULL) {
    uint64_t *dst = NULL;
    uint32_t i = 0;
    while (i < 512) {
      uint64_t slow = 0; // entrada que no se puede tratar con el cerrojo cogido
      unsigned long f = paging_pt_lock(pml4);
      for (; i < 512; i++) {
        uint64_t pte = src[i];
        if (!pte)
          continue;
        uint64_t at = va + (uint64_t)i * PAGE_SIZE;
        if (!(pte & PTE_PRESENT)) {
          if (!pte_is_swap(pte))
            continue;
          slow = pte;
          break;
        }
        if (pte & (PTE_SHARED_OBJ | PTE_SPECIAL | PTE_NOCACHE)) {
          while (vma && vma->end <= at)
            vma = vma->next;
          // Pagina de un fichero o memfd: el hijo la recupera del propio fichero
          // al tocarla (casi siempre hace exec y no toca ninguna).
          if ((pte & PTE_SHARED_OBJ) && vma && vma->start <= at &&
              vma->type == VMA_SHARED && vma->file_fd)
            continue;
          // MMIO, driver, vDSO: mismo fisico, ni se copia ni se libera.
          if (!dst) {
            slow = pte;
            break;
          }
          dst[i] = pte;
          continue;
        }
        if (!dst) {
          slow = pte;
          break;
        }
        // [COW] Pagina privada de RAM: los dos comparten el marco, de solo
        // lectura y marcado PTE_COW. La primera escritura de cualquiera cae en
        // fault_wp(), que copia (o, si el otro ya salio, devuelve la escritura).
        // Se marcan tambien las no escribibles (codigo): un mprotect(PROT_WRITE)
        // posterior no debe poder escribir en un marco compartido.
        if (pmm_page_share(pte & PTE_FRAME) != 0) {
          slow = pte; // refcount saturado: copia completa
          break;
        }
        uint64_t cow = (pte & ~(uint64_t)PTE_WRITABLE) | PTE_COW;
        dst[i] = cow;
        if (cow != pte) {
          __atomic_store_n(&src[i], cow, __ATOMIC_RELEASE);
          if (pte & PTE_WRITABLE)
            *degraded = 1;
        }
      }
      paging_pt_unlock(pml4, f);
      if (i >= 512)
        break;

      if (!dst) {
        dst = paging_pte_ensure(child_pml4, va);
        if (!dst)
          return -1;
        continue;
      }
      uint64_t np = pmm_alloc_page();
      if (!np) {
        LOG_ERR("[FORK] sin memoria clonando página");
        return -1;
      }
      if (pte_is_swap(slow)) {
        if (swap_read_page(pte_swap_type(slow), pte_swap_offset(slow), np) != 0) {
          pmm_free_page(np);
          return -1;
        }
        uint64_t at = va + (uint64_t)i * PAGE_SIZE;
        vma_t *sv = vma_find(parent, at);
        uint64_t fl = sv ? sv->flags : PTE_USER | PTE_WRITABLE | PTE_NX;
        dst[i] = np | (fl & ~(uint64_t)PTE_FRAME) | PTE_PRESENT;
      } else {
        copy_page(phys_to_virt(np), phys_to_virt(slow & PTE_FRAME));
        dst[i] = np | (slow & ~(uint64_t)PTE_FRAME);
      }
      i++;
    }
    va += 0x200000ULL;
  }
  return 0;
}

// Quita del hijo (que aun no corre) las paginas del driver de [start, end).
static void child_forget(process_t *child, uint64_t start, uint64_t end) {
  uint64_t *pml4 = (uint64_t *)phys_to_virt(child->pml4_phys);
  uint64_t *pt;
  while ((pt = paging_pt_next(pml4, &start, end)) != NULL) {
    uint64_t stop = (start | 0x1FFFFFULL) + 1;
    for (; start < stop && start < end; start += PAGE_SIZE)
      *pt++ = 0;
  }
}

// ---------------------------------------------------------------------------
// [fork] Clonar los VMAs del padre al hijo.
// ---------------------------------------------------------------------------
static int clone_vmas(process_t *parent, process_t *child) {
  child->vma_list = NULL;
  child->vma_cache = NULL;
  child->vma_root = NULL;
  spin_init(&child->vma_lock);

  for (vma_t *v = parent->vma_list; v; v = v->next) {
    // [LinuxKPI L4] VM_DONTCOPY: el hijo no hereda el mapeo del driver.
    if (v->type == VMA_DEV && (v->dev_flags & VMA_DEV_DONTCOPY)) {
      child_forget(child, v->start, v->end);
      continue;
    }
    vma_t *nv = (vma_t *)kzalloc(sizeof(vma_t));
    if (!nv) {
      vma_destroy_all(child);
      return -1;
    }
    nv->start = v->start;
    nv->end = v->end;
    nv->flags = v->flags;
    nv->type = v->type;
    nv->pad = v->pad;

    // [2.4] Hereda file_fd + file_node con refs propias.
    vma_inherit_backing(nv, v, 0);
    // [LinuxKPI L4] El driver ve el VMA nuevo (vm_ops->open). Si lo rechaza,
    // el hijo no lo hereda.
    if (v->type == VMA_DEV && vma_dev_inherit(nv, v, child) != 0) {
      child_forget(child, v->start, v->end);
      vma_free_one(nv); // dev_ops ya es NULL: sin close
      continue;
    }
    vma_link(child, nv);
  }
  return 0;
}

// ---------------------------------------------------------------------------
// [fork] sys_fork: implementación.
//
// Requiere que el dispatcher haya dejado los regs del syscall accesibles
// vía syscall_current_regs(). Ver syscall.c.
// ---------------------------------------------------------------------------
extern registers_t *syscall_current_regs(void);

struct nproc_ctx {
  uint32_t uid;
  int n;
};
static int nproc_count_cb(process_t *p, void *arg) {
  struct nproc_ctx *c = (struct nproc_ctx *)arg;
  if (p->uid == c->uid)
    c->n++;
  return 0;
}

int64_t sys_fork_ex(uint64_t child_rsp);
int64_t sys_fork(void) { return sys_fork_ex(0); }

// child_rsp != 0: el hijo arranca con esa pila (clone(CLONE_VM|CLONE_VFORK, stack)
// de posix_spawn de glibc, emulado con fork COW: el hijo ve una copia de la
// memoria del padre, incluida la pila que el padre preparo con fn/arg).
int64_t sys_fork_ex(uint64_t child_rsp) {
  return sys_clone_process(child_rsp, NULL, NULL, NULL);
}

// Lo llama user_fork_return antes de que el hijo pase a userland.
void fork_child_start(void) {
  task_t *self = sched_current();
  uint32_t *p = self->set_child_tid;
  if (p) {
    self->set_child_tid = NULL;
    uint32_t tid = task_tid(self);
    if (self->proc && tid == self->proc->pid)
      tid = process_user_pid(self->proc, self->proc); // lider: su pid en su espacio
    (void)put_user_u32(p, tid);
  }
}

int64_t sys_clone_process(uint64_t child_rsp, uint32_t *ptid, uint32_t *ctid_set,
                          uint32_t *ctid_clear) {
  return sys_clone_process_fs(child_rsp, ptid, ctid_set, ctid_clear, 0);
}

int process_may_create_child(process_t *parent) {
  // Como Linux: en un espacio de PID cuyo init ya salio no se crean procesos.
  pidns_t *kns = parent->pidns_kids ? parent->pidns_kids : pidns_of(parent);
  if (pidns_chain_dead(kns))
    return -ENOMEM;

  // [U7.2] RLIMIT_NPROC por usuario (anti fork-bomb). Root y CAP_SYS_RESOURCE
  // quedan exentos, como en Linux.
  if (!cap_raised(parent, CAP_SYS_RESOURCE) && !cap_raised(parent, CAP_SYS_ADMIN)) {
    struct nproc_ctx c = {parent->uid, 0};
    process_for_each(nproc_count_cb, &c);
    if ((uint64_t)c.n >= parent->rlimits[RLIMIT_NPROC].rlim_cur) {
      LOG_INFO("[AUDIT] proceso denegado: uid=%u alcanza RLIMIT_NPROC (%d)",
               (unsigned)parent->uid, c.n);
      return -EAGAIN;
    }
  }
  return 0;
}

static bool vfork_is_done(void *c) {
  return __atomic_load_n(&((process_t *)c)->vfork_done, __ATOMIC_ACQUIRE);
}
static bool mm_not_shared(void *p) {
  return !__atomic_load_n(&((process_t *)p)->mm_users, __ATOMIC_ACQUIRE);
}

// share_fs: clone(CLONE_FS), el hijo comparte raiz, cwd y umask con el padre.
static int64_t clone_process(uint64_t child_rsp, uint32_t *ptid,
                             uint32_t *ctid_set, uint32_t *ctid_clear,
                             int share_fs, int vfork) {
  process_t *parent = process_current();
  if (!parent) {
    LOG_ERR("[FORK] sin proceso actual");
    return -EINVAL;
  }
  int may = process_may_create_child(parent);
  if (may != 0)
    return may;

  registers_t *regs = syscall_current_regs();
  if (!regs) {
    LOG_ERR("[FORK] sin registers del syscall");
    return -EINVAL;
  }

  // El padre puede ser a su vez un hijo de vfork, con la memoria prestada.
  process_t *mp = mm_proc(parent);

  // 1. Freeze the parent's address space while its page tables and VMA list
  // are cloned. The lock is sleepable because swapped pages may need I/O.
  mm_lock(mp);

  // 2. Clonar PML4 (kernel half compartido).
  uint64_t child_pml4_phys = vfork ? 0 : paging_clone_kernel_space();
  if (!child_pml4_phys && !vfork) {
    LOG_ERR("[FORK] paging_clone_kernel_space falló");
    mm_unlock(mp);
    return -ENOMEM;
  }

  // 2. Copiar user space.
  int degraded = 0;
  int cu_rc = vfork ? 0
                    : clone_user_space(
                          mp, (uint64_t *)phys_to_virt(child_pml4_phys), &degraded);
  // [COW] Los PTE del padre pasaron a solo lectura: ninguna CPU puede seguir
  // escribiendo por un TLB viejo. Un solo shootdown para todo el espacio
  // (tambien si el clon fallo a medias).
  if (degraded)
    tlb_flush_mm(mp->pml4_phys, 0, USER_LIMIT, 0);
  if (cu_rc != 0) {
    paging_free_user_space(child_pml4_phys);
    mm_unlock(mp);
    return -ENOMEM;
  }

  // 3. Crear tarea del hijo con los regs del padre.
  registers_t fork_regs = *regs;
  if (child_rsp)
    fork_regs.rsp = child_rsp;
  task_t *child_task = sched_create_forked_user_task(
      &fork_regs, vfork ? mp->pml4_phys : child_pml4_phys);
  if (child_task)
    sched_inherit_fpu(child_task, regs); // regs original, no la copia local
  if (!child_task) {
    LOG_ERR("[FORK] sched_create_forked_user_task falló");
    paging_free_user_space(child_pml4_phys);
    mm_unlock(mp);
    return -ENOMEM;
  }
  {
    // TLS del hilo que llama a fork (puede no ser el principal: el hijo es
    // una copia de ESE hilo) y su %gs de usuario (Wine: el TEB).
    task_t *ct = sched_current();
    child_task->fs_base = (ct && ct->proc == parent) ? ct->fs_base : parent->fs_base;
    child_task->gs_base = (ct && ct->proc == parent) ? ct->gs_base : 0;
    if (ct && ct->proc == parent) {
      // TLS de 32 bits, %fs y altstack: del hilo que hace fork.
      uint16_t fsel;
      __asm__ volatile("mov %%fs, %0" : "=r"(fsel));
      child_task->fs_sel = fsel;
      if (fsel) {
        child_task->fs_base = rdmsr(0xC0000100);
      }
      for (int i = 0; i < 3; i++)
        child_task->tls_desc[i] = ct->tls_desc[i];
      if (!vfork) { // la copia sigue registrada, como en Linux
        child_task->rseq_ptr = ct->rseq_ptr;
        child_task->rseq_len = ct->rseq_len;
        child_task->rseq_sig = ct->rseq_sig;
      }
      child_task->ss_sp = ct->ss_sp;
      child_task->ss_size = ct->ss_size;
      child_task->ss_flags = ct->ss_flags;
    }
  }

  // 4. process_t del hijo.
  process_t *child = (process_t *)kzalloc(sizeof(process_t));
  if (!child) {
    LOG_ERR("[FORK] sin memoria para process_t");
    paging_free_user_space(child_pml4_phys);
    if (child_task->stack)
      kfree(child_task->stack);
    kfree(child_task);
    mm_unlock(mp);
    return -ENOMEM;
  }

  if (share_fs) {
    unsigned long ffl = spin_lock_irqsave(&g_fs_lock);
    child->fs = fs_get(parent->fs);
    spin_unlock_irqrestore(&g_fs_lock, ffl);
  } else {
    child->fs = fs_dup(parent->fs);
  }
  if (!child->fs) {
    LOG_ERR("[FORK] sin memoria para fs");
    paging_free_user_space(child_pml4_phys);
    if (child_task->stack)
      kfree(child_task->stack);
    kfree(child_task);
    kfree(child);
    mm_unlock(mp);
    return -ENOMEM;
  }
  child->pid = pid_alloc();
  child->ppid = parent->pid;
  pidns_assign(child, parent->pidns_kids ? parent->pidns_kids : pidns_of(parent));
  memcpy(child->comm, parent->comm, sizeof(child->comm)); // pdeath_sig no se hereda
  child->pgid = parent->pgid;
  child->sid = parent->sid;
  memcpy(child->pgid_ns, parent->pgid_ns, sizeof(child->pgid_ns));
  memcpy(child->sid_ns, parent->sid_ns, sizeof(child->sid_ns));
  child->exit_code = 0;
  child->is_zombie = 0;
  child->nice_val = parent->nice_val; // el nice se hereda
  child->team_size = 1; // ← AÑADIR
  child->ctty = parent->ctty;

  // [2.4] Heredar el nodo del binario con ref propia.
  child->exe_file = parent->exe_file;
  if (child->exe_file)
    vfs_node_ref(child->exe_file);
  if (parent->exe_path[0]) {
    size_t pl = strlen(parent->exe_path);
    if (pl >= sizeof(child->exe_path))
      pl = sizeof(child->exe_path) - 1;
    memcpy(child->exe_path, parent->exe_path, pl);
    child->exe_path[pl] = '\0';
  } else {
    child->exe_path[0] = '\0';
  }

  // [2.3] Heredar campos de /proc/<pid>/stat.
  child->start_tick = parent->start_tick;
  child->start_code = parent->start_code;
  child->end_code = parent->end_code;
  child->start_data = parent->start_data;
  child->end_data = parent->end_data;
  child->arg_start = parent->arg_start;
  child->arg_end = parent->arg_end;
  child->env_start = parent->env_start;
  child->env_end = parent->env_end;

  // Nombre: prefijo con el del padre.
  {
    size_t i = 0;
    while (parent->name[i] && i < sizeof(child->name) - 1) {
      child->name[i] = parent->name[i];
      i++;
    }
    child->name[i] = '\0';
  }

  child->task = child_task;
  task_get(child_task);
  child->pml4_phys = child_pml4_phys;
  child->load_base = mp->load_base;
  child->heap_start = mp->heap_start;
  child->heap_end = mp->heap_end;
  child->heap_max = mp->heap_max;
  child->next_mmap_addr = mp->next_mmap_addr;
  child->stack_base = mp->stack_base;
  child->stack_low = mp->stack_low;
  child->stack_top = mp->stack_top;
  child->persona = parent->persona;
  child->stack_guard = mp->stack_guard;

  child->fs_base = parent->fs_base;

  // [FASE 4.2] Heredar el .aur: mismo binario, mismas capabilities.
  child->aur = parent->aur;

  process_init_signals(child);
  for (int i = 0; i < SIG_MAX; i++)
    child->sigactions[i] = parent->sigactions[i];
  // La mascara es del hilo: el hijo hereda la del hilo que llama a fork.
  child_task->sig_blocked = sched_current() ? sched_current()->sig_blocked : 0;
  child->pending_signals = 0;
  // [SIGALTSTACK] POSIX: el altstack se hereda a través de fork.
  // execve NO lo resetea (solo resetea handlers). Por eso no hay
  // nada que hacer en process_execve_prepare.
  child->sigaltstack_sp = parent->sigaltstack_sp;
  child->sigaltstack_size = parent->sigaltstack_size;
  child->sigaltstack_flags = parent->sigaltstack_flags;

  process_copy_creds(child, parent);

  if (process_inherit_envp(parent, child) != 0) {
    LOG_ERR("[FORK] process_inherit_envp falló");
    paging_free_user_space(child_pml4_phys);
    if (child_task->stack)
      kfree(child_task->stack);
    kfree(child_task);
    pidns_unassign(child);
    fs_put(child->fs);
    kfree(child);
    mm_unlock(mp);
    return -ENOMEM;
  }

  if (process_inherit_argv(parent, child) != 0) {
    LOG_ERR("[FORK] process_inherit_argv falló");
    process_clear_envp(child);
    paging_free_user_space(child_pml4_phys);
    if (child_task->stack)
      kfree(child_task->stack);
    kfree(child_task);
    pidns_unassign(child);
    fs_put(child->fs);
    kfree(child);
    mm_unlock(mp);
    return -ENOMEM;
  }

  if (!vfork && clone_vmas(mp, child) != 0) {
    LOG_ERR("[FORK] clone_vmas falló");
    paging_free_user_space(child_pml4_phys);
    if (child_task->stack)
      kfree(child_task->stack);
    kfree(child_task);
    pidns_unassign(child);
    fs_put(child->fs);
    kfree(child);
    mm_unlock(mp);
    return -ENOMEM;
  }

  mm_unlock(mp);

  for (int f = 0; f < MAX_PROCESS_FDS; f++) {
    child->fds[f] = parent->fds[f];
    if (child->fds[f])
      __atomic_fetch_add(&child->fds[f]->ref_count, 1, __ATOMIC_ACQ_REL);
  }
  child->fd_cloexec_mask = parent->fd_cloexec_mask;

  mutex_init(&child->mm_lock);
  child->mm_owner = NULL;
  child->mm_depth = 0;
  mutex_init(&child->fd_lock);
  wait_queue_init(&child->child_wq);
  wait_queue_init(&child->mm_wq);
  child_task->proc = child;
  // glibc guarda asi el tid en el TCB del hijo. Sin esto se quedaba con el del
  // padre: en el hijo, los mutex recursivos, robustos y con comprobacion de
  // errores tomaban al padre por dueno.
  child_task->set_child_tid = ctid_set;
  child_task->clear_child_tid = ctid_clear;
  if (ptid)
    (void)put_user_u32(ptid, process_user_pid(child, parent));

  // El pid que ve el padre, antes de publicar: el hijo puede salir y que lo
  // recojan en cuanto corra.
  const uint32_t upid = process_user_pid(child, parent);
  const uint32_t gpid = child->pid;

  if (vfork) {
    child->mm_from = mp;
    __atomic_fetch_add(&mp->mm_users, 1, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&mp->pin_count, 1, __ATOMIC_ACQ_REL);
    child->pin_count = 1; // se mira abajo su vfork_done
  }

  unsigned long flags = spin_lock_irqsave(&process_lock);
  child->next = process_list;
  process_list = child;
  // Si el init de su espacio salio mientras nacia, el hijo muere con los demas
  // (el recorrido de la salida ya habia pasado por la lista).
  int ns_gone = pidns_chain_dead(child->pidns);
  spin_unlock_irqrestore(&process_lock, flags);

  sched_publish_task(child_task);
  if (ns_gone)
    signal_send_tid(gpid, SIGKILL);

  LOG_INFO("[FORK] '%s' (PID=%u) clonado a PID=%u", parent->name, parent->pid,
           gpid);

  if (vfork) {
    // Como Linux, solo SIGKILL interrumpe esta espera.
    task_t *me = sched_current();
    uint64_t mask = me->sig_blocked;
    me->sig_blocked = ~(1ULL << SIGKILL);
    wait_event_interruptible(&mp->mm_wq, vfork_is_done, child);
    me->sig_blocked = mask;
    process_unpin(child);
  }
  return (int64_t)upid;
}

int64_t sys_clone_process_fs(uint64_t child_rsp, uint32_t *ptid,
                             uint32_t *ctid_set, uint32_t *ctid_clear,
                             int share_fs) {
  return clone_process(child_rsp, ptid, ctid_set, ctid_clear, share_fs, 0);
}

int64_t sys_vfork_process(uint64_t child_rsp, uint32_t *ptid,
                          uint32_t *ctid_set, uint32_t *ctid_clear,
                          int share_fs) {
  return clone_process(child_rsp, ptid, ctid_set, ctid_clear, share_fs, 1);
}

task_t *process_clone_thread(process_t *parent, registers_t *regs,
                             uint64_t stack, uint64_t tls, uint64_t *ptid_out,
                             uint64_t *ctid_set_out, uint64_t *ctid_clear_out) {
  if (!parent || !regs)
    return NULL;

  task_t *child_task =
      sched_create_forked_user_task_ex(regs, parent->pml4_phys, stack);
  if (child_task)
    sched_inherit_fpu(child_task, regs);
  if (!child_task) {
    LOG_ERR("[CLONE] sched_create_forked_user_task_ex falló");
    return NULL;
  }

  {
    task_t *ct = sched_current();
    uint64_t cur_fs = (ct && ct->proc == parent) ? ct->fs_base : parent->fs_base;
    child_task->fs_base = tls ? tls : cur_fs;
    // %gs de usuario: el hilo nuevo hereda la del que lo crea (Wine pone la
    // suya en cuanto arranca el hilo).
    child_task->gs_base = (ct && ct->proc == parent) ? ct->gs_base : 0;
    // Entradas TLS de 32 bits: se copian (Linux copia tls_array en clone).
    // La altstack no: un hilo nuevo empieza sin ella.
    if (ct && ct->proc == parent)
      for (int i = 0; i < 3; i++)
        child_task->tls_desc[i] = ct->tls_desc[i];
  }
  child_task->cpu_affinity = smp_processor_id();

  // Sin task_get: nadie guarda este puntero (como proc->task con el principal).
  child_task->proc = parent;

  unsigned long flags = spin_lock_irqsave(&process_lock);
  parent->team_size++;
  int new_size = parent->team_size;
  spin_unlock_irqrestore(&process_lock, flags);

  // El tid sale del mismo contador que los pid (como Linux): asi tkill,
  // tgkill y kill no confunden un hilo con otro proceso. Antes era task->id.
  uint32_t tid = pid_alloc();
  child_task->tid = tid;
  // El hilo nuevo hereda la mascara del que lo crea.
  child_task->sig_blocked = sched_current() ? sched_current()->sig_blocked : 0;

  // CLONE_PARENT_SETTID: escribe el tid en el padre (musl usa &self->tid).
  if (ptid_out) {
    if (put_user_u32((uint32_t *)ptid_out, tid) < 0)
      LOG_WARN("[CLONE] PARENT_SETTID falló (tid=%u)", tid);
  }

  // CLONE_CHILD_SETTID: escribe el tid en el hijo. musl 1.2.x NO usa
  // este flag (solo CLEARTID), pero otros libcs sí.
  if (ctid_set_out) {
    if (put_user_u32((uint32_t *)ctid_set_out, tid) < 0)
      LOG_WARN("[CLONE] CHILD_SETTID falló (tid=%u)", tid);
  }

  // CLONE_CHILD_CLEARTID: registra la dirección donde el kernel
  // escribirá 0 al morir el hilo (con futex-wake). musl usa
  // &__thread_list_lock. NO escribir nada aquí — solo guardar el
  // puntero para process_exit_current.
  if (ctid_clear_out) {
    child_task->clear_child_tid = (uint32_t *)ctid_clear_out;
  }

  task_get(child_task); // para quien llama: puede morir antes de que vuelva
  sched_publish_task(child_task);

  LOG_INFO("[CLONE] thread tid=%u team pid=%u cpu=%d (team_size=%d)", tid,
           parent->pid, child_task->cpu_affinity, new_size);
  return child_task;
}

// Helper:
void process_set_exe_path(process_t *p, const char *path) {
  if (!p || !path)
    return;
  // /proc/<pid>/exe apunta al fichero real, como en Linux: ld.so saca de ahi
  // $ORIGIN, y con un enlace (AppRun.wrapped -> usr/bin/kdenlive) un AppImage
  // no encontraba sus propias bibliotecas.
  vfs_node_t *node = vfs_lookup(path);
  if (node && node->name[0] == '/')
    path = node->name;
  size_t n = strlen(path);
  if (n >= sizeof(p->exe_path))
    n = sizeof(p->exe_path) - 1;
  memcpy(p->exe_path, path, n);
  p->exe_path[n] = '\0';
  if (node)
    vfs_node_free(node);
}

// Como de_thread() de Linux: execve desde un proceso con hilos termina los
// demas y el que llama pasa a ser el hilo principal (tid == pid). Lo usa, por
// ejemplo, `flatpak run`, que tiene hilos de GLib y hace exec de bwrap.
static int exec_de_thread(process_t *proc) {
  task_t *cur = sched_current();
  if (!cur || cur->proc != proc)
    return -EINVAL;

  unsigned long flags = spin_lock_irqsave(&process_lock);
  if (proc->group_exiting || proc->exec_task) {
    spin_unlock_irqrestore(&process_lock, flags);
    return -EINTR; // otro hilo se adelanto: este va a morir
  }
  proc->exec_task = cur;
  spin_unlock_irqrestore(&process_lock, flags);

  for (;;) {
    // Se repite en cada vuelta: un hilo que moria pudo crear otro.
    task_t *t;
    while ((t = sched_next_thread_get(proc, cur, 1ULL << SIGKILL)) != NULL) {
      __atomic_fetch_or(&t->sig_pending, 1ULL << SIGKILL, __ATOMIC_RELEASE);
      if (t->state == TASK_STOPPED)
        sched_cont_task(t);
      wait_queue_interrupt_task(t);
      task_put(t);
    }
    if (__atomic_load_n(&proc->team_size, __ATOMIC_ACQUIRE) <= 1 &&
        !sched_has_other_threads(proc, cur))
      break;
    if (proc->group_exiting ||
        (__atomic_load_n(&cur->sig_pending, __ATOMIC_ACQUIRE) &
         (1ULL << SIGKILL))) {
      flags = spin_lock_irqsave(&process_lock);
      proc->exec_task = NULL;
      spin_unlock_irqrestore(&process_lock, flags);
      return -EINTR;
    }
    sched_yield();
  }

  task_t *old = NULL;
  flags = spin_lock_irqsave(&process_lock);
  if (proc->task != cur) {
    old = proc->task;
    task_get(cur);
    proc->task = cur;
  }
  cur->tid = 0; // hilo principal
  proc->exec_task = NULL;
  spin_unlock_irqrestore(&process_lock, flags);
  if (old)
    task_put(old);
  return 0;
}

// ---------------------------------------------------------------------------
// [execve] Reemplazo in-place del espacio de usuario.
//
// No crea proceso nuevo: muta el actual. Conserva PID, fds, cwd.
// En éxito deja *new_entry / *new_rsp listos para que k_execve escriba
// el trap frame del syscall (rip/rsp) y el iretq aterrice en el nuevo
// entry point con el CR3 ya cargado.
//
// En error devuelve un errno negativo y NO toca el proceso.
// ---------------------------------------------------------------------------
int process_execve_prepare(const char *path, int argc, const char *const *argv,
                           int envc, const char *const *envp,
                           uint64_t *new_entry, uint64_t *new_rsp) {
  process_t *proc = process_current();
  if (!proc || !path || !new_entry || !new_rsp)
    return -EINVAL;
  if (argc < 0 || argc > PROCESS_ARGV_MAX)
    return -EINVAL;
  if (envc < 0 || envc > PROCESS_ENVP_MAX)
    return -EINVAL;

  uint32_t tpid = proc->pid;

  vfs_node_t *exe_node = vfs_lookup(path);
  if (!exe_node)
    return -ENOENT;
  if (exe_node->flags & VFS_DIRECTORY) {
    vfs_node_free(exe_node);
    return -EACCES; // como Linux
  }
  if (!exe_node->ops || !exe_node->ops->read) {
    vfs_node_free(exe_node);
    return -EACCES;
  }
  int may = exec_may(exe_node, path);
  if (may != 0) {
    vfs_node_free(exe_node);
    return may;
  }
  // Como Linux: nunca argc=0, argv[0] queda "" (un setuid que lo dé por hecho
  // no debe leer el entorno como argumentos).
  static const char *const no_args[] = {""};
  if (argc == 0) {
    argv = no_args;
    argc = 1;
  }

  // [U1.4] Se calculan aquí para que el auxv (AT_UID.., AT_SECURE) ya refleje
  // los valores finales. El uid real no cambia.
  uint32_t x_euid, x_egid;
  int x_secure = exec_ids(proc, exe_node, path, &x_euid, &x_egid);

  uint64_t new_pml4_phys = paging_clone_kernel_space();
  if (!new_pml4_phys) {
    vfs_node_free(exe_node);
    return -ENOMEM;
  }
  uint64_t *new_pml4 = (uint64_t *)phys_to_virt(new_pml4_phys);

  uint64_t load_base = 0x555555554000ULL + aslr_pages(proc, 28);

  struct elf_vfs_ctx ctx = {.node = exe_node};
  uint64_t entry = 0, vma_start = ~0ULL, vma_end = 0;
  uint64_t phdr_vaddr = 0;
  uint16_t phnum = 0, phent = 0;
  char interp_path[VFS_PATH_MAX];
  size_t interp_len = 0;
  elf_segment_t exe_segs[ELF_MAX_SEGMENTS];
  int n_exe_segs = 0;

  int rc =
      (exe_node->ops && exe_node->ops->get_page ? elf_load_streaming_lazy
                                                 : elf_load_streaming)(
                         elf_read_vfs, &ctx, exe_node->size, new_pml4,
                         load_base, &entry, &vma_start, &vma_end, &phdr_vaddr,
                         &phnum, &phent, interp_path, sizeof(interp_path),
                         &interp_len, exe_segs, &n_exe_segs, ELF_MAX_SEGMENTS);
  if (rc != 0) {
    LOG_WARN("[EXECVE-TRACE] pid=%u elf_load_streaming failed rc=%d", tpid, rc);
    if (rc == -ENOMEM || pmm_free_pages_count() < 2048)
      mem_hog_report();
    vfs_node_free(exe_node);
    paging_free_user_space(new_pml4_phys);
    return rc == -ENOMEM ? -ENOMEM : -ENOEXEC;
  }

  // [FASE 4.2] Parse .aur (best effort) del binario que se va a ejecutar.
  struct aur_module_info aur_info;
  memset(&aur_info, 0, sizeof(aur_info));
  int aur_rc = aur_loader_parse_streaming(elf_read_vfs, &ctx, exe_node->size,
                                          &aur_info);
  if (aur_rc != 0 && aur_rc != -ENOENT) {
    LOG_WARN("[AUR] parse .aur falló (%d) en execve '%s'", aur_rc, path);
    memset(&aur_info, 0, sizeof(aur_info));
  }

  uint64_t at_base = 0;
  uint64_t final_entry = entry;
  uint64_t interp_vma_start = 0, interp_vma_end = 0;
  vfs_node_t *interp_inode = NULL;
  elf_segment_t interp_segs[ELF_MAX_SEGMENTS];
  int n_interp_segs = 0;

  if (interp_len > 0) {
    interp_inode = vfs_lookup(interp_path);
    if (!interp_inode) {
      LOG_ERR("[EXECVE] Intérprete no encontrado: %s", interp_path);
      vfs_node_free(exe_node);
      paging_free_user_space(new_pml4_phys);
      return -ENOENT;
    }
    if (!interp_inode->ops || !interp_inode->ops->read) {
      vfs_node_free(interp_inode);
      vfs_node_free(exe_node);
      paging_free_user_space(new_pml4_phys);
      return -EACCES;
    }

    struct elf_vfs_ctx ictx = {.node = interp_inode};
    uint64_t interp_load_base = 0x00007f0000000000ULL + aslr_pages(proc, 24);
    uint64_t interp_entry = 0;
    uint64_t interp_phdr = 0;
    uint16_t interp_phnum = 0, interp_phent = 0;

    int irc = (interp_inode->ops->get_page ? elf_load_streaming_lazy
                                           : elf_load_streaming)(
        elf_read_vfs, &ictx, interp_inode->size, new_pml4, interp_load_base,
        &interp_entry, &interp_vma_start, &interp_vma_end, &interp_phdr,
        &interp_phnum, &interp_phent, NULL, 0, NULL, interp_segs,
        &n_interp_segs, ELF_MAX_SEGMENTS);
    if (irc != 0) {
      vfs_node_free(interp_inode);
      vfs_node_free(exe_node);
      paging_free_user_space(new_pml4_phys);
      return irc == -ENOMEM ? -ENOMEM : -ENOEXEC;
    }

    at_base = interp_load_base;
    final_entry = interp_entry;
  }

  uint64_t stack_base = USER_STACK_BASE - aslr_pages(proc, 16);
  uint64_t stack_top = stack_base + USER_STACK_SIZE;
  for (uint64_t off = 0; off < USER_STACK_SIZE; off += PAGE_SIZE) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) {
      if (interp_inode)
        vfs_node_free(interp_inode);
      vfs_node_free(exe_node);
      paging_free_user_space(new_pml4_phys);
      return -ENOMEM;
    }
    memset(phys_to_virt(phys), 0, PAGE_SIZE);
    if (paging_map_page_in(new_pml4, stack_base + off, phys,
                           PTE_USER | PTE_WRITABLE | PTE_PRESENT | PTE_NX) !=
        0) {
      pmm_free_page(phys);
      if (interp_inode)
        vfs_node_free(interp_inode);
      vfs_node_free(exe_node);
      paging_free_user_space(new_pml4_phys);
      return -ENOMEM;
    }
  }

  uint64_t vdso_base = vdso_map_in(new_pml4);
  if (!vdso_base)
    LOG_WARN("[EXECVE] vdso_map_in fallo");

  proc_auxv_info_t ai = {
      .phdr_vaddr = phdr_vaddr,
      .entry = entry,
      .phnum = phnum,
      .phent = phent,
      .vdso_base = vdso_base,
      .uid = proc->uid,
      .euid = x_euid,
      .gid = proc->gid,
      .egid = x_egid,
      .secure = x_secure,
  };
  uint64_t user_rsp = setup_arg_block(new_pml4, stack_top, argc, argv, envc,
                                      envp, &ai, path, at_base);
  if (!user_rsp) {
    LOG_WARN("[EXECVE-TRACE] pid=%u setup_arg_block failed", tpid);
    if (interp_inode)
      vfs_node_free(interp_inode);
    vfs_node_free(exe_node);
    paging_free_user_space(new_pml4_phys);
    return -ENOMEM;
  }

  // Los demas hilos salen aqui, con la imagen nueva ya cargada: si algo
  // falla antes, el proceso sigue intacto.
  int dt = exec_de_thread(proc);
  if (dt < 0) {
    if (interp_inode)
      vfs_node_free(interp_inode);
    vfs_node_free(exe_node);
    paging_free_user_space(new_pml4_phys);
    return dt;
  }

  // Un hijo de vfork de otro hilo puede estar usando aun esta memoria.
  wait_event(&proc->mm_wq, mm_not_shared, proc);

  // ===== COMMIT =====
  // Con la memoria vieja aun puesta: si no, al morir se escribiria en esas
  // direcciones de la imagen nueva.
  thread_release_mm(proc, sched_current());
  uint64_t old_pml4_phys = proc->pml4_phys;
  process_t *lender = proc->mm_from; // vfork: la memoria vieja es del padre
  proc->mm_from = NULL;

  vma_destroy_all(proc);

  // Con vma_lock: /proc o swap pueden estar recorriendo las tablas viejas.
  unsigned long vlf = vma_readers_lock(proc);
  proc->pml4_phys = new_pml4_phys;
  vma_readers_unlock(proc, vlf);
  if (proc->task)
    proc->task->cr3 = new_pml4_phys;

  proc->load_base = load_base;
  proc->heap_start = USER_HEAP_BASE;
  proc->heap_end = USER_HEAP_BASE;
  proc->heap_max = USER_HEAP_MAX;
  proc->next_mmap_addr = USER_MMAP_BASE + aslr_pages(proc, 28);
  proc->stack_base = stack_base;
  proc->stack_low = stack_base - MAX_STACK_GROWTH;
  proc->stack_top = stack_top;
  proc->stack_guard = proc->stack_low;
  proc->stack_low += PAGE_SIZE;

  for (int i = 0; i < SIG_MAX; i++) {
    if (proc->sigactions[i].handler != SIG_IGN)
      proc->sigactions[i].handler = SIG_DFL;
    proc->sigactions[i].flags = 0;
    proc->sigactions[i].restorer = NULL;
    proc->sigactions[i].mask = 0;
  }
  // execve borra los temporizadores POSIX; los de setitimer/alarm siguen.
  ptimer_exec(proc->pid);

  exec_apply_ids(proc, x_euid, x_egid);

  proc->fs_base = 0;
  if (proc->task)
    proc->task->fs_base = 0;
  {
    // execve: sin %gs de usuario (la del programa anterior no vale).
    task_t *ct = sched_current();
    if (ct && ct->proc == proc) {
      ct->gs_base = 0;
      wrmsr(MSR_KERNEL_GS_BASE, 0);
      // Ni TLS de 32 bits ni altstack del programa anterior.
      __asm__ volatile("mov %0, %%fs" ::"r"((uint32_t)0));
      wrmsr(0xC0000100, 0);
      ct->fs_sel = 0;
      ct->fs_base = 0;
      for (int i = 0; i < 3; i++)
        ct->tls_desc[i] = 0;
      gdt_load_tls(ct);
      ct->ss_sp = 0;
      ct->ss_size = 0;
      ct->ss_flags = 2;
    }
    if (proc->task)
      proc->task->gs_base = 0;
  }

  {
    const char *base = path;
    for (const char *p = path; *p; p++)
      if (*p == '/')
        base = p + 1;
    size_t n = 0;
    while (base[n] && n < sizeof(proc->name) - 1) {
      proc->name[n] = base[n];
      n++;
    }
    proc->name[n] = '\0';
    proc->comm[0] = '\0'; // execve: el comm vuelve a ser el del binario
  }

  // [2.4] Los VMA de cada PT_LOAD del binario y del intérprete.
  if (n_exe_segs == 0)
    LOG_ERR("[EXECVE] ELF sin PT_LOAD");
  if (map_elf_segs(proc, exe_segs, n_exe_segs, exe_node) != 0 ||
      map_elf_segs(proc, interp_segs, n_interp_segs, interp_inode) != 0)
    LOG_ERR("[EXECVE] '%s': no se pudieron crear los VMA del ELF", path);
  if (interp_inode)
    vfs_node_free(interp_inode);

  if (!vma_create(proc, proc->stack_low, proc->stack_top,
                  PTE_USER | PTE_WRITABLE | PTE_NX, VMA_STACK))
    LOG_ERR("[EXECVE] vma_create stack falló");

  if (process_set_envp(proc, envc, envp) != 0)
    LOG_WARN("[EXECVE] process_set_envp falló, entorno conservado");
  if (process_set_argv(proc, argc, argv) != 0)
    LOG_WARN("[EXECVE] process_set_argv falló, argv conservado");

  // [FASE 4.2] Reset del .aur anterior; instalar el nuevo si existe.
  memset(&proc->aur, 0, sizeof(proc->aur));
  if (aur_info.name[0]) {
    proc->aur = aur_info;
    process_aur_dump(proc);
  }

  __asm__ volatile("pushfq; pop %0; cli" : "=r"(vlf) : : "memory");
  tlb_switch(new_pml4_phys, 0);
  __asm__ volatile("push %0; popfq" : : "r"(vlf) : "memory", "cc");

  wrmsr(0xC0000100, 0);
  paging_free_user_space(old_pml4_phys);
  if (lender)
    mm_return(proc, lender);

  for (int f = 0; f < MAX_PROCESS_FDS; f++) {
    if fd_cloexec_test(proc, f) {
      fd_cloexec_clr(proc, f);
      if (proc->fds[f])
        vfs_close_for_proc(proc, f);
    }
  }

  // [2.4] exe_file: el proceso toma una ref propia. La primaria del
  // vfs_lookup la soltamos aquí; la del VMA ya está cogida.
  if (proc->exe_file && proc->exe_file != exe_node)
    vfs_node_free(proc->exe_file);
  proc->exe_file = exe_node;
  vfs_node_ref(exe_node);
  process_set_exe_path(proc, path);
  vfs_node_free(exe_node); // soltamos la primaria del lookup

  // [2.3] Campos para /proc/<pid>/stat.
  proc->start_tick = sched_get_ticks();
  calc_elf_code_data_ranges(exe_segs, n_exe_segs, &proc->start_code,
                            &proc->end_code, &proc->start_data,
                            &proc->end_data);
  set_brk_after_exe(proc, exe_segs, n_exe_segs);
  proc->arg_start = user_rsp + 8;
  proc->arg_end = user_rsp + 8 + 8ULL * (uint64_t)(argc + 1);
  proc->env_start = proc->arg_end;
  proc->env_end = proc->env_start + 8ULL * (uint64_t)(envc + 1);

  *new_entry = final_entry;
  *new_rsp = user_rsp;

  LOG_INFO("[EXECVE] '%s' cargado (entry=%p rsp=%p argc=%d envc=%d at_base=%p)",
           path, (void *)final_entry, (void *)user_rsp, argc, envc,
           (void *)at_base);
  return 0;
}

// ---------------------------------------------------------------------------
// [JOB CONTROL] Helpers
// ---------------------------------------------------------------------------
int process_is_in_pgrp(process_t *p, uint32_t pgid) {
  if (!p)
    return 0;
  return p->pgid == pgid;
}

// [U1.3] Regla de kill(2) de Linux: root puede todo; el resto solo si su uid
// real o efectivo coincide con el uid real o guardado del destino.
int capable(int cap) {
  process_t *p = process_current();
  if (!p)
    return 1;
  if (p->userns)
    return 0; // las caps de un espacio de usuario no valen para lo global
  return (p->cap_eff >> cap) & 1;
}

// uid "root" segun el espacio de usuario del proceso (en el inicial, uid 0).
int uid_rootlike(const process_t *p, uint32_t kuid) {
  return userns_from_kuid(p ? p->userns : NULL, kuid) == 0 &&
         (!p || !p->userns || userns_make_kuid(p->userns, 0) == kuid);
}

void process_caps_after_setuid(process_t *p, uint32_t ouid, uint32_t oeuid,
                               uint32_t osuid) {
  ouid = uid_rootlike(p, ouid) ? 0 : 1;
  oeuid = uid_rootlike(p, oeuid) ? 0 : 1;
  osuid = uid_rootlike(p, osuid) ? 0 : 1;
  uint32_t nu = uid_rootlike(p, p->uid) ? 0 : 1, ne = uid_rootlike(p, p->euid) ? 0 : 1,
           ns = uid_rootlike(p, p->suid) ? 0 : 1;
  if ((ouid == 0 || oeuid == 0 || osuid == 0) && nu != 0 && ne != 0 &&
      ns != 0) {
    if (!p->keepcaps) {
      p->cap_prm = 0;
      p->cap_eff = 0;
    }
    p->cap_amb = 0;
  }
  if (oeuid == 0 && ne != 0)
    p->cap_eff = 0;
  if (oeuid != 0 && ne == 0)
    p->cap_eff = p->cap_prm;
}

int process_may_signal(const process_t *sender, const process_t *target) {
  if (!sender || !target || sender == target)
    return 1;
  if (sender->cap_eff & (1ULL << CAP_KILL))
    return 1;
  return sender->uid == target->uid || sender->uid == target->suid ||
         sender->euid == target->uid || sender->euid == target->suid;
}

static int process_signal_pgrp_as(uint32_t pgid_arg, uint64_t signal_mask,
                                  const process_t *sender);

// Como process_signal_pgrp pero respetando permisos de `sender`.
// -ESRCH si el grupo no existe, -EPERM si existe pero no se puede señalar a nadie.
int process_signal_pgrp_checked(uint32_t pgid_arg, uint64_t signal_mask,
                                const process_t *sender) {
  int members = 0, allowed = 0;
  unsigned long fl = spin_lock_irqsave(&process_lock);
  for (process_t *q = process_list; q; q = q->next) {
    if (q->pgid == pgid_arg && !q->is_zombie && q->task) {
      members++;
      if (process_may_signal(sender, q))
        allowed++;
    }
  }
  spin_unlock_irqrestore(&process_lock, fl);
  if (!members)
    return -ESRCH;
  if (!allowed)
    return -EPERM;
  return process_signal_pgrp_as(pgid_arg, signal_mask, sender);
}

int process_signal_pgrp(uint32_t pgid_arg, uint64_t signal_mask) {
  return process_signal_pgrp_as(pgid_arg, signal_mask, NULL);
}

// Marca la senal en `p` (con process_lock tomado): quita lo que el init de su
// espacio descarta, reanuda si hace falta y filtra lo ignorado. Devuelve la
// mascara que queda por entregar; el aviso al hilo va despues, sin cerrojo.
static uint64_t signal_prep_locked(process_t *p, uint64_t signal_mask,
                                   const process_t *sender, int *resume_out) {
  int resume = 0;
  uint64_t mask = signal_mask;
  for (int sg = 1; sender && sg < SIG_MAX; sg++)
    if ((mask & (1ULL << sg)) && pidns_init_drops(sender, p, sg))
      mask &= ~(1ULL << sg);
  if ((mask & (1ULL << SIGCONT)) && p->stopped) {
    p->stopped = 0;
    p->stop_event_pending = 0;
    p->cont_event_pending = 1;
    resume = 1;
    mask &= ~(1ULL << SIGCONT);
  } else if ((mask & (1ULL << SIGKILL)) && p->stopped) {
    p->stopped = 0;
    p->stop_event_pending = 0;
    resume = 1;
  }
  // [FIX] Descartar señales ignoradas: no se encolan ni interrumpen.
  mask = signal_filter_ignored(p, mask);
  if (mask) {
    __atomic_fetch_or(&p->pending_signals, mask, __ATOMIC_RELEASE);
    signalfd_notify(p, mask);
  }
  *resume_out = resume;
  return mask;
}

// Reparte una senal a todos los procesos que cumplan `match` (bajo process_lock):
// una pasada con el arreglo dimensionado por el recuento, sin topes. Los que
// nazcan durante la pasada se recogen en otra (la senal es idempotente).
typedef int (*sig_match_fn)(process_t *p, void *ctx);
static int signal_matching(const process_t *sender, uint64_t mask, sig_match_fn match,
                           void *mctx) {
  int total = 0;
  for (int attempt = 0; attempt < 8; attempt++) {
    unsigned long fl = spin_lock_irqsave(&process_lock);
    int cnt = 0;
    for (process_t *q = process_list; q; q = q->next)
      cnt++;
    spin_unlock_irqrestore(&process_lock, fl);
    int cap = cnt + 16;
    task_t **tasks = (task_t **)kmalloc(sizeof(task_t *) * cap);
    uint32_t *ppids = (uint32_t *)kmalloc(sizeof(uint32_t) * cap);
    uint64_t *masks = (uint64_t *)kmalloc(sizeof(uint64_t) * cap);
    uint8_t *resumes = (uint8_t *)kmalloc(cap);
    if (!tasks || !ppids || !masks || !resumes) {
      kfree(tasks); kfree(ppids); kfree(masks); kfree(resumes);
      return total ? total : -ENOMEM;
    }
    int n = 0, overflow = 0;
    fl = spin_lock_irqsave(&process_lock);
    for (process_t *q = process_list; q; q = q->next) {
      if (!q->task || !match(q, mctx))
        continue;
      if (n >= cap) {
        overflow = 1;
        break;
      }
      int resume = 0;
      uint64_t m = signal_prep_locked(q, mask, sender, &resume);
      task_get(q->task);
      tasks[n] = q->task;
      ppids[n] = q->ppid;
      masks[n] = m;
      resumes[n] = (uint8_t)resume;
      n++;
    }
    spin_unlock_irqrestore(&process_lock, fl);
    for (int i = 0; i < n; i++) {
      if (resumes[i]) {
        sched_cont_task(tasks[i]);
        process_wake_parent(ppids[i]);
      }
      if (masks[i])
        signal_wake_process(tasks[i], masks[i]);
      task_put(tasks[i]);
    }
    kfree(tasks); kfree(ppids); kfree(masks); kfree(resumes);
    total += n;
    if (!overflow)
      break;
  }
  return total > 0 ? total : -ESRCH;
}

struct all_vis_ctx {
  process_t *sender;
  pidns_t *vns;
};
static int all_visible_match(process_t *q, void *c) {
  struct all_vis_ctx *x = (struct all_vis_ctx *)c;
  if (q == x->sender || q->is_zombie || q->pid <= 1)
    return 0;
  if (!pidns_within(pidns_of(q), x->vns))
    return 0; // fuera de su espacio de PID
  if (x->vns->level > 0 && x->vns->init_gpid == q->pid)
    return 0; // el init del espacio no entra en kill(-1)
  return process_may_signal(x->sender, q);
}

// kill(-1): todos los procesos visibles para `sender`.
int process_signal_all_visible(process_t *sender, int sig) {
  struct all_vis_ctx c = {sender, pidns_of(sender)};
  int r = signal_matching(sender, 1ULL << sig, all_visible_match, &c);
  return r > 0 ? 0 : r;
}

struct pgrp_ctx {
  uint32_t pgid;
  const process_t *sender;
};
static int pgrp_match(process_t *p, void *c) {
  struct pgrp_ctx *x = (struct pgrp_ctx *)c;
  return p->pgid == x->pgid && !p->is_zombie &&
         (!x->sender || process_may_signal(x->sender, p));
}

static int process_signal_pgrp_as(uint32_t pgid_arg, uint64_t signal_mask,
                                  const process_t *sender) {
  if (pgid_arg == 0)
    return -ESRCH;
  struct pgrp_ctx c = {pgid_arg, sender};
  return signal_matching(sender, signal_mask, pgrp_match, &c);
}

int process_pgrp_exists(uint32_t pgid) {
  if (pgid == 0)
    return 0;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t *p = process_list;
  int found = 0;
  while (p) {
    // [3.3] Un pgrp existe mientras haya CUALQUIER proceso (vivo o
    // zombie) con ese pgid. Linux usa find_vpid(), que respeta zombies.
    // Filtrar zombies aquí hacía fallar tcsetpgrp() en fg sobre jobs
    // recién muertos.
    if (p->pgid == pgid) {
      found = 1;
      break;
    }
    p = p->next;
  }
  spin_unlock_irqrestore(&process_lock, flags);
  return found;
}

void process_clear_ctty_for(struct tty *t) {
  if (!t)
    return;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t *p = process_list;
  while (p) {
    if (p->ctty == t)
      p->ctty = NULL;
    p = p->next;
  }
  spin_unlock_irqrestore(&process_lock, flags);
}

// ---------------------------------------------------------------------------
// [JOB CONTROL] Parar el proceso actual hasta que llegue SIGCONT.
//
// El proceso queda en TASK_STOPPED en la runqueue. El selector del
// scheduler lo ignora. Solo sched_cont_task lo devuelve a READY.
//
// El bucle `while (proc->stopped)` es la clave: cuando SIGCONT llega
// desde otro proceso (process_signal_pid/pgrp), se pone stopped=0 y se
// llama a sched_cont_task. Al despertar, salimos del bucle.
// ---------------------------------------------------------------------------
void process_stop_current(int sig) {
  process_t *proc = process_current();
  task_t *cur = sched_current();
  if (!proc || !cur)
    return;

  proc->stopped = 1;
  proc->stop_signal = sig;
  proc->stop_event_pending = 1;

  // Avisar al padre para que su waitpid(WUNTRACED) vea el evento.
  process_wake_parent(proc->ppid);

  while (proc->stopped) {
    // STOPPED y luego volver a mirar: un SIGCONT entre la comprobacion y el
    // cambio de estado no encontraba a quien despertar, y se quedaba parado.
    preempt_disable();
    __atomic_store_n((int *)&cur->state, TASK_STOPPED, __ATOMIC_SEQ_CST);
    int go = !__atomic_load_n(&proc->stopped, __ATOMIC_SEQ_CST);
    if (go) // antes de permitir la expulsion: ver wait_common
      sched_cancel_block();
    preempt_enable();
    if (!go)
      sched_block();
    sched_cancel_block();
  }
}

// ---------------------------------------------------------------------------
// [JOB CONTROL] Despertar al padre (por PID) para que su child_wq
// re-evalúe la condición. Si el padre no está en waitpid, la llamada a
// wait_queue_wake_task es no-op.
// ---------------------------------------------------------------------------
void process_wake_parent(uint32_t parent_pid) {
  if (parent_pid == 0)
    return;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t *p = process_list;
  process_t *parent = NULL;
  task_t *parent_task = NULL;
  while (p) {
    if (p->pid == parent_pid && !p->is_zombie) {
      parent = p;
      __atomic_fetch_add(&p->pin_count, 1, __ATOMIC_ACQ_REL);
      if (p->task) {
        parent_task = p->task;
        task_get(parent_task);
      }
      break;
    }
    p = p->next;
  }
  spin_unlock_irqrestore(&process_lock, flags);

  if (parent) {
    wake_up_all(&parent->child_wq); // waitpid en cualquier hilo
    __atomic_fetch_sub(&parent->pin_count, 1, __ATOMIC_ACQ_REL);
  }
  if (parent_task) {
    wait_queue_wake_task(parent_task);
    task_put(parent_task);
  }
}

// Añadir al final de process.c:
process_t *process_find_by_pml4(uint64_t pml4_phys) {
  if (!pml4_phys)
    return NULL;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t *p = process_list;
  process_t *found = NULL;
  while (p) {
    if (p->pml4_phys == pml4_phys && !p->is_zombie) {
      found = p;
      break;
    }
    p = p->next;
  }
  spin_unlock_irqrestore(&process_lock, flags);
  return found;
}

// Como el anterior, pero sin que su process_t se libere hasta process_unpin().
process_t *process_pin_by_pml4(uint64_t pml4_phys) {
  if (!pml4_phys)
    return NULL;
  unsigned long flags = spin_lock_irqsave(&process_lock);
  process_t *p = process_list;
  while (p && (p->pml4_phys != pml4_phys || p->is_zombie))
    p = p->next;
  if (p)
    __atomic_fetch_add(&p->pin_count, 1, __ATOMIC_ACQ_REL);
  spin_unlock_irqrestore(&process_lock, flags);
  return p;
}
void process_unpin(process_t *p) {
  __atomic_fetch_sub(&p->pin_count, 1, __ATOMIC_ACQ_REL);
}

// [FASE 4.7] Lanza un proceso huérfano (ppid 0) con argv; lo usa aur_bus para
// pasar el BDF al .aur.
process_t *process_load_args(const char *path, int argc,
                             const char *const *argv) {
  return process_load_with_ppid_args(path, argc, argv, 0, NULL, 0);
}

// El primer proceso de usuario "de verdad": lleva el pid 1 y adopta huerfanos.
process_t *process_load_init(const char *path) {
  __atomic_store_n(&pid1_loader, sched_current(), __ATOMIC_RELEASE);
  process_t *p = process_load(path);
  __atomic_store_n(&pid1_loader, NULL, __ATOMIC_RELEASE);
  return p;
}

process_t *process_launch(const char *path, int argc, const char *const *argv) {
  process_t *p = process_load_args(path, argc, argv);
  if (p) // sin la marca nadie lo recoge: el puntero sigue siendo valido
    __atomic_store_n(&p->autoreap, 1, __ATOMIC_RELEASE);
  return p;
}

// [LinuxKPI L4] Identidad de una tarea para el task_struct de la capa.
int task_info_get(task_t *t, task_info_t *out) {
  if (!t || !out)
    return -EINVAL;
  memset(out, 0, sizeof(*out));
  out->tid = task_tid(t);
  process_t *p = t->proc;
  out->proc = p;
  if (p) {
    out->tgid = p->pid;
    out->uid = p->uid;
    out->euid = p->euid;
    const char *n = p->name, *s = p->name;
    for (; *s; s++)
      if (*s == '/' && s[1])
        n = s + 1;
    strncpy(out->comm, n, sizeof(out->comm) - 1);
  } else {
    out->tgid = out->tid;
    out->is_kernel = 1;
    const char *n = t->kthread ? kthread_name(t->kthread) : NULL;
    strncpy(out->comm, n && n[0] ? n : "kworker", sizeof(out->comm) - 1);
  }
  return 0;
}
