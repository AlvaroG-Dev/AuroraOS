// kernel/heap.c
// Kernel Heap: Implicit Free List allocator (First-Fit + Coalescing)
// Thread-safe con spinlock (IRQ-safe).
//
// Este archivo sirve los bloques > SLAB_MAX_SIZE. Los bloques pequeños
// van al SLAB (ver slab.c). kmalloc/kfree deciden a qué allocator ir
// según el tamaño y la dirección.

#include "heap.h"
#include "klog.h"
#include "paging.h"
#include "pmm.h"
#include "panic.h"
#include "serial.h"
#include "slab.h"
#include "spinlock.h"
#include "string.h"

// ---------------------------------------------------------------------------
// Cabecera de cada bloque del heap
// ---------------------------------------------------------------------------
typedef struct __attribute__((aligned(16))) block_header {
  size_t size;               // offset 0
  uint32_t is_free;          // offset 8
  uint32_t magic;            // offset 12
  struct block_header *next; // offset 16
  uint64_t _pad;             // offset 24  → total 32, alineado a 16
} block_header_t;

#define HEAP_MAGIC 0xCAFEBABE
#define HEADER_SIZE sizeof(block_header_t) // == 32
#define HEAP_GROW 4 // páginas a pedir al VMM cuando se agota el heap

// Límite máximo por una sola allocación. Evita que un kmalloc con
// un tamaño absurdo (basura, typo, corrupción) intente reservar
// cientos de MB y agote el PMM. 64 MB es holgado para todo uso
// razonable del kernel actual; si en el futuro hace falta más,
// subir el límite aquí.
#define HEAP_MAX_SINGLE_ALLOC (64 * 1024 * 1024)

static block_header_t *heap_head = NULL; // Primer bloque
static block_header_t *heap_tail = NULL; // Ultimo bloque
// Cota inferior del primer bloque libre: todo lo anterior esta ocupado.
static block_header_t *heap_first_free = NULL;
static uint64_t heap_top = 0;            // Próxima dirección virtual libre
static spinlock_t heap_lock;             // Protege heap_head / heap_top

// ---------------------------------------------------------------------------
// Internas (sin lock — el llamante debe tener heap_lock cogido)
// ---------------------------------------------------------------------------

static block_header_t *heap_grow_locked(size_t pages) {
  // [FIX] Rechazar peticiones que excedan el límite. Nadie debería
  // pedir más de HEAP_MAX_SINGLE_ALLOC de una vez.
  size_t max_pages = HEAP_MAX_SINGLE_ALLOC / PAGE_SIZE;
  if (pages > max_pages) {
    LOG_ERR("[HEAP] petición de %lu páginas excede el límite (%lu)",
            (unsigned long)pages, (unsigned long)max_pages);
    return NULL;
  }

  // El heap vive en [HEAP_VMA, HEAP_END) (ver memlayout.h). Si heap_top
  // pasara de HEAP_END, vmm_alloc_pages mapearía páginas fuera de su
  // región y podría pisar el SLAB.
  uint64_t new_top = heap_top + (uint64_t)pages * PAGE_SIZE;
  if (new_top > HEAP_END) {
    // Sin esto el log se inunda (un fallo por syscall). Volcado de diagnostico
    // una sola vez: quien ocupa el heap (por tamano) para localizar la fuga.
    static unsigned exhaust_n;
    if (exhaust_n++ == 0) {
      unsigned long cnt[8] = {0}, byt[8] = {0}, freeb = 0, top[6] = {0};
      for (block_header_t *b = heap_head; b; b = b->next) {
        if (b->is_free) { freeb += b->size; continue; }
        size_t sz = b->size;
        int c = sz < 4096 ? 0 : sz < 16384 ? 1 : sz < 65536 ? 2 : sz < 262144 ? 3
              : sz < 1048576 ? 4 : sz < 4194304 ? 5 : sz < 16777216 ? 6 : 7;
        cnt[c]++; byt[c] += sz;
        for (int i = 0; i < 6; i++)
          if (sz > top[i]) { for (int j = 5; j > i; j--) top[j] = top[j-1]; top[i] = sz; break; }
      }
      LOG_ERR("[HEAP] AGOTADO heap_top=0x%lx HEAP_END=0x%lx libre_en_bloques=%lu KB",
              (unsigned long)new_top, (unsigned long)HEAP_END, freeb / 1024);
      static const char *const nm[8] = {"<4K","<16K","<64K","<256K","<1M","<4M","<16M",">=16M"};
      for (int i = 0; i < 8; i++)
        LOG_ERR("[HEAP]   usados %s: %lu bloques, %lu KB", nm[i], cnt[i], byt[i] / 1024);
      LOG_ERR("[HEAP]   mayores: %lu %lu %lu %lu %lu %lu bytes", top[0], top[1], top[2],
              top[3], top[4], top[5]);
    } else if ((exhaust_n & 0x3ff) == 0) {
      LOG_ERR("[HEAP] sigue agotado (%u peticiones fallidas)", exhaust_n);
    }
    return NULL;
  }

  uint64_t vaddr = heap_top;
  if (vmm_alloc_pages(vaddr, pages, PTE_WRITABLE | PTE_NX) != 0) {
    LOG_ERR("[HEAP] ERROR: vmm_alloc_pages fallo");
    return NULL;
  }
  heap_top += pages * PAGE_SIZE;

  block_header_t *blk = (block_header_t *)vaddr;
  blk->size = pages * PAGE_SIZE - HEADER_SIZE;
  blk->is_free = 1;
  blk->magic = HEAP_MAGIC;
  blk->next = NULL;

  if (!heap_head) {
    heap_head = blk;
  } else {
    block_header_t *cur = heap_tail ? heap_tail : heap_head;
    while (cur->next)
      cur = cur->next;
    cur->next = blk;
  }
  heap_tail = blk;
  return blk;
}



// ---------------------------------------------------------------------------
// Asignaciones grandes: paginas fisicas directas (como __get_free_pages de
// Linux). Todo kmalloc >= LARGE_MIN va aqui en vez de a la lista del heap:
//  - sin limite fijo de region (crece mientras haya RAM; antes 256 MiB en total);
//  - kfree devuelve las paginas al PMM al instante (el heap nunca encogia);
//  - sin fragmentacion de direcciones ni cabeceras de 32 bytes: un bloque de
//    4 KiB ocupa exactamente una pagina;
//  - los punteros estan en la ventana de RAM, asi que virt_to_phys() vale
//    (necesario para DMA / LinuxKPI).
// Si no hay un hueco fisico contiguo se cae al heap clasico (paginas sueltas
// mapeadas contiguas), como el vmalloc de Linux.
// El tamano de cada bloque se guarda en un registro (slab) dentro de una tabla
// hash por direccion.
// ---------------------------------------------------------------------------
// Todo lo que no cabe en el SLAB: la lista del heap clasico se recorre entera.
#define LARGE_MIN (SLAB_MAX_SIZE + 1)
#define LARGE_BUCKETS 8192

typedef struct large_rec {
  uint64_t addr;
  uint64_t npages;
  struct large_rec *next;
} large_rec_t;

static large_rec_t *large_tab[LARGE_BUCKETS];
static spinlock_t large_lock;
static uint64_t large_blocks, large_pages, large_peak_pages, large_fallbacks;

static inline unsigned large_hash(uint64_t addr) {
  uint64_t x = addr >> 12;
  x ^= x >> 13;
  return (unsigned)(x * 0x9E3779B1u) & (LARGE_BUCKETS - 1);
}

static inline int is_large_ptr(const void *p) {
  uint64_t a = (uint64_t)p;
  return a >= PHYS_MAP_BASE && a < MMIO_MAP_BASE;
}

static void *large_alloc(size_t size, int zero) {
  uint64_t n = ((uint64_t)size + PAGE_SIZE - 1) / PAGE_SIZE;
  uint64_t phys = (n == 1) ? pmm_alloc_page() : pmm_alloc_pages(n);
  if (!phys)
    return NULL;
  large_rec_t *r = (large_rec_t *)slab_alloc(sizeof(*r));
  if (!r) {
    pmm_free_pages(phys, n);
    return NULL;
  }
  void *va = phys_to_virt(phys);
  // A cero, como las paginas nuevas del heap clasico: hay codigo (drivers
  // LinuxKPI) que da por hecho que un bloque recien asignado esta limpio.
  if (zero)
    memset(va, 0, (size_t)(n * PAGE_SIZE));
  r->addr = (uint64_t)va;
  r->npages = n;
  unsigned h = large_hash(r->addr);
  unsigned long fl = spin_lock_irqsave(&large_lock);
  r->next = large_tab[h];
  large_tab[h] = r;
  large_blocks++;
  large_pages += n;
  if (large_pages > large_peak_pages)
    large_peak_pages = large_pages;
  spin_unlock_irqrestore(&large_lock, fl);
  return va;
}

// Quita el registro de `ptr`; devuelve su numero de paginas (0 si no existe).
static uint64_t large_take(const void *ptr) {
  uint64_t a = (uint64_t)ptr;
  unsigned h = large_hash(a);
  unsigned long fl = spin_lock_irqsave(&large_lock);
  large_rec_t **pp = &large_tab[h];
  while (*pp && (*pp)->addr != a)
    pp = &(*pp)->next;
  large_rec_t *r = *pp;
  uint64_t n = 0;
  if (r) {
    *pp = r->next;
    n = r->npages;
    large_blocks--;
    large_pages -= n;
  }
  spin_unlock_irqrestore(&large_lock, fl);
  if (r)
    slab_free(r);
  return n;
}

static size_t large_size(const void *ptr) {
  uint64_t a = (uint64_t)ptr;
  unsigned h = large_hash(a);
  size_t n = 0;
  unsigned long fl = spin_lock_irqsave(&large_lock);
  for (large_rec_t *r = large_tab[h]; r; r = r->next)
    if (r->addr == a) {
      n = (size_t)(r->npages * PAGE_SIZE);
      break;
    }
  spin_unlock_irqrestore(&large_lock, fl);
  return n;
}

static void large_free(void *ptr) {
  uint64_t n = large_take(ptr);
  if (!n) {
    LOG_ERR("[HEAP] kfree: bloque grande desconocido %p (doble free?)", ptr);
    return;
  }
  pmm_free_pages(virt_to_phys(ptr), n);
}

static void *kmalloc_locked(size_t size) {
  // [FIX] Rechazar peticiones absurdas antes de tocar el PMM.
  if (size > HEAP_MAX_SINGLE_ALLOC) {
    LOG_ERR("[HEAP] kmalloc(%lu) excede el límite de %lu bytes",
            (unsigned long)size, (unsigned long)HEAP_MAX_SINGLE_ALLOC);
    return NULL;
  }

  // Empieza en el primer bloque libre conocido (todos los anteriores estan
  // ocupados) y une al vuelo los libres contiguos (kfree solo une hacia
  // delante). Antes cada kmalloc y cada kfree recorrian el heap entero.
  block_header_t *cur = heap_first_free ? heap_first_free : heap_head;
  heap_first_free = NULL;
  while (cur) {
    if (cur->is_free) {
      while (cur->next && cur->next->is_free) {
        cur->size += HEADER_SIZE + cur->next->size;
        if (heap_tail == cur->next)
          heap_tail = cur;
        cur->next = cur->next->next;
      }
      if (!heap_first_free)
        heap_first_free = cur;
    }
    if (cur->is_free && cur->size >= size) {
      if (cur->size >= size + HEADER_SIZE + 16) {
        block_header_t *split =
            (block_header_t *)((uint8_t *)cur + HEADER_SIZE + size);
        split->size = cur->size - size - HEADER_SIZE;
        split->is_free = 1;
        split->magic = HEAP_MAGIC;
        split->next = cur->next;
        cur->size = size;
        cur->next = split;
        if (heap_tail == cur)
          heap_tail = split;
      }
      cur->is_free = 0;
      cur->magic = HEAP_MAGIC;
      if (heap_first_free == cur)
        heap_first_free = cur->next; // cota inferior: puede estar ocupado
      return (void *)((uint8_t *)cur + HEADER_SIZE);
    }
    cur = cur->next;
  }

  size_t pages_needed = (size + HEADER_SIZE + PAGE_SIZE - 1) / PAGE_SIZE;
  if (pages_needed < HEAP_GROW)
    pages_needed = HEAP_GROW;

  block_header_t *new_blk = heap_grow_locked(pages_needed);
  if (!new_blk)
    return NULL;

  if (new_blk->size >= size + HEADER_SIZE + 16) {
    block_header_t *split =
        (block_header_t *)((uint8_t *)new_blk + HEADER_SIZE + size);
    split->size = new_blk->size - size - HEADER_SIZE;
    split->is_free = 1;
    split->magic = HEAP_MAGIC;
    split->next = new_blk->next;
    new_blk->size = size;
    new_blk->next = split;
    if (heap_tail == new_blk)
      heap_tail = split;
  }
  new_blk->is_free = 0;
  new_blk->magic = HEAP_MAGIC;

  return (void *)((uint8_t *)new_blk + HEADER_SIZE);
}

static void kfree_locked(void *ptr) {
  if (!ptr)
    return;

  uint64_t p = (uint64_t)ptr;
  if (p < HEAP_VMA || p >= heap_top) {
    LOG_ERR("[HEAP] kfree: puntero fuera del heap: %p (heap=[%p, %p))", ptr,
            (void *)HEAP_VMA, (void *)heap_top);
    return;
  }

  block_header_t *blk = (block_header_t *)((uint8_t *)ptr - HEADER_SIZE);

  if (blk->magic != HEAP_MAGIC) {
    LOG_ERR("[HEAP] kfree invalido: ptr=%p blk=%p magic=%p", ptr, (void *)blk,
            (void *)(uint64_t)blk->magic);
    return;
  }

  blk->is_free = 1;
  // Une solo con los libres que le siguen (O(1) normalmente); los que le
  // preceden se unen al pasar kmalloc por encima.
  while (blk->next && blk->next->is_free) {
    if (heap_tail == blk->next)
      heap_tail = blk;
    if (heap_first_free == blk->next)
      heap_first_free = blk;
    blk->size += HEADER_SIZE + blk->next->size;
    blk->next = blk->next->next;
  }
  // NULL = "desconocido, empezar por el principio": no se toca.
  if (heap_first_free && blk < heap_first_free)
    heap_first_free = blk;
}

// ---------------------------------------------------------------------------
// Helper: tamaño usable de un bloque del heap.
// Debe llamarse con heap_lock cogido.
// Devuelve 0 si ptr no es un bloque válido del heap.
// ---------------------------------------------------------------------------
static size_t heap_usable_size_locked(void *ptr) {
  if (!ptr)
    return 0;
  uint64_t p = (uint64_t)ptr;
  if (p < HEAP_VMA || p >= heap_top)
    return 0;
  block_header_t *blk = (block_header_t *)((uint8_t *)ptr - HEADER_SIZE);
  if (blk->magic != HEAP_MAGIC)
    return 0;
  return blk->size;
}

// ---------------------------------------------------------------------------
// Helper: tamaño usable real de un bloque (SLAB o heap).
// Usado por kzalloc y krealloc.
// ---------------------------------------------------------------------------
static size_t usable_size_any(void *ptr) {
  if (!ptr)
    return 0;

  if (slab_is_slab_ptr(ptr)) {
    return slab_usable_size(ptr);
  }
  if (is_large_ptr(ptr))
    return large_size(ptr);

  unsigned long flags = spin_lock_irqsave(&heap_lock);
  size_t s = heap_usable_size_locked(ptr);
  spin_unlock_irqrestore(&heap_lock, flags);
  return s;
}

// ---------------------------------------------------------------------------
// API pública
// ---------------------------------------------------------------------------

void heap_init(void) {
  spin_init(&heap_lock);
  spin_init(&large_lock);

  unsigned long flags = spin_lock_irqsave(&heap_lock);
  heap_top = HEAP_VMA;
  heap_head = NULL;
  heap_grow_locked(HEAP_GROW);
  spin_unlock_irqrestore(&heap_lock, flags);

  LOG_INFO("[HEAP] Heap inicializado en %p (límite por alloc: %lu MB)",
           (void *)HEAP_VMA,
           (unsigned long)(HEAP_MAX_SINGLE_ALLOC / (1024 * 1024)));

  // Inicializar SLAB después del heap. SLAB no depende del heap para
  // crecer (pide páginas al VMM directamente), pero el orden es natural:
  // heap primero, slab después.
  slab_init();
}

static void *kmalloc_any(size_t size, int zero) {
  if (size == 0)
    return NULL;

  // Camino rápido: objetos pequeños → SLAB.
  if (size <= SLAB_MAX_SIZE) {
    return slab_alloc(size);
  }

  // Camino slow: rechazar antes de alinear. La suma size + 15 puede
  // desbordar size_t y convertir una petición enorme en una asignación
  // pequeña, que después el llamante podría sobrescribir.
  if (size > HEAP_MAX_SINGLE_ALLOC || size > SIZE_MAX - 15) {
    LOG_ERR("[HEAP] kmalloc(%lu) excede el límite de %lu bytes",
            (unsigned long)size, (unsigned long)HEAP_MAX_SINGLE_ALLOC);
    return NULL;
  }
  size = (size + 15) & ~(size_t)15;

  if (size >= LARGE_MIN) {
    void *lp = large_alloc(size, zero);
    if (lp)
      return lp;
    large_fallbacks++; // sin hueco fisico contiguo: heap clasico
  }

  unsigned long flags = spin_lock_irqsave(&heap_lock);
  void *result = kmalloc_locked(size);
  spin_unlock_irqrestore(&heap_lock, flags);
  return result;
}

void *kmalloc(size_t size) { return kmalloc_any(size, 1); }
void *kmalloc_dirty(size_t size) { return kmalloc_any(size, 0); }

void kfree(void *ptr) {
  if (!ptr)
    return;

  // Camino rápido: SLAB.
  if (slab_is_slab_ptr(ptr)) {
    slab_free(ptr);
    return;
  }

  if (is_large_ptr(ptr)) {
    large_free(ptr);
    return;
  }

  unsigned long flags = spin_lock_irqsave(&heap_lock);
  kfree_locked(ptr);
  spin_unlock_irqrestore(&heap_lock, flags);
}

void heap_dump(void) {
  // [PANIC] Si estamos en panic, NO coger el lock. Si el panic ocurrió
  // dentro de kmalloc, heap_lock puede estar cogido y nos colgaríamos
  // intentando cogerlo otra vez.
  extern int panic_in_progress(void);
  int locked = !panic_in_progress();
  unsigned long flags = 0;

  if (locked)
    flags = spin_lock_irqsave(&heap_lock);

  LOG_INFO("[HEAP] grandes (paginas directas): %lu bloques, %lu KB (pico %lu KB), "
           "%lu caidas al heap clasico",
           (unsigned long)large_blocks, (unsigned long)(large_pages * 4),
           (unsigned long)(large_peak_pages * 4), (unsigned long)large_fallbacks);
  LOG_INFO("[HEAP] Estado del heap (bloques > %d bytes):", SLAB_MAX_SIZE);
  block_header_t *cur = heap_head;
  int idx = 0;
  while (cur) {
    LOG_INFO("  [%u] addr=%p size=%lu%s magic=%p", idx++, (void *)cur,
             (unsigned long)cur->size, cur->is_free ? " FREE" : " USED",
             (void *)(uint64_t)cur->magic);
    cur = cur->next;
  }

  if (locked)
    spin_unlock_irqrestore(&heap_lock, flags);

  // NO llamar a slab_dump_stats() aquí. El SLAB tiene su propio dump
  // (dump_slab / slab_dump_stats) y ya se invoca por separado desde
  // panic.c. Evitamos así la duplicación.
}

// ---------------------------------------------------------------------------
// Wrappers estilo kernel
// ---------------------------------------------------------------------------

void *kzalloc(size_t size) {
  if (size == 0)
    return NULL;
  void *p = kmalloc(size);
  if (!p)
    return NULL;
  // Pedimos el tamaño real del bloque (redondeado al cache SLAB o al
  // bloque del heap) para no dejar bytes sin inicializar.
  if (is_large_ptr(p))
    return p; // large_alloc ya devuelve las paginas a cero
  size_t usable = usable_size_any(p);
  memset(p, 0, usable);
  return p;
}

void *kcalloc(size_t nmemb, size_t size) {
  if (nmemb == 0 || size == 0)
    return NULL;

  // Overflow check: nmemb * size no debe desbordar size_t.
  if (nmemb > (size_t)-1 / size)
    return NULL;

  size_t total = nmemb * size;
  return kzalloc(total);
}

void *krealloc(void *ptr, size_t new_size) {
  // Casos borde.
  if (ptr == NULL)
    return kmalloc(new_size);
  if (new_size == 0) {
    kfree(ptr);
    return NULL;
  }

  size_t old_usable = usable_size_any(ptr);
  if (old_usable == 0) {
    LOG_ERR("[HEAP] krealloc: puntero inválido %p", ptr);
    return NULL;
  }

  // Caso 1: el bloque actual es SLAB y el nuevo tamaño todavía cabe en
  // el mismo cache. No movemos.
  if (slab_is_slab_ptr(ptr) && new_size <= SLAB_MAX_SIZE) {
    size_t current_cache_size = slab_usable_size(ptr);
    if (new_size <= current_cache_size)
      return ptr;
  }

  // Caso 2: el bloque actual es del heap y ya es suficientemente grande.
  // No movemos.
  if (!slab_is_slab_ptr(ptr) && old_usable >= new_size &&
      (!is_large_ptr(ptr) || new_size >= old_usable / 2))
    return ptr; // un bloque grande que se encoge a la mitad se mueve y devuelve paginas

  // Caso general: alloc nuevo, copiar, liberar viejo.
  void *new_ptr = kmalloc(new_size);
  if (!new_ptr)
    return NULL; // el bloque viejo sigue siendo válido

  size_t to_copy = (old_usable < new_size) ? old_usable : new_size;
  memcpy(new_ptr, ptr, to_copy);
  kfree(ptr);
  return new_ptr;
}

char *kstrdup(const char *s) {
  if (!s)
    return NULL;
  size_t len = strlen(s);
  if (len == (size_t)-1)
    return NULL;
  char *copy = (char *)kmalloc(len + 1);
  if (!copy)
    return NULL;
  memcpy(copy, s, len);
  copy[len] = '\0';
  return copy;
}

char *kstrndup(const char *s, size_t n) {
  if (!s)
    return NULL;
  // Buscar el NUL dentro de los primeros n bytes.
  size_t len = 0;
  while (len < n && s[len] != '\0')
    len++;
  char *copy = (char *)kmalloc(len + 1);
  if (!copy)
    return NULL;
  memcpy(copy, s, len);
  copy[len] = '\0';
  return copy;
}

uint64_t heap_vma_start(void) { return HEAP_VMA; }
uint64_t heap_vma_end(void) { return heap_top; }