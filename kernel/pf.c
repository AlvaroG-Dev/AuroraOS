// kernel/pf.c
#include "random.h"
#include "flight.h"
#include "pf.h"
#include "cpu.h"
#include "ext2.h"
#include "gdt.h"
#include "heap.h"
#include "ipi.h"
#include "klog.h"
#include "blkcow.h"
#include "mutex.h"
#include "paging.h"
#include "pmm.h"
#include "process.h"
#include "sysctl.h"
#include "sched.h"
#include "serial.h"
#include "signal.h"
#include "memfd.h"
#include "string.h"
#include "swap.h"
#include "tmpfs.h"
#include "uaccess.h"
#include "vfs.h"
#include <stddef.h>
void sysring_dump_current(void);

// ---------------------------------------------------------------------------
// Estadísticas
// ---------------------------------------------------------------------------
static volatile uint64_t pf_killed = 0;

uint64_t pf_stats_killed(void) { return pf_killed; }

void pf_dump_stats(void) {
  LOG_INFO("[PF] Página faults: %lu resueltos, %lu fatales",
           (unsigned long)pf_stats_resolved(), (unsigned long)pf_killed);
}

// ---------------------------------------------------------------------------
// [2.4] Copia el backing (file_fd + file_node) de src a dst, con los
// refs correctos, ajustando el file_offset por off_delta. Se usa en
// los splits de VMA (unmap, mprotect) y en clone_vmas.
// ---------------------------------------------------------------------------
void vma_inherit_backing(vma_t *dst, const vma_t *src, uint64_t off_delta) {
  if (!dst || !src)
    return;
  if (src->file_fd) {
    dst->file_fd = src->file_fd;
    __atomic_fetch_add(&src->file_fd->ref_count, 1, __ATOMIC_ACQ_REL);
    dst->file_offset = src->file_offset + off_delta;
  }
  if (src->file_node) {
    dst->file_node = src->file_node;
    vfs_node_ref(src->file_node);
  }
}

// [LinuxKPI L4] Un VMA_DEV nuevo (`dst`, ya con su rango y backing) que
// nace de `src`: copia el estado del driver y llama a dev_ops->open.
int vma_dev_inherit(vma_t *dst, const vma_t *src, struct process *owner) {
  if (src->type != VMA_DEV)
    return 0;
  dst->dev_ops = src->dev_ops;
  dst->dev_priv = src->dev_priv;
  dst->dev_flags = src->dev_flags;
  dst->dev_cache = src->dev_cache;
  dst->dev_proc = owner;
  if (dst->dev_ops && dst->dev_ops->open) {
    int rc = dst->dev_ops->open(dst, (vma_t *)src);
    if (rc) {
      dst->dev_ops = NULL; // sin close
      return rc;
    }
  }
  return 0;
}

static void vma_release_backing(vma_t *v) {
  if (!v)
    return;
  if (v->type == VMA_DEV && v->dev_ops && v->dev_ops->close) {
    const vma_dev_ops_t *ops = v->dev_ops;
    v->dev_ops = NULL;
    ops->close(v);
  }
  if (v->file_fd) {
    file_descriptor_t *f = v->file_fd;
    v->file_fd = NULL;
    vfs_fd_put_ref(f);
  }
  if (v->file_node) {
    vfs_node_free(v->file_node);
    v->file_node = NULL;
  }
}

// ---------------------------------------------------------------------------
// VMA: crear, partir, juntar. El indice (arbol + lista) esta en vma.c.
// ---------------------------------------------------------------------------
// Unos pocos VMA libres por proceso (con mm_lock): cada mmap+munmap o mprotect de
// un trozo crea y suelta alguno.
#define VMA_SPARES 8
static vma_t *vma_new(struct process *proc, uint64_t start, uint64_t end,
                      uint64_t flags, uint32_t type) {
  vma_t *v = proc->vma_spare;
  if (v) {
    proc->vma_spare = v->next;
    proc->vma_spares--;
    *v = (vma_t){0};
  } else {
    v = (vma_t *)kzalloc(sizeof(vma_t));
    if (!v)
      return NULL;
  }
  v->start = start;
  v->end = end;
  v->flags = flags;
  v->type = type;
  return v;
}

static void vma_release_backing(vma_t *v);
static void vma_drop(struct process *proc, vma_t *v) {
  vma_release_backing(v);
  if (proc->vma_spares >= VMA_SPARES) {
    kfree(v);
    return;
  }
  v->next = proc->vma_spare;
  proc->vma_spare = v;
  proc->vma_spares++;
}

vma_t *vma_create(struct process *proc, uint64_t start, uint64_t end,
                  uint64_t flags, uint32_t type) {
  // VMAs are user-space objects.  Never allow an end address above
  // USER_LIMIT: the upper half of the address space is shared by the kernel.
  if (!proc || start >= end || start >= USER_LIMIT || end > USER_LIMIT)
    return NULL;

  uint64_t vma_start = start & ~0xFFFULL;
  uint64_t vma_end = (end + 0xFFFULL) & ~0xFFFULL;
  if (vma_end <= vma_start)
    return NULL;

  // Nunca se solapan: vma_find() devuelve uno solo, y otro debajo quedaria
  // oculto y sus fallos usarian los permisos del primero.
  vma_t *n = vma_first(proc, vma_start);
  if (n && n->start < vma_end)
    return NULL;

  vma_t *v = vma_new(proc, vma_start, vma_end, flags, type);
  if (v)
    vma_link(proc, v);
  return v;
}

// Parte `v` en `at`: v se queda [start, at) y `right` (reservado por quien llama)
// pasa a ser [at, end), con el mismo respaldo.
static vma_t *vma_split(struct process *proc, vma_t *v, uint64_t at,
                        vma_t *right) {
  right->flags = v->flags;
  right->type = v->type;
  right->pad = v->pad;
  vma_inherit_backing(right, v, at - v->start);
  vma_link_split(proc, v, right, at);
  if (vma_dev_inherit(right, v, proc) != 0)
    LOG_WARN("[PF] vm_ops->open fallo al dividir un VMA_DEV");
  return right;
}

static int vma_can_merge(const vma_t *a, const vma_t *b) {
  if (!a || !b || a->end != b->start || a->type != b->type ||
      a->flags != b->flags || a->pad != b->pad || a->file_fd != b->file_fd ||
      a->file_node != b->file_node)
    return 0;
  if (a->type == VMA_ANON)
    return !a->file_fd;
  return (a->type == VMA_FILE || a->type == VMA_SHARED) && a->file_fd &&
         a->file_offset + (a->end - a->start) == b->file_offset;
}

// Junta los VMA contiguos iguales que toquen [start, end]. Un programa que pide o
// protege memoria a trozos (malloc, V8, Wine, ld.so) deja si no miles de VMA.
static void vma_merge_range(struct process *proc, vma_t *v, uint64_t end) {
  while (v && v->next && v->start <= end) {
    vma_t *n = v->next;
    if (!vma_can_merge(v, n)) {
      v = n;
      continue;
    }
    vma_absorb_next(proc, v);
    vma_drop(proc, n);
  }
}

// ---------------------------------------------------------------------------
// [3.5] vma_create_file: como vma_create pero para VMA_FILE. Toma una
// referencia al file_descriptor_t (que sobrevive al close del usuario).
// ---------------------------------------------------------------------------
vma_t *vma_create_file(struct process *proc, uint64_t start, uint64_t end,
                       uint64_t flags, struct file_descriptor *fd,
                       uint64_t file_offset) {
  vma_t *v = vma_create(proc, start, end, flags, VMA_FILE);
  if (!v)
    return NULL;
  v->file_fd = fd;
  v->file_offset = file_offset;
  if (fd) {
    __atomic_fetch_add(&fd->ref_count, 1, __ATOMIC_ACQ_REL);
    // [2.4] Guardar también el nodo, con ref propia. Es redundante con
    // file_fd->node pero unifica el camino de maps/smaps y sobrevive
    // a un eventual cierre del file_descriptor_t.
    v->file_node = fd->node;
    if (fd->node)
      vfs_node_ref(fd->node);
  }
  return v;
}

vma_t *vma_create_elf(struct process *proc, uint64_t start, uint64_t end,
                      uint64_t flags, struct vfs_node *exe_node) {
  vma_t *v = vma_create(proc, start, end, flags, VMA_ELF);
  if (!v)
    return NULL;
  if (exe_node) {
    v->file_node = exe_node;
    vfs_node_ref(exe_node);
  }
  return v;
}

void vma_free_one(vma_t *v) {
  if (!v)
    return;
  vma_release_backing(v);
  kfree(v);
}

void vma_destroy_all(struct process *proc) {
  if (!proc)
    return;
  // Primero se descuelga: /proc puede estar recorriendo la lista (vma_lock).
  unsigned long f = vma_readers_lock(proc);
  vma_t *v = proc->vma_list;
  proc->vma_list = NULL;
  proc->vma_cache = NULL;
  proc->vma_root = NULL;
  vma_readers_unlock(proc, f);
  while (v) {
    vma_t *next = v->next;
    vma_release_backing(v);
    kfree(v);
    v = next;
  }
  while ((v = proc->vma_spare) != NULL) {
    proc->vma_spare = v->next;
    kfree(v);
  }
  proc->vma_spares = 0;
}

// ---------------------------------------------------------------------------
// [Fase C.2] Helper para asignar una página de usuario y ponerla a cero.
// Se usa en try_stack_growth, try_vma_demand, process_sbrk, process_spawn.
// ---------------------------------------------------------------------------
// [FIX] Sin reclaim inline. Antes, si el PMM estaba lleno, hacíamos
// swap_reclaim_one() para liberar 1 página. Bajo presión sostenida
// (memhog pidiendo más que RAM+swap), esto livelockeaba: cada PF
// liberaba 1 página haciendo ~50 ms de I/O, la mapeaba, el proceso
// tocaba la siguiente y volvía a empezar. Efectivo a 80 KB/s.
//
// Ahora el PF falla rápido. kswapd (que corre en su propio contexto
// y puede dormir) hace todo el reclaim en background. Si aún así no
// hay páginas, el proceso muere por OOM — es lo correcto cuando la
// demanda excede la memoria disponible.
// Pagina para un proceso. Si no hay libres, reclamo DIRECTO antes de rendirse
// (matar al proceso): se devuelve cache de bloques (la mas barata de reponer) y,
// si hay swap, se expulsan paginas anonimas. Antes solo kswapd actuaba, cada
// 500 ms, y una rafaga de fallos (arranque de VS Code: ~1 GB) agotaba la RAM
// antes de que despertase. Solo se usa en el camino de fallo de pagina de
// usuario: ahi no se tiene ningun cerrojo de bloques.
extern size_t bc_reclaim(size_t bytes);
static uint64_t user_alloc_page(void) {
  uint64_t p = pmm_alloc_page();
  if (p)
    return p;
  bc_reclaim(16u << 20);
  p = pmm_alloc_page();
  if (p)
    return p;
  if (swap_device_count() > 0)
    for (int i = 0; i < 256; i++)
      if (!swap_reclaim_one())
        break;
  return pmm_alloc_page();
}

// ---------------------------------------------------------------------------
// Recoger lo que se quita de un espacio de direcciones.
//
// Los marcos se liberan DESPUES de invalidar el TLB de las demas CPUs: otro hilo
// del proceso puede conservar la traduccion y escribir en un marco ya reasignado
// (V8/Electron descartan y desmapean memoria con otros hilos vivos). Se apuntan
// todos y se avisa UNA vez, y solo a las CPUs que tienen cargado el espacio;
// antes habia un aviso a todas cada 64 paginas.
// ---------------------------------------------------------------------------
#define GATHER_LOCAL 64
#define GATHER_CHUNK 510
#define GATHER_MAX_CHUNKS 64 // 128 MiB por ronda

typedef struct {
  struct process *proc;
  uint64_t *pml4;
  uint64_t lo, hi; // direcciones tocadas (hi = 0: nada)
  int tables;
  uint64_t *cur, *cnt; // lote en curso: marcos o entradas de swap a soltar
  uint64_t cap;
  uint64_t chunks; // paginas de lote encadenadas (fisica; [0] = anterior)
  int nchunks;
  uint64_t nlocal;
  uint64_t local[GATHER_LOCAL];
} gather_t;

static void gather_reset(gather_t *g) {
  g->lo = ~0ULL;
  g->hi = 0;
  g->tables = 0;
  g->cur = g->local;
  g->cnt = &g->nlocal;
  g->nlocal = 0;
  g->cap = GATHER_LOCAL;
  g->chunks = 0;
  g->nchunks = 0;
}

static void gather_init(gather_t *g, struct process *proc) {
  g->proc = proc;
  g->pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  gather_reset(g);
}

static void gather_put(const uint64_t *e, uint64_t n) {
  for (uint64_t i = 0; i < n; i++) {
    if (pte_is_swap(e[i]))
      swap_free_slot(pte_swap_type(e[i]), pte_swap_offset(e[i]));
    else
      pmm_free_page(e[i]);
  }
}

static void gather_flush(gather_t *g) {
  if (g->hi)
    tlb_flush_mm(g->proc->pml4_phys, g->lo, g->hi, g->tables);
  gather_put(g->local, g->nlocal);
  for (uint64_t c = g->chunks; c;) {
    uint64_t *p = (uint64_t *)phys_to_virt(c);
    uint64_t prev = p[0];
    gather_put(p + 2, p[1]);
    pmm_free_page(c);
    c = prev;
  }
  gather_reset(g);
}

// Sitio para `want` entradas (o las que se pueda, >= 1). Fuera de spinlocks.
static uint64_t gather_room(gather_t *g, uint64_t want) {
  uint64_t left = g->cap - *g->cnt;
  if (left < want) {
    uint64_t c = g->nchunks < GATHER_MAX_CHUNKS ? pmm_alloc_page() : 0;
    if (c) {
      uint64_t *p = (uint64_t *)phys_to_virt(c);
      p[0] = g->chunks;
      p[1] = 0;
      g->chunks = c;
      g->nchunks++;
      g->cur = p + 2;
      g->cnt = p + 1;
      g->cap = GATHER_CHUNK;
    } else if (!left || g->nchunks >= GATHER_MAX_CHUNKS) {
      gather_flush(g);
    }
    left = g->cap - *g->cnt;
  }
  return left < want ? left : want;
}

static inline void gather_add(gather_t *g, uint64_t e) {
  g->cur[(*g->cnt)++] = e;
}

static inline void gather_touch(gather_t *g, uint64_t va, uint64_t end) {
  if (va < g->lo)
    g->lo = va;
  if (end > g->hi)
    g->hi = end;
}

static inline uint64_t pt_end(uint64_t va, uint64_t end) {
  uint64_t e = (va | 0x1FFFFFULL) + 1;
  return e < end ? e : end;
}

// Vacia los PTE de [start, end). `owned`: las paginas sin marca de ajenas son del
// proceso y se liberan.
static void zap_ptes(gather_t *g, uint64_t start, uint64_t end, int owned) {
  uint64_t va = start;
  uint64_t *pte;
  while ((pte = paging_pt_next(g->pml4, &va, end)) != NULL) {
    uint64_t n = gather_room(g, (pt_end(va, end) - va) / PAGE_SIZE);
    uint64_t first = 0, last = 0;
    unsigned long f = paging_pt_lock(g->pml4);
    for (uint64_t i = 0; i < n; i++) {
      uint64_t raw = pte[i];
      if (!raw)
        continue;
      pte[i] = 0;
      if (raw & PTE_PRESENT) {
        if (!last)
          first = va + i * PAGE_SIZE;
        last = va + (i + 1) * PAGE_SIZE;
        if (owned && !(raw & (PTE_SPECIAL | PTE_SHARED_OBJ)))
          gather_add(g, raw & PTE_FRAME);
      } else if (pte_is_swap(raw)) {
        gather_add(g, raw);
      }
    }
    paging_pt_unlock(g->pml4, f);
    if (last)
      gather_touch(g, first, last);
    va += n * PAGE_SIZE;
  }
}

// Suelta las tablas de paginas vacias que caen enteras en [start, end).
static void zap_tables(gather_t *g, uint64_t start, uint64_t end) {
  uint64_t va = (start + 0x1FFFFFULL) & ~0x1FFFFFULL;
  end &= ~0x1FFFFFULL;
  while (va < end && paging_pt_next(g->pml4, &va, end)) {
    (void)gather_room(g, 1);
    unsigned long f = vma_readers_lock(g->proc); // nadie de fuera la esta leyendo
    uint64_t t = paging_pt_detach(g->pml4, va);
    vma_readers_unlock(g->proc, f);
    if (t) {
      g->tables = 1;
      gather_touch(g, va, va + 0x200000ULL);
      gather_add(g, t);
    }
    va += 0x200000ULL;
  }
}

static int vma_owns_pages(const vma_t *v) {
  return v->type != VMA_MMIO && v->type != VMA_DEV &&
         (v->type != VMA_SHARED || (v->pad & VMA_F_PRIVRO));
}

// ---------------------------------------------------------------------------
// Estadisticas de fallos por tipo de VMA (/proc/aurora-prof), por CPU: con varios
// hilos fallando a la vez, un contador unico era otra linea de cache disputada.
// ---------------------------------------------------------------------------
static struct {
  uint64_t cnt[8], cyc[8], io[8], resolved;
} __attribute__((aligned(64))) g_pf_cpu[MAX_CPUS];

void pf_prof_read(int type, uint64_t *cnt, uint64_t *cyc, uint64_t *io_ns) {
  *cnt = *cyc = *io_ns = 0;
  for (int i = 0; i < MAX_CPUS; i++) {
    *cnt += g_pf_cpu[i].cnt[type & 7];
    *cyc += g_pf_cpu[i].cyc[type & 7];
    *io_ns += g_pf_cpu[i].io[type & 7];
  }
}

uint64_t pf_stats_resolved(void) {
  uint64_t n = 0;
  for (int i = 0; i < MAX_CPUS; i++)
    n += g_pf_cpu[i].resolved;
  return n;
}

static inline uint64_t rdtsc_now(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}

// ---------------------------------------------------------------------------
// Fallos de pagina
// ---------------------------------------------------------------------------
enum {
  MF_NONE = 0,  // la direccion no es de nadie
  MF_OK = 1,    // resuelto: reintentar la instruccion
  MF_MAJOR = 2, // resuelto trayendola de swap
  MF_PERM = 3,  // el mapeo no lo permite
  MF_OOM = -1,
  MF_IO = -2,   // sin contenido (pasado el final del fichero, error de E/S)
};

#define PF_AROUND_PAGES 16
#define PF_AROUND_SHARED 32 // paginas compartidas del fichero (128 KiB)
extern int ext2_get_pages_around(vfs_node_t *node, uint64_t pgoff, uint32_t n,
                                 uint64_t *phys_out, int create);
extern int ext2_peek_page(vfs_node_t *node, uint64_t pgoff, uint64_t *phys_out);
extern int ext2_is_node(vfs_node_t *node);
extern void ext2_page_wnote(vfs_node_t *node, uint64_t pgoff);

static int mem_plenty(void) {
  return pmm_free_pages_count() > pmm_total_usable_pages() / 4;
}

// Escribe los PTE de `n` paginas seguidas desde `va` (misma tabla) donde no haya
// nada. Deja en phys[i] = 0 las que quedaron puestas. -1 sin memoria.
static int pte_fill(uint64_t *pml4, uint64_t va, uint64_t *phys, uint32_t n,
                    uint64_t flags) {
  uint64_t *pte = paging_pte_ensure(pml4, va);
  if (!pte)
    return -1;
  flags = (flags & ~(uint64_t)PTE_FRAME) | PTE_PRESENT;
  unsigned long f = paging_pt_lock(pml4);
  for (uint32_t i = 0; i < n; i++)
    if (phys[i] && pte[i] == 0) {
      __atomic_store_n(&pte[i], phys[i] | flags, __ATOMIC_RELEASE);
      phys[i] = 0;
    }
  paging_pt_unlock(pml4, f);
  return 0;
}

// Memoria que nace a cero en `page`: brk, anonima, pila. 1 si lo es.
static int anon_area(struct process *proc, uint64_t page, uint64_t *hi,
                     uint64_t *flags) {
  if (page >= (proc->heap_start & ~0xFFFULL) && page < proc->heap_end) {
    // Las paginas de brk se dan al primer acceso, no al crecer (process_sbrk).
    *hi = (proc->heap_end + 0xFFFULL) & ~0xFFFULL;
    *flags = PTE_USER | PTE_WRITABLE | PTE_NX;
    return 1;
  }
  vma_t *v = vma_find(proc, page);
  if (v) {
    if (v->type != VMA_ANON && v->type != VMA_STACK && v->type != VMA_ELF &&
        !(v->type == VMA_FILE && !v->file_fd))
      return 0;
    *hi = v->end;
    *flags = v->flags;
    return 1;
  }
  if (proc->stack_low && page >= proc->stack_low && page < proc->stack_base) {
    *hi = page + PAGE_SIZE;
    *flags = PTE_USER | PTE_WRITABLE | PTE_NX;
    return 1;
  }
  return 0;
}

static inline int perm_ok(uint64_t flags, uint64_t err) {
  return (flags & PTE_USER) && (!(err & 0x02) || (flags & PTE_WRITABLE)) &&
         (!(err & 0x10) || !(flags & PTE_NX));
}

// Con mm_lock; puede soltarlo y volver a cogerlo. -100: ha cambiado, repetir.
#define MF_RETRY (-100)
static int fault_anon(struct process *proc, uint64_t *pml4, uint64_t page,
                      uint64_t hi, uint64_t flags) {
  // Un hilo que recorre memoria nueva en orden (memset, memcpy, un montón que
  // crece) recibe cada vez mas paginas por fallo, hasta 16; en accesos sueltos se
  // da una. Asi no se gasta memoria que nadie ha pedido.
  task_t *t = sched_current();
  uint32_t n = 1;
  if (t) {
    if (t->pf_next == page && t->pf_win) {
      n = t->pf_win * 2;
      if (n > PF_AROUND_PAGES)
        n = PF_AROUND_PAGES;
      uint64_t room = (pt_end(page, hi) - page) / PAGE_SIZE;
      if (n > room)
        n = (uint32_t)room;
      if (n > 1 && !mem_plenty())
        n = 1;
    }
    t->pf_win = n;
    t->pf_next = page + (uint64_t)n * PAGE_SIZE;
  }

  // Con varios hilos, pedir y poner a cero va sin mm_lock: es casi todo el coste
  // del fallo, y los demas hilos no tienen por que esperarlo.
  int drop = proc->team_size > 1 && proc->mm_depth == 1;
  if (drop)
    mm_unlock(proc);
  uint64_t phys[PF_AROUND_PAGES];
  uint32_t got = 0;
  for (; got < n; got++) {
    phys[got] = got ? pmm_alloc_page() : user_alloc_page();
    if (!phys[got])
      break;
    clear_page(phys_to_virt(phys[got]));
  }
  int rc = got ? MF_OK : MF_OOM;
  if (drop) {
    mm_lock(proc);
    uint64_t hi2, fl2;
    if (!anon_area(proc, page, &hi2, &fl2) || fl2 != flags ||
        hi2 < page + (uint64_t)got * PAGE_SIZE)
      rc = rc == MF_OK ? MF_RETRY : rc;
  }
  if (rc == MF_OK && pte_fill(pml4, page, phys, got, flags) != 0)
    rc = MF_OOM;
  for (uint32_t i = 0; i < got; i++)
    if (phys[i])
      pmm_free_page(phys[i]);
  return rc;
}

static int map_private_copy(uint64_t *pml4, uint64_t page, uint64_t from,
                            uint64_t flags) {
  uint64_t np = user_alloc_page();
  if (!np)
    return MF_OOM;
  copy_page(phys_to_virt(np), phys_to_virt(from));
  int rc = pte_fill(pml4, page, &np, 1, flags);
  if (np)
    pmm_free_page(np);
  return rc ? MF_OOM : MF_OK;
}

// Paginas de un objeto compartido (memfd, tmpfs, cache del fichero en ext2).
static int fault_shared(struct process *proc, uint64_t *pml4, vma_t *vma,
                        uint64_t page, int write) {
  file_descriptor_t *sf = vma->file_fd;
  if (!sf || !sf->node || !sf->node->ops || !sf->node->ops->get_page)
    return MF_IO;
  vfs_node_t *node = sf->node;
  int priv = (vma->pad & VMA_F_PRIVRO) != 0;
  uint64_t pgoff = (vma->file_offset + (page - vma->start)) / PAGE_SIZE;

  uint64_t phys = 0;
  if (node->ops->get_page(node, pgoff, &phys) != 0 || !phys) {
    // MAP_PRIVATE: sin pagina compartible (tras el final del fichero, o la
    // cache de tarfs sin memoria) se hace una copia propia.
    if (!priv || !node->ops->read)
      return MF_IO;
    return MF_NONE; // sigue por fault_file
  }
  // MAP_PRIVATE de fichero: leer comparte la pagina del fichero (sin escritura);
  // escribir la copia (COW, como la page cache de Linux).
  if (priv && write)
    return map_private_copy(pml4, page, phys, vma->flags);

  uint64_t flags = vma->flags | PTE_SPECIAL | PTE_SHARED_OBJ;
  if (priv)
    flags &= ~(uint64_t)PTE_WRITABLE;

  // Fault-around (como Linux): ventana de 128 KiB alineada, siempre dentro de una
  // tabla. Con memoria de sobra se crean las vecinas que falten; con poca, solo
  // las que el fichero ya tiene.
  uint64_t ph[PF_AROUND_SHARED];
  uint64_t ws = page & ~(uint64_t)(PF_AROUND_SHARED * PAGE_SIZE - 1);
  uint64_t we = ws + PF_AROUND_SHARED * PAGE_SIZE;
  if (ws < vma->start)
    ws = vma->start;
  if (we > vma->end)
    we = vma->end;
  uint32_t cnt = (uint32_t)((we - ws) / PAGE_SIZE);
  uint32_t me = (uint32_t)((page - ws) / PAGE_SIZE);
  uint64_t po0 = pgoff - me;
  // MAP_SHARED de ext2: con escritura solo la pagina que se escribe, para que el
  // volcado sepa cuales mirar. Las demas, de lectura, y fault_wp las cambia.
  int e2 = !priv && ext2_is_node(node);
  if (e2 && write)
    ext2_page_wnote(node, pgoff);
  else if (e2)
    flags &= ~(uint64_t)PTE_WRITABLE;
  if (e2 && write) {
    memset(ph, 0, sizeof(ph));
  } else if ((priv || e2) && ext2_get_pages_around(node, po0, cnt, ph, mem_plenty()) == 0) {
    ;
  } else if (priv || e2) {
    for (uint32_t k = 0; k < cnt; k++)
      if (k == me || ext2_peek_page(node, po0 + k, &ph[k]) != 0)
        ph[k] = 0;
  } else {
    // Quien lo recorre en orden recibe ademas paginas nuevas por delante.
    task_t *t = sched_current();
    uint32_t ahead = 0;
    if (t) {
      if (t->pf_next == page && t->pf_win && mem_plenty())
        ahead = t->pf_win * 2 < cnt - me ? t->pf_win * 2 : cnt - me;
      t->pf_win = ahead ? ahead : 1;
      t->pf_next = page + (uint64_t)t->pf_win * PAGE_SIZE;
    }
    if (memfd_get_pages(node, po0, cnt, ph, me, me + ahead) != 0 &&
        tmpfs_get_pages(node, po0, cnt, ph) != 0)
      memset(ph, 0, sizeof(ph));
  }
  ph[me] = phys;
  return pte_fill(pml4, ws, ph, cnt, flags) ? MF_OOM : MF_OK;
}

// Copia propia leida del fichero (sistemas sin get_page).
static int fault_file(uint64_t *pml4, vma_t *vma, uint64_t page, int write) {
  file_descriptor_t *f = vma->file_fd;
  if (!f || !f->node || !f->node->ops || !f->node->ops->read)
    return MF_IO;
  uint64_t off = vma->file_offset + (page - vma->start);
  // Fault-around: en mapeos de solo lectura (codigo, bibliotecas) se lee un
  // bloque de hasta 64 KiB con UNA lectura. Cada proceso tiene copias PROPIAS de
  // estas paginas: con poca memoria libre no se especula, o los hijos de Chromium
  // agotaban la RAM antes de lanzar el proceso de GPU.
  uint32_t n = 1;
  uint8_t *buf = NULL;
  if (vma->type == VMA_FILE && !(vma->flags & PTE_WRITABLE) && !write &&
      mem_plenty()) {
    uint64_t room = (pt_end(page, vma->end) - page) / PAGE_SIZE;
    n = room < PF_AROUND_PAGES ? (uint32_t)room : PF_AROUND_PAGES;
    if (n > 1)
      buf = kmalloc((size_t)n * PAGE_SIZE);
  }
  int64_t len = -1;
  if (buf) {
    len = f->node->ops->read(f->node, off, (size_t)n * PAGE_SIZE, buf);
    if (len < 0) {
      kfree(buf);
      buf = NULL;
    }
  }
  if (!buf)
    n = 1;
  uint64_t phys[PF_AROUND_PAGES];
  uint32_t got = 0;
  int rc = MF_OK;
  for (; got < n; got++) {
    uint64_t done = (uint64_t)got * PAGE_SIZE;
    if (got && (uint64_t)len <= done)
      break; // pasado el final del fichero: fallo normal
    phys[got] = got ? pmm_alloc_page() : user_alloc_page();
    if (!phys[got])
      break;
    uint8_t *dst = (uint8_t *)phys_to_virt(phys[got]);
    clear_page(dst);
    if (buf) {
      uint64_t left = (uint64_t)len > done ? (uint64_t)len - done : 0;
      memcpy(dst, buf + done, left < PAGE_SIZE ? left : PAGE_SIZE);
    } else {
      len = f->node->ops->read(f->node, off, PAGE_SIZE, dst);
      if (len < 0)
        rc = MF_IO;
    }
    if (!got && len == 0 && (f->node->flags & VFS_FILE))
      rc = MF_IO; // pasado el final del fichero: SIGBUS, como Linux
  }
  kfree(buf);
  if (!got)
    rc = MF_OOM;
  if (rc == MF_OK && pte_fill(pml4, page, phys, got, vma->flags) != 0)
    rc = MF_OOM;
  for (uint32_t i = 0; i < got; i++)
    if (phys[i])
      pmm_free_page(phys[i]);
  return rc;
}

// Con varios hilos, la lectura del disco no se hace con mm_lock: el que falla en
// una biblioteca aun sin leer paraba el mmap, el malloc y los fallos de todos los
// demas. Se trae a la cache del fichero sin el y se repite el fallo.
static int preload_unlocked(struct process *proc, vma_t *vma, uint64_t page) {
  if (vma->type != VMA_SHARED || !vma->file_fd || !vma->file_fd->node ||
      proc->team_size <= 1 || proc->mm_depth != 1)
    return 0;
  vfs_node_t *node = vma->file_fd->node;
  uint64_t pgoff = (vma->file_offset + (page - vma->start)) / PAGE_SIZE, ph;
  if (!ext2_is_node(node) || ext2_peek_page(node, pgoff, &ph) == 0)
    return 0;
  vfs_node_ref(node);
  mm_unlock(proc);
  (void)node->ops->get_page(node, pgoff, &ph);
  vfs_node_free(node);
  mm_lock(proc);
  return 1;
}

static int fault_swapin(struct process *proc, uint64_t *pml4, uint64_t page,
                        uint64_t raw) {
  uint32_t type = pte_swap_type(raw), slot = pte_swap_offset(raw);
  uint64_t flags, hi;
  vma_t *vma = vma_find(proc, page);
  if (vma)
    flags = vma->flags;
  else if (!anon_area(proc, page, &hi, &flags))
    return MF_NONE;
  uint64_t np = user_alloc_page();
  if (!np)
    return MF_OOM;
  if (swap_read_page(type, slot, np) != 0) {
    pmm_free_page(np);
    return MF_IO;
  }
  if (paging_map_page_in(pml4, page, np, flags | PTE_PRESENT) != 0) {
    pmm_free_page(np);
    return MF_OOM;
  }
  swap_free_slot(type, slot);
  return MF_MAJOR;
}

// La tabla ya permite el acceso y era el TLB de esta CPU el que tenia lo viejo. Con
// tope, por si la negativa fuera de otra cosa.
static int fault_spurious(uint64_t page) {
  task_t *t = sched_current();
  paging_invalidate_tlb(page);
  if (!t)
    return MF_OK;
  if (t->pf_spur_addr != page) {
    t->pf_spur_addr = page;
    t->pf_spur_n = 0;
  }
  if (++t->pf_spur_n < 64)
    return MF_OK;
  t->pf_spur_n = 0;
  return MF_PERM;
}

// Escritura sobre una pagina presente sin permiso de escritura: COW de fork, copia
// de una pagina de fichero en MAP_PRIVATE, o pagina que kswapd esta expulsando.
static int fault_wp(struct process *proc, uint64_t *pml4, uint64_t page,
                    uint64_t *pte, uint64_t raw) {
  if (raw & PTE_WRITABLE) // otra CPU (u otro hilo) ya lo resolvio
    return fault_spurious(page);
  if (!(raw & PTE_USER))
    return MF_PERM;
  vma_t *vma = vma_find(proc, page);
  // Sin VMA (brk) las paginas siempre fueron de lectura y escritura.
  if (vma && !(vma->flags & PTE_WRITABLE))
    return MF_PERM;

  int privfile = (raw & PTE_SHARED_OBJ) && vma && vma->type == VMA_SHARED &&
                 (vma->pad & VMA_F_PRIVRO);
  if (!privfile && !(raw & PTE_COW)) {
    if (!vma)
      return MF_PERM;
    if (vma->type == VMA_SHARED && (raw & PTE_SHARED_OBJ) && vma->file_fd &&
        vma->file_fd->node)
      ext2_page_wnote(vma->file_fd->node,
                      (vma->file_offset + (page - vma->start)) / PAGE_SIZE);
    uint64_t was = raw;
    if (__atomic_compare_exchange_n(pte, &was, raw | PTE_WRITABLE, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      paging_invalidate_tlb(page);
    return MF_OK;
  }

  uint64_t old = raw & PTE_FRAME;
  if (!privfile && !pmm_page_is_shared(old)) {
    // Ultimo dueño (el hijo ya salio o hizo exec): sin copia. Las vecinas estaran
    // casi siempre igual; se devuelven de una vez en lugar de a fallo por pagina.
    uint64_t base = page & ~(uint64_t)(PF_AROUND_PAGES * PAGE_SIZE - 1);
    uint64_t *p0 = pte - (page - base) / PAGE_SIZE;
    unsigned long f = paging_pt_lock(pml4);
    for (int i = 0; i < PF_AROUND_PAGES; i++) {
      uint64_t va = base + (uint64_t)i * PAGE_SIZE, e = p0[i];
      if (!(e & PTE_PRESENT) || !(e & PTE_COW) || (e & PTE_WRITABLE) ||
          pmm_page_is_shared(e & PTE_FRAME))
        continue;
      if (va != page && (vma ? (va < vma->start || va >= vma->end)
                             : (va < proc->heap_start || va >= proc->heap_end)))
        continue;
      p0[i] = (e & ~(uint64_t)PTE_COW) | PTE_WRITABLE;
    }
    paging_pt_unlock(pml4, f);
    paging_invalidate_tlb(page);
    return MF_OK;
  }

  uint64_t np = user_alloc_page();
  if (!np)
    return MF_OOM;
  copy_page(phys_to_virt(np), phys_to_virt(old));
  uint64_t keep = privfile ? (vma->flags | PTE_PRESENT)
                           : ((raw & ~(uint64_t)(PTE_FRAME | PTE_COW)) |
                              PTE_WRITABLE);
  __atomic_store_n(pte, np | (keep & ~(uint64_t)PTE_FRAME), __ATOMIC_RELEASE);
  // Otro hilo en otra CPU puede conservar la traduccion vieja: hay que quitarla
  // antes de soltar el marco, o leeria uno ya reutilizado.
  tlb_flush_mm(proc->pml4_phys, page, page + PAGE_SIZE, 0);
  if (!privfile)
    pmm_free_page(old); // nuestra referencia (lo libera si era la ultima)
  return MF_OK;
}

// Resuelve un fallo en `cr2`. *vout: copia del VMA, para informar (start = 0 si no
// hay).
static int mm_fault(struct process *proc, uint64_t cr2, uint64_t err,
                    vma_t *vout) {
  if (vout)
    vout->start = vout->end = 0;
  if (!proc || !proc->pml4_phys || cr2 >= USER_LIMIT)
    return MF_NONE;
  uint64_t t0 = rdtsc_now();
  task_t *me = sched_current();
  uint64_t io0 = me ? me->io_ns : 0;
  uint64_t cpu0 = me ? me->run_ns : 0; // al ms, sin leer el reloj aqui
  uint64_t page = cr2 & ~0xFFFULL;
  int write = (err & 0x02) != 0;
  unsigned type = VMA_ANON;
  int rc, preloaded = 0;

  mm_lock(proc);
again:;
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  uint64_t at = page;
  uint64_t *pte = paging_pt_next(pml4, &at, page + 1);
  uint64_t raw = pte ? __atomic_load_n(pte, __ATOMIC_ACQUIRE) : 0;
  vma_t *vma = NULL;
  uint64_t hi, flags;

  if (raw & PTE_PRESENT) {
    if (write && (err & 0x01)) {
      rc = fault_wp(proc, pml4, page, pte, raw);
    } else if (!(err & 0x01)) {
      rc = MF_OK; // otro hilo la puso mientras esperabamos el cerrojo
    } else if ((err & 0x0C) == 0x04 && perm_ok(raw, err)) {
      // mprotect amplio los permisos sin avisar a las demas CPUs (como Linux).
      rc = fault_spurious(page);
    } else {
      rc = MF_PERM;
    }
  } else if (raw && pte_is_swap(raw)) {
    rc = fault_swapin(proc, pml4, page, raw);
  } else if (anon_area(proc, page, &hi, &flags)) {
    vma = proc->vma_cache;
    if (vma && page >= vma->start && page < vma->end)
      type = vma->type;
    rc = perm_ok(flags, err) ? fault_anon(proc, pml4, page, hi, flags) : MF_PERM;
    if (rc == MF_RETRY)
      goto again;
  } else if ((vma = vma_find(proc, page)) != NULL) {
    type = vma->type;
    // pf7 = memoria compartida de verdad (memfd, tmpfs); separa el coste de
    // Chromium del de su binario (pf5).
    if (type == VMA_SHARED && !(vma->pad & VMA_F_PRIVRO))
      type = 7;
    if (type == VMA_MMIO || !perm_ok(vma->flags, err)) {
      rc = MF_PERM; // VMA_MMIO: ops->mmap ya mapeo todo lo que hay
    } else if (type == VMA_DEV) {
      rc = vma->dev_ops && vma->dev_ops->fault &&
                   vma->dev_ops->fault(vma, page, write) == 0
               ? MF_OK
               : MF_IO;
    } else {
      if (!preloaded && preload_unlocked(proc, vma, page)) {
        preloaded = 1;
        goto again;
      }
      rc = vma->type == VMA_SHARED ? fault_shared(proc, pml4, vma, page, write)
                                   : MF_NONE;
      if (rc == MF_NONE)
        rc = fault_file(pml4, vma, page, write);
    }
  } else {
    rc = MF_NONE;
  }

  if (rc != MF_OK && rc != MF_MAJOR && vout) {
    vma_t *v = vma_find(proc, page);
    if (v)
      *vout = *v;
  }
  mm_unlock(proc);

  uint64_t dt = rdtsc_now() - t0;
  int cpu = smp_processor_id();
  g_pf_cpu[cpu].cnt[type & 7]++;
  g_pf_cpu[cpu].cyc[type & 7] += dt;
  if (rc == MF_OK || rc == MF_MAJOR)
    g_pf_cpu[cpu].resolved++;
  uint64_t freq = klog_get_tsc_freq();
  uint64_t io = me ? me->io_ns - io0 : 0;
  g_pf_cpu[cpu].io[type & 7] += io;
  // Esperar al disco la primera vez que se toca un fichero no es un fallo lento: va
  // a /proc/aurora-prof. Aqui, solo los que tardan por otra cosa.
  if (freq && dt > freq / 200) {
    uint64_t us = dt / (freq / 1000000 + 1);
    uint64_t cpu1 = cpu0;
    if (me)
      sched_self_run_ns(&cpu1, NULL);
    if (us > io / 1000 + 5000)
      LOG_WARN("[PF-SLOW] pid=%u cr2=%p type=%u total=%lu us (disco %lu, cpu %lu)",
               proc->pid, (void *)page, type, (unsigned long)us,
               (unsigned long)(io / 1000), (unsigned long)((cpu1 - cpu0) / 1000));
  }
  return rc;
}

// Trae las paginas de [start, end) que falten (MAP_POPULATE, MADV_POPULATE_*).
static int64_t mm_populate(struct process *proc, uint64_t start, uint64_t end,
                           int write) {
  for (uint64_t va = start; va < end;) {
    uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
    uint64_t at = va, raw = 0;
    mm_lock(proc);
    uint64_t *pte = paging_pt_next(pml4, &at, va + 1);
    if (pte)
      raw = *pte;
    mm_unlock(proc);
    if ((raw & PTE_PRESENT) && (!write || (raw & PTE_WRITABLE))) {
      va += PAGE_SIZE;
      continue;
    }
    int rc = mm_fault(proc, va,
                      0x04 | (write ? 0x02 : 0) | (raw & PTE_PRESENT), NULL);
    if (rc != MF_OK && rc != MF_MAJOR)
      return rc == MF_OOM || rc == MF_NONE ? -ENOMEM : -EFAULT;
    if (raw & PTE_PRESENT)
      va += PAGE_SIZE;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Matar el proceso actual
// ---------------------------------------------------------------------------
void kill_current_process(registers_t *regs, const char *reason) {
  task_t *task = sched_current();
  process_t *proc = process_current();

  if (task) {
    LOG_ERR("[PF] Matando tarea ID=%u PID=%u: %s", task->id,
            proc ? proc->pid : 0, reason);
  }
  pf_killed++;

  (void)regs;
  process_exit_group_current(-1);
}

// ---------------------------------------------------------------------------
// Contador de #PF por PID. Lo lee time.c en el dump periódico. Solo
// los primeros 128 PIDs (los relevantes son sh, python3, terminal).
// ---------------------------------------------------------------------------
volatile uint64_t g_pf_per_pid[128] = {0};

extern void user_diag_stack(registers_t *regs);

// Fallo de usuario que no se ha podido resolver: avisar y mandar la señal.
static void user_fault_bad(struct process *proc, registers_t *regs, uint64_t cr2,
                           uint64_t err, int rc, vma_t *vma) {
  if (rc == MF_OOM) {
    // Antes de matar: devolver RAM de la capa COW de la raiz (disco de paso).
    if (blkcow_reclaim(65536) > 0)
      return;
    LOG_ERR("[PF] PID=%u addr=%p: OOM (sin páginas libres ni swap)", proc->pid,
            (void *)cr2);
    kill_current_process(regs, "out of memory");
    return;
  }
  if (rc == MF_IO) {
    // Como Linux: mapeo valido pero sin contenido (el fichero es mas corto, el
    // driver no la da, error de disco).
    LOG_WARN("[PF] PID=%u rip=%p cr2=%p: sin contenido en el VMA [%p-%p) "
             "tipo=%u name='%s' off=%lx -> SIGBUS",
             proc->pid, (void *)regs->rip, (void *)cr2, (void *)vma->start,
             (void *)vma->end, vma->type,
             (vma->file_fd && vma->file_fd->node) ? vma->file_fd->node->name : "-",
             (unsigned long)vma->file_offset);
    signal_force_fault(SIGBUS, 2 /* BUS_ADRERR */, cr2, regs);
    return;
  }
  if (rc == MF_PERM) {
    uint64_t dpte = 0;
    paging_get_pte_in((uint64_t *)phys_to_virt(mm_proc(proc)->pml4_phys), cr2 & ~0xFFFULL,
                      &dpte);
    LOG_WARN("[PF] violacion de permisos: PID=%u rip=%p cr2=%p err=0x%lx "
             "pte=0x%lx vma=[%p-%p) flags=0x%lx tipo=%u",
             proc->pid, (void *)regs->rip, (void *)cr2, (unsigned long)err,
             (unsigned long)dpte, (void *)vma->start, (void *)vma->end,
             vma->end ? (unsigned long)vma->flags : 0UL,
             vma->end ? vma->type : 0u);
    signal_force_fault(SIGSEGV, 2 /* SEGV_ACCERR */, cr2, regs);
    return;
  }

  if (cr2 >= mm_proc(proc)->stack_guard &&
      cr2 < mm_proc(proc)->stack_guard + PAGE_SIZE) {
    LOG_WARN("[PF] PID=%u: desbordamiento de pila (guarda) -> SIGSEGV",
             proc->pid);
    signal_force_fault(SIGSEGV, 1 /* SEGV_MAPERR */, cr2, regs);
    return;
  }
  LOG_ERR("[PF] PID=%u addr=%p rip=%p cr2=%p - not in any VMA", proc->pid,
          (void *)cr2, (void *)regs->rip, (void *)cr2);
  {
    // Diagnostico: registros y direccion de retorno del llamador.
    uint64_t ret = 0;
    if (copy_from_user(&ret, (const void *)regs->rsp, sizeof(ret)) != 0)
      ret = 0;
    LOG_ERR("[PF]   rsp=%p ret=%p rdi=%p rsi=%p rax=%p rdx=%p",
            (void *)regs->rsp, (void *)ret, (void *)regs->rdi,
            (void *)regs->rsi, (void *)regs->rax, (void *)regs->rdx);
    // En que fichero estan rip y la direccion de retorno (biblioteca +
    // offset dentro del fichero, para buscar el simbolo con nm/objdump).
    uint64_t where[2] = {regs->rip, ret};
    mm_lock(mm_proc(proc));
    for (int i = 0; i < 2; i++) {
      vma_t *cv = where[i] ? vma_find(mm_proc(proc), where[i]) : NULL;
      if (cv && cv->file_node)
        LOG_ERR("[PF]   %s en %s+0x%lx", i ? "ret" : "rip", cv->file_node->name,
                (unsigned long)(where[i] - cv->start + cv->file_offset));
    }
    mm_unlock(mm_proc(proc));
  }
  user_diag_stack(regs);
  sysring_dump_current();
  signal_force_fault(SIGSEGV, 1 /* SEGV_MAPERR */, cr2, regs);
}

int handle_page_fault(registers_t *regs) {
  uint64_t cr2 = read_cr2();
  uint64_t err = regs->error_code;
  struct process *proc = process_current();
  struct process *mp = mm_proc(proc);

  // 1. Fallo en modo usuario.
  if (err & 0x04) {
    if (!proc) {
      kill_current_process(regs, "no process context");
      return 1;
    }
    // [DIAG] Contar #PF por PID.
    if (proc->pid < 128)
      g_pf_per_pid[proc->pid]++;
    vma_t vma;
    int rc = mm_fault(mp, cr2, err, &vma);
    // [RUSAGE] ru_minflt / ru_majflt (getrusage, wait4, /proc/PID/stat).
    __atomic_fetch_add(rc == MF_MAJOR ? &proc->ru_majflt : &proc->ru_minflt, 1,
                       __ATOMIC_RELAXED);
    if (rc != MF_OK && rc != MF_MAJOR)
      user_fault_bad(proc, regs, cr2, err,
                     rc == MF_NONE && (err & 0x01) ? MF_PERM : rc, &vma);
    return 1;
  }

  // 2. Fallo en modo kernel.
  if ((regs->cs & 3) == 0) {
    // Lectura de userland con un cerrojo cogido (futex): no traer la pagina.
    task_t *cur = sched_current();
    uint64_t fix;
    if (cur && cur->pf_disabled &&
        (fix = uaccess_lookup_fixup(regs->rip)) != 0) {
      regs->rip = fix;
      return 1;
    }
  }
  if (cr2 >= USER_LIMIT)
    return 0;

  // copy_to_user y demas: pagina aun sin traer, o compartida por fork (COW; con
  // CR0.WP llega aqui como fallo de proteccion).
  if (proc && ((err & 0x01) == 0 || (err & 0x02))) {
    int rc = mm_fault(mp, cr2, err, NULL);
    if (rc == MF_OK || rc == MF_MAJOR)
      return 1;
  }

  uint64_t fixup = uaccess_lookup_fixup(regs->rip);
  if (fixup) {
    LOG_WARN("[PF] uaccess fixup: pid=%u rip=%p cr2=%p err=%lx -> fixup=%p",
             proc ? proc->pid : 0, (void *)regs->rip, (void *)cr2, err,
             (void *)fixup);
    regs->rip = fixup;
    return 1;
  }

  if ((err & 0x01) != 0 && proc) {
    LOG_ERR("[PF] kernel access to user page without fixup: "
            "pid=%u rip=%p cr2=%p err=%lx - matando proceso",
            proc->pid, (void *)regs->rip, (void *)cr2, err);
    kill_current_process(regs, "kernel access to user page (no fixup)");
    return 1;
  }

  return 0;
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
void pf_init(void) {
  pf_killed = 0;
  LOG_INFO("[PF] Demand paging inicializado");
}

// ---------------------------------------------------------------------------
// Syscalls: mmap / munmap
// ---------------------------------------------------------------------------
#define MMAP_PROT_READ 0x1
#define MMAP_PROT_WRITE 0x2
#define MMAP_PROT_EXEC 0x4

#define MMAP_MAP_SHARED 0x01
#define MMAP_MAP_PRIVATE 0x02
#define MMAP_MAP_FIXED 0x10
#define MMAP_MAP_ANONYMOUS 0x20
#define MMAP_MAP_32BIT 0x40
#define MMAP_MAP_LOCKED 0x2000
#define MMAP_MAP_POPULATE 0x8000
#define MMAP_MAP_FIXED_NOREPLACE 0x100000ULL

// PROT_NONE no lleva PTE_USER: tocarla es un SIGSEGV.
static uint64_t prot_to_flags(uint64_t prot) {
  uint64_t f = PTE_PRESENT;
  if (prot & (MMAP_PROT_READ | MMAP_PROT_WRITE | MMAP_PROT_EXEC))
    f |= PTE_USER;
  if (prot & MMAP_PROT_WRITE)
    f |= PTE_WRITABLE;
  if (!(prot & MMAP_PROT_EXEC))
    f |= PTE_NX;
  return f;
}

// ---------------------------------------------------------------------------
// vma_unmap_range — primitiva común de munmap y mmap(MAP_FIXED).
//
// Quita los VMAs (y sus páginas) que se solapen con [start, end), alineados a
// página. Cuesta lo que haya mapeado, no lo que mida el rango.
//
// Devuelve:
//   >= 0  número de VMAs tocados (0 si el rango estaba libre, que NO
//         es error: MAP_FIXED sobre hueco es lo normal).
//   < 0   -ENOMEM si falla el split de un VMA (nada se modifica).
// ---------------------------------------------------------------------------
int64_t vma_unmap_range(struct process *proc, uint64_t start, uint64_t end) {
  if (!proc || start >= end)
    return -EINVAL;
  if (start >= USER_LIMIT || end > USER_LIMIT)
    return -EINVAL;

  vma_t *v = vma_first(proc, start);
  if (!v || v->start >= end)
    return 0;
  if (v->start < start && v->end > end) { // hueco en medio: dos trozos
    vma_t *right = vma_new(proc, 0, 0, 0, 0);
    if (!right)
      return -ENOMEM;
    vma_split(proc, v, end, right);
  }

  gather_t g;
  gather_init(&g, proc);
  int touched = 0;
  vma_t *dead = NULL;
  // Tramos de VMA seguidos: sus paginas se quitan de una pasada y ellos, enteros,
  // salen juntos del arbol.
  uint64_t zs = 0, ze = 0;
  int zown = 0;
  vma_t *ca = NULL, *cb = NULL;
  while (v && v->start < end) {
    vma_t *next = v->next;
    uint64_t us = start > v->start ? start : v->start;
    uint64_t ue = end < v->end ? end : v->end;
    int own = vma_owns_pages(v);
    if (ze != us || own != zown) {
      if (ze > zs)
        zap_ptes(&g, zs, ze, zown);
      zs = us;
      zown = own;
    }
    ze = ue;
    touched++;
    if (us == v->start && ue == v->end) {
      if (!ca)
        ca = v;
      cb = v;
    } else if (us == v->start) {
      if (v->file_fd)
        v->file_offset += ue - v->start;
      vma_set_range(proc, v, ue, v->end);
    } else {
      vma_set_range(proc, v, v->start, us);
    }
    v = next;
  }
  if (ze > zs)
    zap_ptes(&g, zs, ze, zown);
  if (ca) {
    vma_cut(proc, ca, cb);
    dead = ca;
  }
  zap_tables(&g, start, end);
  gather_flush(&g);
  // El respaldo se suelta cuando ninguna CPU conserva ya sus traducciones: su
  // dueño (fichero, driver) puede liberar entonces las paginas.
  while (dead) {
    vma_t *next = dead->next;
    dead->next = NULL;
    vma_drop(proc, dead);
    dead = next;
  }
  return touched;
}

// brk hacia abajo: lo que queda por encima de `start`.
void mm_zap_heap(struct process *proc, uint64_t start, uint64_t end) {
  if (start >= end)
    return;
  gather_t g;
  gather_init(&g, proc);
  zap_ptes(&g, start, end, 1);
  zap_tables(&g, start, end);
  gather_flush(&g);
}

// ---------------------------------------------------------------------------
// munmap(addr, length)
//
// Linux devuelve 0 siempre que la operación sea válida, incluso si el
// rango no tenía nada mapeado.
// ---------------------------------------------------------------------------
// [MM] Todas las operaciones sobre el espacio de direcciones se serializan
// con mm_lock (reentrante): sin esto, dos hilos haciendo mmap/munmap a la vez
// corrompian la lista de VMAs y next_mmap_addr (Wine: fallos "not in any VMA").
static int64_t sys_munmap_nolock(struct process *proc, uint64_t addr, uint64_t length) {
  if (!proc || length == 0 || (addr & 0xFFFULL))
    return -EINVAL;
  if (length > UINT64_MAX - 0xFFFULL)
    return -EINVAL;

  addr &= ~0xFFFULL;
  length = (length + 0xFFFULL) & ~0xFFFULL;
  if (addr >= USER_LIMIT || length > USER_LIMIT - addr)
    return -EINVAL;

  int64_t r = vma_unmap_range(proc, addr, addr + length);
  return r < 0 ? r : 0;
}

// ---------------------------------------------------------------------------
// [4.3] mprotect: parte los VMA de los extremos, cambia los permisos de lo que
// cubre y los de las paginas ya presentes. No crea paginas: las que falten
// naceran con los permisos del VMA al tocarlas.
// ---------------------------------------------------------------------------
// Cambia los PTE presentes de [start, end). Devuelve 1 si alguno pierde permisos.
static int prot_ptes(uint64_t *pml4, uint64_t start, uint64_t end,
                     uint64_t new_flags, int privfile, uint64_t *lo,
                     uint64_t *hi) {
  int reduced = 0;
  uint64_t va = start;
  uint64_t *pte;
  while ((pte = paging_pt_next(pml4, &va, end)) != NULL) {
    uint64_t n = (pt_end(va, end) - va) / PAGE_SIZE;
    unsigned long f = paging_pt_lock(pml4);
    for (uint64_t i = 0; i < n; i++) {
      uint64_t raw = pte[i];
      if (!(raw & PTE_PRESENT))
        continue;
      // Conservar lo que no es permiso: paginas compartidas o del driver
      // (PTE_SPECIAL/PTE_SHARED_OBJ, que exit y fork miran) y la cache.
      uint64_t e = (raw & ~(uint64_t)(PTE_USER | PTE_WRITABLE | PTE_NX)) |
                   new_flags;
      // [COW] Una pagina aun compartida por fork no puede volverse escribible
      // aqui: la primera escritura la copiara. Igual la de un fichero en un
      // MAP_PRIVATE.
      // Y la de un MAP_SHARED de ext2 (privfile == 2): fault_wp avisa al FS.
      if ((raw & PTE_COW) ||
          (privfile && (raw & PTE_SHARED_OBJ) &&
           (privfile == 1 || !(raw & PTE_WRITABLE))))
        e &= ~(uint64_t)PTE_WRITABLE;
      if (e == raw)
        continue;
      __atomic_store_n(&pte[i], e, __ATOMIC_RELEASE);
      uint64_t a = va + i * PAGE_SIZE;
      if (a < *lo)
        *lo = a;
      if (a + PAGE_SIZE > *hi)
        *hi = a + PAGE_SIZE;
      if ((raw & ~e & (PTE_USER | PTE_WRITABLE)) || (e & ~raw & PTE_NX))
        reduced = 1;
    }
    paging_pt_unlock(pml4, f);
    va += n * PAGE_SIZE;
  }
  return reduced;
}

static int in_brk(const struct process *proc, uint64_t a, uint64_t b) {
  return a >= (proc->heap_start & ~0xFFFULL) &&
         b <= ((proc->heap_end + 0xFFFULL) & ~0xFFFULL);
}

static int prot_privfile(const vma_t *v) {
  return v->type != VMA_SHARED         ? 0
         : (v->pad & VMA_F_PRIVRO)     ? 1
         : v->file_fd && ext2_is_node(v->file_fd->node) ? 2 : 0;
}

// Junta con sus vecinos el trozo que mprotect dejo aparte.
static void prot_settle(struct process *proc) {
  if (!proc->prot_frag)
    return;
  proc->prot_frag = 0;
  vma_merge_range(proc, vma_first(proc, proc->prot_lo ? proc->prot_lo - 1 : 0),
                  proc->prot_hi);
  proc->prot_hi = 0;
}

static int64_t sys_mprotect_nolock(struct process *proc, uint64_t addr, uint64_t length,
                     uint64_t prot) {
  if (!proc)
    return -EINVAL;
  if (length == 0)
    return 0;
  if ((addr & 0xFFFULL) != 0)
    return -EINVAL;
  if (length > UINT64_MAX - 0xFFFULL)
    return -EINVAL;
  uint64_t len = (length + 0xFFFULL) & ~0xFFFULL;
  uint64_t end = addr + len;
  if (end < addr || end > USER_LIMIT)
    return -ENOMEM;

  uint64_t new_flags = prot_to_flags(prot);
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  uint64_t lo = ~0ULL, hi = 0, pos = addr;
  int reduced = 0, changed = 0;
  int64_t ret = 0;

  // Un compilador JIT cambia una y otra vez los permisos del mismo trozo: mientras
  // no pase a otro, el trozo sigue siendo un VMA aparte y solo cambian sus
  // permisos. Se vuelve a juntar con sus vecinos al tocar otro sitio.
  int again = addr == proc->prot_lo && end == proc->prot_hi;
  if (!again) {
    prot_settle(proc);
    proc->prot_lo = addr;
    proc->prot_hi = end;
  }

  // Como mucho se parten el primero y el ultimo.
  vma_t *first = vma_first(proc, addr);
  // Un extremo de un VMA que pasa a ser como su vecino (malloc ampliando su zona
  // sobre una reserva PROT_NONE): basta con mover la frontera entre los dos.
  if (first && first->start <= addr && first->end >= end &&
      first->flags != new_flags && (first->start == addr) != (first->end == end)) {
    int up = first->start == addr; // el trozo se une al de antes
    vma_t *o = up ? first->prev : first->next;
    vma_t as = *first;
    as.flags = new_flags;
    if (up ? vma_can_merge(o, &as) : vma_can_merge(&as, o)) {
      reduced = prot_ptes(pml4, addr, end, new_flags, prot_privfile(first), &lo, &hi);
      vma_t *r = up ? first : o; // el de la derecha empieza en otro sitio
      if (r->type != VMA_ANON)
        r->file_offset += up ? end - addr : addr - end;
      vma_move_edge(proc, up ? o : first, up ? end : addr);
      goto flush;
    }
  }
  vma_t *spare[2] = {NULL, NULL};
  int need = 0;
  for (vma_t *v = first; v && v->start < end; v = v->next)
    if (v->flags != new_flags)
      need += (v->start < addr) + (v->end > end);
  for (int i = 0; i < need; i++)
    if (!(spare[i] = vma_new(proc, 0, 0, 0, 0))) {
      if (spare[0])
        vma_drop(proc, spare[0]);
      return -ENOMEM;
    }

  vma_t *from = first && first->prev ? first->prev : first;
  for (vma_t *v = first; v && v->start < end; v = v->next) {
    if (v->start > pos) { // sin VMA: el brk, o un hueco
      if (!in_brk(proc, pos, v->start))
        ret = -ENOMEM; // como Linux: el resto queda hecho
      reduced |= prot_ptes(pml4, pos, v->start, new_flags, 0, &lo, &hi);
    }
    pos = v->end;
    if (v->flags == new_flags)
      continue; // ya lo estaba: sus paginas tambien
    if (v->start < addr)
      v = vma_split(proc, v, addr, spare[--need]);
    if (v->end > end)
      vma_split(proc, v, end, spare[--need]);
    v->flags = new_flags;
    changed = 1;
    reduced |= prot_ptes(pml4, v->start, v->end, new_flags, prot_privfile(v), &lo,
                         &hi);
    pos = v->end;
  }
  if (pos < end) {
    if (!in_brk(proc, pos, end))
      ret = -ENOMEM;
    reduced |= prot_ptes(pml4, pos, end, new_flags, 0, &lo, &hi);
  }
  if (changed && again)
    proc->prot_frag = 1;
  else if (changed)
    vma_merge_range(proc, from, end);

flush:
  // Si solo se amplian permisos no hace falta avisar a las demas CPUs: la que
  // tuviera los viejos falla una vez y se corrige sola (fault_spurious).
  if (reduced)
    tlb_flush_mm(proc->pml4_phys, lo, hi, 0);
  else if (hi)
    tlb_flush_mm_local(proc->pml4_phys, lo, hi);
  return ret;
}

// ---------------------------------------------------------------------------
// mmap(addr, length, prot, flags, fd, offset)
// ---------------------------------------------------------------------------
// Sitio para `len` bytes: el primer hueco desde la base del proceso (la fija ASLR
// en exec). Se reutilizan los huecos liberados, con sus tablas de paginas: antes
// la direccion solo crecia y cada mmap estrenaba tablas nuevas.
#define MMAP_WIN_LO 0x00007e0000000000ULL
#define MMAP_WIN_HI 0x00007F0000000000ULL
static uint64_t mmap_pick(struct process *proc, uint64_t len, int low32) {
  if (low32) // MAP_32BIT: por debajo de 2 GiB
    return vma_find_gap(proc, 0x40000000ULL, 0x80000000ULL, len);
  uint64_t base = proc->next_mmap_addr;
  if (base < 0x40000000ULL || base >= MMAP_WIN_HI)
    base = MMAP_WIN_LO;
  uint64_t a = vma_find_gap(proc, base, MMAP_WIN_HI, len);
  if (!a && base > MMAP_WIN_LO)
    a = vma_find_gap(proc, MMAP_WIN_LO, MMAP_WIN_HI, len);
  // V8 y Electron reservan bloques de GiB: la zona baja esta libre (el PIE esta en
  // 0x5555... y la pila en 0x7fff...).
  if (!a)
    a = vma_find_gap(proc, 0x0000100000000000ULL, 0x0000500000000000ULL, len);
  return a;
}

static int range_free(struct process *proc, uint64_t start, uint64_t end) {
  vma_t *v = vma_first(proc, start);
  return !v || v->start >= end;
}

static int node_on(const vfs_node_t *n, const char *fs) {
  return n->fs && n->fs->name && strcmp(n->fs->name, fs) == 0;
}

// ¿Se puede mapear `f` asi? 0 o -errno. Se mira antes de tocar nada: MAP_FIXED no
// debe quitar lo que hubiera si luego falla.
static int mmap_file_check(file_descriptor_t *f, uint64_t prot, uint64_t flags,
                           uint64_t offset) {
  vfs_node_t *n = f->node;
  // Un char device solo se mapea si lo soporta de verdad (DRM: dumb
  // buffers por get_page); el resto de char devices siguen siendo -EINVAL.
  bool chr_mappable = n && (n->flags & VFS_CHARDEVICE) && n->ops &&
                      (n->ops->get_page || n->ops->mmap_dev);
  if (!n || (!(n->flags & VFS_FILE) && !chr_mappable) || !n->ops)
    return -EINVAL;
  if (!n->ops->mmap_dev && n->ops->mmap)
    return 0; // el objeto valida su offset
  if (offset & 0xFFFULL)
    return -EINVAL;
  if (n->ops->mmap_dev)
    return 0;
  if ((flags & MMAP_MAP_SHARED) && (prot & MMAP_PROT_WRITE)) {
    // MAP_SHARED escribible sobre un FS sin get_page no se puede honrar.
    if (!n->ops->get_page)
      return -ENODEV;
    // tarfs (el initrd) es de solo lectura y sus paginas son el propio initrd.
    if (node_on(n, "tarfs"))
      return -EACCES;
    // ext2: exige el fichero abierto en O_RDWR y un montaje escribible.
    if (node_on(n, "ext2") && ((f->flags & 3) != O_RDWR ||
                               ((vfs_mount_flags(n->name) | n->mflags) & VFS_MS_RDONLY)))
      return -EACCES;
  }
  if (!n->ops->get_page && !n->ops->read)
    return -EINVAL;
  return 0;
}

static int64_t mmap_file(struct process *proc, uint64_t base, uint64_t len,
                         uint64_t prot, uint64_t flags, file_descriptor_t *f,
                         uint64_t offset) {
  vfs_node_t *n = f->node;
  uint64_t pte_flags = prot_to_flags(prot);

  if (!n->ops->mmap_dev && n->ops->mmap) {
    if (!vma_create(proc, base, base + len, pte_flags, VMA_MMIO))
      return -ENOMEM;
    int rc = n->ops->mmap(n, proc, base, len, prot, flags, offset);
    if (rc != 0) {
      vma_unmap_range(proc, base, base + len);
      return rc;
    }
    return (int64_t)base;
  }

  vma_t *v = vma_create_file(proc, base, base + len, pte_flags, f, offset);
  if (!v)
    return -ENOMEM;

  if (n->ops->mmap_dev) { // [LinuxKPI L4]
    v->type = VMA_DEV;
    v->dev_proc = proc;
    int rc = n->ops->mmap_dev(f, proc, v, prot, flags);
    if (rc != 0) {
      v->dev_ops = NULL; // el driver no lo acepto: sin close
      vma_unmap_range(proc, base, base + len);
      return rc;
    }
    return (int64_t)base;
  }

  if ((flags & MMAP_MAP_SHARED) && n->ops->get_page) {
    v->type = VMA_SHARED;
    // tarfs se mapea como MAP_PRIVATE (identico al leer, y un mprotect posterior
    // a escritura copia en vez de escribir en el initrd).
    if (node_on(n, "tarfs"))
      v->pad = VMA_F_PRIVRO;
  } else if (!(flags & MMAP_MAP_SHARED) && (n->flags & VFS_FILE) &&
             n->ops->get_page) {
    // MAP_PRIVATE de fichero con get_page (tmpfs/memfd/ext2): comparte las
    // paginas del fichero (como la page cache de Linux) y copia al escribir.
    // Asi ve lo que otro proceso escribe despues: Wine mapea asi la memoria
    // de sesion de wineserver (vistas PAGE_READONLY; con una copia al primer
    // fallo los clientes leian objetos viejos, "Session object id doesn't
    // match"). Con la raiz en ext2, ademas, cada biblioteca (libc, Mesa, las
    // DLL de Wine...) esta una sola vez en memoria para todos los procesos y
    // solo el primero la lee del disco.
    v->type = VMA_SHARED;
    v->pad = VMA_F_PRIVRO;
    if ((prot & MMAP_PROT_EXEC) && len >= (4ull << 20) && node_on(n, "ext2"))
      ext2_warm_mapping(n, offset, len); // precarga asincrona
  }
  // El resto (sin get_page): VMA_FILE, copias propias. MAP_SHARED de solo lectura
  // es indistinguible de MAP_PRIVATE (xkbcommon lo usa para leer sus reglas).
  return (int64_t)base;
}

static int64_t sys_mmap_nolock(struct process *proc, uint64_t addr, uint64_t length,
                 uint64_t prot, uint64_t flags, file_descriptor_t *f,
                 uint64_t offset) {
  int is_anon = (flags & MMAP_MAP_ANONYMOUS) != 0;
  uint64_t len = (length + 0xFFFULL) & ~0xFFFULL;
  uint64_t base = 0;

  if (!is_anon) {
    int rc = mmap_file_check(f, prot, flags, offset);
    if (rc)
      return rc;
  }

  if (flags & (MMAP_MAP_FIXED | MMAP_MAP_FIXED_NOREPLACE)) {
    if ((addr & 0xFFFULL) != 0)
      return -EINVAL;
    if (addr >= USER_LIMIT || len > USER_LIMIT - addr)
      return -EINVAL;
    // vm.mmap_min_addr: sin mapear la pagina 0 (explotacion de NULL-deref).
    if (addr < g_mmap_min_addr && !capable(CAP_SYS_RAWIO))
      return -EPERM;
    if (flags & MMAP_MAP_FIXED_NOREPLACE) {
      if (!range_free(proc, addr, addr + len))
        return -EEXIST;
    } else {
      int64_t ur = vma_unmap_range(proc, addr, addr + len);
      if (ur < 0)
        return ur;
    }
    base = addr;
  } else {
    uint64_t hint = addr & ~0xFFFULL;
    if (hint && hint >= g_mmap_min_addr && hint < USER_LIMIT &&
        len <= USER_LIMIT - hint && range_free(proc, hint, hint + len))
      base = hint;
    else
      base = mmap_pick(proc, len, (flags & MMAP_MAP_32BIT) != 0);
    if (!base)
      return -ENOMEM;
  }

  if (!is_anon)
    return mmap_file(proc, base, len, prot, flags, f, offset);

  if (flags & MMAP_MAP_SHARED) {
    // MAP_SHARED|MAP_ANONYMOUS: memoria que fork comparte (no COW). Va sobre
    // un memfd interno, como shmat (sysvshm.c), y hereda su MAP_SHARED.
    file_descriptor_t *mf = memfd_new_kernel("dev/zero", len);
    if (!mf)
      return -ENOMEM;
    int64_t r = mmap_file(proc, base, len, prot, flags, mf, 0);
    vfs_fd_put_ref(mf); // queda la del VMA
    return r;
  }

  // Anonima: si un vecino es igual se alarga el, sin crear otro VMA.
  uint64_t vf = prot_to_flags(prot);
  vma_t *next = vma_first(proc, base);
  vma_t *prev = base ? vma_find(proc, base - 1) : NULL;
  if (prev && prev->type == VMA_ANON && prev->flags == vf && !prev->pad &&
      !prev->file_fd) {
    vma_set_range(proc, prev, prev->start, base + len);
    if (vma_can_merge(prev, next))
      vma_merge_range(proc, vma_first(proc, base + len - 1), base + len);
    return (int64_t)base;
  }
  if (next && next->start == base + len && next->type == VMA_ANON &&
      next->flags == vf && !next->pad && !next->file_fd) {
    vma_set_range(proc, next, base, next->end);
    return (int64_t)base;
  }
  return vma_create(proc, base, base + len, vf, VMA_ANON) ? (int64_t)base
                                                          : -ENOMEM;
}

// ---------------------------------------------------------------------------
// [B] mremap. glibc lo usa en realloc() de bloques mmap'd.
//
//   mremap(old_addr, old_size, new_size, flags, new_addr)
//
// Flags Linux: MREMAP_MAYMOVE=1, MREMAP_FIXED=2, MREMAP_DONTUNMAP=4 (no).
// ---------------------------------------------------------------------------
#define MREMAP_MAYMOVE 1
#define MREMAP_FIXED 2
#define PMD_SIZE 0x200000ULL

// Mueve los PTE (presentes y de swap) de [from, from+len) a `to`, que esta vacio.
// Si los dos coinciden modulo 2 MiB, las tablas enteras cambian de sitio.
static int move_ptes(struct process *proc, uint64_t from, uint64_t to,
                     uint64_t len) {
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  uint64_t end = from + len, delta = to - from;
  int whole = ((from ^ to) & (PMD_SIZE - 1)) == 0;
  // Las tablas del destino, antes de mover nada: asi solo se falla sin cambios.
  uint64_t va = from;
  while (paging_pt_next(pml4, &va, end)) {
    uint64_t stop = pt_end(va, end);
    if (whole && !(va & (PMD_SIZE - 1)) && stop - va == PMD_SIZE) {
      if (paging_pt_move(pml4, va, va + delta, 1) != 0)
        return -ENOMEM;
    } else if (!paging_pte_ensure(pml4, va + delta) ||
               !paging_pte_ensure(pml4, stop - PAGE_SIZE + delta)) {
      return -ENOMEM;
    }
    va = stop;
  }
  int tables = 0;
  unsigned long rf = vma_readers_lock(proc);
  va = from;
  uint64_t *src;
  while ((src = paging_pt_next(pml4, &va, end)) != NULL) {
    uint64_t stop = pt_end(va, end);
    if (whole && !(va & (PMD_SIZE - 1)) && stop - va == PMD_SIZE &&
        paging_pt_move(pml4, va, va + delta, 0) == 0) {
      tables = 1;
      va = stop;
      continue;
    }
    // Hasta donde llegue tambien la tabla del destino.
    uint64_t ds = pt_end(va + delta, stop + delta) - delta;
    uint64_t *dst = paging_pte_ensure(pml4, va + delta);
    unsigned long f = paging_pt_lock(pml4);
    for (uint64_t i = 0, n = (ds - va) / PAGE_SIZE; i < n; i++)
      if (src[i]) {
        dst[i] = src[i];
        src[i] = 0;
      }
    paging_pt_unlock(pml4, f);
    va = ds;
  }
  vma_readers_unlock(proc, rf);
  tlb_flush_mm(proc->pml4_phys, from, end, tables);
  return 0;
}

static int64_t sys_mremap_nolock(struct process *proc, uint64_t old_addr, uint64_t old_size,
                   uint64_t new_size, uint64_t flags, uint64_t new_addr) {
  if (!proc || old_size == 0)
    return -EINVAL;
  prot_settle(proc); // exige una sola zona
  if (flags & ~(uint64_t)(MREMAP_MAYMOVE | MREMAP_FIXED))
    return -EINVAL;
  int fixed = (flags & MREMAP_FIXED) != 0;
  if (fixed && (!(flags & MREMAP_MAYMOVE) || (new_addr & 0xFFF)))
    return -EINVAL;
  if (old_addr & 0xFFF)
    return -EINVAL;

  old_size = (old_size + 0xFFF) & ~0xFFFULL;
  new_size = (new_size + 0xFFF) & ~0xFFFULL;

  // Linux: new_size == 0 equivale a munmap(old_addr, old_size).
  if (new_size == 0) {
    (void)sys_munmap_nolock(proc, old_addr, old_size);
    return -EINVAL;
  }
  if (old_addr >= USER_LIMIT || old_size > USER_LIMIT - old_addr)
    return -EINVAL;
  if (new_size > USER_LIMIT - old_addr)
    return -ENOMEM;

  vma_t *v = vma_find(proc, old_addr);
  if (!v || old_addr + old_size > v->end)
    return -EFAULT;

  if (fixed) {
    if (new_addr >= USER_LIMIT || new_size > USER_LIMIT - new_addr ||
        (new_addr < old_addr + old_size && old_addr < new_addr + new_size))
      return -EINVAL;
    if (new_addr < g_mmap_min_addr)
      return -EPERM;
  } else if (new_size == old_size) {
    return (int64_t)old_addr;
  }

  // --- Shrink: recortar la cola ---
  if (new_size < old_size) {
    int64_t r = vma_unmap_range(proc, old_addr + new_size, old_addr + old_size);
    if (r < 0)
      return r;
    if (!fixed)
      return (int64_t)old_addr;
    old_size = new_size;
    v = vma_find(proc, old_addr);
  }

  // Como Linux con VM_PFNMAP/VM_DONTEXPAND: un mapeo de dispositivo no crece.
  if (v->type == VMA_DEV || v->type == VMA_MMIO)
    return -EFAULT;

  // --- Grow: ¿hay hueco contiguo detrás? Los PTE nuevos los da el fallo ---
  uint64_t new_end = old_addr + new_size;
  if (!fixed && v->end == old_addr + old_size &&
      (!v->next || v->next->start >= new_end)) {
    vma_set_range(proc, v, v->start, new_end);
    vma_merge_range(proc, vma_first(proc, new_end - 1), new_end);
    return (int64_t)old_addr;
  }

  // --- Mover ---
  if (!(flags & MREMAP_MAYMOVE))
    return -ENOMEM;
  // Solo se sabe mover VMAs anonimos y respaldados por fichero.
  if (v->type != VMA_ANON && v->type != VMA_FILE && v->type != VMA_SHARED)
    return -ENOMEM;

  uint64_t dst;
  if (fixed) {
    int64_t r = vma_unmap_range(proc, new_addr, new_addr + new_size);
    if (r < 0)
      return r;
    v = vma_find(proc, old_addr);
    dst = new_addr;
  } else {
    // Con bloques grandes, un sitio con el mismo resto modulo 2 MiB: se mueven
    // tablas enteras y no pagina a pagina.
    dst = 0;
    if (old_size >= PMD_SIZE) {
      dst = mmap_pick(proc, new_size + PMD_SIZE, 0);
      if (dst)
        dst += (old_addr - dst) & (PMD_SIZE - 1);
    }
    if (!dst)
      dst = mmap_pick(proc, new_size, 0);
    if (!dst)
      return -ENOMEM;
  }

  // El VMA nuevo hereda tipo, permisos y respaldo del viejo.
  vma_t *nv = vma_create(proc, dst, dst + new_size, v->flags, v->type);
  if (!nv)
    return -ENOMEM;
  nv->pad = v->pad;
  vma_inherit_backing(nv, v, old_addr - v->start);
  if (move_ptes(proc, old_addr, dst, old_size) != 0) {
    (void)vma_unmap_range(proc, dst, dst + new_size);
    return -ENOMEM;
  }

  // Los PTE ya estan vacios: solo se retira el VMA viejo y su respaldo.
  (void)vma_unmap_range(proc, old_addr, old_addr + old_size);
  vma_merge_range(proc, vma_first(proc, dst ? dst - 1 : 0), dst + new_size);
  return (int64_t)dst;
}

// ---------------------------------------------------------------------------
// [A.2] madvise(2).
//
// Las pistas (NORMAL/RANDOM/SEQUENTIAL...) no cambian nada visible.
//
// MADV_DONTNEED y MADV_FREE: se sueltan las paginas; al volver a tocarlas nacen a
// cero (anonima, brk, pila) o se releen del fichero. MADV_FREE es "cuando haga
// falta": hacerlo ya es igual de valido para quien lo usa.
// ---------------------------------------------------------------------------
static int64_t madvise_dontneed(struct process *proc, uint64_t start,
                                uint64_t end, uint64_t advice) {
  vma_t *first = vma_first(proc, start);
  // Como Linux: MADV_FREE solo vale para memoria anonima, y ninguno de los
  // dos para mapeos de dispositivo.
  for (vma_t *v = first; v && v->start < end; v = v->next)
    if (v->type == VMA_DEV || v->type == VMA_MMIO ||
        (v->type == VMA_SHARED && advice == MADV_FREE))
      return -EINVAL;

  gather_t g;
  gather_init(&g, proc);
  // brk no tiene VMA, pero sus paginas tambien nacen a cero al tocarlas.
  uint64_t hs = (proc->heap_start + 0xFFFULL) & ~0xFFFULL;
  uint64_t he = proc->heap_end & ~0xFFFULL;
  if (start < he && end > hs)
    zap_ptes(&g, start > hs ? start : hs, end < he ? end : he, 1);
  for (vma_t *v = first; v && v->start < end; v = v->next) {
    // Los segmentos cargados por exec no guardan de donde releerse.
    if (v->type == VMA_ELF)
      continue;
    // La pagina de un fichero compartido (/dev/shm, memfd) es del fichero: solo se
    // quita del mapeo (lleva PTE_SHARED_OBJ).
    zap_ptes(&g, start > v->start ? start : v->start,
             end < v->end ? end : v->end, vma_owns_pages(v));
  }
  zap_tables(&g, start, end);
  gather_flush(&g);
  return 0;
}

static int64_t sys_madvise_check(uint64_t addr, uint64_t len, uint64_t *start,
                                 uint64_t *end) {
  if ((addr & 0xFFFULL) || addr > UINT64_MAX - len ||
      addr + len > UINT64_MAX - 0xFFFULL)
    return -EINVAL;
  *start = addr;
  *end = (addr + len + 0xFFFULL) & ~0xFFFULL;
  if (*start >= USER_LIMIT || *end > USER_LIMIT)
    return -EINVAL;
  return 0;
}

int64_t sys_madvise(struct process *proc, uint64_t addr, uint64_t len, uint64_t advice) {
  if (!proc)
    return -EINVAL;
  proc = mm_proc(proc);
  if (len == 0)
    return 0;
  uint64_t start, end;
  int64_t rc = sys_madvise_check(addr, len, &start, &end);
  if (rc)
    return rc;

  switch (advice) {
  case MADV_WILLNEED: {
    // Ficheros de ext2: se van leyendo por detras.
    mm_lock(proc);
    for (vma_t *v = vma_first(proc, start); v && v->start < end; v = v->next)
      if (v->type == VMA_SHARED && v->file_fd && v->file_fd->node &&
          node_on(v->file_fd->node, "ext2")) {
        uint64_t s = start > v->start ? start : v->start;
        uint64_t e = end < v->end ? end : v->end;
        ext2_warm_mapping(v->file_fd->node, v->file_offset + (s - v->start),
                          e - s);
      }
    mm_unlock(proc);
    return 0;
  }
  case MADV_NORMAL:
  case MADV_RANDOM:
  case MADV_SEQUENTIAL:
  case MADV_DONTDUMP:
  case MADV_DODUMP:
  // Pistas sin efecto aqui (no hay KSM, THP ni volcados). Con EINVAL, V8/Chromium
  // reintentaba reservas de 4 GiB una tras otra hasta agotar la ventana de mmap
  // ("Fatal process out of memory: SegmentedTable::InitializeTable").
  case 10: // MADV_DONTFORK
  case 11: // MADV_DOFORK
  case 12: // MADV_MERGEABLE
  case 13: // MADV_UNMERGEABLE
  case 14: // MADV_HUGEPAGE
  case 15: // MADV_NOHUGEPAGE
  case 18: // MADV_WIPEONFORK
  case 19: // MADV_KEEPONFORK
  case 20: // MADV_COLD
  case 21: // MADV_PAGEOUT
    return 0;
  case 22: // MADV_POPULATE_READ
  case 23: // MADV_POPULATE_WRITE
    return mm_populate(proc, start, end, advice == 23);
  case MADV_DONTNEED:
  case MADV_FREE:
    mm_lock(proc);
    rc = madvise_dontneed(proc, start, end, advice);
    mm_unlock(proc);
    return rc;
  default:
    return -EINVAL;
  }
}

// ---------------------------------------------------------------------------
// [LinuxKPI L4] VMA_DEV: mapear y quitar paginas del driver.
// ---------------------------------------------------------------------------
// Un dev_proc con la raiz de tablas fuera de la RAM o desalineada es un proceso
// ya liberado (o corrupto): escribir en esas "tablas" corrompe memoria ajena.
// Mejor negarse y dejar constancia (flight + log) que seguir.
static int vma_dev_proc_ok(vma_t *vma, const char *what, uint64_t addr) {
  uint64_t pml4_phys = vma->dev_proc->pml4_phys;
  if (pml4_phys && !(pml4_phys & 0xFFF) &&
      pml4_phys < pmm_total_pages() * PAGE_SIZE)
    return 1;
  flight_rec("devproc-BAD", (uint64_t)vma->dev_proc, pml4_phys, addr);
  LOG_ERR("[VMA-DEV] %s: dev_proc=%p con pml4_phys=0x%lx invalido (addr=0x%lx)",
          what, (void *)vma->dev_proc, (unsigned long)pml4_phys,
          (unsigned long)addr);
  return 0;
}

int vma_dev_map_page(vma_t *vma, uint64_t addr, uint64_t phys) {
  if (!vma || vma->type != VMA_DEV || !vma->dev_proc || (addr & 0xFFF) ||
      addr < vma->start || addr >= vma->end)
    return -EINVAL;
  if (!vma_dev_proc_ok(vma, "map", addr))
    return -EFAULT;
  uint64_t *pml4 = (uint64_t *)phys_to_virt(vma->dev_proc->pml4_phys);
  uint64_t flags = vma->flags | PTE_PRESENT | PTE_SPECIAL | PTE_SHARED_OBJ |
                   (vma->dev_cache & (PTE_NOCACHE | PTE_WRITETHRU));
  uint64_t old = 0;
  int had = paging_get_pte_in(pml4, addr, &old) && (old & PTE_PRESENT);
  flight_rec("devmap", addr, phys, vma->dev_proc->pid);
  if (paging_map_page_in(pml4, addr, phys & PTE_FRAME, flags) != 0)
    return -ENOMEM;
  if (had)
    tlb_flush_mm(vma->dev_proc->pml4_phys, addr, addr + PAGE_SIZE, 0);
  return 0;
}

void vma_dev_zap(vma_t *vma, uint64_t start, uint64_t end) {
  if (!vma || vma->type != VMA_DEV || !vma->dev_proc)
    return;
  if (start < vma->start)
    start = vma->start;
  if (end > vma->end)
    end = vma->end;
  if (!vma_dev_proc_ok(vma, "zap", start))
    return;
  struct process *proc = vma->dev_proc;
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  flight_rec("devzap", start, end, proc->pid);
  // Puede llamarlo el driver desde otro proceso: con vma_lock las tablas no se
  // sueltan mientras se recorren.
  int any = 0;
  unsigned long rf = vma_readers_lock(proc);
  uint64_t va = start & ~0xFFFULL;
  uint64_t *pte;
  while ((pte = paging_pt_next(pml4, &va, end)) != NULL) {
    uint64_t n = (pt_end(va, end) - va + PAGE_SIZE - 1) / PAGE_SIZE;
    unsigned long f = paging_pt_lock(pml4);
    for (uint64_t i = 0; i < n; i++)
      if (pte[i]) {
        pte[i] = 0;
        any = 1;
      }
    paging_pt_unlock(pml4, f);
    va += n * PAGE_SIZE;
  }
  vma_readers_unlock(proc, rf);
  if (any)
    tlb_flush_mm(proc->pml4_phys, start & ~0xFFFULL, end, 0);
}

int64_t sys_munmap(struct process *proc, uint64_t addr, uint64_t length) {
  if (!proc)
    return -EINVAL;
  proc = mm_proc(proc);
  mm_lock(proc);
  int64_t r = sys_munmap_nolock(proc, addr, length);
  mm_unlock(proc);
  return r;
}

int64_t sys_mprotect(struct process *proc, uint64_t addr, uint64_t length, uint64_t prot) {
  if (!proc)
    return -EINVAL;
  proc = mm_proc(proc);
  mm_lock(proc);
  int64_t r = sys_mprotect_nolock(proc, addr, length, prot);
  mm_unlock(proc);
  return r;
}

int64_t sys_mmap(struct process *proc, uint64_t addr, uint64_t length, uint64_t prot, uint64_t flags, int fd, uint64_t offset) {
  if (!proc || length == 0 || length > UINT64_MAX - 0xFFFULL)
    return -EINVAL;
  file_descriptor_t *f = NULL;
  if (!(flags & MMAP_MAP_ANONYMOUS)) {
    if (fd < 0)
      return -EINVAL;
    f = vfs_fd_get_ref(proc, fd); // otro hilo puede cerrarlo a la vez
    if (!f)
      return -EBADF;
  }
  proc = mm_proc(proc); // los fd son suyos; la memoria puede ser prestada
  mm_lock(proc);
  int64_t r = sys_mmap_nolock(proc, addr, length, prot, flags, f, offset);
  mm_unlock(proc);
  if (f)
    vfs_fd_put_ref(f);
  if ((flags & (MMAP_MAP_POPULATE | MMAP_MAP_LOCKED)) && (prot & 7) &&
      (r >= 0 || r < -4095))
    (void)mm_populate(proc, (uint64_t)r,
                      (uint64_t)r + ((length + 0xFFFULL) & ~0xFFFULL),
                      (prot & MMAP_PROT_WRITE) && !(flags & MMAP_MAP_SHARED));
  return r;
}

int64_t sys_mremap(struct process *proc, uint64_t old_addr, uint64_t old_size, uint64_t new_size, uint64_t flags, uint64_t new_addr) {
  if (!proc)
    return -EINVAL;
  proc = mm_proc(proc);
  mm_lock(proc);
  int64_t r = sys_mremap_nolock(proc, old_addr, old_size, new_size, flags, new_addr);
  mm_unlock(proc);
  return r;
}
