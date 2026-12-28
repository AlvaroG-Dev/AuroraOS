// kernel/pf.c
#include "random.h"
#include "flight.h"
#include "pf.h"
#include "cpu.h"
#include "ext2.h"
#include "gdt.h"
#include "heap.h"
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
#include "uaccess.h"
#include "vfs.h"
#include <stddef.h>
void sysring_dump_current(void);

// ---------------------------------------------------------------------------
// Estadísticas
// ---------------------------------------------------------------------------
static volatile uint64_t pf_resolved = 0;
static volatile uint64_t pf_killed = 0;

uint64_t pf_stats_resolved(void) { return pf_resolved; }
uint64_t pf_stats_killed(void) { return pf_killed; }

void pf_dump_stats(void) {
  LOG_INFO("[PF] Página faults: %lu resueltos, %lu fatales",
           (unsigned long)pf_resolved, (unsigned long)pf_killed);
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
// VMA list
// ---------------------------------------------------------------------------
vma_t *vma_find(struct process *proc, uint64_t addr) {
  if (!proc)
    return NULL;
  // Wine tiene miles de VMAs y la lista no esta ordenada por uso: casi todos
  // los fallos seguidos caen en el mismo VMA (cargar una DLL, recorrer un
  // buffer). Se prueba primero el ultimo encontrado.
  vma_t *c = proc->vma_cache;
  if (c && addr >= c->start && addr < c->end)
    return c;
  vma_t *v = proc->vma_list;
  while (v) {
    if (addr >= v->start && addr < v->end) {
      proc->vma_cache = v;
      return v;
    }
    v = v->next;
  }
  return NULL;
}

vma_t *vma_create(struct process *proc, uint64_t start, uint64_t end,
                  uint64_t flags, uint32_t type) {
  // VMAs are user-space objects.  Never allow an end address above
  // USER_LIMIT: the upper half of the address space is shared by the kernel.
  if (!proc || start >= end || start >= USER_LIMIT || end > USER_LIMIT)
    return NULL;

  // VMAs must never overlap.  vma_find() returns the first matching
  // VMA, so allowing an overlap could hide an existing ELF/stack/heap
  // region and make page-fault handling use the wrong permissions/type.
  uint64_t vma_start = start & ~0xFFFULL;
  uint64_t vma_end = (end + 0xFFFULL) & ~0xFFFULL;
  if (vma_end <= vma_start)
    return NULL;

  for (vma_t *curr = proc->vma_list; curr; curr = curr->next) {
    if (vma_start < curr->end && vma_end > curr->start)
      return NULL;
  }

  vma_t *v = (vma_t *)kzalloc(sizeof(vma_t));
  if (!v)
    return NULL;
  v->start = vma_start;
  v->end = vma_end;
  v->flags = flags;
  v->type = type;
  v->pad = 0;

  // Insertar ordenado por dirección ascendente.
  vma_t **pp = &proc->vma_list;
  while (*pp && (*pp)->start < v->start)
    pp = &(*pp)->next;
  v->next = *pp;
  *pp = v;
  return v;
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
  vma_t *v = proc->vma_list;
  while (v) {
    vma_t *next = v->next;
    vma_release_backing(v);
    kfree(v);
    v = next;
  }
  proc->vma_list = NULL;
  proc->vma_cache = NULL;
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

static uint64_t alloc_user_page_zeroed(void) {
  uint64_t phys = user_alloc_page();
  if (!phys)
    return 0;
  memset(phys_to_virt(phys), 0, PAGE_SIZE);
  return phys;
}

// ---------------------------------------------------------------------------
// Stack growth
// ---------------------------------------------------------------------------
static int try_stack_growth(struct process *proc, uint64_t fault_addr,
                            uint64_t flags) {
  if (!proc || !proc->stack_low)
    return 0;
  if (fault_addr >= proc->stack_base)
    return 0;
  if (fault_addr < proc->stack_low)
    return 0;

  uint64_t page = fault_addr & ~0xFFFULL;
  uint64_t phys = alloc_user_page_zeroed();
  if (!phys)
    return 0;

  uint64_t map_flags = PTE_USER | PTE_WRITABLE | PTE_PRESENT | PTE_NX;
  (void)flags;

  if (paging_map_page_in((uint64_t *)phys_to_virt(proc->pml4_phys), page, phys,
                         map_flags) != 0) {
    pmm_free_page(phys);
    return 0;
  }

  return 1;
}

// ---------------------------------------------------------------------------
// Heap de brk bajo demanda: process_sbrk ya no reserva ni pone a cero las
// paginas al crecer (glibc pide de 132 KiB en 132 KiB y Wine mucho mas, y
// cada brk costaba decenas de ms); se asignan al primer acceso.
// ---------------------------------------------------------------------------
static int try_heap_demand(struct process *proc, uint64_t fault_addr) {
  if (!proc || fault_addr < proc->heap_start || fault_addr >= proc->heap_end)
    return 0;
  uint64_t page = fault_addr & ~0xFFFULL;
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  if (paging_get_phys_in(pml4, page))
    return 0; // presente: no es un fallo de demanda (permisos)
  uint64_t phys = alloc_user_page_zeroed();
  if (!phys)
    return 0;
  if (paging_map_page_in(pml4, page, phys,
                         PTE_USER | PTE_WRITABLE | PTE_PRESENT | PTE_NX) != 0) {
    pmm_free_page(phys);
    return 0;
  }
  return 1;
}

// ---------------------------------------------------------------------------
// Demanda paging sobre una VMA existente
// ---------------------------------------------------------------------------
// Perfil de fallos de pagina por tipo de VMA (/proc/aurora-prof).
uint64_t g_prof_pf_cnt[8], g_prof_pf_cyc[8];
static int try_vma_demand_impl(struct process *proc, vma_t *vma, uint64_t fault_addr,
                               uint64_t err_code);
#define PF_AROUND_PAGES 16
#define PF_AROUND_SHARED 32 // paginas compartidas del fichero (128 KiB)
extern int ext2_get_pages_around(vfs_node_t *node, uint64_t pgoff, uint32_t n,
                                 uint64_t *phys_out, int create);
extern int ext2_peek_page(vfs_node_t *node, uint64_t pgoff, uint64_t *phys_out);
static int pte_already_present(struct process *proc, uint64_t addr);
static int try_vma_demand(struct process *proc, vma_t *vma, uint64_t fault_addr,
                          uint64_t err_code) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t t0 = ((uint64_t)hi << 32) | lo;
  int r = try_vma_demand_impl(proc, vma, fault_addr, err_code);
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  unsigned t = (unsigned)vma->type & 7;
  // pf7 = VMA_SHARED que NO es mapeo privado de fichero (memoria compartida,
  // memfd, tmpfs): separa el coste de Chromium del de su binario (pf5).
  if (vma->type == VMA_SHARED && !(vma->pad & VMA_F_PRIVRO))
    t = 7;
  __atomic_fetch_add(&g_prof_pf_cyc[t], (((uint64_t)hi << 32) | lo) - t0, __ATOMIC_RELAXED);
  __atomic_fetch_add(&g_prof_pf_cnt[t], 1, __ATOMIC_RELAXED);
  return r;
}
static int try_vma_demand_impl(struct process *proc, vma_t *vma, uint64_t fault_addr,
                               uint64_t err_code) {
  // [FASE 4.3] VMA_MMIO: las páginas ya están mapeadas por ops->mmap.
  // Un #PF aquí significa acceso fuera del rango o munmap del usuario.
  if (vma->type == VMA_MMIO)
    return 0;

  int is_write = (err_code & 0x02) != 0;
  if (is_write && !(vma->flags & PTE_WRITABLE))
    return 0;

  if (vma->type == VMA_DEV) { // [LinuxKPI L4]
    if (!vma->dev_ops || !vma->dev_ops->fault)
      return 0;
    return vma->dev_ops->fault(vma, fault_addr & ~0xFFFULL, is_write) == 0;
  }

  if (vma->type == VMA_SHARED) {
    file_descriptor_t *sf = vma->file_fd;
    if (!sf || !sf->node || !sf->node->ops || !sf->node->ops->get_page)
      return 0;
    uint64_t spage = fault_addr & ~0xFFFULL;
    uint64_t pgoff = (vma->file_offset + (spage - vma->start)) / PAGE_SIZE;
    uint64_t sphys = 0;
    if (sf->node->ops->get_page(sf->node, pgoff, &sphys) != 0 || !sphys) {
      // MAP_PRIVATE: sin pagina compartible (tras el final del fichero, o la
      // cache de tarfs sin memoria) se hace una copia propia como antes.
      if (!(vma->pad & VMA_F_PRIVRO) || !sf->node->ops->read)
        return 0;
      goto private_copy;
    }
    if (vma->pad & VMA_F_PRIVRO) {
      // MAP_PRIVATE de fichero: leer comparte la pagina del fichero (sin
      // escritura); escribir la copia (COW, como la page cache de Linux).
      if (is_write) {
        uint64_t np = user_alloc_page();
        if (!np)
          return 0;
        memcpy(phys_to_virt(np), phys_to_virt(sphys), PAGE_SIZE);
        if (paging_map_page_in((uint64_t *)phys_to_virt(proc->pml4_phys), spage,
                               np, vma->flags | PTE_PRESENT) != 0) {
          pmm_free_page(np);
          return 0;
        }
        return 1;
      }
      if (paging_map_page_in((uint64_t *)phys_to_virt(proc->pml4_phys), spage,
                             sphys,
                             (vma->flags & ~(uint64_t)PTE_WRITABLE) |
                                 PTE_PRESENT | PTE_SPECIAL | PTE_SHARED_OBJ) != 0)
        return 0;
      // Fault-around (como Linux): en lecturas se mapean tambien las paginas
      // vecinas (ventana de 16 alineada) que ya estan en la cache del fichero,
      // sin E/S ni asignacion: un fallo de ~50 us pasa a cubrir 64 KiB.
      {
        uint64_t *pml = (uint64_t *)phys_to_virt(proc->pml4_phys);
        uint64_t wstart = spage & ~(uint64_t)(PF_AROUND_SHARED * PAGE_SIZE - 1);
        if (wstart < vma->start)
          wstart = vma->start;
        uint64_t wend = wstart + PF_AROUND_SHARED * PAGE_SIZE;
        if (wend > vma->end)
          wend = vma->end;
        uint32_t cnt = (uint32_t)((wend - wstart) / PAGE_SIZE);
        uint64_t phs[PF_AROUND_SHARED];
        uint64_t po0 = (vma->file_offset + (wstart - vma->start)) / PAGE_SIZE;
        // Con memoria de sobra se crean las paginas vecinas que falten (una
        // sola toma del cerrojo del FS); con poca, solo las ya cacheadas.
        int create = pmm_free_pages_count() > pmm_total_usable_pages() / 4;
        if (cnt && ext2_get_pages_around(sf->node, po0, cnt, phs, create) == 0) {
          for (uint32_t k = 0; k < cnt; k++) {
            uint64_t va = wstart + (uint64_t)k * PAGE_SIZE;
            if (va == spage || !phs[k] || paging_get_phys_in(pml, va))
              continue;
            (void)paging_map_page_in(
                pml, va, phs[k],
                (vma->flags & ~(uint64_t)PTE_WRITABLE) | PTE_PRESENT |
                    PTE_SPECIAL | PTE_SHARED_OBJ);
          }
        } else {
          for (uint64_t va = wstart; va < wend; va += PAGE_SIZE) {
            if (va == spage || paging_get_phys_in(pml, va))
              continue;
            uint64_t po = (vma->file_offset + (va - vma->start)) / PAGE_SIZE;
            uint64_t ph = 0;
            if (ext2_peek_page(sf->node, po, &ph) != 0 || !ph)
              continue;
            (void)paging_map_page_in(
                pml, va, ph,
                (vma->flags & ~(uint64_t)PTE_WRITABLE) | PTE_PRESENT |
                    PTE_SPECIAL | PTE_SHARED_OBJ);
          }
        }
      }
      return 1;
    }
    if (paging_map_page_in((uint64_t *)phys_to_virt(proc->pml4_phys), spage,
                           sphys,
                           vma->flags | PTE_PRESENT | PTE_SPECIAL |
                               PTE_SHARED_OBJ) != 0)
      return 0;
    return 1;
  }

private_copy:;
  uint64_t page = fault_addr & ~0xFFFULL;
  uint8_t *around_buf = NULL;
  uint64_t around_n = 0;
  int64_t around_len = 0;
  uint32_t lo, hi;
  uint64_t freq = klog_get_tsc_freq();

  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t t0 = ((uint64_t)hi << 32) | lo;

  uint64_t phys = user_alloc_page();
  if (!phys)
    return 0;

  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t t1 = ((uint64_t)hi << 32) | lo;

  memset(phys_to_virt(phys), 0, PAGE_SIZE);

  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t t2 = ((uint64_t)hi << 32) | lo;

  if ((vma->type == VMA_FILE ||
       (vma->type == VMA_SHARED && (vma->pad & VMA_F_PRIVRO))) &&
      vma->file_fd) {
    file_descriptor_t *f = vma->file_fd;
    if (!f->node || !f->node->ops || !f->node->ops->read) {
      pmm_free_page(phys);
      return 0;
    }
    uint64_t file_off = vma->file_offset + (page - vma->start);
    // Fault-around: en mapeos de solo lectura (codigo, bibliotecas) se lee un
    // bloque de hasta 64 KiB con UNA lectura y se mapean las paginas
    // siguientes: Electron (224 MB de binario) pasaba de un fallo de 5-90 ms
    // por cada 4 KiB a uno por cada 64 KiB.
    uint64_t npg = 1;
    // Cada proceso tiene copias PROPIAS de estas paginas (no hay page cache
    // compartida): con poca memoria libre no se especula, o los hijos de
    // Chromium agotaban la RAM antes de lanzar el proceso de GPU.
    if (vma->type == VMA_FILE && !(vma->flags & PTE_WRITABLE) && !is_write &&
        pmm_free_pages_count() > pmm_total_usable_pages() / 4) {
      uint64_t room = (vma->end - page) / PAGE_SIZE;
      npg = room < PF_AROUND_PAGES ? room : PF_AROUND_PAGES;
      if (npg > 1)
        around_buf = kmalloc(npg * PAGE_SIZE);
      if (!around_buf)
        npg = 1;
    }
    int64_t r;
    if (around_buf) {
      around_n = npg;
      around_len = f->node->ops->read(f->node, file_off, npg * PAGE_SIZE, around_buf);
      if (around_len < 0) {
        kfree(around_buf);
        around_buf = NULL;
        around_len = 0;
      } else {
        size_t c = (uint64_t)around_len < PAGE_SIZE ? (size_t)around_len : PAGE_SIZE;
        memcpy(phys_to_virt(phys), around_buf, c);
      }
      r = around_buf ? 0 : f->node->ops->read(f->node, file_off, PAGE_SIZE,
                                              phys_to_virt(phys));
    } else {
      r = f->node->ops->read(f->node, file_off, PAGE_SIZE, phys_to_virt(phys));
    }
    if (r < 0) {
      kfree(around_buf);
      pmm_free_page(phys);
      return 0;
    }
  }

  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t t3 = ((uint64_t)hi << 32) | lo;

  uint64_t map_flags = vma->flags | PTE_PRESENT;
  if (paging_map_page_in((uint64_t *)phys_to_virt(proc->pml4_phys), page, phys,
                         map_flags) != 0) {
    kfree(around_buf);
    pmm_free_page(phys);
    return 0;
  }
  if (around_buf) {
    for (uint64_t k = 1; k < around_n; k++) {
      if ((uint64_t)around_len <= k * PAGE_SIZE)
        break; // el resto es pasado el final del fichero: fallo normal
      uint64_t va = page + k * PAGE_SIZE;
      if (pte_already_present(proc, va))
        continue;
      uint64_t np = user_alloc_page();
      if (!np)
        break;
      uint64_t left = (uint64_t)around_len - k * PAGE_SIZE;
      memset(phys_to_virt(np), 0, PAGE_SIZE);
      memcpy(phys_to_virt(np), around_buf + k * PAGE_SIZE,
             left < PAGE_SIZE ? left : PAGE_SIZE);
      if (paging_map_page_in((uint64_t *)phys_to_virt(proc->pml4_phys), va, np,
                             map_flags) != 0) {
        pmm_free_page(np);
        break;
      }
    }
    kfree(around_buf);
  }

  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  uint64_t t4 = ((uint64_t)hi << 32) | lo;

  if (freq) {
    uint64_t us_pmm = (t1 - t0) * 1000000ULL / freq;
    uint64_t us_memset = (t2 - t1) * 1000000ULL / freq;
    uint64_t us_read = (t3 - t2) * 1000000ULL / freq;
    uint64_t us_map = (t4 - t3) * 1000000ULL / freq;
    uint64_t us_total = us_pmm + us_memset + us_read + us_map;

    if (us_total > 5000) {
      LOG_WARN("[PF-SLOW] pid=%u cr2=%p type=%u total=%lu us "
               "(pmm=%lu memset=%lu read=%lu map=%lu)",
               proc->pid, (void *)page, vma->type, (unsigned long)us_total,
               (unsigned long)us_pmm, (unsigned long)us_memset,
               (unsigned long)us_read, (unsigned long)us_map);
    }
  }
  return 1;
}

// Con varios hilos, dos fallos de la misma pagina no presente se serializan en
// mm_lock: el segundo no debe volver a crear la pagina (pisaria el PTE del
// primero y los datos que el hilo ya escribio se perderian como un cero).
static int pte_already_present(struct process *proc, uint64_t addr) {
  uint64_t raw = 0;
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  return paging_get_pte_in(pml4, addr & ~0xFFFULL, &raw) && (raw & PTE_PRESENT);
}

// ---------------------------------------------------------------------------
// Resolver un fallo como demand paging (para el path de kernel).
// Devuelve 1 si resolvió, 0 si no.
// ---------------------------------------------------------------------------
static int pf_try_demand_paging(struct process *proc, uint64_t cr2,
                                uint64_t err) {
  if (!proc)
    return 0;

  mm_lock(proc);
  if (pte_already_present(proc, cr2)) {
    mm_unlock(proc);
    return 1;
  }
  int ok = try_stack_growth(proc, cr2, err) || try_heap_demand(proc, cr2);
  if (!ok) {
    vma_t *vma = vma_find(proc, cr2);
    ok = vma && try_vma_demand(proc, vma, cr2, err);
  }
  mm_unlock(proc);
  return ok;
}

// ---------------------------------------------------------------------------
// [COW] Fallo de escritura sobre una pagina presente de solo lectura.
//
// Devuelve 1 si lo resolvio (hay que reintentar la instruccion), 0 si no era
// un fallo COW (violacion real de permisos), -1 si no hay memoria.
//
// Si el frame sigue compartido (refcount > 1) copia a un frame propio; si el
// otro dueño ya salio o ya copio, basta con volver a hacer escribible el PTE.
// Se serializa con fork (que degrada los PTE del padre) usando mm_lock.
// Tambien cubre el fallo "espurio" de un TLB viejo: el PTE ya es escribible
// y solo hay que invalidar la entrada local.
// ---------------------------------------------------------------------------
// Escritura sobre una pagina de fichero compartida en un MAP_PRIVATE
// (VMA_SHARED + VMA_F_PRIVRO): se copia a una pagina propia del proceso.
// 1 resuelto, 0 no es el caso, -1 sin memoria.
static int pf_privfile_cow(struct process *proc, uint64_t cr2) {
  uint64_t page_va = cr2 & ~0xFFFULL;
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  uint64_t pte;
  mm_lock(proc);
  vma_t *vma = vma_find(proc, page_va);
  if (!vma || vma->type != VMA_SHARED || !(vma->pad & VMA_F_PRIVRO) ||
      !(vma->flags & PTE_WRITABLE) || !paging_get_pte_in(pml4, page_va, &pte) ||
      !(pte & PTE_PRESENT)) {
    mm_unlock(proc);
    return 0;
  }
  if (pte & PTE_WRITABLE) { // otro hilo ya la copio
    mm_unlock(proc);
    paging_invalidate_tlb(page_va);
    return 1;
  }
  if (!(pte & PTE_SHARED_OBJ)) {
    mm_unlock(proc);
    return 0;
  }
  uint64_t np = user_alloc_page();
  if (!np) {
    mm_unlock(proc);
    return -1;
  }
  memcpy(phys_to_virt(np), phys_to_virt(pte & PTE_FRAME), PAGE_SIZE);
  paging_map_page_in(pml4, page_va, np, vma->flags | PTE_PRESENT);
  mm_unlock(proc);
  if (proc->team_size > 1)
    paging_invalidate_tlb_global(page_va);
  else
    paging_invalidate_tlb(page_va);
  return 1;
}

static int pf_handle_cow(struct process *proc, uint64_t cr2) {
  uint64_t page_va = cr2 & ~0xFFFULL;
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  uint64_t pte;

  mm_lock(proc);
  if (!paging_get_pte_in(pml4, page_va, &pte) || !(pte & PTE_PRESENT) ||
      !(pte & PTE_USER)) {
    mm_unlock(proc);
    return 0;
  }
  if (pte & PTE_WRITABLE) {
    // Otra CPU (u otro hilo) ya resolvio este COW: TLB desfasado.
    mm_unlock(proc);
    paging_invalidate_tlb(page_va);
    return 1;
  }
  if (!(pte & PTE_COW)) {
    mm_unlock(proc);
    return 0;
  }
  // Una pagina COW solo se hace escribible si el VMA lo permite. Sin VMA
  // (region brk, pila) las paginas siempre fueron de lectura/escritura.
  vma_t *vma = vma_find(proc, page_va);
  if (vma && !(vma->flags & PTE_WRITABLE)) {
    mm_unlock(proc);
    return 0;
  }

  uint64_t old_phys = pte & PTE_FRAME;
  uint64_t keep = pte & ~(uint64_t)(PTE_FRAME | PTE_COW);

  if (!pmm_page_is_shared(old_phys)) {
    // Ultimo dueño: sin copia.
    paging_set_pte_in(pml4, page_va, keep | old_phys | PTE_WRITABLE);
    mm_unlock(proc);
    return 1;
  }

  uint64_t new_phys = user_alloc_page();
  if (!new_phys) {
    mm_unlock(proc);
    return -1;
  }
  memcpy(phys_to_virt(new_phys), phys_to_virt(old_phys), PAGE_SIZE);
  paging_set_pte_in(pml4, page_va, keep | new_phys | PTE_WRITABLE);
  mm_unlock(proc);
  // Otro hilo del proceso en otra CPU puede conservar la traduccion vieja
  // (solo lectura, al frame viejo): hay que invalidarla en todas antes de
  // soltar el frame, o podria leer un frame ya reutilizado.
  if (proc->team_size > 1)
    paging_invalidate_tlb_global(page_va);
  // Soltar nuestra referencia al frame viejo (lo libera si era la ultima).
  pmm_free_page(old_phys);
  return 1;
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
// Contador global de swap-in (para distinguir fallos mayores en el envoltorio).
// Aproximado con varias CPUs; solo alimenta ru_majflt.
static uint64_t pf_swapin_count;

extern void user_diag_stack(registers_t *regs);
static int handle_page_fault_inner(registers_t *regs) {
  uint64_t cr2 = read_cr2();
  uint64_t err = regs->error_code;

  int present = err & 0x01;
  int user = err & 0x04;
  // [DIAG] Contar #PF por PID. Solo cuando el fallo viene de userland;
  // un #PF en kernel con cr2 en user no es lo que buscamos.
  if (user) {
    process_t *p = process_current();
    if (p && p->pid < 128) {
      g_pf_per_pid[p->pid]++;
    }
  }

  // -------------------------------------------------------------------------
  // 1. Fallo en modo usuario: path clásico.
  // -------------------------------------------------------------------------
  if (user) {

    if (present) {
      // [COW] Escritura sobre pagina compartida por fork.
      if ((err & 0x02) != 0) {
        struct process *cproc = process_current();
        if (cproc) {
          int fcrc = pf_privfile_cow(cproc, cr2);
          if (fcrc > 0) {
            pf_resolved++;
            return 1;
          }
          if (fcrc < 0) {
            kill_current_process(regs, "out of memory (COW)");
            return 1;
          }
          int crc = pf_handle_cow(cproc, cr2);
          if (crc > 0) {
            pf_resolved++;
            return 1;
          }
          if (crc < 0) {
            kill_current_process(regs, "out of memory (COW)");
            return 1;
          }
        }
      }
      // [SWAP] ¿Violación de escritura sobre una página RW que kswapd
      // marcó temporalmente RO para reclaimarla?
      if ((err & 0x02) != 0) {
        struct process *proc = process_current();
        if (proc) {
          vma_t *vma = vma_find(proc, cr2);
          if (vma && (vma->flags & PTE_WRITABLE)) {
            uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
            uint64_t page_va = cr2 & ~0xFFFULL;
            uint64_t pte;
            if (paging_get_pte_in(pml4, page_va, &pte) && (pte & PTE_PRESENT) &&
                !(pte & PTE_WRITABLE)) {
              uint64_t new_pte = (pte & PTE_FRAME) | vma->flags | PTE_PRESENT;
              paging_set_pte_in(pml4, page_va, new_pte);
              pf_resolved++;
              return 1;
            }
          }
        }
      }
      // Página presente + cualquier fallo = violación de permisos.
      {
        struct process *dp = process_current();
        vma_t *dv = dp ? vma_find(dp, cr2) : NULL;
        uint64_t dpte = 0;
        if (dp)
          paging_get_pte_in((uint64_t *)phys_to_virt(dp->pml4_phys),
                            cr2 & ~0xFFFULL, &dpte);
        LOG_WARN("[PF] violacion de permisos: PID=%u rip=%p cr2=%p err=0x%lx "
                 "pte=0x%lx vma=[%p-%p) flags=0x%lx",
                 dp ? dp->pid : 0, (void *)regs->rip, (void *)cr2,
                 (unsigned long)err, (unsigned long)dpte,
                 dv ? (void *)dv->start : 0, dv ? (void *)dv->end : 0,
                 dv ? (unsigned long)dv->flags : 0UL);
      }
      signal_force_fault(SIGSEGV, 2 /* SEGV_ACCERR */, cr2, regs);
      pf_resolved++;
      return 1;
    }

    // Página NO presente.
    struct process *proc = process_current();
    if (!proc) {
      kill_current_process(regs, "no process context");
      return 1;
    }

    // [SWAP] ¿La PTE es una swap entry?
    {
      uint64_t page_va = cr2 & ~0xFFFULL;
      mm_lock(proc);
      uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
      uint64_t raw_pte;

      if (paging_get_pte_in(pml4, page_va, &raw_pte) && pte_is_swap(raw_pte)) {
        uint32_t sw_type = pte_swap_type(raw_pte);
        uint32_t sw_slot = pte_swap_offset(raw_pte);

        uint64_t new_phys = user_alloc_page();
        if (!new_phys) {
          mm_unlock(proc);
          kill_current_process(regs, "swap-in: sin memoria física");
          return 1;
        }

        __atomic_fetch_add(&pf_swapin_count, 1, __ATOMIC_RELAXED);
        if (swap_read_page(sw_type, sw_slot, new_phys) != 0) {
          pmm_free_page(new_phys);
          mm_unlock(proc);
          kill_current_process(regs, "swap-in: error de E/S");
          return 1;
        }

        vma_t *vma = vma_find(proc, page_va);
        if (!vma) {
          pmm_free_page(new_phys);
          mm_unlock(proc);
          kill_current_process(regs, "swap-in: VMA desaparecida");
          return 1;
        }
        uint64_t map_flags = vma->flags | PTE_PRESENT;

        if (paging_map_page_in(pml4, page_va, new_phys, map_flags) != 0) {
          pmm_free_page(new_phys);
          mm_unlock(proc);
          kill_current_process(regs, "swap-in: fallo al mapear");
          return 1;
        }

        swap_free_slot(sw_type, sw_slot);
        mm_unlock(proc);
        pf_resolved++;
        return 1;
      }
      mm_unlock(proc);
    }

    // Bajo mm_lock: otro hilo puede estar haciendo munmap/mmap del mismo
    // rango a la vez y el VMA dejaria de existir mientras lo usamos.
    mm_lock(proc);
    if (pte_already_present(proc, cr2)) {
      // Otro hilo ya la mapeo mientras esperabamos el cerrojo: reintentar.
      mm_unlock(proc);
      pf_resolved++;
      return 1;
    }
    if (try_stack_growth(proc, cr2, err) || try_heap_demand(proc, cr2)) {
      mm_unlock(proc);
      pf_resolved++;
      return 1;
    }

    vma_t *vma = vma_find(proc, cr2);
    if (vma) {
      if (try_vma_demand(proc, vma, cr2, err)) {
        mm_unlock(proc);
        pf_resolved++;
        return 1;
      }
      vma_t vcopy = *vma;
      mm_unlock(proc);
      vma = &vcopy;
      if (pmm_free_pages_count() < 64) {
        // Antes de matar: devolver RAM de la capa COW de la raiz (disco de paso).
        if (blkcow_reclaim(65536) > 0) {
          pf_resolved++;
          return 1;
        }
        LOG_ERR("[PF] PID=%u addr=%p: OOM (sin páginas libres ni swap)",
                proc->pid, (void *)cr2);
        kill_current_process(regs, "out of memory");
      } else {
        LOG_WARN("[PF] PID=%u rip=%p cr2=%p err=0x%lx: acceso no permitido "
                 "por el VMA [%p-%p) flags=0x%lx -> SIGSEGV",
                 proc->pid, (void *)regs->rip, (void *)cr2,
                 (unsigned long)err, (void *)vma->start, (void *)vma->end,
                 (unsigned long)vma->flags);
        LOG_WARN("[PF]   vma type=%d pad=%lx fd=%p node=%p name='%s' priv=%p off=%lx",
                 (int)vma->type, (unsigned long)vma->pad, (void *)vma->file_fd,
                 vma->file_fd ? (void *)vma->file_fd->node : NULL,
                 (vma->file_fd && vma->file_fd->node) ? vma->file_fd->node->name : "-",
                 (vma->file_fd && vma->file_fd->node) ? vma->file_fd->node->priv : NULL,
                 (unsigned long)vma->file_offset);
        signal_force_fault(SIGSEGV, 2 /* SEGV_ACCERR */, cr2, regs);
      }
      return 1;
    }
    mm_unlock(proc);

    if (cr2 >= proc->stack_guard && cr2 < proc->stack_guard + PAGE_SIZE) {
      LOG_WARN("[PF] PID=%u: desbordamiento de pila (guarda) -> SIGSEGV",
               proc->pid);
      signal_force_fault(SIGSEGV, 1 /* SEGV_MAPERR */, cr2, regs);
      return 1;
    }
    LOG_ERR("[PF] PID=%u addr=%p rip=%p cr2=%p - not in any VMA",
            proc ? proc->pid : 0, (void *)cr2, (void *)regs->rip, (void *)cr2);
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
      for (int i = 0; i < 2; i++) {
        vma_t *cv = where[i] ? vma_find(proc, where[i]) : NULL;
        if (cv && cv->file_node)
          LOG_ERR("[PF]   %s en %s+0x%lx", i ? "ret" : "rip",
                  cv->file_node->name,
                  (unsigned long)(where[i] - cv->start + cv->file_offset));
      }
    }
    user_diag_stack(regs);
    sysring_dump_current();
    signal_force_fault(SIGSEGV, 1 /* SEGV_MAPERR */, cr2, regs);
    return 1;
  }

  // -------------------------------------------------------------------------
  // 2. Fallo en modo kernel.
  // -------------------------------------------------------------------------
  if (cr2 >= USER_LIMIT) {
    return 0;
  }

  struct process *proc = process_current();

  // [COW] El kernel (copy_to_user, etc.) escribio sobre una pagina compartida
  // por fork. Con CR0.WP llega aqui como fallo de proteccion.
  if ((err & 0x03) == 0x03 && proc && proc->pml4_phys &&
      pf_privfile_cow(proc, cr2) > 0) {
    pf_resolved++;
    return 1;
  }
  if ((err & 0x03) == 0x03 && proc && proc->pml4_phys) {
    int crc = pf_handle_cow(proc, cr2);
    if (crc > 0) {
      pf_resolved++;
      return 1;
    }
    // crc < 0 (sin memoria) o 0: sigue al fixup de uaccess -> -EFAULT.
  }

  if ((err & 0x01) == 0 && pf_try_demand_paging(proc, cr2, err)) {
    pf_resolved++;
    return 1;
  }

  uint64_t fixup = uaccess_lookup_fixup(regs->rip);
  if (fixup) {
    LOG_WARN("[PF] uaccess fixup: pid=%u rip=%p cr2=%p err=%lx -> fixup=%p",
             proc ? proc->pid : 0, (void *)regs->rip, (void *)cr2, err,
             (void *)fixup);
    regs->rip = fixup;
    pf_resolved++;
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

int handle_page_fault(registers_t *regs) {
  uint64_t err = regs->error_code;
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
  uint64_t before = pf_swapin_count;
  int rc = handle_page_fault_inner(regs);
  // [RUSAGE] ru_minflt / ru_majflt (getrusage, wait4, /proc/PID/stat).
  if (rc && (err & 0x04)) {
    process_t *p = process_current();
    if (p) {
      if (pf_swapin_count != before)
        __atomic_fetch_add(&p->ru_majflt, 1, __ATOMIC_RELAXED);
      else
        __atomic_fetch_add(&p->ru_minflt, 1, __ATOMIC_RELAXED);
    }
  }
  return rc;
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
void pf_init(void) {
  pf_resolved = 0;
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

// ---------------------------------------------------------------------------
// vma_unmap_range — primitiva común de munmap y mmap(MAP_FIXED).
//
// Libera todos los VMAs (y sus páginas físicas) que se solapen con
// [start, end). start y end deben estar alineados a página.
//
// Devuelve:
//   >= 0  número de VMAs tocados (0 si el rango estaba libre, que NO
//         es error: MAP_FIXED sobre hueco es lo normal).
//   < 0   -ENOMEM si falla el split de un VMA (nada se modifica).
// ---------------------------------------------------------------------------
// Marcos a liberar tras invalidar el TLB de TODAS las CPUs: otro hilo del
// proceso puede conservar la traduccion y escribir en un marco ya liberado y
// reasignado (V8/Electron descartan y desmapean memoria con otros hilos vivos).
typedef struct {
  uint64_t p[64];
  int n;
} free_batch_t;

static void fb_flush(struct process *proc, free_batch_t *fb) {
  if (!fb->n)
    return;
  if (proc->team_size > 1 || proc != process_current())
    paging_invalidate_tlb_global(0);
  while (fb->n)
    pmm_free_page(fb->p[--fb->n]);
}

static void fb_add(struct process *proc, free_batch_t *fb, uint64_t phys) {
  fb->p[fb->n++] = phys;
  if (fb->n == 64)
    fb_flush(proc, fb);
}

int64_t vma_unmap_range(struct process *proc, uint64_t start, uint64_t end) {
  if (!proc || start >= end)
    return -EINVAL;
  if (start >= USER_LIMIT || end > USER_LIMIT)
    return -EINVAL;

  vma_t *new_vmas = NULL;
  vma_t **new_vmas_tail = &new_vmas;
  for (vma_t *v = proc->vma_list; v; v = v->next) {
    if (v->end <= start || v->start >= end)
      continue;
    if (start > v->start && end < v->end) {
      vma_t *right = (vma_t *)kzalloc(sizeof(vma_t));
      if (!right) {
        while (new_vmas) {
          vma_t *next = new_vmas->next;
          vma_release_backing(new_vmas);
          kfree(new_vmas);
          new_vmas = next;
        }
        return -ENOMEM;
      }
      right->start = end;
      right->end = v->end;
      right->flags = v->flags;
      right->type = v->type;
      right->pad = v->pad;
      right->next = NULL;
      vma_inherit_backing(right, v, end - v->start);
      *new_vmas_tail = right;
      new_vmas_tail = &right->next;
    }
  }

  int touched = 0;
  vma_t **pp = &proc->vma_list;
  while (*pp) {
    vma_t *v = *pp;
    if (v->end <= start || v->start >= end) {
      pp = &v->next;
      continue;
    }

    uint64_t unmap_start = start > v->start ? start : v->start;
    uint64_t unmap_end = end < v->end ? end : v->end;

    free_batch_t fb = {.n = 0};
    int shared = 0;
    for (uint64_t p = unmap_start; p < unmap_end; p += PAGE_SIZE) {
      uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);

      uint64_t raw;
      if (paging_get_pte_in(pml4, p, &raw) && pte_is_swap(raw)) {
        swap_free_slot(pte_swap_type(raw), pte_swap_offset(raw));
        paging_set_pte_in(pml4, p, 0);
        continue;
      }

      uint64_t phys = paging_get_phys_in(pml4, p);
      if (phys) {
        uint64_t praw = 0;
        paging_get_pte_in(pml4, p, &praw);
        paging_unmap_page_in(pml4, p);
        // [FASE 4.3] No liberar física de VMA_MMIO (BAR PCI)
        if (v->type != VMA_MMIO && v->type != VMA_SHARED && v->type != VMA_DEV)
          fb_add(proc, &fb, phys);
        // MAP_PRIVATE de fichero: las copias propias (COW) si son del proceso.
        else if (v->type == VMA_SHARED && (v->pad & VMA_F_PRIVRO) &&
                 !(praw & (PTE_SPECIAL | PTE_SHARED_OBJ)))
          fb_add(proc, &fb, phys);
        else
          shared = 1;
      }
    }
    fb_flush(proc, &fb);
    // Paginas ajenas (fichero compartido, driver): no se liberan aqui, pero al
    // soltar el VMA puede hacerlo su dueño. Antes, ningun otro hilo debe
    // conservar la traduccion, o escribiria en memoria ya reasignada.
    if (shared && (proc->team_size > 1 || proc != process_current()))
      paging_invalidate_tlb_global(0);

    if (start <= v->start && end >= v->end) {
      *pp = v->next;
      if (proc->vma_cache == v)
        proc->vma_cache = NULL;
      vma_release_backing(v);
      kfree(v);
      touched++;
      continue;
    }
    if (start <= v->start) {
      if (v->file_fd)
        v->file_offset += (end - v->start);
      v->start = end;
      touched++;
      pp = &v->next;
      continue;
    }
    if (end >= v->end) {
      v->end = start;
      touched++;
      pp = &v->next;
      continue;
    }
    vma_t *right = new_vmas;
    new_vmas = new_vmas->next;
    right->next = v->next;
    v->end = start;
    v->next = right;
    if (vma_dev_inherit(right, v, proc) != 0)
      LOG_WARN("[PF] vm_ops->open fallo al dividir un VMA_DEV");
    touched++;
    pp = &right->next;
  }

  while (new_vmas) {
    vma_t *next = new_vmas->next;
    vma_release_backing(new_vmas);
    kfree(new_vmas);
    new_vmas = next;
  }
  return touched;
}

// ---------------------------------------------------------------------------
// munmap(addr, length)
//
// Linux devuelve 0 siempre que la operación sea válida, incluso si el
// rango no tenía nada mapeado. La versión anterior devolvía -1 en ese
// caso: incorrecto y rompía el patrón "reserva con mmap, libera
// parcialmente" que usa musl al final de algunas rutas.
// ---------------------------------------------------------------------------
// [MM] Todas las operaciones sobre el espacio de direcciones se serializan
// con mm_lock (reentrante): sin esto, dos hilos haciendo mmap/munmap a la vez
// corrompian la lista de VMAs y next_mmap_addr (Wine: fallos "not in any VMA").
static int64_t sys_munmap_nolock(struct process *proc, uint64_t addr, uint64_t length);
static int64_t sys_mprotect_nolock(struct process *proc, uint64_t addr, uint64_t length, uint64_t prot);
static int64_t sys_mmap_nolock(struct process *proc, uint64_t addr, uint64_t length, uint64_t prot, uint64_t flags, int fd, uint64_t offset);
static int64_t sys_mremap_nolock(struct process *proc, uint64_t old_addr, uint64_t old_size, uint64_t new_size, uint64_t flags, uint64_t new_addr);
static int64_t sys_madvise_nolock(struct process *proc, uint64_t addr, uint64_t len, uint64_t advice);

static int64_t sys_munmap_nolock(struct process *proc, uint64_t addr, uint64_t length) {
  if (!proc || length == 0)
    return -EINVAL;
  if (length > UINT64_MAX - 0xFFFULL)
    return -EINVAL;

  addr &= ~0xFFFULL;
  length = (length + 0xFFFULL) & ~0xFFFULL;
  if (addr >= USER_LIMIT || length > USER_LIMIT - addr)
    return -EINVAL;

  int64_t r = vma_unmap_range(proc, addr, addr + length);
  if (r < 0)
    return r;
  return 0;
}

// ---------------------------------------------------------------------------
// [4.3] mprotect.
//
// 1. Alinea addr/len.
// 2. Traduce PROT_* a flags PTE.
// 3. Recorre los VMAs que solapan [addr, end):
//      - completamente dentro → cambia flags
//      - solapa izquierda (v->start < addr < v->end ≤ end) → split,
//        derecha [addr, v->end) con nuevos flags
//      - solapa derecha (v->start ≥ addr, v->end > end) → split,
//        izquierda [v->start, end) con nuevos flags
//      - cubre rango entero → split en 3
// 4. Para cada página presente en [addr, end), actualiza la PTE.
// 5. TLB shootdown de cada página tocada.
//
// No crea páginas nuevas. Las páginas no presentes se demand-page-arán
// con los flags del VMA cuando se toquen.
// ---------------------------------------------------------------------------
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

  // [DIAG] Cronómetro TSC para ver si mprotect es el culpable del
  // TICK-GAP de 1.4 s con IF=0.
  uint32_t _lo, _hi;
  __asm__ volatile("rdtsc" : "=a"(_lo), "=d"(_hi));
  uint64_t _t0 = ((uint64_t)_hi << 32) | _lo;

  uint64_t new_flags = PTE_PRESENT;
  if (prot & (MMAP_PROT_READ | MMAP_PROT_WRITE | MMAP_PROT_EXEC))
    new_flags |= PTE_USER;
  if (prot & MMAP_PROT_WRITE)
    new_flags |= PTE_WRITABLE;
  if (!(prot & MMAP_PROT_EXEC))
    new_flags |= PTE_NX;

  int need = 0;
  for (vma_t *v = proc->vma_list; v; v = v->next) {
    if (v->end <= addr || v->start >= end)
      continue;
    if (addr > v->start && end < v->end)
      need += 2;
    else if (addr > v->start || end < v->end)
      need += 1;
  }

  vma_t *pool = NULL;
  for (int i = 0; i < need; i++) {
    vma_t *p = (vma_t *)kzalloc(sizeof(vma_t));
    if (!p) {
      while (pool) {
        vma_t *n = pool->next;
        kfree(pool);
        pool = n;
      }
      return -ENOMEM;
    }
    p->next = pool;
    pool = p;
  }

  vma_t **pp = &proc->vma_list;
  while (*pp) {
    vma_t *v = *pp;
    if (v->end <= addr || v->start >= end) {
      pp = &v->next;
      continue;
    }

    int left_cov = (v->start >= addr);
    int right_cov = (v->end <= end);

    if (left_cov && right_cov) {
      v->flags = new_flags;
      pp = &v->next;
    } else if (left_cov) {
      vma_t *right = pool;
      pool = pool->next;
      right->start = end;
      right->end = v->end;
      right->flags = v->flags;
      right->type = v->type;
      right->pad = v->pad;
      right->next = v->next;
      vma_inherit_backing(right, v, end - v->start);
      vma_dev_inherit(right, v, proc);

      v->end = end;
      v->flags = new_flags;
      v->next = right;
      pp = &right->next;
    } else if (right_cov) {
      vma_t *mid = pool;
      pool = pool->next;
      mid->start = addr;
      mid->end = v->end;
      mid->flags = new_flags;
      mid->type = v->type;
      mid->pad = v->pad;
      mid->next = v->next;
      vma_inherit_backing(mid, v, addr - v->start);
      vma_dev_inherit(mid, v, proc);

      v->end = addr;
      v->next = mid;
      pp = &mid->next;
    } else {
      vma_t *mid = pool;
      pool = pool->next;
      vma_t *right = pool;
      pool = pool->next;

      mid->start = addr;
      mid->end = end;
      mid->flags = new_flags;
      mid->type = v->type;
      mid->pad = v->pad;
      mid->next = right;
      vma_inherit_backing(mid, v, addr - v->start);
      vma_dev_inherit(mid, v, proc);

      right->start = end;
      right->end = v->end;
      right->flags = v->flags;
      right->type = v->type;
      right->pad = v->pad;
      right->next = v->next;
      vma_inherit_backing(right, v, end - v->start);
      vma_dev_inherit(right, v, proc);

      v->end = addr;
      v->next = mid;
      pp = &right->next;
    }
  }

  while (pool) {
    vma_t *n = pool->next;
    kfree(pool);
    pool = n;
  }

  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  int multi = (proc->team_size > 1);
  int need_global = 0; // un solo shootdown al final, no uno por pagina
  for (uint64_t p = addr; p < end; p += PAGE_SIZE) {
    uint64_t phys = paging_get_phys_in(pml4, p);
    uint64_t raw = 0;
    if (phys && paging_get_pte_in(pml4, p, &raw) && (raw & PTE_PRESENT)) {
      // Conservar lo que no es permiso: paginas compartidas o del driver
      // (PTE_SPECIAL/PTE_SHARED_OBJ, que exit y fork miran) y la cache.
      uint64_t keep = raw & (PTE_SPECIAL | PTE_SHARED_OBJ | PTE_NOCACHE |
                             PTE_WRITETHRU | PTE_COW);
      uint64_t pflags = new_flags | keep;
      // [COW] Una pagina aun compartida por fork no puede volverse
      // escribible aqui: la primera escritura la copiara en pf_handle_cow.
      if (raw & PTE_COW)
        pflags &= ~(uint64_t)PTE_WRITABLE;
      // Pagina del fichero en un MAP_PRIVATE: sigue de solo lectura, la
      // primera escritura la copia (pf_privfile_cow).
      if ((raw & PTE_SHARED_OBJ) && (pflags & PTE_WRITABLE)) {
        vma_t *fv = vma_find(proc, p);
        if (fv && fv->type == VMA_SHARED && (fv->pad & VMA_F_PRIVRO))
          pflags &= ~(uint64_t)PTE_WRITABLE;
      }
      paging_map_page_in(pml4, p, raw & PTE_FRAME, pflags);
      if (multi)
        need_global = 1;
      else
        paging_invalidate_tlb(p);
    }
  }
  // Cada shootdown espera el ack de todas las CPUs; con 4 paginas o menos se
  // invalida cada una, con mas basta un flush completo (una sola ronda).
  if (need_global) {
    if ((end - addr) / PAGE_SIZE <= 4) {
      for (uint64_t p = addr; p < end; p += PAGE_SIZE)
        paging_invalidate_tlb_global(p);
    } else {
      paging_invalidate_tlb_global(0);
    }
  }

  // [DIAG] Reportar si mprotect tardó >5 ms.
  {
    uint32_t _lo2, _hi2;
    __asm__ volatile("rdtsc" : "=a"(_lo2), "=d"(_hi2));
    uint64_t _t1 = ((uint64_t)_hi2 << 32) | _lo2;
    uint64_t _freq = klog_get_tsc_freq();
    if (_freq) {
      uint64_t _us = (_t1 - _t0) * 1000000ULL / _freq;
      if (_us > 5000) {
        LOG_WARN("[MPROTECT-SLOW] pid=%u [%p,%p) %lu paginas en %lu us",
                 proc->pid, (void *)addr, (void *)end,
                 (unsigned long)((end - addr) / PAGE_SIZE), (unsigned long)_us);
      }
    }
  }

  return 0;
}

// ---------------------------------------------------------------------------
// mmap(addr, length, prot, flags, fd, offset)
//
// Soporta mapeos anónimos y file-backed.
//
//   is_anon  = flags & MAP_ANONYMOUS != 0   → VMA_ANON
//   is_file  = !is_anon && fd >= 0          → VMA_FILE
//
// [3.5] File-backed: el VMA guarda el file_descriptor_t (con ref_count++)
// y el offset dentro del fichero. El demand pager lee la página del
// inodo cuando ocurre el #PF.
//
// MAP_SHARED file-backed requiere writeback; devolvemos -ENODEV hasta
// que exista esa infraestructura. Solo MAP_PRIVATE por ahora.
// ---------------------------------------------------------------------------
#define MMAP_MAP_FIXED_NOREPLACE 0x100000ULL

static int64_t sys_mmap_nolock(struct process *proc, uint64_t addr, uint64_t length,
                 uint64_t prot, uint64_t flags, int fd, uint64_t offset) {
  if (!proc || length == 0)
    return -EINVAL;

  int is_anon = (flags & MMAP_MAP_ANONYMOUS) != 0;
  int is_file = !is_anon && fd >= 0;

  if (!is_anon && !is_file)
    return -EINVAL;
  if (length > UINT64_MAX - 0xFFFULL)
    return -EINVAL;
  uint64_t len = (length + 0xFFFULL) & ~0xFFFULL;
  if (len == 0)
    return -EINVAL;

  uint64_t pte_flags = PTE_USER | PTE_PRESENT;
  if (prot & MMAP_PROT_WRITE)
    pte_flags |= PTE_WRITABLE;
  if (!(prot & MMAP_PROT_EXEC))
    pte_flags |= PTE_NX;

  int is_fixed = (flags & MMAP_MAP_FIXED) != 0;
  int is_noreplace = (flags & MMAP_MAP_FIXED_NOREPLACE) != 0;
  uint64_t base;

  if (is_fixed || is_noreplace) {
    if ((addr & 0xFFFULL) != 0)
      return -EINVAL;
    if (addr >= USER_LIMIT || len > USER_LIMIT - addr)
      return -EINVAL;
    // vm.mmap_min_addr: sin mapear la pagina 0 (explotacion de NULL-deref).
    if (addr < g_mmap_min_addr && !capable(CAP_SYS_RAWIO))
      return -EPERM;
    if (is_noreplace) {
      vma_t *v = proc->vma_list;
      while (v) {
        if (addr < v->end && addr + len > v->start)
          return -EEXIST;
        v = v->next;
      }
    } else {
      int64_t ur = vma_unmap_range(proc, addr, addr + len);
      if (ur < 0)
        return ur;
    }
    base = addr;
  } else {
    base = 0;
    if (addr != 0) {
      uint64_t hint = addr & ~0xFFFULL;
      if (hint >= g_mmap_min_addr && hint < USER_LIMIT &&
          len <= USER_LIMIT - hint) {
        uint64_t hint_end = hint + len;
        vma_t *v = proc->vma_list;
        int collision = 0;
        while (v) {
          if (hint < v->end && hint_end > v->start) {
            collision = 1;
            break;
          }
          v = v->next;
        }
        if (!collision)
          base = hint;
      }
    }
    if (base == 0) {
      uint64_t next = proc->next_mmap_addr;
      int low32 = (flags & 0x40) != 0; // MAP_32BIT: por debajo de 2 GiB
      if (low32)
        next = 0x0000000040000000ULL;
      else if (next < 0x0000000040000000ULL)
        next = 0x00007e0000000000ULL;
      uint64_t candidate = (next + 0xFFFULL) & ~0xFFFULL;
      // Saltar los VMAs que ya ocupen el hueco (mapeos con hint, MAP_FIXED,
      // mremap...): la lista esta ordenada por direccion creciente.
      for (int retry = 0; retry < 4096; retry++) {
        vma_t *hit = NULL;
        for (vma_t *v = proc->vma_list; v; v = v->next) {
          if (candidate < v->end && candidate + len > v->start) {
            hit = v;
            break;
          }
        }
        if (!hit)
          break;
        candidate = (hit->end + 0xFFFULL) & ~0xFFFULL;
      }
      uint64_t end = candidate + len;
      int bumped = 1;
      if (end < candidate || end > 0x00007F0000000000ULL ||
          (low32 && end > 0x0000000080000000ULL)) {
        if (low32)
          return -ENOMEM;
        // Ventana agotada (el bump nunca reutiliza huecos liberados, y V8/
        // Electron reserva y recorta bloques de GiB): primer hueco libre en
        // la ventana y, si no, en la zona baja 0x1000_0000_0000..0x5000_0000_0000
        // (libre: el PIE esta en 0x5555... y la pila en 0x7fff...).
        static const uint64_t rng[2][2] = {
            {0x00007e0000000000ULL, 0x00007F0000000000ULL},
            {0x0000100000000000ULL, 0x0000500000000000ULL}};
        uint64_t found = 0;
        for (int r = 0; r < 2 && !found; r++) {
          uint64_t c = rng[r][0];
          for (vma_t *v = proc->vma_list; v && !found; v = v->next) {
            if (v->end <= c)
              continue;
            if (v->start >= rng[r][1])
              break;
            if (v->start >= c && v->start - c >= len)
              found = c;
            else
              c = (v->end + 0xFFFULL) & ~0xFFFULL;
          }
          if (!found && rng[r][1] > c && rng[r][1] - c >= len)
            found = c;
        }
        if (!found)
          return -ENOMEM;
        candidate = found;
        bumped = 0;
      }
      base = candidate;
      if (!low32 && bumped)
        proc->next_mmap_addr = candidate + len;
    }
  }

  if (is_anon && (flags & MMAP_MAP_SHARED)) {
    // MAP_SHARED|MAP_ANONYMOUS: memoria que fork comparte (no COW). Va sobre
    // un memfd interno, como shmat (sysvshm.c), y hereda su MAP_SHARED.
    file_descriptor_t *mf = memfd_new_kernel("dev/zero", len);
    if (!mf)
      return -ENOMEM;
    int tfd = vfs_fd_install_ref(proc, mf, 1);
    if (tfd < 0) {
      vfs_fd_put_ref(mf);
      return tfd;
    }
    int64_t r = sys_mmap(proc, base, len, prot,
                         (flags & ~(uint64_t)(MMAP_MAP_ANONYMOUS |
                                              MMAP_MAP_FIXED_NOREPLACE)) |
                             MMAP_MAP_FIXED,
                         tfd, 0);
    vfs_close_for_proc(proc, tfd);
    return r;
  }
  if (is_anon) {
    vma_t *v = vma_create(proc, base, base + len, pte_flags, VMA_ANON);
    if (!v)
      return -ENOMEM;
  } else {
    if (fd < 0 || fd >= MAX_PROCESS_FDS || !proc->fds[fd])
      return -EBADF;
    file_descriptor_t *f = proc->fds[fd];
    // Un char device solo se mapea si lo soporta de verdad (DRM: dumb
    // buffers por get_page); el resto de char devices siguen siendo -EINVAL.
    bool chr_mappable = f->node && (f->node->flags & VFS_CHARDEVICE) &&
                        f->node->ops &&
                        (f->node->ops->get_page || f->node->ops->mmap_dev);
    if (!f->node || (!(f->node->flags & VFS_FILE) && !chr_mappable))
      return -EINVAL;

    if (f->node->ops && f->node->ops->mmap_dev) { // [LinuxKPI L4]
      if (offset & 0xFFFULL)
        return -EINVAL;
      vma_t *v = vma_create_file(proc, base, base + len, pte_flags, f, offset);
      if (!v)
        return -ENOMEM;
      v->type = VMA_DEV;
      v->dev_proc = proc;
      int rc = f->node->ops->mmap_dev(f, proc, v, prot, flags);
      if (rc != 0) {
        v->dev_ops = NULL; // el driver no lo acepto: sin close
        vma_unmap_range(proc, base, base + len);
        return rc;
      }
      return (int64_t)base;
    }

    if (f->node->ops && f->node->ops->mmap) {
      vma_t *v = vma_create(proc, base, base + len, pte_flags, VMA_MMIO);
      if (!v)
        return -ENOMEM;

      int rc = f->node->ops->mmap(f->node, proc, base, len,
                                   prot, flags, offset);
      if (rc != 0) {
        vma_unmap_range(proc, base, base + len);
        return rc;
      }
      return (int64_t)base;
    }

    if ((flags & MMAP_MAP_SHARED) && f->node->ops && f->node->ops->get_page) {
      if (offset & 0xFFFULL)
        return -EINVAL;
      // ext2: MAP_SHARED + PROT_WRITE exige el fichero abierto en O_RDWR y un
      // montaje escribible (como Linux); si no, EACCES.
      // tarfs (el initrd) es de solo lectura y sus paginas son el propio
      // initrd: nunca escribibles; se mapea como MAP_PRIVATE (identico al
      // leer, y un mprotect posterior a escritura copia en vez de escribir
      // en el initrd).
      int tarfs = f->node->fs && f->node->fs->name &&
                  strcmp(f->node->fs->name, "tarfs") == 0;
      if (tarfs && (prot & MMAP_PROT_WRITE))
        return -EACCES;
      if ((prot & MMAP_PROT_WRITE) && f->node->fs && f->node->fs->name &&
          strcmp(f->node->fs->name, "ext2") == 0 &&
          ((f->flags & 3) != O_RDWR ||
           (vfs_mount_flags(f->node->name) & VFS_MS_RDONLY)))
        return -EACCES;
      vma_t *v = vma_create_file(proc, base, base + len, pte_flags, f, offset);
      if (!v)
        return -ENOMEM;
      v->type = VMA_SHARED;
      if (tarfs)
        v->pad = VMA_F_PRIVRO;
      else if (f->node->fs && f->node->fs->name &&
               strcmp(f->node->fs->name, "ext2") == 0)
        ext2_mmap_shared_note(f->node);
      return (int64_t)base;
    }
    // MAP_PRIVATE de fichero con get_page (tmpfs/memfd/ext2): comparte las
    // paginas del fichero (como la page cache de Linux) y copia al escribir.
    // Asi ve lo que otro proceso escribe despues: Wine mapea asi la memoria
    // de sesion de wineserver (vistas PAGE_READONLY; con una copia al primer
    // fallo los clientes leian objetos viejos, "Session object id doesn't
    // match"). Con la raiz en ext2, ademas, cada biblioteca (libc, Mesa, las
    // DLL de Wine...) esta una sola vez en memoria para todos los procesos y
    // solo el primero la lee del disco.
    if (!(flags & MMAP_MAP_SHARED) &&
        (f->node->flags & VFS_FILE) && f->node->ops && f->node->ops->get_page &&
        !(offset & 0xFFFULL)) {
      vma_t *v = vma_create_file(proc, base, base + len, pte_flags, f, offset);
      if (!v)
        return -ENOMEM;
      v->type = VMA_SHARED;
      v->pad = VMA_F_PRIVRO;
      if ((prot & MMAP_PROT_EXEC) && len >= (4ull << 20) && f->node->fs &&
          f->node->fs->name && strcmp(f->node->fs->name, "ext2") == 0)
        ext2_warm_mapping(f->node, offset, len); // precarga asincrona
      return (int64_t)base;
    }
    // MAP_SHARED escribible sobre un FS sin get_page no se puede honrar. De
    // solo lectura es indistinguible de MAP_PRIVATE (xkbcommon lo usa para
    // leer sus reglas), asi que se trata como tal.
    if ((flags & MMAP_MAP_SHARED) && (prot & MMAP_PROT_WRITE))
      return -ENODEV;
    if (!f->node->ops || !f->node->ops->read)
      return -EINVAL;
    if (offset & 0xFFFULL)
      return -EINVAL;
    vma_t *v = vma_create_file(proc, base, base + len, pte_flags, f, offset);
    if (!v)
      return -ENOMEM;
  }
  return (int64_t)base;
}

// ---------------------------------------------------------------------------
// [B] mremap. Musl lo usa en realloc() de bloques mmap'd.
//
//   mremap(old_addr, old_size, new_size, flags, new_addr)
//
// Flags Linux: MREMAP_MAYMOVE=1, MREMAP_FIXED=2, MREMAP_DONTUNMAP=4.
// MREMAP_FIXED exige new_addr alineado y libre → lo rechazamos con
// EINVAL hasta que alguien lo necesite.
// ---------------------------------------------------------------------------
#define MREMAP_MAYMOVE 1
#define MREMAP_FIXED 2

static int64_t sys_mremap_nolock(struct process *proc, uint64_t old_addr, uint64_t old_size,
                   uint64_t new_size, uint64_t flags, uint64_t new_addr) {
  if (!proc || old_size == 0)
    return -EINVAL;
  if (flags & MREMAP_FIXED)
    return -EINVAL; // no soportado
  if (old_addr & 0xFFF)
    return -EINVAL;

  old_size = (old_size + 0xFFF) & ~0xFFF;
  new_size = (new_size + 0xFFF) & ~0xFFF;

  // Linux: new_size == 0 equivale a munmap(old_addr, old_size).
  if (new_size == 0) {
    (void)sys_munmap(proc, old_addr, old_size);
    return -EINVAL;
  }
  if (old_addr >= USER_LIMIT || old_size > USER_LIMIT - old_addr)
    return -EINVAL;
  if (new_size > USER_LIMIT - old_addr)
    return -ENOMEM;

  vma_t *v = vma_find(proc, old_addr);
  if (!v || old_addr + old_size > v->end)
    return -EFAULT;

  if (new_size == old_size)
    return (int64_t)old_addr;

  // --- Shrink: recortar la cola del VMA ---
  if (new_size < old_size) {
    (void)vma_unmap_range(proc, old_addr + new_size, old_addr + old_size);
    return (int64_t)old_addr;
  }

  // Como Linux con VM_PFNMAP/VM_DONTEXPAND: un mapeo de dispositivo no crece.
  if (v->type == VMA_DEV || v->type == VMA_MMIO)
    return -EFAULT;

  // --- Grow: ¿hay hueco contiguo detrás? ---
  uint64_t new_end = old_addr + new_size;
  int can_extend = 1;
  for (vma_t *q = proc->vma_list; q; q = q->next) {
    if (q == v)
      continue;
    // Colisión si [v->end, new_end) intersecta [q->start, q->end).
    if (q->end > v->end && q->start < new_end) {
      can_extend = 0;
      break;
    }
  }
  if (can_extend) {
    // Extender in-place. Los PTEs nuevos los demanda el PF handler.
    v->end = new_end;
    return (int64_t)old_addr;
  }

  // --- Move + copy: mmap anónimo nuevo, memcpy, munmap viejo ---
  if (!(flags & MREMAP_MAYMOVE))
    return -ENOMEM;

  // Solo se sabe mover VMAs anonimos y respaldados por fichero.
  if (v->type != VMA_ANON && v->type != VMA_FILE && v->type != VMA_SHARED)
    return -ENOMEM;

  int prot = MMAP_PROT_READ;
  if (v->flags & PTE_WRITABLE)
    prot |= MMAP_PROT_WRITE;

  int64_t dst = sys_mmap(proc, 0, new_size, prot,
                         MMAP_MAP_PRIVATE | MMAP_MAP_ANONYMOUS, -1, 0);
  if (dst < 0)
    return dst;

  // [mremap] El VMA nuevo hereda tipo, flags y respaldo del viejo (antes era
  // siempre anonimo: un MAP_SHARED de fichero, como el pkgcache.bin de apt,
  // perdia su fichero y los datos al crecer).
  vma_t *nv = vma_find(proc, (uint64_t)dst);
  if (!nv) {
    (void)sys_munmap(proc, (uint64_t)dst, new_size);
    return -ENOMEM;
  }
  nv->type = v->type;
  nv->pad = v->pad;
  nv->flags = v->flags;
  vma_inherit_backing(nv, v, old_addr - v->start);

  // Mover los PTE (presentes y de swap) en vez de copiar paginas: antes solo
  // se copiaba lo que ya estaba mapeado en el destino (nada: es por demanda),
  // asi que el contenido se perdia. Las paginas no presentes se vuelven a
  // pedir por demanda al VMA nuevo (fichero) o salen a cero (anonimo).
  uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
  for (uint64_t off = 0; off < old_size; off += PAGE_SIZE) {
    uint64_t raw = 0;
    if (!paging_get_pte_in(pml4, old_addr + off, &raw) || raw == 0)
      continue;
    if (pte_is_swap(raw)) {
      if (paging_set_pte_in(pml4, (uint64_t)dst + off, raw) != 0) {
        swap_free_slot(pte_swap_type(raw), pte_swap_offset(raw));
        LOG_WARN("[MREMAP] pid=%u: pagina en swap perdida en %p", proc->pid,
                 (void *)(old_addr + off));
      }
      paging_set_pte_in(pml4, old_addr + off, 0);
      continue;
    }
    if (!(raw & PTE_PRESENT))
      continue;
    paging_map_page_in(pml4, (uint64_t)dst + off, raw & PTE_FRAME,
                       raw & ~(uint64_t)PTE_FRAME);
    paging_set_pte_in(pml4, old_addr + off, 0);
  }
  paging_invalidate_tlb_global(0);

  // Los PTE ya estan vacios: munmap solo retira el VMA viejo y su respaldo.
  (void)sys_munmap(proc, old_addr, old_size);
  return dst;
}

// ---------------------------------------------------------------------------
// [A.2] madvise(2).
//
// Los hints (NORMAL/RANDOM/SEQUENTIAL/WILLNEED) son no-ops: no cambian
// el comportamiento visible para el usuario en un SO sin readahead ni
// swap predictivo.
//
// MADV_DONTDUMP/MADV_DODUMP: no tenemos core dumps → no-op.
//
// MADV_DONTNEED y MADV_FREE: liberamos la página física y desmapeamos
// el PTE. La próxima falta:
//   - VMA_ANON/STACK → alloc_user_page_zeroed() en try_vma_demand.
//   - VMA_FILE      → file->node->ops->read() en try_vma_demand.
//
// Con una salvedad: páginas que NO están dentro de ningún VMA (la
// región brk que glibc gestiona con sbrk) NO se tocan. Si las
// liberásemos, la siguiente escritura dispararía un #PF que el
// handler no sabe resolver (no hay VMA) y mataría el proceso.
//
// MADV_FREE es semánticamente "libera cuando haga falta". Como no
// tenemos presión de memoria diferida, lo tratamos igual que
// DONTNEED. El observable (próximo acceso da 0 o re-lee) es idéntico.
// ---------------------------------------------------------------------------
static int64_t sys_madvise_nolock(struct process *proc, uint64_t addr, uint64_t len,
                    uint64_t advice) {
  if (!proc)
    return -EINVAL;

  if (len == 0)
    return 0;

  if (addr > UINT64_MAX - len)
    return -EINVAL;
  uint64_t start = addr & ~0xFFFULL;
  uint64_t end = (addr + len + 0xFFFULL) & ~0xFFFULL;
  if (end < start)
    return -EINVAL;
  if (start >= USER_LIMIT || end > USER_LIMIT)
    return -EINVAL;

  switch (advice) {
  case MADV_NORMAL:
  case MADV_RANDOM:
  case MADV_SEQUENTIAL:
  case MADV_WILLNEED:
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
  case 22: // MADV_POPULATE_READ
  case 23: // MADV_POPULATE_WRITE
    return 0;

  case MADV_DONTNEED:
  case MADV_FREE: {
    uint64_t *pml4 = (uint64_t *)phys_to_virt(proc->pml4_phys);
    uint64_t freed = 0, skipped = 0;
    int shared = 0;
    // Como Linux: MADV_FREE solo vale para memoria anonima, y ninguno de los
    // dos para mapeos de dispositivo.
    for (vma_t *v = proc->vma_list; v; v = v->next) {
      if (v->end <= start || v->start >= end)
        continue;
      if (v->type == VMA_DEV || v->type == VMA_MMIO ||
          (v->type == VMA_SHARED && advice == MADV_FREE))
        return -EINVAL;
    }
    // Los marcos se liberan en lotes DESPUES de invalidar el TLB de todas las
    // CPUs: otro hilo del proceso (V8/Electron descarta paginas con
    // MADV_DONTNEED mientras otros hilos corren) podia seguir escribiendo en un
    // marco ya liberado y reasignado -> corrupcion del heap.
    free_batch_t fb = {.n = 0};
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
      // Páginas fuera de VMA (brk, principalmente): intocables.
      if (!vma_find(proc, p)) {
        skipped++;
        continue;
      }

      uint64_t raw;
      if (paging_get_pte_in(pml4, p, &raw) && pte_is_swap(raw)) {
        swap_free_slot(pte_swap_type(raw), pte_swap_offset(raw));
        paging_set_pte_in(pml4, p, 0);
        freed++;
        continue;
      }
      uint64_t phys = paging_get_phys_in(pml4, p);
      if (phys) {
        uint64_t praw = 0;
        paging_get_pte_in(pml4, p, &praw);
        paging_unmap_page_in(pml4, p);
        // La pagina de un fichero compartido (/dev/shm, memfd) es del fichero:
        // solo se quita del mapeo. Liberarla aqui la entregaba a otro proceso
        // mientras el fichero la seguia usando (PulseAudio la "aspira" asi).
        if (praw & (PTE_SPECIAL | PTE_SHARED_OBJ)) {
          shared = 1;
          continue;
        }
        fb_add(proc, &fb, phys);
        freed++;
      }
    }
    fb_flush(proc, &fb);
    if (shared && (proc->team_size > 1 || proc != process_current()))
      paging_invalidate_tlb_global(0);
    LOG_TRACE("[MADV] pid=%u [%p,%p) advice=%lu free=%lu skip=%lu", proc->pid,
              (void *)start, (void *)end, (unsigned long)advice,
              (unsigned long)freed, (unsigned long)skipped);
    return 0;
  }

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
  if (had) {
    if (vma->dev_proc->team_size > 1 || vma->dev_proc != process_current())
      paging_invalidate_tlb_global(addr);
    else
      paging_invalidate_tlb(addr);
  }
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
  uint64_t *pml4 = (uint64_t *)phys_to_virt(vma->dev_proc->pml4_phys);
  flight_rec("devzap", start, end, vma->dev_proc->pid);
  int any = 0;
  for (uint64_t p = start & ~0xFFFULL; p < end; p += PAGE_SIZE)
    if (paging_unmap_page_in(pml4, p) == 0)
      any = 1;
  // Otro hilo del proceso (u otro proceso, si zapea el driver) puede tener
  // la traduccion en su TLB.
  if (any)
    paging_invalidate_tlb_global(0);
}

int64_t sys_munmap(struct process *proc, uint64_t addr, uint64_t length) {
  if (!proc)
    return -EINVAL;
  mm_lock(proc);
  int64_t r = sys_munmap_nolock(proc, addr, length);
  mm_unlock(proc);
  return r;
}

int64_t sys_mprotect(struct process *proc, uint64_t addr, uint64_t length, uint64_t prot) {
  if (!proc)
    return -EINVAL;
  mm_lock(proc);
  int64_t r = sys_mprotect_nolock(proc, addr, length, prot);
  mm_unlock(proc);
  return r;
}

int64_t sys_mmap(struct process *proc, uint64_t addr, uint64_t length, uint64_t prot, uint64_t flags, int fd, uint64_t offset) {
  if (!proc)
    return -EINVAL;
  mm_lock(proc);
  int64_t r = sys_mmap_nolock(proc, addr, length, prot, flags, fd, offset);
  mm_unlock(proc);
  return r;
}

int64_t sys_mremap(struct process *proc, uint64_t old_addr, uint64_t old_size, uint64_t new_size, uint64_t flags, uint64_t new_addr) {
  if (!proc)
    return -EINVAL;
  mm_lock(proc);
  int64_t r = sys_mremap_nolock(proc, old_addr, old_size, new_size, flags, new_addr);
  mm_unlock(proc);
  return r;
}

int64_t sys_madvise(struct process *proc, uint64_t addr, uint64_t len, uint64_t advice) {
  if (!proc)
    return -EINVAL;
  mm_lock(proc);
  int64_t r = sys_madvise_nolock(proc, addr, len, advice);
  mm_unlock(proc);
  return r;
}
