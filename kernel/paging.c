#include "paging.h"
#include "cpu.h"
#include "ipi.h"
#include "klog.h"
#include "pmm.h"
#include "serial.h"
#include "spinlock.h"
#include "string.h"
#include "swap.h"
#include <stddef.h>

#define IA32_PAT_MSR 0x277
static uint64_t *kernel_pml4 = NULL;
int cpu_smap_enabled = 0;

// [C1] Protege el walk + creación de tablas intermedias en paging_map_page_in
// y la modificación de PTEs en paging_unmap_page_in. Orden de adquisición:
//   paging_lock -> pmm_lock
// (nunca al revés; pmm.c no llama a paging).
//
// Uno para la mitad del kernel (compartida) y, para la de usuario, uno por
// espacio (repartidos por hash): antes habia uno solo para toda la maquina y dos
// procesos fallando paginas a la vez se esperaban.
#define PT_LOCKS 64
static struct {
  spinlock_t l;
} __attribute__((aligned(64))) pt_locks[PT_LOCKS + 1];

static inline spinlock_t *pt_lock_of(const uint64_t *pml4, uint64_t virt) {
  if (PML4_INDEX(virt) >= 256 || pml4 == kernel_pml4)
    return &pt_locks[PT_LOCKS].l;
  return &pt_locks[(((uint64_t)pml4 >> 12) * 0x9E3779B97F4A7C15ULL) >> 58].l;
}

/* Test-only allocation fault injection. -1 disables it; 0 fails now. */
static int paging_test_fail_alloc_after = -1;

void paging_invalidate_tlb_global(uint64_t virt) {
  if (virt == 0) {
    // Full flush: recargar CR3 en todos los CPUs. Es lo más simple
    // que garantiza que ningún TLB tiene entradas colgando.
    ipi_tlb_shootdown_all();
  } else {
    // Por página: usar el existente.
    ipi_tlb_shootdown(virt);
  }
}

void paging_test_set_alloc_fail_after(int successful_allocs) {
  paging_test_fail_alloc_after = successful_allocs;
}

static uint64_t *alloc_page_table_early(void) {
  uint64_t phys = pmm_alloc_page();
  if (!phys) {
    LOG_ERR("[PAGING] ERROR: PMM sin páginas libres (early)");
    return NULL;
  }
  uint64_t *pt = (uint64_t *)phys;
  memset(pt, 0, PAGE_SIZE);
  return pt;
}

static uint64_t *alloc_page_table(void) {
  if (paging_test_fail_alloc_after == 0)
    return NULL;
  if (paging_test_fail_alloc_after > 0)
    paging_test_fail_alloc_after--;

  // [FIX] Sin reclaim inline. Antes intentábamos swap_reclaim_one() para
  // liberar 1 página cuando el PMM estaba lleno. Bajo presión sostenida
  // (memhog pidiendo más que RAM+swap), eso livelockeaba: cada #PF
  // liberaba 1 página con ~50 ms de I/O, la mapeaba, el proceso tocaba
  // la siguiente y volvía a empezar. Efectivo a 80 KB/s en lugar de
  // morir por OOM en segundos.
  //
  // kswapd (contexto propio, puede dormir) hace todo el reclaim en
  // background. Si aún así no hay páginas, el PF handler falla rápido y
  // mata al proceso por OOM — es lo correcto cuando la demanda excede
  // la memoria disponible.
  uint64_t phys = pmm_alloc_page();
  if (!phys) {
    LOG_ERR("[PAGING] ERROR: PMM sin páginas libres");
    return NULL;
  }
  uint64_t *pt = (uint64_t *)phys_to_virt(phys);
  memset(pt, 0, PAGE_SIZE);
  return pt;
}

static void pat_init(void) {
  uint64_t pat = rdmsr(IA32_PAT_MSR);
  pat &= ~(0xFFULL << 24);
  pat |= (0x01ULL << 24);
  wrmsr(IA32_PAT_MSR, pat);
  LOG_INFO("[PAGING] IA32_PAT MSR: PAT3 = Write-Combining (WC)");
}

static uint64_t *split_huge_page(uint64_t *pd, uint64_t pd_idx) {
  uint64_t huge_entry = pd[pd_idx];
  uint64_t huge_phys_base = huge_entry & ~((uint64_t)0x1FFFFF);

  // [H2] Conservar bits bajos (PRESENT/WRITABLE/USER/PWT/PCD/A/D/GLOBAL)
  // Y el bit NX (bit 63), que antes se perdía al hacer & 0xFFF.
  uint64_t inherit_low = (huge_entry & 0xFFF) & ~PTE_HUGE;
  uint64_t inherit_high = huge_entry & PTE_NX;

  uint64_t *new_pt = alloc_page_table();
  if (!new_pt)
    return NULL;

  for (int i = 0; i < PAGE_ENTRIES; i++) {
    new_pt[i] = (huge_phys_base + (uint64_t)i * PAGE_SIZE) | inherit_low |
                inherit_high | PTE_PRESENT;
  }

  uint64_t new_pt_phys = virt_to_phys(new_pt);
  pd[pd_idx] = (new_pt_phys & PTE_FRAME) | PTE_PRESENT | PTE_WRITABLE |
               (huge_entry & PTE_USER);

  return new_pt;
}

static void clear_nx_range(uint64_t start, uint64_t end) {
  uint64_t pages_found = 0;
  uint64_t pages_cleared = 0;

  for (uint64_t va = start & ~0xFFFULL; va < end; va += PAGE_SIZE) {
    uint64_t pml4_idx = PML4_INDEX(va);
    uint64_t pdpt_idx = PDPT_INDEX(va);
    uint64_t pd_idx = PD_INDEX(va);
    uint64_t pt_idx = PT_INDEX(va);

    if (!(kernel_pml4[pml4_idx] & PTE_PRESENT))
      continue;
    uint64_t *pdpt =
        (uint64_t *)phys_to_virt(kernel_pml4[pml4_idx] & PTE_FRAME);
    if (!(pdpt[pdpt_idx] & PTE_PRESENT))
      continue;

    if (pdpt[pdpt_idx] & PTE_HUGE) {
      pages_found++;
      if (pdpt[pdpt_idx] & PTE_NX)
        pages_cleared++;
      pdpt[pdpt_idx] &= ~PTE_NX;
      continue;
    }

    uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[pdpt_idx] & PTE_FRAME);
    if (!(pd[pd_idx] & PTE_PRESENT))
      continue;

    if (pd[pd_idx] & PTE_HUGE) {
      pages_found++;
      if (pd[pd_idx] & PTE_NX)
        pages_cleared++;
      pd[pd_idx] &= ~PTE_NX;
      continue;
    }

    uint64_t *pt = (uint64_t *)phys_to_virt(pd[pd_idx] & PTE_FRAME);
    if (!(pt[pt_idx] & PTE_PRESENT))
      continue;
    pages_found++;
    if (pt[pt_idx] & PTE_NX)
      pages_cleared++;
    pt[pt_idx] &= ~PTE_NX;
  }

  uint64_t cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
  __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");

  LOG_INFO("[PAGING] clear_nx_range: %lu páginas encontradas, %lu limpiadas",
           (unsigned long)pages_found, (unsigned long)pages_cleared);
}

// ---------------------------------------------------------------------------
// [SEC] W^X del kernel (Plan_Seguridad S3): .text RX, .rodata R-NX, datos RW-NX,
// tanto en la imagen (KERNEL_VMA) como en su alias del mapa fisico directo.
// ---------------------------------------------------------------------------
// Puntero a la PTE hoja de `va` (parte la pagina de 2 MB si hace falta).
// NULL si no esta mapeada o es de 1 GB.
static uint64_t *kernel_pte_slot(uint64_t va, int split) {
  uint64_t e = kernel_pml4[PML4_INDEX(va)];
  if (!(e & PTE_PRESENT))
    return NULL;
  uint64_t *pdpt = (uint64_t *)phys_to_virt(e & PTE_FRAME);
  e = pdpt[PDPT_INDEX(va)];
  if (!(e & PTE_PRESENT) || (e & PTE_HUGE))
    return NULL;
  uint64_t *pd = (uint64_t *)phys_to_virt(e & PTE_FRAME);
  e = pd[PD_INDEX(va)];
  if (!(e & PTE_PRESENT))
    return NULL;
  uint64_t *pt;
  if (e & PTE_HUGE) {
    if (!split)
      return NULL;
    pt = split_huge_page(pd, PD_INDEX(va));
    if (!pt)
      return NULL;
  } else {
    pt = (uint64_t *)phys_to_virt(e & PTE_FRAME);
  }
  if (!(pt[PT_INDEX(va)] & PTE_PRESENT))
    return NULL;
  return &pt[PT_INDEX(va)];
}

// Flags de la pagina hoja de `va` (0 si no esta mapeada). Para pruebas.
uint64_t paging_kernel_leaf_flags(uint64_t va) {
  uint64_t e = kernel_pml4[PML4_INDEX(va)];
  if (!(e & PTE_PRESENT))
    return 0;
  uint64_t *pdpt = (uint64_t *)phys_to_virt(e & PTE_FRAME);
  e = pdpt[PDPT_INDEX(va)];
  if (!(e & PTE_PRESENT))
    return 0;
  if (e & PTE_HUGE)
    return e;
  uint64_t *pd = (uint64_t *)phys_to_virt(e & PTE_FRAME);
  e = pd[PD_INDEX(va)];
  if (!(e & PTE_PRESENT))
    return 0;
  if (e & PTE_HUGE)
    return e;
  uint64_t *pt = (uint64_t *)phys_to_virt(e & PTE_FRAME);
  return pt[PT_INDEX(va)];
}

static uint64_t wx_pages;
static int wx_apply(uint64_t start, uint64_t end, uint64_t clear, uint64_t set) {
  int bad = 0;
  for (uint64_t va = start & ~0xFFFULL; va < end; va += PAGE_SIZE) {
    uint64_t *slot = kernel_pte_slot(va, 1);
    if (!slot) {
      bad++;
      continue;
    }
    *slot = (*slot & ~clear) | set;
    __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
    wx_pages++;
  }
  return bad;
}

void paging_protect_kernel_image(void) {
  extern uint8_t __text_start, __text_end, __rodata_start, __data_start;
  extern uint8_t _kernel_end;
  uint64_t t0 = (uint64_t)&__text_start, t1 = (uint64_t)&__text_end;
  uint64_t r0 = (uint64_t)&__rodata_start, r1 = (uint64_t)&__data_start;
  uint64_t d1 = (uint64_t)&_kernel_end;
  t1 = (t1 + 0xFFF) & ~0xFFFULL;
  int bad = 0;
  // Imagen: .text solo ejecutable; .rodata (y tablas) solo lectura y no
  // ejecutable; datos/bss no ejecutables.
  bad += wx_apply(t0, t1, PTE_WRITABLE | PTE_NX, 0);
  bad += wx_apply(r0, r1, PTE_WRITABLE, PTE_NX);
  bad += wx_apply(r1, d1, 0, PTE_NX);
  // Alias en el mapa fisico directo: sin escritura ni ejecucion sobre codigo
  // y constantes (si no, W^X se esquiva escribiendo por el alias).
  uint64_t p0 = t0 - KERNEL_VMA, p1 = r1 - KERNEL_VMA;
  bad += wx_apply(PHYS_MAP_BASE + p0, PHYS_MAP_BASE + p1, PTE_WRITABLE, PTE_NX);
  uint64_t cr3;
  __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
  __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
  LOG_INFO("[SEC] W^X kernel: .text=%lu KB RX, rodata=%lu KB RO+NX, %lu paginas "
           "ajustadas%s",
           (unsigned long)((t1 - t0) >> 10), (unsigned long)((r1 - r0) >> 10),
           (unsigned long)wx_pages, bad ? " (con paginas sin mapear)" : "");
}

static int paging_map_huge_page_early(uint64_t virt, uint64_t phys,
                                      uint64_t flags) {
  if ((virt & 0x1FFFFF) != 0 || (phys & 0x1FFFFF) != 0) {
    LOG_ERR("[PAGING] paging_map_huge_page: alineación inválida");
    return -1;
  }

  uint64_t pml4_idx = PML4_INDEX(virt);
  uint64_t pdpt_idx = PDPT_INDEX(virt);
  uint64_t pd_idx = PD_INDEX(virt);

  uint64_t intermediate_flags = PTE_PRESENT | PTE_WRITABLE;

  if (!(kernel_pml4[pml4_idx] & PTE_PRESENT)) {
    uint64_t *new_pdpt = alloc_page_table_early();
    if (!new_pdpt)
      return -1;
    kernel_pml4[pml4_idx] =
        ((uint64_t)new_pdpt & PTE_FRAME) | intermediate_flags;
  }
  uint64_t *pdpt = (uint64_t *)(kernel_pml4[pml4_idx] & PTE_FRAME);

  if (!(pdpt[pdpt_idx] & PTE_PRESENT)) {
    uint64_t *new_pd = alloc_page_table_early();
    if (!new_pd)
      return -1;
    pdpt[pdpt_idx] = ((uint64_t)new_pd & PTE_FRAME) | intermediate_flags;
  }
  uint64_t *pd = (uint64_t *)(pdpt[pdpt_idx] & PTE_FRAME);

  pd[pd_idx] = (phys & ~0x1FFFFFULL) | (flags & 0xFFF) | PTE_PRESENT | PTE_HUGE;

  paging_invalidate_tlb(virt);
  return 0;
}

uint64_t paging_phys_window_size(uint64_t max_phys_addr) {
  if (max_phys_addr == 0)
    return 0;

  if (max_phys_addr >= PHYS_MAP_MAX_SIZE)
    return PHYS_MAP_MAX_SIZE;

  uint64_t remainder = max_phys_addr & 0x1FFFFFULL;
  if (remainder != 0)
    max_phys_addr += 0x200000ULL - remainder;

  return max_phys_addr;
}

// ---------------------------------------------------------------------------
// [PF-SLOW] Callback del pre-touch. Se invoca una vez por cada rango
// EFI_CONVENTIONAL_MEMORY. Lee (NUNCA escribe) el primer byte de cada
// página de 2 MB completamente contenida en el rango.
//
// - La lectura ya dispara el EPT fault bajo KVM: no hace falta escribir.
// - No escribimos porque cualquier byte podría caer en MMIO si el
//   firmware reporta un rango mal alineado. Escribir en MMIO puede
//   colgar el bus o disparar efectos laterales.
// - Alineamos HACIA ARRIBA a 2 MB y comprobamos que la página completa
//   cabe en [start, end), así ningún acceso sale del rango usable.
// ---------------------------------------------------------------------------
static void touch_ram_range(uint64_t start, uint64_t end, void *ctx) {
  (void)ctx;
  volatile uint8_t *base = (volatile uint8_t *)PHYS_MAP_BASE;

  uint64_t pa = (start + 0x1FFFFFULL) & ~0x1FFFFFULL;
  for (; pa + 0x200000ULL <= end; pa += 0x200000ULL) {
    volatile uint8_t v = base[pa];
    (void)v;
  }
}

static void map_phys_window(uint64_t max_phys_addr) {
  uint64_t size = paging_phys_window_size(max_phys_addr);
  if (size == 0) {
    LOG_WARN("[PAGING] map_phys_window: max_phys_addr == 0, no se mapea nada");
    return;
  }

  if (max_phys_addr > PHYS_MAP_MAX_SIZE) {
    LOG_WARN("[PAGING] RAM física excede la ventana directa: "
             "limitando el mapeo a %lu GB",
             (unsigned long)(PHYS_MAP_MAX_SIZE / (1024 * 1024 * 1024)));
  }

  LOG_INFO("[PAGING] Mapeando ventana fisica: %p - %p (%lu MB)",
           (void *)PHYS_MAP_BASE, (void *)(PHYS_MAP_BASE + size),
           (unsigned long)(size / (1024 * 1024)));

  uint64_t flags = PTE_WRITABLE | PTE_GLOBAL | PTE_NX; // RAM = Write-Back

  for (uint64_t off = 0; off < size; off += 0x200000) {
    if (paging_map_huge_page_early(PHYS_MAP_BASE + off, off, flags) != 0) {
      LOG_ERR("[PAGING] map_phys_window: fallo mapeando %p",
              (void *)(PHYS_MAP_BASE + off));
      return;
    }
  }

  LOG_INFO("[PAGING] Ventana fisica mapeada (%lu entradas de 2 MB)",
           (unsigned long)(size / 0x200000));

  // ---------------------------------------------------------------------
  // [PF-SLOW] Pre-touch de la RAM real.
  //
  // Bajo KVM con EPT, la primera lectura/escritura del guest a cada
  // huge page fisica (2 MB) dispara un EPT fault que cuesta ~600 us
  // en el host. Pre-tocar AQUI cada pagina de 2 MB de RAM concentra
  // ese coste en el boot y evita los [PF-SLOW] de runtime.
  //
  // IMPORTANTE: solo tocamos rangos EFI_CONVENTIONAL_MEMORY. El bucle
  // anterior recorria TODO el rango fisico hasta max_phys_addr, lo
  // que incluye MMIO (framebuffer, IOAPIC, LAPIC, BARs PCI, HPET...).
  // En segun que firmware, escribir a un registro MMIO concreto
  // cuelga el bus o dispara un MCE; en VBox con EPT puede hacer que
  // el hipervisor aborte la VM. Solo tocamos RAM, y solo lectura:
  // la lectura ya dispara el EPT fault, escribir no aporta nada y
  // si es MMIO sí puede tener efectos laterales.
  //
  // En metal real el EPT no existe y esto es esencialmente no-op.
  // ---------------------------------------------------------------------
  {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t t0 = ((uint64_t)hi << 32) | lo;

    pmm_for_each_usable(touch_ram_range, NULL);

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t t1 = ((uint64_t)hi << 32) | lo;

    // klog_get_tsc_freq() devuelve 2600000000 (default) hasta que
    // klog_calibrate_tsc se ejecute en kmain_task. El valor es
    // aproximado pero util como orden de magnitud.
    uint64_t freq = klog_get_tsc_freq();
    uint64_t us = freq ? (t1 - t0) * 1000000ULL / freq : 0;

    LOG_INFO("[PAGING] Pre-touch RAM usable (%lu MB de ventana) en ~%lu us",
             (unsigned long)(size / (1024 * 1024)), (unsigned long)us);
  }
}

void paging_init(uint64_t *boot_pml4, uint64_t max_phys_addr) {
  for (int i = 0; i <= PT_LOCKS; i++)
    spin_init(&pt_locks[i].l);
  kernel_pml4 = boot_pml4;
  uint64_t boot_pml4_phys = (uint64_t)boot_pml4;

  pat_init();

  {
    uint64_t cr4 = read_cr4();
    LOG_INFO("[PAGING] CR4 inicial = %p (LA57=%d PCIDE=%d SMEP=%d SMAP=%d)",
             (void *)cr4, (int)((cr4 >> 12) & 1), (int)((cr4 >> 17) & 1),
             (int)((cr4 >> 20) & 1), (int)((cr4 >> 21) & 1));

    int cr4_changed = 0;

    if (cr4 & (1ULL << 12)) {
      LOG_WARN("[PAGING] LA57 activo, desactivando...");
      cr4 &= ~(1ULL << 12);
      cr4_changed = 1;
    }

    if (cr4 & (1ULL << 17)) {
      LOG_INFO("[PAGING] PCID activo, desactivando...");
      cr4 &= ~(1ULL << 17);
      cr4_changed = 1;
    }

    if (cr4_changed) {
      write_cr4(cr4);
      uint64_t cr4_after = read_cr4();
      LOG_INFO("[PAGING] CR4 tras desactivar = %p (LA57=%d PCIDE=%d)",
               (void *)cr4_after, (int)((cr4_after >> 12) & 1),
               (int)((cr4_after >> 17) & 1));
    } else {
      LOG_INFO("[PAGING] CR4 ya estaba limpio (sin LA57, sin PCID)");
    }
  }

  map_phys_window(max_phys_addr);

  kernel_pml4 = (uint64_t *)phys_to_virt(boot_pml4_phys);
  LOG_INFO("[PAGING] kernel_pml4 virtual = %p (físico = %p)",
           (void *)kernel_pml4, (void *)boot_pml4_phys);

  {
    LOG_INFO("[PAGING] Identity map 0x7000-0x9000 (trampoline SMP)");
    int ok = 1;
    for (uint64_t pa = 0x7000; pa < 0x9000; pa += PAGE_SIZE) {
      int rc = paging_map_page_in(kernel_pml4, pa, pa,
                                  PTE_PRESENT | PTE_WRITABLE | PTE_GLOBAL);
      if (rc != 0) {
        LOG_ERR("[PAGING] fallo mapeando 0x%llx (rc=%d)",
                (unsigned long long)pa, rc);
        ok = 0;
      }
    }
    if (ok) {
      LOG_INFO("[PAGING] Identity map 0x7000-0x9000 OK");
    }
  }

  if (cpu_has_nx()) {
    uint64_t efer = rdmsr(MSR_EFER);
    efer |= EFER_NXE;
    wrmsr(MSR_EFER, efer);
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
    LOG_INFO("[PAGING] NX habilitado (EFER.NXE=1)");
  } else {
    LOG_WARN("[PAGING] CPU sin soporte NX");
  }

  extern uint8_t __text_start;
  extern uint8_t __text_end;
  clear_nx_range((uint64_t)&__text_start, (uint64_t)&__text_end);
  LOG_INFO("[PAGING] .text del kernel marcado como ejecutable");

  if (cpu_has_smep()) {
    uint64_t cr4 = read_cr4();
    cr4 |= (1ULL << 20);
    write_cr4(cr4);
    LOG_INFO("[PAGING] SMEP habilitado (CR4.SMEP=1)");
  } else {
    LOG_WARN("[PAGING] CPU sin soporte SMEP");
  }

  if (cpu_has_smap()) {
    uint64_t cr4 = read_cr4();
    cr4 |= (1ULL << 21);
    write_cr4(cr4);
    cpu_smap_enabled = 1;
    LOG_INFO("[PAGING] SMAP habilitado (CR4.SMAP=1)");
  } else {
    LOG_WARN("[PAGING] CPU sin soporte SMAP");
  }

  uint64_t cr4_final = read_cr4();
  LOG_INFO("[PAGING] CR4 final = %p (LA57=%d PCIDE=%d SMEP=%d SMAP=%d)",
           (void *)cr4_final, (int)((cr4_final >> 12) & 1),
           (int)((cr4_final >> 17) & 1), (int)((cr4_final >> 20) & 1),
           (int)((cr4_final >> 21) & 1));

  LOG_INFO("[PAGING] PML4 virtual en %p | Modo: PHYS_MAP_BASE + MMIO_MAP_BASE",
           (void *)kernel_pml4);

  // Las dos entradas PML4 de la ventana MMIO (1 TiB) se crean ya: los
  // procesos copian kernel_pml4[256..511] al nacer, asi que una entrada
  // creada despues por mmio_map (p. ej. un BAR de 64 bits por encima de
  // 512 GiB, que UEFI coloca asi y BIOS no) no llegaria a los procesos
  // existentes y daria #PF al tocar el BAR bajo su CR3 (sin USB -> sin /data).
  for (uint64_t i = PML4_INDEX(MMIO_MAP_BASE); i <= PML4_INDEX(MMIO_MAP_BASE) + 1; i++) {
    if (kernel_pml4[i] & PTE_PRESENT)
      continue;
    uint64_t *pdpt = alloc_page_table_early();
    if (pdpt)
      kernel_pml4[i] = ((uint64_t)pdpt & PTE_FRAME) | PTE_PRESENT | PTE_WRITABLE;
  }
  // Igual para la region del SLAB (memlayout.h): una sola entrada PML4.
  _Static_assert(PML4_INDEX(SLAB_VMA) == PML4_INDEX(SLAB_END - 1),
                 "el SLAB debe caber en una entrada PML4");
  if (!(kernel_pml4[PML4_INDEX(SLAB_VMA)] & PTE_PRESENT)) {
    uint64_t *pdpt = alloc_page_table_early();
    if (pdpt)
      kernel_pml4[PML4_INDEX(SLAB_VMA)] =
          ((uint64_t)pdpt & PTE_FRAME) | PTE_PRESENT | PTE_WRITABLE;
  }
}

uint64_t *paging_get_pml4(void) { return kernel_pml4; }

int paging_map_page(uint64_t virt, uint64_t phys, uint64_t flags) {
  if (!paging_is_canonical(virt))
    return -1;
  return paging_map_page_in(kernel_pml4, virt, phys, flags);
}

int paging_map_range(uint64_t virt, uint64_t phys, uint64_t size,
                     uint64_t flags) {
  if (size == 0)
    return 0;

  uint64_t last_virt = virt + size - 1;
  uint64_t last_phys = phys + size - 1;
  if (last_virt < virt || last_phys < phys)
    return -1;
  if (last_phys > PTE_FRAME + PAGE_SIZE - 1)
    return -1;

  if (!paging_is_canonical(virt) || !paging_is_canonical(last_virt))
    return -1;
  int virt_low = virt <= 0x00007FFFFFFFFFFFULL;
  int last_virt_low = last_virt <= 0x00007FFFFFFFFFFFULL;
  int virt_high = virt >= 0xFFFF800000000000ULL;
  int last_virt_high = last_virt >= 0xFFFF800000000000ULL;
  if (virt_low != last_virt_low || virt_high != last_virt_high)
    return -1;

  for (uint64_t off = 0; off < size; off += PAGE_SIZE) {
    if (paging_map_page(virt + off, phys + off, flags) != 0)
      return -1;
  }
  return 0;
}

int paging_unmap_page(uint64_t virt) {
  if (!paging_is_canonical(virt))
    return -1;
  uint64_t pml4_idx = PML4_INDEX(virt);
  uint64_t pdpt_idx = PDPT_INDEX(virt);
  uint64_t pd_idx = PD_INDEX(virt);
  uint64_t pt_idx = PT_INDEX(virt);

  uint64_t *pml4 = kernel_pml4;
  if (!(pml4[pml4_idx] & PTE_PRESENT))
    return -1;
  uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[pml4_idx] & PTE_FRAME);

  if (!(pdpt[pdpt_idx] & PTE_PRESENT))
    return -1;
  uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[pdpt_idx] & PTE_FRAME);

  if (!(pd[pd_idx] & PTE_PRESENT))
    return -1;
  if (pd[pd_idx] & PTE_HUGE)
    return -1;
  uint64_t *pt = (uint64_t *)phys_to_virt(pd[pd_idx] & PTE_FRAME);

  pt[pt_idx] = 0;
  paging_invalidate_tlb(virt);
  return 0;
}

uint64_t paging_get_phys(uint64_t virt) {
  if (!paging_is_canonical(virt))
    return 0;
  return paging_get_phys_in(kernel_pml4, virt);
}

void paging_invalidate_tlb(uint64_t virt) {
  __asm__ volatile("invlpg (%0)" : : "r"(virt) : "memory");
}

int vmm_alloc_pages(uint64_t vaddr, uint64_t num_pages, uint64_t flags) {
  if (num_pages == 0)
    return -1;

  for (uint64_t i = 0; i < num_pages; i++) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) {
      for (uint64_t j = 0; j < i; j++) {
        uint64_t v = vaddr + j * PAGE_SIZE;
        uint64_t p = paging_get_phys(v);
        if (p) {
          paging_unmap_page(v);
          pmm_free_page(p);
        }
      }
      return -1;
    }
    if (paging_map_page(vaddr + i * PAGE_SIZE, phys, flags) != 0) {
      pmm_free_page(phys);
      for (uint64_t j = 0; j < i; j++) {
        uint64_t v = vaddr + j * PAGE_SIZE;
        uint64_t p = paging_get_phys(v);
        if (p) {
          paging_unmap_page(v);
          pmm_free_page(p);
        }
      }
      return -1;
    }
  }
  return 0;
}

void vmm_free_pages(uint64_t vaddr, uint64_t num_pages) {
  for (uint64_t i = 0; i < num_pages; i++) {
    uint64_t v = vaddr + i * PAGE_SIZE;
    uint64_t phys = paging_get_phys(v);
    if (phys) {
      paging_unmap_page(v);
      pmm_free_page(phys);
    }
  }
}

uint64_t paging_clone_kernel_space(void) {
  uint64_t phys = pmm_alloc_page();
  if (!phys) {
    LOG_ERR("[PAGING] ERROR: no se pudo asignar PML4 para proceso");
    return 0;
  }
  uint64_t *new_pml4 = (uint64_t *)phys_to_virt(phys);
  memset(new_pml4, 0, PAGE_SIZE);

  for (int i = 256; i < 512; i++) {
    new_pml4[i] = kernel_pml4[i];
  }

  return phys;
}

int paging_map_page_in(uint64_t *pml4, uint64_t virt, uint64_t phys,
                       uint64_t flags) {
  if (!pml4 || !paging_is_canonical(virt))
    return -1;

  uint64_t pml4_idx = PML4_INDEX(virt);
  if ((flags & PTE_USER) && pml4_idx >= 256)
    return -1;

  spinlock_t *ptl = pt_lock_of(pml4, virt);
  unsigned long lock_flags = spin_lock_irqsave(ptl);
  int ret = -1;

  uint64_t pdpt_idx = PDPT_INDEX(virt);
  uint64_t pd_idx = PD_INDEX(virt);
  uint64_t pt_idx = PT_INDEX(virt);

  uint64_t intermediate_flags = PTE_PRESENT | PTE_WRITABLE;
  if (flags & PTE_USER)
    intermediate_flags |= PTE_USER;

  uint64_t old_pml4 = pml4[pml4_idx];
  int was_present = 1;
  uint64_t old_pdpt = 0;
  int created_pml4 = 0;
  int created_pdpt = 0;

  if (!(old_pml4 & PTE_PRESENT)) {
    uint64_t *new_pdpt = alloc_page_table();
    if (!new_pdpt)
      goto out;
    pml4[pml4_idx] = (virt_to_phys(new_pdpt) & PTE_FRAME) | intermediate_flags;
    created_pml4 = 1;
  } else {
    if (flags & PTE_USER)
      pml4[pml4_idx] |= PTE_USER;
    if (flags & PTE_WRITABLE)
      pml4[pml4_idx] |= PTE_WRITABLE;
  }
  uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[pml4_idx] & PTE_FRAME);
  old_pdpt = pdpt[pdpt_idx];

  if (!(old_pdpt & PTE_PRESENT)) {
    uint64_t *new_pd = alloc_page_table();
    if (!new_pd) {
      if (created_pml4) {
        pmm_free_page(pml4[pml4_idx] & PTE_FRAME);
        pml4[pml4_idx] = old_pml4;
      }
      goto out;
    }
    pdpt[pdpt_idx] = (virt_to_phys(new_pd) & PTE_FRAME) | intermediate_flags;
    created_pdpt = 1;
  } else {
    if (flags & PTE_USER)
      pdpt[pdpt_idx] |= PTE_USER;
    if (flags & PTE_WRITABLE)
      pdpt[pdpt_idx] |= PTE_WRITABLE;
  }
  uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[pdpt_idx] & PTE_FRAME);

  if ((pd[pd_idx] & PTE_PRESENT) && (pd[pd_idx] & PTE_HUGE)) {
    uint64_t *split_pt = split_huge_page(pd, pd_idx);
    if (!split_pt) {
      if (created_pdpt) {
        pmm_free_page(pdpt[pdpt_idx] & PTE_FRAME);
        pdpt[pdpt_idx] = old_pdpt;
      }
      if (created_pml4) {
        pmm_free_page(pml4[pml4_idx] & PTE_FRAME);
        pml4[pml4_idx] = old_pml4;
      }
      goto out;
    }
  }

  if (!(pd[pd_idx] & PTE_PRESENT)) {
    uint64_t *new_pt = alloc_page_table();
    if (!new_pt) {
      if (created_pdpt) {
        pmm_free_page(pdpt[pdpt_idx] & PTE_FRAME);
        pdpt[pdpt_idx] = old_pdpt;
      }
      if (created_pml4) {
        pmm_free_page(pml4[pml4_idx] & PTE_FRAME);
        pml4[pml4_idx] = old_pml4;
      }
      goto out;
    }
    pd[pd_idx] = (virt_to_phys(new_pt) & PTE_FRAME) | intermediate_flags;
  } else {
    if (flags & PTE_USER)
      pd[pd_idx] |= PTE_USER;
    if (flags & PTE_WRITABLE)
      pd[pd_idx] |= PTE_WRITABLE;
  }
  uint64_t *pt = (uint64_t *)phys_to_virt(pd[pd_idx] & PTE_FRAME);

  // [H4] Avisar si estamos sobrescribiendo un mapeo existente con otra
  // página física. Silencioso si es el mismo phys (idempotente) o si
  // la PTE estaba vacía.
  uint64_t old_entry = pt[pt_idx];
  was_present = old_entry & PTE_PRESENT;
  if ((old_entry & PTE_PRESENT) &&
      ((old_entry & PTE_FRAME) != (phys & PTE_FRAME))) {
    LOG_TRACE("[PAGING] remap: virt=%p old_phys=%p new_phys=%p", (void *)virt,
              (void *)(old_entry & PTE_FRAME), (void *)(phys & PTE_FRAME));
  }

  pt[pt_idx] = (phys & PTE_FRAME) | (flags & (0xFFF | PTE_NX)) | PTE_PRESENT;
  ret = 0;

out:
  spin_unlock_irqrestore(ptl, lock_flags);
  // La CPU no guarda en el TLB las entradas no presentes.
  if (ret == 0 && was_present)
    paging_invalidate_tlb(virt);
  return ret;
}

int paging_unmap_page_in(uint64_t *pml4, uint64_t virt) {
  if (!pml4 || !paging_is_canonical(virt))
    return -1;

  spinlock_t *ptl = pt_lock_of(pml4, virt);
  unsigned long lock_flags = spin_lock_irqsave(ptl);
  int ret = -1;

  uint64_t pml4_idx = PML4_INDEX(virt);
  uint64_t pdpt_idx = PDPT_INDEX(virt);
  uint64_t pd_idx = PD_INDEX(virt);
  uint64_t pt_idx = PT_INDEX(virt);

  if (!(pml4[pml4_idx] & PTE_PRESENT))
    goto out;
  uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[pml4_idx] & PTE_FRAME);
  if (!(pdpt[pdpt_idx] & PTE_PRESENT))
    goto out;
  uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[pdpt_idx] & PTE_FRAME);
  if (!(pd[pd_idx] & PTE_PRESENT))
    goto out;
  if (pd[pd_idx] & PTE_HUGE)
    goto out;
  uint64_t *pt = (uint64_t *)phys_to_virt(pd[pd_idx] & PTE_FRAME);
  if (!(pt[pt_idx] & PTE_PRESENT))
    goto out;

  pt[pt_idx] = 0;
  ret = 0;

out:
  spin_unlock_irqrestore(ptl, lock_flags);
  if (ret == 0)
    paging_invalidate_tlb(virt);
  return ret;
}

// Paginas presentes en [start,end) saltando los niveles vacios de la tabla:
// coste proporcional a lo mapeado, no al tamano del rango (V8/Electron reserva
// terabytes y recorrer pagina a pagina dejaba la CPU minutos con IRQs apagadas).
uint64_t paging_count_present_in(uint64_t *pml4, uint64_t start,
                                 uint64_t end) {
  uint64_t n = 0;
  if (!pml4)
    return 0;
  uint64_t va = start & ~0xFFFULL;
  if (end > 0x0000800000000000ULL)
    end = 0x0000800000000000ULL;
  uint64_t *pte;
  while ((pte = paging_pt_next(pml4, &va, end)) != NULL) {
    uint64_t stop = (va | 0x1FFFFF) + 1;
    if (stop > end)
      stop = end;
    for (; va < stop; va += PAGE_SIZE)
      n += *pte++ & PTE_PRESENT;
  }
  return n;
}

uint64_t paging_get_phys_in(uint64_t *pml4, uint64_t virt) {
  if (!pml4 || !paging_is_canonical(virt))
    return 0;
  uint64_t pml4_idx = PML4_INDEX(virt);
  uint64_t pdpt_idx = PDPT_INDEX(virt);
  uint64_t pd_idx = PD_INDEX(virt);
  uint64_t pt_idx = PT_INDEX(virt);

  if (!(pml4[pml4_idx] & PTE_PRESENT))
    return 0;
  uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[pml4_idx] & PTE_FRAME);

  if (!(pdpt[pdpt_idx] & PTE_PRESENT))
    return 0;
  uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[pdpt_idx] & PTE_FRAME);

  if (!(pd[pd_idx] & PTE_PRESENT))
    return 0;
  if (pd[pd_idx] & PTE_HUGE) {
    return (pd[pd_idx] & PTE_FRAME) + (virt & 0x1FFFFF);
  }
  uint64_t *pt = (uint64_t *)phys_to_virt(pd[pd_idx] & PTE_FRAME);

  if (!(pt[pt_idx] & PTE_PRESENT))
    return 0;
  return (pt[pt_idx] & PTE_FRAME) | (virt & 0xFFF);
}

// ---------------------------------------------------------------------------
// paging_free_user_space: libera todas las páginas de usuario y las
// tablas intermedias del PML4 dado, y el propio PML4.
//
// Nadie puede estar usandolo: el proceso ha muerto o ya cargo otro CR3.
// ---------------------------------------------------------------------------
void paging_free_user_space(uint64_t pml4_phys) {
  if (!pml4_phys)
    return;

  // Una CPU ociosa puede conservar cargado este espacio (tlb_switch).
  tlb_release_mm(pml4_phys);

  uint64_t *pml4 = (uint64_t *)phys_to_virt(pml4_phys);
  spinlock_t *ptl = pt_lock_of(pml4, 0);

  // El cerrojo solo se coge para descolgar cada tabla; vaciarla ya no necesita
  // proteccion. Antes se tenia, con las IRQ cortadas, durante toda la salida del
  // proceso, y paraba los fallos de pagina de todos los demas.
  for (int i = 0; i < 256; i++) {
    if (!(pml4[i] & PTE_PRESENT))
      continue;
    uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[i] & PTE_FRAME);

    for (int j = 0; j < 512; j++) {
      if (!(pdpt[j] & PTE_PRESENT))
        continue;
      uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[j] & PTE_FRAME);

      for (int k = 0; k < 512; k++) {
        if (!(pd[k] & PTE_PRESENT))
          continue;
        unsigned long lf = spin_lock_irqsave(ptl);
        uint64_t e = pd[k];
        pd[k] = 0;
        spin_unlock_irqrestore(ptl, lf);
        if (!(e & PTE_PRESENT) || (e & PTE_HUGE))
          continue;

        uint64_t *pt = (uint64_t *)phys_to_virt(e & PTE_FRAME);
        for (int l = 0; l < 512; l++) {
          uint64_t raw = pt[l];
          if (raw & PTE_PRESENT) {
            if (!(raw & PTE_SPECIAL))
              pmm_free_page(raw & PTE_FRAME);
          } else if (raw && pte_is_swap(raw)) {
            // [FIX] Página en swap. Liberar el slot; si no, queda
            // huérfano hasta el siguiente reboot.
            swap_free_slot(pte_swap_type(raw), pte_swap_offset(raw));
          }
        }
        pmm_free_page(e & PTE_FRAME);
      }
      uint64_t e3 = pdpt[j];
      pdpt[j] = 0;
      pmm_free_page(e3 & PTE_FRAME);
    }
    uint64_t e4 = pml4[i];
    pml4[i] = 0;
    pmm_free_page(e4 & PTE_FRAME);
  }
  pmm_free_page(pml4_phys);
}

// ---------------------------------------------------------------------------
// Recorrido de rangos de usuario (pf.c, fork, swap). Con mm_lock del proceso (o,
// para leer el de otro, su vma_lock: ver pf.h): solo asi las tablas no se liberan.
// ---------------------------------------------------------------------------
uint64_t *paging_pt_next(uint64_t *pml4, uint64_t *vap, uint64_t end) {
  uint64_t va = *vap;
  while (va < end) {
    uint64_t e = pml4[PML4_INDEX(va)];
    if (!(e & PTE_PRESENT)) {
      va = (va & ~((1ULL << 39) - 1)) + (1ULL << 39);
      continue;
    }
    e = ((uint64_t *)phys_to_virt(e & PTE_FRAME))[PDPT_INDEX(va)];
    if (!(e & PTE_PRESENT) || (e & PTE_HUGE)) {
      va = (va & ~((1ULL << 30) - 1)) + (1ULL << 30);
      continue;
    }
    // Entradas vacias seguidas de un mismo directorio, sin volver a bajar.
    uint64_t *pd = (uint64_t *)phys_to_virt(e & PTE_FRAME);
    uint64_t i = PD_INDEX(va);
    while (i < 512) {
      e = __atomic_load_n(&pd[i], __ATOMIC_ACQUIRE);
      if ((e & PTE_PRESENT) && !(e & PTE_HUGE)) {
        *vap = va;
        return (uint64_t *)phys_to_virt(e & PTE_FRAME) + PT_INDEX(va);
      }
      va = (va & ~((1ULL << 21) - 1)) + (1ULL << 21);
      if (va >= end)
        return NULL;
      i++;
    }
  }
  return NULL;
}

// Tabla que contiene la entrada de `va` en el nivel `last` (12 = PTE, 21 = PDE).
static uint64_t *table_ensure(uint64_t *pml4, uint64_t va, int last) {
  spinlock_t *ptl = pt_lock_of(pml4, va);
  const uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER;
  uint64_t *t = pml4;
  for (int shift = 39; shift > last; shift -= 9) {
    uint64_t *slot = &t[(va >> shift) & 511];
    if (!(__atomic_load_n(slot, __ATOMIC_ACQUIRE) & PTE_PRESENT)) {
      uint64_t *n = alloc_page_table();
      if (!n)
        return NULL;
      unsigned long f = spin_lock_irqsave(ptl);
      if (!(*slot & PTE_PRESENT)) {
        __atomic_store_n(slot, virt_to_phys(n) | fl, __ATOMIC_RELEASE);
        n = NULL;
      }
      spin_unlock_irqrestore(ptl, f);
      if (n)
        pmm_free_page(virt_to_phys(n));
    }
    if (*slot & PTE_HUGE)
      return NULL;
    // Los permisos los decide la PTE, no las tablas intermedias.
    if ((*slot & fl) != fl)
      __atomic_fetch_or(slot, fl, __ATOMIC_RELAXED);
    t = (uint64_t *)phys_to_virt(*slot & PTE_FRAME);
  }
  return t;
}

uint64_t *paging_pte_ensure(uint64_t *pml4, uint64_t va) {
  uint64_t probe = va;
  uint64_t *p = paging_pt_next(pml4, &probe, va + 1);
  if (p)
    return p;
  p = table_ensure(pml4, va, 12);
  return p ? &p[PT_INDEX(va)] : NULL;
}

int paging_pt_move(uint64_t *pml4, uint64_t from, uint64_t to, int prepare) {
  uint64_t *d = table_ensure(pml4, to, 21);
  uint64_t *s = d ? table_ensure(pml4, from, 21) : NULL;
  if (!s)
    return -1;
  if (prepare)
    return 0;
  // `to` puede conservar una tabla vacia de un mapeo anterior: se intercambian.
  unsigned long f = paging_pt_lock(pml4);
  uint64_t e = s[PD_INDEX(from)];
  __atomic_store_n(&s[PD_INDEX(from)], d[PD_INDEX(to)], __ATOMIC_RELEASE);
  __atomic_store_n(&d[PD_INDEX(to)], e, __ATOMIC_RELEASE);
  paging_pt_unlock(pml4, f);
  return 0;
}

unsigned long paging_pt_lock(uint64_t *pml4) {
  return spin_lock_irqsave(pt_lock_of(pml4, 0));
}
void paging_pt_unlock(uint64_t *pml4, unsigned long flags) {
  spin_unlock_irqrestore(pt_lock_of(pml4, 0), flags);
}

uint64_t paging_pt_detach(uint64_t *pml4, uint64_t va) {
  uint64_t e = pml4[PML4_INDEX(va)];
  if (!(e & PTE_PRESENT))
    return 0;
  e = ((uint64_t *)phys_to_virt(e & PTE_FRAME))[PDPT_INDEX(va)];
  if (!(e & PTE_PRESENT) || (e & PTE_HUGE))
    return 0;
  uint64_t *pde = (uint64_t *)phys_to_virt(e & PTE_FRAME) + PD_INDEX(va);
  uint64_t phys = 0;
  unsigned long f = paging_pt_lock(pml4);
  e = *pde;
  if ((e & PTE_PRESENT) && !(e & PTE_HUGE)) {
    uint64_t *pt = (uint64_t *)phys_to_virt(e & PTE_FRAME);
    uint64_t any = 0;
    for (int i = 0; i < 512; i++)
      any |= pt[i];
    if (!any) {
      __atomic_store_n(pde, 0, __ATOMIC_RELEASE);
      phys = e & PTE_FRAME;
    }
  }
  paging_pt_unlock(pml4, f);
  return phys;
}

void *mmio_map(uint64_t phys, uint64_t size, uint64_t flags) {
  if (size == 0)
    return NULL;

  const uint64_t pte_max_phys = PTE_FRAME + PAGE_SIZE - 1;
  const uint64_t mmio_window_size = (1ULL << 40);
  const uint64_t mmio_max_phys = mmio_window_size - 1;
  const uint64_t max_phys =
      pte_max_phys < mmio_max_phys ? pte_max_phys : mmio_max_phys;

  if (phys > max_phys || size - 1 > max_phys - phys)
    return NULL;

  uint64_t last_phys = phys + size - 1;
  uint64_t start = phys & ~0xFFFULL;
  uint64_t end = (last_phys & ~0xFFFULL) + PAGE_SIZE;

  if (end > mmio_window_size)
    return NULL;

  uint64_t pte_flags = flags | PTE_PRESENT;

  for (uint64_t page = start; page < end; page += PAGE_SIZE) {
    uint64_t virt = MMIO_MAP_BASE + page;
    if (paging_map_page(virt, page, pte_flags) != 0) {
      for (uint64_t p = start; p < page; p += PAGE_SIZE) {
        paging_unmap_page(MMIO_MAP_BASE + p);
      }
      LOG_ERR("[MMIO] mmio_map: fallo mapeando phys=%p", (void *)page);
      return NULL;
    }
  }

  // Un driver como el de NVIDIA mapea el BAR0 pagina a pagina (miles de veces):
  // solo se anotan las primeras y los mapas grandes (cada linea va al log persistente).
  static unsigned mmio_small_logged;
  if (size >= 0x10000 || mmio_small_logged < 32) {
    if (size < 0x10000)
      mmio_small_logged++;
    LOG_DEBUG("[MMIO] Mapeado phys=%p size=%lu -> virt=%p flags=%p",
              (void *)phys, (unsigned long)size,
              (void *)(MMIO_MAP_BASE + phys), (void *)flags);
  }

  return (void *)(MMIO_MAP_BASE + phys);
}

void mmio_unmap(uint64_t phys, uint64_t size) {
  if (size == 0)
    return;

  const uint64_t pte_max_phys = PTE_FRAME + PAGE_SIZE - 1;
  const uint64_t mmio_window_size = (1ULL << 40);
  const uint64_t mmio_max_phys = mmio_window_size - 1;
  const uint64_t max_phys =
      pte_max_phys < mmio_max_phys ? pte_max_phys : mmio_max_phys;

  if (phys > max_phys || size - 1 > max_phys - phys)
    return;

  uint64_t last_phys = phys + size - 1;
  uint64_t start = phys & ~0xFFFULL;
  uint64_t end = (last_phys & ~0xFFFULL) + PAGE_SIZE;

  if (end > mmio_window_size)
    return;

  for (uint64_t page = start; page < end; page += PAGE_SIZE) {
    paging_unmap_page(MMIO_MAP_BASE + page);
  }
}

// ---------------------------------------------------------------------------
// [SWAP] Acceso crudo al PTE.
// ---------------------------------------------------------------------------
int paging_get_pte_in(uint64_t *pml4, uint64_t virt, uint64_t *pte_out) {
  if (!pml4 || !pte_out || !paging_is_canonical(virt))
    return 0;
  *pte_out = 0;

  uint64_t pml4_idx = PML4_INDEX(virt);
  uint64_t pdpt_idx = PDPT_INDEX(virt);
  uint64_t pd_idx = PD_INDEX(virt);
  uint64_t pt_idx = PT_INDEX(virt);

  if (!(pml4[pml4_idx] & PTE_PRESENT))
    return 0;
  uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[pml4_idx] & PTE_FRAME);
  if (!(pdpt[pdpt_idx] & PTE_PRESENT))
    return 0;
  uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[pdpt_idx] & PTE_FRAME);
  if (!(pd[pd_idx] & PTE_PRESENT))
    return 0;
  if (pd[pd_idx] & PTE_HUGE)
    return 0;
  uint64_t *pt = (uint64_t *)phys_to_virt(pd[pd_idx] & PTE_FRAME);

  *pte_out = pt[pt_idx];
  return 1;
}

int paging_set_pte_in(uint64_t *pml4, uint64_t virt, uint64_t raw_pte) {
  if (!pml4 || !paging_is_canonical(virt))
    return -1;

  uint64_t pml4_idx = PML4_INDEX(virt);
  uint64_t pdpt_idx = PDPT_INDEX(virt);
  uint64_t pd_idx = PD_INDEX(virt);
  uint64_t pt_idx = PT_INDEX(virt);

  spinlock_t *ptl = pt_lock_of(pml4, virt);
  unsigned long flags = spin_lock_irqsave(ptl);
  int ret = -1;

  if (!(pml4[pml4_idx] & PTE_PRESENT))
    goto out;
  uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[pml4_idx] & PTE_FRAME);
  if (!(pdpt[pdpt_idx] & PTE_PRESENT))
    goto out;
  uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[pdpt_idx] & PTE_FRAME);
  if (!(pd[pd_idx] & PTE_PRESENT))
    goto out;
  if (pd[pd_idx] & PTE_HUGE)
    goto out;
  uint64_t *pt = (uint64_t *)phys_to_virt(pd[pd_idx] & PTE_FRAME);

  pt[pt_idx] = raw_pte;
  ret = 0;

out:
  spin_unlock_irqrestore(ptl, flags);
  if (ret == 0)
    paging_invalidate_tlb(virt);
  return ret;
}