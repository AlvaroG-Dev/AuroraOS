#ifndef PAGING_H
#define PAGING_H

#include "memlayout.h"
#include <stdint.h>

#define PAGE_SIZE 0x1000
#define PAGE_ENTRIES 512

// ---------------------------------------------------------------------------
// Ventanas de memoria física
// ---------------------------------------------------------------------------
// PHYS_MAP_BASE: mapea toda la RAM física 1:1 con páginas de 2 MB.
//   Flags: PTE_WRITABLE | PTE_NOCACHE | PTE_GLOBAL | PTE_NX
// MMIO_MAP_BASE: mapea MMIO (framebuffer, PCI BARs) con páginas de 4 KB.
//   Flags: los que pida el driver (PTE_WRITECOMB o PTE_NOCACHE).
//
// Ambas están en la mitad superior del espacio virtual (PML4 entries 256-511),
// así que paging_clone_kernel_space las copia automáticamente al PML4 de
// cada proceso. Cualquier CR3 puede acceder a ellas.
//
//   PHYS_MAP_BASE = 0xFFFF800000000000  (PML4 entry 256)
//   MMIO_MAP_BASE = 0xFFFFC00000000000  (PML4 entry 384)
//   KERNEL_VMA    = 0xFFFFFFFF80000000  (PML4 entry 511)
#define PHYS_MAP_BASE 0xFFFF800000000000ULL
#define MMIO_MAP_BASE 0xFFFFC00000000000ULL

// Cobertura máxima de la ventana física de RAM: 512 GB (todo el rango que
// cabe en una PML4 entry). El mapa real se limita a la RAM detectada.
#define PHYS_MAP_MAX_SIZE (512ULL * 1024 * 1024 * 1024)

#define PTE_PRESENT 0x001
#define PTE_WRITABLE 0x002
#define PTE_USER 0x004
#define PTE_WRITETHRU 0x008
#define PTE_NOCACHE 0x010
#define PTE_ACCESSED 0x020
#define PTE_DIRTY 0x040
#define PTE_HUGE 0x080
#define PTE_GLOBAL 0x100
#define PTE_SPECIAL 0x200 // Shared page; not freed during process teardown.
#define PTE_SHARED_OBJ 0x400 // Pagina de objeto compartido (memfd): fork la comparte.
#define PTE_COW 0x800 // Copy-on-write: frame compartido por fork (ver pf.c).
#define PTE_FRAME 0x000FFFFFFFFFF000ULL
#define PTE_NX (1ULL << 63)
#define PTE_WRITECOMB (PTE_WRITETHRU | PTE_NOCACHE)

#define PML4_INDEX(v) (((v) >> 39) & 0x1FF)
#define PDPT_INDEX(v) (((v) >> 30) & 0x1FF)
#define PD_INDEX(v) (((v) >> 21) & 0x1FF)
#define PT_INDEX(v) (((v) >> 12) & 0x1FF)

uint64_t paging_phys_window_size(uint64_t max_phys_addr);
void paging_init(uint64_t *boot_pml4, uint64_t max_phys_addr);
uint64_t *paging_get_pml4(void);
int paging_map_page(uint64_t virt, uint64_t phys, uint64_t flags);
int paging_map_range(uint64_t virt, uint64_t phys, uint64_t size,
                     uint64_t flags);
int paging_unmap_page(uint64_t virt);
uint64_t paging_get_phys(uint64_t virt);
// [SEC] W^X de la imagen del kernel y flags de la hoja (para pruebas).
void paging_protect_kernel_image(void);
uint64_t paging_kernel_leaf_flags(uint64_t va);
void paging_invalidate_tlb(uint64_t virt);

// [H3] Invalida el TLB de la página 'virt' en TODOS los CPUs online.
// Usar cuando se modifica un mapeo que puede estar cacheado en otras
// CPUs: páginas globales (PTE_GLOBAL), o mapeos del kernel (que están
// en todas las PML4 de proceso). Debe llamarse con IRQs ON.
//
// Si no hay APs activos, degenera en paging_invalidate_tlb.
void paging_invalidate_tlb_global(uint64_t virt);

// VMM: Aloja/libera páginas virtuales continuas usando el PMM
int vmm_alloc_pages(uint64_t vaddr, uint64_t num_pages, uint64_t flags);
void vmm_free_pages(uint64_t vaddr, uint64_t num_pages);

// === FUNCIONES PARA GESTIÓN DE PROCESOS ===
uint64_t paging_clone_kernel_space(void);
int paging_map_page_in(uint64_t *pml4, uint64_t virt, uint64_t phys,
                       uint64_t flags);
void paging_test_set_alloc_fail_after(int successful_allocs);
int paging_unmap_page_in(uint64_t *pml4, uint64_t virt);
uint64_t paging_get_phys_in(uint64_t *pml4, uint64_t virt);
uint64_t paging_count_present_in(uint64_t *pml4, uint64_t start, uint64_t end);
void paging_free_user_space(uint64_t pml4_phys);

// Recorrer un rango de usuario tabla a tabla, saltando lo que no esta mapeado.
// Primera direccion >= *va y < end cuya tabla existe: la deja en *va y devuelve
// el puntero a su PTE (validas las siguientes hasta el limite de 2 MiB). NULL si
// no hay mas. El coste es el de lo mapeado, no el del rango: V8 y Electron
// reservan terabytes.
uint64_t *paging_pt_next(uint64_t *pml4, uint64_t *va, uint64_t end);
// PTE de `va`, creando las tablas que falten. NULL sin memoria.
uint64_t *paging_pte_ensure(uint64_t *pml4, uint64_t va);
// Serializa los cambios de PTE de usuario de un espacio (IRQ cortadas).
unsigned long paging_pt_lock(uint64_t *pml4);
void paging_pt_unlock(uint64_t *pml4, unsigned long flags);
// Pasa la tabla de `from` a `to` (2 MiB, alineados; `to` vacio). prepare: solo crea
// los directorios que falten. 0 u -1 sin memoria.
int paging_pt_move(uint64_t *pml4, uint64_t from, uint64_t to, int prepare);
// Descuelga la tabla que cubre `va` si esta vacia y devuelve su marco (0 si no).
// Quien llama lo libera DESPUES de tlb_flush_mm(..., tables=1).
uint64_t paging_pt_detach(uint64_t *pml4, uint64_t va);

// ---------------------------------------------------------------------------
// Traducción de direcciones físicas <-> virtuales (ventana de RAM)
// ---------------------------------------------------------------------------
static inline void *phys_to_virt(uint64_t phys) {
  return (void *)(PHYS_MAP_BASE + phys);
}

static inline uint64_t virt_to_phys(const void *virt) {
  return (uint64_t)virt - PHYS_MAP_BASE;
}

static inline uint64_t *phys_to_ptr(uint64_t phys) {
  return (uint64_t *)phys_to_virt(phys);
}

static inline int paging_is_canonical(uint64_t virt) {
  return virt <= 0x00007FFFFFFFFFFFULL || virt >= 0xFFFF800000000000ULL;
}

// ---------------------------------------------------------------------------
// Huge pages (2 MB) para el mapeo de la ventana física
// ---------------------------------------------------------------------------
int paging_map_huge_page(uint64_t virt, uint64_t phys, uint64_t flags);

// ---------------------------------------------------------------------------
// MMIO: mapear regiones de MMIO en MMIO_MAP_BASE.
// La ventana MMIO abarca dos entradas PML4 (1 TiB), para admitir BAR PCIe
// de 64 bits colocados por firmware/QEMU por encima de 512 GiB.
// El espacio virtual se calcula como MMIO_MAP_BASE + dirección física; por
// tanto, solo son válidas direcciones físicas dentro de esa ventana.
void *mmio_map(uint64_t phys, uint64_t size, uint64_t flags);

// Deshace un mapeo hecho con mmio_map.
void mmio_unmap(uint64_t phys, uint64_t size);

// [SMP-FIX] Invalida TODO el TLB de todos los CPUs online.
// Se usa tras cambiar CR3 y antes de liberar las tablas de páginas
// del CR3 viejo. Si virt==0, se interpreta como "full flush".
void paging_invalidate_tlb_global(uint64_t virt);

// ---------------------------------------------------------------------------
// [SWAP] Acceso crudo al PTE (sin forzar PTE_PRESENT).
//
// paging_get_pte_in: devuelve 1 si el path de tablas existe (y rellena
//   *pte_out con el valor crudo del PTE, que puede ser 0), 0 si el path
//   no existe (no hay tabla).
//
// paging_set_pte_in: escribe raw_pte en el PTE. El path debe existir.
//   Devuelve 0 si OK, -1 si el path no existe o hay una huge page.
//   Invalida el TLB de la página.
// ---------------------------------------------------------------------------
int paging_get_pte_in(uint64_t *pml4, uint64_t virt, uint64_t *pte_out);
int paging_set_pte_in(uint64_t *pml4, uint64_t virt, uint64_t raw_pte);

#endif