// kernel/pmm.c
#include "pmm.h"
#include "buddy.h"
#include "cpu.h"
#include "klog.h"
#include "paging.h"
#include "sched.h" // sched_get_ticks
#include "serial.h"
#include "spinlock.h"
#include "string.h"
#include <stddef.h>

extern uint8_t _kernel_end; // definido en linker script

static uint8_t *bitmap = 0;
static uint64_t bitmap_phys_global = 0;
static uint64_t max_blocks = 0;
static uint64_t bitmap_size_bytes = 0;
static uint64_t used_blocks = 0;
static uint64_t last_alloc_bit = 0;
static uint64_t total_usable_pages = 0;

// [PF-SLOW] Rangos EFI_CONVENTIONAL_MEMORY capturados en pmm_init().
// Sirven para que el pre-touch de map_phys_window() no toque MMIO.
// 64 entradas es holgado: un EFI memory map típico tiene <30.
#define PMM_MAX_USABLE_RANGES 64

typedef struct {
  uint64_t start; // dirección física, inclusiva
  uint64_t end;   // dirección física, exclusiva
} pmm_usable_range_t;

static pmm_usable_range_t usable_ranges[PMM_MAX_USABLE_RANGES];
static int usable_ranges_count = 0;

#define EFI_CONVENTIONAL_MEMORY 7

static int pmm_validate_efi_range(uint64_t phys, uint64_t pages,
                                  uint64_t *size_out) {
  if (pages > UINT64_MAX / PAGE_SIZE)
    return 0;

  uint64_t size = pages * PAGE_SIZE;
  if (phys > UINT64_MAX - size)
    return 0;

  if (size_out)
    *size_out = size;
  return 1;
}

static inline int bitmap_in_range(uint64_t bit) { return bit < max_blocks; }

static inline int bitmap_test_safe(uint8_t *bmp, uint64_t bit) {
  if (!bmp || !bitmap_in_range(bit))
    return 1;
  return !!(bmp[bit / 8] & (1 << (bit % 8)));
}
static inline void bitmap_set_safe(uint8_t *bmp, uint64_t bit) {
  if (!bmp || !bitmap_in_range(bit))
    return;
  bmp[bit / 8] |= (1 << (bit % 8));
}
static inline void bitmap_clear_safe(uint8_t *bmp, uint64_t bit) {
  if (!bmp || !bitmap_in_range(bit))
    return;
  bmp[bit / 8] &= ~(1 << (bit % 8));
}

static spinlock_t pmm_lock;

// ---------------------------------------------------------------------------
// [COW] Refcount por frame. Guarda las referencias EXTRA de cada frame (0 =
// un solo dueño, que es lo normal), así un array a cero significa "nada
// compartido". Vive en memoria obtenida de pmm_alloc_pages tras buddy_init;
// si no se pudo reservar, pmm_page_share() devuelve -1 y fork copia.
//
// pmm_free_page() solo libera el frame cuando no quedan referencias extra,
// de modo que munmap/exit/brk/madvise funcionan sin cambios con páginas
// compartidas por fork.
// ---------------------------------------------------------------------------
static uint16_t *page_extra = 0;

// ---------------------------------------------------------------------------
// Paginas "fijadas": las de un memfd (la RAM de la mini-VM, entre otras). Su
// unico dueno es el memfd y solo memfd_close las suelta (tras quitar la marca).
// Si otro camino del kernel las libera, o el asignador las vuelve a entregar,
// la pagina acabaria con dos usos a la vez: la RAM del huesped se llenaria de
// datos del anfitrion (pantallazos de Windows con pool corrupto, vm24-vm34).
// Aqui ese free se rechaza (la pagina se pierde, pero nadie la pisa) y queda
// anotado con la cadena de llamadas para encontrar al culpable.
// ---------------------------------------------------------------------------
static uint8_t *page_pin = 0;
static struct pmm_pin_stats pin_st;

static inline int page_pinned(uint64_t bit) {
  return page_pin && bitmap_in_range(bit) &&
         (__atomic_load_n(&page_pin[bit / 8], __ATOMIC_ACQUIRE) & (1u << (bit % 8)));
}

void pmm_page_pin(uint64_t phys, int on) {
  uint64_t bit = phys / PAGE_SIZE;
  if (!page_pin || !bitmap_in_range(bit))
    return;
  uint8_t m = (uint8_t)(1u << (bit % 8));
  if (on)
    __atomic_or_fetch(&page_pin[bit / 8], m, __ATOMIC_ACQ_REL);
  else
    __atomic_and_fetch(&page_pin[bit / 8], (uint8_t)~m, __ATOMIC_ACQ_REL);
}

// Anota un uso indebido de una pagina fijada (kind 0 = free, 1 = asignacion).
static void pin_violation(int kind, uint64_t phys) {
  uint64_t n = kind == 1 ? ++pin_st.bad_alloc : ++pin_st.bad_free;
  pin_st.last_phys = phys;
  pin_st.last_kind = (uint32_t)kind;
  uint64_t rbp;
  __asm__ volatile("mov %%rbp, %0" : "=r"(rbp));
  for (int i = 0; i < PMM_PIN_FRAMES; i++) {
    uint64_t ret = 0;
    if (rbp >= 0xffff800000000000ULL && !(rbp & 7)) {
      ret = ((uint64_t *)rbp)[1];
      rbp = ((uint64_t *)rbp)[0];
    } else {
      rbp = 0;
    }
    pin_st.callers[i] = ret;
  }
  if (n <= 8)
    LOG_ERR("[PMM] %s de una pagina fijada (memfd) phys=%p: llamadas %lx %lx %lx %lx",
            kind == 2 ? "cierre en uso" : kind ? "asignacion" : "free", (void *)phys, (unsigned long)pin_st.callers[0],
            (unsigned long)pin_st.callers[1], (unsigned long)pin_st.callers[2],
            (unsigned long)pin_st.callers[3]);
}

void pmm_pin_report(int kind, uint64_t phys) { pin_violation(kind, phys); }

void pmm_pin_get_stats(struct pmm_pin_stats *out) {
  if (out)
    *out = pin_st;
}

// Alguna pagina fijada en [first, first+count)?
static int range_has_pinned(uint64_t first, uint64_t count) {
  if (!page_pin)
    return 0;
  for (uint64_t i = 0; i < count; i++)
    if (page_pinned(first + i))
      return 1;
  return 0;
}

void pmm_init(uint64_t memmap, uint64_t memmap_size,
              uint64_t memmap_desc_size) {
  if (!memmap || memmap_size == 0)
    return;
  // EFI_MEMORY_DESCRIPTOR has a 40-byte minimum layout. Validate the
  // stride before any loop; a zero/short stride could otherwise cause an
  // infinite loop or out-of-bounds reads on a corrupt boot handoff.
  if (memmap_desc_size < 40 || memmap_desc_size > memmap_size ||
      memmap_size % memmap_desc_size != 0) {
    LOG_ERR("[PMM] mapa EFI inválido: size=%lu desc_size=%lu",
            (unsigned long)memmap_size, (unsigned long)memmap_desc_size);
    return;
  }

  spin_init(&pmm_lock);

  uint8_t *ptr = (uint8_t *)memmap;
  uint64_t max_phys_addr = 0;

  for (uint64_t i = 0; i < memmap_size; i += memmap_desc_size) {
    uint32_t type = *(uint32_t *)(ptr + i + 0);
    if (type != EFI_CONVENTIONAL_MEMORY)
      continue;
    uint64_t phys = *(uint64_t *)(ptr + i + 8);
    uint64_t pages = *(uint64_t *)(ptr + i + 24);
    uint64_t size;
    if (!pmm_validate_efi_range(phys, pages, &size))
      continue;
    uint64_t end_addr = phys + size;
    if (end_addr > max_phys_addr) {
      max_phys_addr = end_addr;
    }
  }

  if (max_phys_addr == 0) {
    LOG_ERR("[PMM] ERROR: mapa de memoria invalido (no hay memoria usable)");
    return;
  }

  max_blocks = max_phys_addr / PAGE_SIZE;
  bitmap_size_bytes = (max_blocks + 7) / 8;

  uint64_t bitmap_phys = 0;
  int bitmap_found = 0;
  for (uint64_t i = 0; i < memmap_size; i += memmap_desc_size) {
    uint32_t type = *(uint32_t *)(ptr + i + 0);
    uint64_t phys = *(uint64_t *)(ptr + i + 8);
    uint64_t pages = *(uint64_t *)(ptr + i + 24);

    /*
     * This is a second pass over the EFI map. Do not assume descriptors
     * validated by the first pass are still safe here: malformed entries
     * must never wrap pages * PAGE_SIZE or phys + bitmap_size_bytes.
     */
    if (type != EFI_CONVENTIONAL_MEMORY || phys == 0)
      continue;
    uint64_t size;
    if (!pmm_validate_efi_range(phys, pages, &size))
      continue;
    if (size < bitmap_size_bytes)
      continue;
    if (phys > UINT64_MAX - bitmap_size_bytes)
      continue;

    uint64_t bitmap_end = phys + bitmap_size_bytes;
    if (bitmap_end <= phys || bitmap_end > 0x100000000ULL)
      continue;

    bitmap_phys = phys;
    bitmap_found = 1;
    break;
  }

  if (!bitmap_found) {
    LOG_ERR("[PMM] ERROR: No hay RAM por debajo de 4GB para el bitmap!");
    return;
  }

  bitmap = (uint8_t *)bitmap_phys;
  bitmap_phys_global = bitmap_phys;

  memset(bitmap, 0xFF, bitmap_size_bytes);
  used_blocks = max_blocks;

  for (uint64_t i = 0; i < memmap_size; i += memmap_desc_size) {
    uint32_t type = *(uint32_t *)(ptr + i + 0);
    uint64_t phys = *(uint64_t *)(ptr + i + 8);
    uint64_t pages = *(uint64_t *)(ptr + i + 24);

    if (type != EFI_CONVENTIONAL_MEMORY)
      continue;
    uint64_t size;
    if (!pmm_validate_efi_range(phys, pages, &size))
      continue;

    // [PF-SLOW] Registrar el rango usable para el pre-touch de paging.
    if (usable_ranges_count < PMM_MAX_USABLE_RANGES) {
      usable_ranges[usable_ranges_count].start = phys;
      usable_ranges[usable_ranges_count].end = phys + size;
      usable_ranges_count++;
    } else {
      LOG_WARN("[PMM] demasiados rangos usables (>%d); pre-touch se "
               "limitará a los primeros",
               PMM_MAX_USABLE_RANGES);
    }

    uint64_t start_bit = phys / PAGE_SIZE;
    uint64_t end_bit = start_bit + pages;
    if (end_bit < start_bit)
      continue;
    if (end_bit > max_blocks)
      end_bit = max_blocks;

    for (uint64_t bit = start_bit; bit < end_bit; bit++) {
      if (bitmap_test_safe(bitmap, bit)) {
        bitmap_clear_safe(bitmap, bit);
        if (used_blocks > 0)
          used_blocks--;
        total_usable_pages++; // [FIX B] cuenta real de páginas usables
      }
    }
  }

  if (bitmap_in_range(0) && !bitmap_test_safe(bitmap, 0)) {
    bitmap_set_safe(bitmap, 0);
    used_blocks++;
  }

  uint64_t bmp_start_bit = bitmap_phys / PAGE_SIZE;
  uint64_t bitmap_end = bitmap_phys + bitmap_size_bytes;
  if (bitmap_end < bitmap_phys || bitmap_end > UINT64_MAX - (PAGE_SIZE - 1)) {
    LOG_ERR("[PMM] ERROR: rango del bitmap desbordado");
    return;
  }
  uint64_t bmp_end_bit = (bitmap_end + PAGE_SIZE - 1) / PAGE_SIZE;
  for (uint64_t b = bmp_start_bit; b < bmp_end_bit; b++) {
    if (bitmap_in_range(b) && !bitmap_test_safe(bitmap, b)) {
      bitmap_set_safe(bitmap, b);
      used_blocks++;
    }
  }

  /*
   * Never hand legacy low memory to general-purpose clients or DMA. It may
   * contain IVT/BDA, firmware data and startup trampolines even if a faulty
   * EFI map marks some of those pages as conventional. Do this before the
   * buddy allocator is initialized from the shared bitmap.
   */
  uint64_t low_mem_pages = 0x100000ULL / PAGE_SIZE;
  if (low_mem_pages > max_blocks)
    low_mem_pages = max_blocks;
  uint64_t low_mem_new = 0;
  for (uint64_t b = 0; b < low_mem_pages; b++) {
    if (!bitmap_test_safe(bitmap, b)) {
      bitmap_set_safe(bitmap, b);
      used_blocks++;
      low_mem_new++;
    }
  }
  LOG_INFO("[PMM] Reservada memoria baja [0, 1 MiB): %lu páginas nuevas",
           (unsigned long)low_mem_new);

  LOG_INFO(
      "[PMM] Bitmap inicializado en %p. Max RAM: %lu MB, Libres: %lu MB",
      (void *)bitmap_phys, (unsigned long)(max_phys_addr / (1024 * 1024)),
      (unsigned long)((max_blocks - used_blocks) * PAGE_SIZE / (1024 * 1024)));
}

static volatile int pcp_on; // cache de paginas por CPU lista (mas abajo)

void pmm_relocate_bitmap(void) {
  if (!bitmap_phys_global)
    return;

  bitmap = (uint8_t *)phys_to_virt(bitmap_phys_global);
  LOG_INFO("[PMM] Bitmap relocalizado a la ventana física: %p", (void *)bitmap);

  extern void buddy_init(uint64_t total_pages, uint8_t *bitmap_ptr);
  buddy_init(max_blocks, bitmap);

  // [COW] Array de referencias extra por frame (2 bytes/página).
  uint64_t bytes = max_blocks * sizeof(uint16_t);
  uint64_t npages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
  uint64_t phys = pmm_alloc_pages(npages);
  if (phys) {
    memset(phys_to_virt(phys), 0, npages * PAGE_SIZE);
    page_extra = (uint16_t *)phys_to_virt(phys);
    pcp_on = 1;
    LOG_INFO("[PMM] Refcount por frame (COW): %lu KB",
             (unsigned long)(npages * PAGE_SIZE / 1024));
  } else {
    LOG_WARN("[PMM] sin memoria para el refcount por frame: fork copiará");
  }

  uint64_t pbytes = (max_blocks + 7) / 8;
  uint64_t ppages = (pbytes + PAGE_SIZE - 1) / PAGE_SIZE;
  uint64_t pphys = pmm_alloc_pages(ppages);
  if (pphys) {
    memset(phys_to_virt(pphys), 0, ppages * PAGE_SIZE);
    page_pin = (uint8_t *)phys_to_virt(pphys);
  } else {
    LOG_WARN("[PMM] sin memoria para el mapa de paginas fijadas");
  }
}

int pmm_page_share(uint64_t phys) {
  uint64_t bit = phys / PAGE_SIZE;
  if (!page_extra || !bitmap_in_range(bit))
    return -1;
  uint16_t v = __atomic_load_n(&page_extra[bit], __ATOMIC_RELAXED);
  while (v < 0xFFFE) { // 0xFFFF = en el monton de una CPU (PG_CACHED)
    if (__atomic_compare_exchange_n(&page_extra[bit], &v, v + 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return 0;
  }
  return -1;
}

int pmm_page_is_shared(uint64_t phys) {
  uint64_t bit = phys / PAGE_SIZE;
  if (!page_extra || !bitmap_in_range(bit))
    return 0;
  return __atomic_load_n(&page_extra[bit], __ATOMIC_ACQUIRE) != 0;
}

// Quita una referencia extra si la hay. 1 = quitada, 0 = era la única.
static int pmm_page_unshare(uint64_t phys) {
  uint64_t bit = phys / PAGE_SIZE;
  if (!page_extra || !bitmap_in_range(bit))
    return 0;
  uint16_t v = __atomic_load_n(&page_extra[bit], __ATOMIC_RELAXED);
  while (v != 0 && v != 0xFFFF) {
    if (__atomic_compare_exchange_n(&page_extra[bit], &v, v - 1, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return 1;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Cache de paginas por CPU. Pedir o soltar una pagina es lo que mas hace un fallo
// de pagina, un munmap o un exit, y antes cada una cogia pmm_lock (uno para toda
// la maquina) y recorria el bitmap bit a bit desde la ultima liberada. Ahora cada
// CPU tiene un monton propio, sin cerrojo (solo IRQ cortadas), que se llena y se
// vacia por lotes. Ademas la pagina recien soltada, aun en la cache del
// procesador, es la primera que se vuelve a dar.
//
// Una pagina del monton esta marcada "usada" en el bitmap y PG_CACHED en
// page_extra (asi se ve un doble free). pmm_free_pages_count() las suma.
// ---------------------------------------------------------------------------
#define PG_CACHED 0xFFFFu
#define PCP_MAX 128
#define PCP_BATCH 64

typedef struct {
  volatile uint32_t n;
  uint32_t pad;
  uint64_t p[PCP_MAX - 1];
} __attribute__((aligned(64))) pcp_t;
static pcp_t g_pcp[MAX_CPUS];

static inline unsigned long pcp_irq_save(void) {
  unsigned long f;
  __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) : : "memory");
  return f;
}
static inline void pcp_irq_restore(unsigned long f) {
  if (f & 0x200)
    __asm__ volatile("sti" ::: "memory");
}

// Hasta `want` paginas libres desde last_alloc_bit, mirando el bitmap de 64 en 64
// bits. Con pmm_lock.
static uint32_t bitmap_take(uint64_t *out, uint32_t want) {
  uint64_t *w = (uint64_t *)bitmap;
  uint64_t words = max_blocks / 64; // el pico final (< 64 paginas) va aparte
  uint32_t got = 0;
  uint64_t first = last_alloc_bit / 64;
  if (first >= words)
    first = 0;
  for (uint64_t k = 0; k < words && got < want; k++) {
    uint64_t i = first + k;
    if (i >= words)
      i -= words;
    uint64_t fr = ~w[i];
    if (!fr)
      continue;
    while (fr && got < want) {
      int b = __builtin_ctzll(fr);
      fr &= fr - 1;
      w[i] |= 1ULL << b;
      out[got++] = (i * 64 + (uint64_t)b) * PAGE_SIZE;
    }
    last_alloc_bit = i * 64; // puede quedar algun bit libre en esta palabra
  }
  for (uint64_t bit = words * 64; bit < max_blocks && got < want; bit++)
    if (!bitmap_test_safe(bitmap, bit)) {
      bitmap_set_safe(bitmap, bit);
      out[got++] = bit * PAGE_SIZE;
    }
  used_blocks += got;
  return got;
}

// Devuelve paginas sueltas al bitmap. Con pmm_lock.
static void bitmap_give(const uint64_t *pg, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    uint64_t bit = pg[i] / PAGE_SIZE;
    if (!bitmap_in_range(bit))
      continue;
    if (!bitmap_test_safe(bitmap, bit)) {
      // [H5] Ya estaba libre: fallo del llamante. Se avisa y se sigue.
      LOG_WARN("[PMM] doble free: phys=%p bit=%lu", (void *)pg[i],
               (unsigned long)bit);
      continue;
    }
    bitmap_clear_safe(bitmap, bit);
    buddy_note_free(bit, 1);
    if (used_blocks > 0)
      used_blocks--;
    if (bit < last_alloc_bit)
      last_alloc_bit = bit;
  }
}

// Vacia el monton de esta CPU (para que el buddy pueda juntar bloques grandes).
static void pcp_drain_local(void) {
  if (!pcp_on)
    return;
  unsigned long f = pcp_irq_save();
  pcp_t *c = &g_pcp[smp_processor_id()];
  uint32_t n = c->n;
  c->n = 0;
  for (uint32_t i = 0; i < n; i++)
    __atomic_store_n(&page_extra[c->p[i] / PAGE_SIZE], 0, __ATOMIC_RELAXED);
  unsigned long flags = spin_lock_irqsave(&pmm_lock);
  bitmap_give(c->p, n);
  spin_unlock_irqrestore(&pmm_lock, flags);
  pcp_irq_restore(f);
}

static uint64_t pmm_alloc_page_raw(void) {
  if (!bitmap || max_blocks == 0)
    return 0;

  if (pcp_on) {
    unsigned long f = pcp_irq_save();
    pcp_t *c = &g_pcp[smp_processor_id()];
    if (c->n == 0) {
      uint64_t tmp[PCP_BATCH];
      unsigned long flags = spin_lock_irqsave(&pmm_lock);
      uint32_t got = bitmap_take(tmp, PCP_BATCH);
      spin_unlock_irqrestore(&pmm_lock, flags);
      // Al reves: se dan en orden creciente de direccion.
      for (uint32_t i = 0; i < got; i++) {
        c->p[i] = tmp[got - 1 - i];
        page_extra[tmp[i] / PAGE_SIZE] = PG_CACHED;
      }
      c->n = got;
    }
    if (c->n) {
      uint64_t pg = c->p[c->n - 1];
      c->n--;
      __atomic_store_n(&page_extra[pg / PAGE_SIZE], 0, __ATOMIC_RELAXED);
      pcp_irq_restore(f);
      return pg;
    }
    pcp_irq_restore(f);
  } else {
    uint64_t pg = 0;
    unsigned long flags = spin_lock_irqsave(&pmm_lock);
    uint32_t got = bitmap_take(&pg, 1);
    spin_unlock_irqrestore(&pmm_lock, flags);
    if (got)
      return pg;
  }

  // [FIX] Rate-limit: loguear como mucho una vez por segundo. Sin esto,
  // un OOM masivo inunda el serial y ralentiza el sistema 100x.
  static volatile uint64_t last_oom_log = 0;
  uint64_t now = sched_get_ticks();
  if (now - last_oom_log >= 1000) {
    last_oom_log = now;
    LOG_ERR("[PMM] Sin páginas libres (used=%lu/%lu)",
            (unsigned long)used_blocks, (unsigned long)max_blocks);
  }
  return 0;
}

static uint64_t alloc_pages_once(uint64_t count) {
  if (count == 0 || !bitmap || max_blocks == 0)
    return 0;

  unsigned long flags = spin_lock_irqsave(&pmm_lock);

  extern int32_t pages_to_order(uint64_t pages);
  extern uint64_t buddy_alloc_order(uint32_t order);
  int32_t order = pages_to_order(count);
  if (order >= 0) {
    uint64_t addr = buddy_alloc_order((uint32_t)order);
    if (addr) {
      used_blocks += count;
      spin_unlock_irqrestore(&pmm_lock, flags);
      return addr;
    }
  }

  uint64_t start = last_alloc_bit;
  uint64_t run = 0;

  for (uint64_t bit = start; bit < max_blocks; bit++) {
    if (!bitmap_test_safe(bitmap, bit)) {
      run++;
      if (run == count) {
        uint64_t first = bit + 1 - count;
        for (uint64_t b = 0; b < count; b++) {
          bitmap_set_safe(bitmap, first + b);
        }
        used_blocks += count;
        last_alloc_bit = first + count;
        spin_unlock_irqrestore(&pmm_lock, flags);
        return first * PAGE_SIZE;
      }
    } else {
      run = 0;
    }
  }

  run = 0;
  for (uint64_t bit = 0; bit < start; bit++) {
    if (!bitmap_test_safe(bitmap, bit)) {
      run++;
      if (run == count) {
        uint64_t first = bit + 1 - count;
        for (uint64_t b = 0; b < count; b++) {
          bitmap_set_safe(bitmap, first + b);
        }
        used_blocks += count;
        last_alloc_bit = first + count;
        spin_unlock_irqrestore(&pmm_lock, flags);
        return first * PAGE_SIZE;
      }
    } else {
      run = 0;
    }
  }

  spin_unlock_irqrestore(&pmm_lock, flags);
  return 0;
}

static uint64_t pmm_alloc_pages_raw(uint64_t count) {
  if (count == 1)
    return pmm_alloc_page();
  uint64_t p = alloc_pages_once(count);
  if (!p && pcp_on && count) {
    pcp_drain_local();
    p = alloc_pages_once(count);
  }
  return p;
}

static uint64_t pmm_alloc_pages_below_raw(uint64_t count, uint64_t limit) {
  if (count == 0 || !bitmap || max_blocks == 0)
    return 0;
  uint64_t align = 1;
  while (align < count)
    align <<= 1;
  uint64_t end = limit / PAGE_SIZE;
  if (end > max_blocks)
    end = max_blocks;

  unsigned long flags = spin_lock_irqsave(&pmm_lock);
  for (uint64_t first = align; first + count <= end; first += align) {
    uint64_t b = 0;
    while (b < count && !bitmap_test_safe(bitmap, first + b))
      b++;
    if (b < count)
      continue;
    for (b = 0; b < count; b++)
      bitmap_set_safe(bitmap, first + b);
    used_blocks += count;
    spin_unlock_irqrestore(&pmm_lock, flags);
    return first * PAGE_SIZE;
  }
  spin_unlock_irqrestore(&pmm_lock, flags);
  return 0;
}

// Una pagina fijada nunca deberia estar libre en el mapa: si el asignador la
// entrega, alguien la libero por otro camino. Se queda marcada como usada (es
// del memfd) y se busca otra.
uint64_t pmm_alloc_page(void) {
  for (int tries = 0; tries < 64; tries++) {
    uint64_t p = pmm_alloc_page_raw();
    if (!p || !page_pinned(p / PAGE_SIZE))
      return p;
    pin_violation(1, p);
  }
  return 0;
}

uint64_t pmm_alloc_pages(uint64_t count) {
  for (int tries = 0; tries < 16; tries++) {
    uint64_t p = pmm_alloc_pages_raw(count);
    if (!p || !range_has_pinned(p / PAGE_SIZE, count))
      return p;
    pin_violation(1, p);
  }
  return 0;
}

uint64_t pmm_alloc_pages_below(uint64_t count, uint64_t limit) {
  for (int tries = 0; tries < 16; tries++) {
    uint64_t p = pmm_alloc_pages_below_raw(count, limit);
    if (!p || !range_has_pinned(p / PAGE_SIZE, count))
      return p;
    pin_violation(1, p);
  }
  return 0;
}

void pmm_free_page(uint64_t phys_addr) {
  if (phys_addr == 0 || !bitmap)
    return;
  // [COW] Frame compartido: solo suelta una referencia.
  if (pmm_page_unshare(phys_addr))
    return;
  if (page_pinned(phys_addr / PAGE_SIZE)) {
    pin_violation(0, phys_addr);
    return;
  }
  uint64_t bit = phys_addr / PAGE_SIZE;
  if (pcp_on && bitmap_in_range(bit)) {
    phys_addr = bit * PAGE_SIZE;
    unsigned long f = pcp_irq_save();
    uint16_t was =
        __atomic_exchange_n(&page_extra[bit], PG_CACHED, __ATOMIC_ACQ_REL);
    if (was == PG_CACHED || !bitmap_test_safe(bitmap, bit)) {
      // [H5] La pagina ya estaba libre: suele ser un fallo del llamante.
      if (was != PG_CACHED)
        __atomic_store_n(&page_extra[bit], 0, __ATOMIC_RELAXED);
      pcp_irq_restore(f);
      LOG_WARN("[PMM] doble free: phys=%p bit=%lu", (void *)phys_addr,
               (unsigned long)bit);
      return;
    }
    pcp_t *c = &g_pcp[smp_processor_id()];
    if (c->n == PCP_MAX - 1) {
      // Lleno: se devuelven las mas antiguas (el fondo), que ya no estan en la
      // cache del procesador.
      for (uint32_t i = 0; i < PCP_BATCH; i++)
        __atomic_store_n(&page_extra[c->p[i] / PAGE_SIZE], 0, __ATOMIC_RELAXED);
      unsigned long flags = spin_lock_irqsave(&pmm_lock);
      bitmap_give(c->p, PCP_BATCH);
      spin_unlock_irqrestore(&pmm_lock, flags);
      uint32_t left = c->n - PCP_BATCH;
      for (uint32_t i = 0; i < left; i++)
        c->p[i] = c->p[i + PCP_BATCH];
      c->n = left;
    }
    c->p[c->n] = phys_addr;
    c->n++;
    pcp_irq_restore(f);
    return;
  }
  unsigned long flags = spin_lock_irqsave(&pmm_lock);
  bitmap_give(&phys_addr, 1);
  spin_unlock_irqrestore(&pmm_lock, flags);
}

void pmm_free_pages(uint64_t phys_addr, uint64_t count) {
  if (phys_addr == 0 || count == 0 || !bitmap)
    return;
  if (range_has_pinned(phys_addr / PAGE_SIZE, count)) {
    pin_violation(0, phys_addr);
    return;
  }
  unsigned long flags = spin_lock_irqsave(&pmm_lock);

  extern int32_t pages_to_order(uint64_t pages);
  extern void buddy_free_order(uint64_t phys_addr, uint32_t order);
  int32_t order = pages_to_order(count);
  if (order >= 0) {
    // [H5] Detectar doble free ANTES de llamar al buddy.
    //
    // buddy_free_order() es idempotente (range_mark_free vuelve a
    // poner a cero bits que ya están a cero), así que sin este
    // chequeo un segundo free del mismo rango decrementa used_blocks
    // por debajo del valor real. Si todas las páginas del rango ya
    // están libres, no hacemos nada y avisamos.
    uint64_t first_bit = phys_addr / PAGE_SIZE;
    int all_free = 1;
    for (uint64_t i = 0; i < count; i++) {
      uint64_t b = first_bit + i;
      if (!bitmap_in_range(b)) {
        all_free = 0;
        break;
      }
      if (bitmap_test_safe(bitmap, b)) { // bit=1 → usada
        all_free = 0;
        break;
      }
    }
    if (all_free) {
      LOG_WARN("[PMM] doble free (rango buddy): phys=%p count=%lu",
               (void *)phys_addr, (unsigned long)count);
      spin_unlock_irqrestore(&pmm_lock, flags);
      return;
    }

    buddy_free_order(phys_addr, (uint32_t)order);
    if (used_blocks >= count)
      used_blocks -= count;
    spin_unlock_irqrestore(&pmm_lock, flags);
    return;
  }

  uint64_t start_bit = phys_addr / PAGE_SIZE;

  for (uint64_t i = 0; i < count; i++) {
    uint64_t b = start_bit + i;
    if (!bitmap_in_range(b))
      continue;
    if (bitmap_test_safe(bitmap, b)) {
      bitmap_clear_safe(bitmap, b);
      if (used_blocks > 0)
        used_blocks--;
    } else {
      LOG_WARN("[PMM] doble free (rango): phys=%p bit=%lu",
               (void *)(b * PAGE_SIZE), (unsigned long)b);
    }
  }
  buddy_note_free(start_bit, count);
  if (start_bit < last_alloc_bit)
    last_alloc_bit = start_bit;
  spin_unlock_irqrestore(&pmm_lock, flags);
}

// ---------------------------------------------------------------------------
// [SMP] Reserva un rango físico como USADO.
//
// Recorre el bitmap y marca las páginas del rango [start, end) que aún
// estén libres. Ignora las ya reservadas. `end` es exclusivo.
//
// Uso típico: reservar memoria baja para el trampoline SMP antes de
// copiarlo, para que pmm_alloc_page() no la entregue por error.
// ---------------------------------------------------------------------------
void pmm_reserve_range(uint64_t start, uint64_t end) {
  if (!bitmap || max_blocks == 0) {
    LOG_WARN("[PMM] reserve_range: bitmap no inicializado");
    return;
  }
  if (end <= start)
    return;

  unsigned long flags = spin_lock_irqsave(&pmm_lock);

  uint64_t first = start / PAGE_SIZE;
  uint64_t last = (end + PAGE_SIZE - 1) / PAGE_SIZE;

  uint64_t newly_reserved = 0;
  for (uint64_t b = first; b < last; b++) {
    if (bitmap_in_range(b) && !bitmap_test_safe(bitmap, b)) {
      bitmap_set_safe(bitmap, b);
      used_blocks++;
      newly_reserved++;
    }
  }

  spin_unlock_irqrestore(&pmm_lock, flags);

  LOG_INFO("[PMM] Reservado rango [0x%llx, 0x%llx) = %lu páginas nuevas",
           (unsigned long long)start, (unsigned long long)end,
           (unsigned long)newly_reserved);
}

uint64_t pmm_total_pages(void) { return max_blocks; }

uint64_t pmm_free_pages_count(void) {
  uint64_t n = (max_blocks > used_blocks) ? (max_blocks - used_blocks) : 0;
  extern int smp_aps_ready(void);
  int ncpu = pcp_on ? smp_aps_ready() + 1 : 0;
  for (int i = 0; i < ncpu && i < MAX_CPUS; i++)
    n += g_pcp[i].n;
  return n;
}

int pmm_test_validate_efi_range(uint64_t phys, uint64_t pages,
                                uint64_t *size_out) {
  return pmm_validate_efi_range(phys, pages, size_out);
}

uint64_t pmm_total_usable_pages(void) { return total_usable_pages; }

void pmm_for_each_usable(void (*cb)(uint64_t start, uint64_t end, void *ctx),
                         void *ctx) {
  if (!cb)
    return;
  for (int i = 0; i < usable_ranges_count; i++) {
    cb(usable_ranges[i].start, usable_ranges[i].end, ctx);
  }
}
uint64_t pmm_cow_extra_total(void) {
  uint64_t t = 0;
  if (!page_extra)
    return 0;
  for (uint64_t i = 0; i < max_blocks; i++)
    if (page_extra[i] != PG_CACHED)
      t += page_extra[i];
  return t;
}
