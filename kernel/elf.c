#include "elf.h"
#include "heap.h" // ← NUEVO: kmalloc/kfree para el buffer temporal
#include "klog.h"
#include "paging.h"
#include "pmm.h"
#include "serial.h"
#include "string.h"
#include "uaccess.h"

// ---- reader de buffer para envolver elf_load sobre streaming -------------
struct elf_buf_ctx {
  const uint8_t *data;
  size_t size;
};

static int elf_validate_header(const Elf64_Ehdr *hdr) {
  if (hdr->e_ident[EI_MAG0] != ELFMAG0 || hdr->e_ident[EI_MAG1] != ELFMAG1 ||
      hdr->e_ident[EI_MAG2] != ELFMAG2 || hdr->e_ident[EI_MAG3] != ELFMAG3)
    return -1;

  if (hdr->e_ident[EI_CLASS] != ELFCLASS64 ||
      hdr->e_ident[EI_DATA] != ELFDATA2LSB ||
      hdr->e_ident[EI_VERSION] != EV_CURRENT)
    return -1;

  if (hdr->e_machine != EM_X86_64)
    return -1;
  if (hdr->e_type != ET_EXEC && hdr->e_type != ET_DYN)
    return -1;

  return 0;
}

int elf_validate(const void *data, size_t size) {
  if (!data || size < sizeof(Elf64_Ehdr))
    return -1;

  const Elf64_Ehdr *hdr = (const Elf64_Ehdr *)data;
  if (elf_validate_header(hdr) != 0)
    return -1;

  // The program-header table itself must fit completely inside the ELF.
  // Check multiplication/addition separately so malformed values cannot
  // wrap around and make the bounds check succeed.
  if (hdr->e_phentsize != sizeof(Elf64_Phdr) || hdr->e_phnum == 0)
    return -1;
  if (hdr->e_phoff > size)
    return -1;
  if ((uint64_t)hdr->e_phnum > (UINT64_MAX - hdr->e_phoff) / sizeof(Elf64_Phdr))
    return -1;

  uint64_t ph_end = hdr->e_phoff + (uint64_t)hdr->e_phnum * sizeof(Elf64_Phdr);
  if (ph_end > size)
    return -1;

  const Elf64_Phdr *phdrs =
      (const Elf64_Phdr *)((const uint8_t *)data + hdr->e_phoff);

  for (uint16_t i = 0; i < hdr->e_phnum; i++) {
    const Elf64_Phdr *ph = &phdrs[i];
    if (ph->p_type != PT_LOAD)
      continue;

    // ELF requires the file image to fit inside the file and the memory
    // image to be at least as large as the initialized file image.
    if (ph->p_offset > size || ph->p_filesz > size - ph->p_offset)
      return -1;
    if (ph->p_filesz > ph->p_memsz)
      return -1;

    // Reject virtual-address ranges that wrap around.
    if (ph->p_memsz > UINT64_MAX - ph->p_vaddr)
      return -1;
  }

  return 0;
}

static int map_page_in_pml4(uint64_t *pml4, uint64_t virt, uint64_t flags) {
  uint64_t phys = pmm_alloc_page();
  if (!phys)
    return -1;

  // Linux entrega memoria de usuario a cero. ld.so (dl-minimal.c) y
  // musl/glibc dependen de ello: el resto de la última página tras _end
  // se usa como heap inicial sin limpiar.
  clear_page(phys_to_virt(phys));

  if (paging_map_page_in(pml4, virt, phys, flags) != 0) {
    LOG_ERR("[ELF] paging_map_page_in falló: va=%p phys=%p", (void *)virt,
            (void *)phys);
    pmm_free_page(phys);
    return -1;
  }
  return 0;
}

static int64_t elf_buf_read(void *ctx, uint64_t offset, size_t size,
                            void *buf) {
  struct elf_buf_ctx *c = (struct elf_buf_ctx *)ctx;
  if (offset > c->size)
    return -1;
  if (size > c->size - offset)
    return -1;
  memcpy(buf, c->data + offset, size);
  return (int64_t)size;
}

// ---- núcleo: elf_load_streaming ------------------------------------------
#define ELF_PHDR_STACK 16

static int elf_load_impl(elf_read_fn read, void *ctx, uint64_t file_size,
                         uint64_t *pml4, uint64_t load_base,
                         uint64_t *entry_out, uint64_t *vma_start_out,
                         uint64_t *vma_end_out, uint64_t *phdr_vaddr_out,
                         uint16_t *phnum_out, uint16_t *phent_out,
                         char *interp_path, size_t interp_max,
                         size_t *interp_len_out, elf_segment_t *segs_out,
                         int *n_segs_out, int max_segs, int allow_lazy) {
  if (!read || !pml4 || !entry_out || !vma_start_out || !vma_end_out)
    return -1;

  *entry_out = 0;
  *vma_start_out = ~0ULL;
  *vma_end_out = 0;
  if (phdr_vaddr_out)
    *phdr_vaddr_out = 0;
  if (phnum_out)
    *phnum_out = 0;
  if (phent_out)
    *phent_out = 0;
  if (interp_path && interp_max > 0)
    interp_path[0] = '\0';
  if (interp_len_out)
    *interp_len_out = 0;
  if (n_segs_out)
    *n_segs_out = 0;

  /* --- 1. Leer Elf64_Ehdr --- */
  if (file_size < sizeof(Elf64_Ehdr)) {
    LOG_ERR("[ELF] Imagen demasiado pequeña (%llu < %llu)",
            (unsigned long long)file_size,
            (unsigned long long)sizeof(Elf64_Ehdr));
    return -1;
  }
  Elf64_Ehdr ehdr;
  if (read(ctx, 0, sizeof(ehdr), &ehdr) != (int64_t)sizeof(ehdr)) {
    LOG_ERR("[ELF] No se pudo leer Elf64_Ehdr");
    return -1;
  }
  if (elf_validate_header(&ehdr) != 0) {
    LOG_ERR("[ELF] Imagen ELF inválida");
    return -1;
  }

  /* --- 2. Validar tabla de program headers --- */
  if (ehdr.e_phentsize != sizeof(Elf64_Phdr) || ehdr.e_phnum == 0) {
    LOG_ERR("[ELF] e_phentsize/e_phnum inválidos");
    return -1;
  }
  if (ehdr.e_phoff > file_size) {
    LOG_ERR("[ELF] e_phoff fuera del fichero");
    return -1;
  }
  if ((uint64_t)ehdr.e_phnum >
      (UINT64_MAX - ehdr.e_phoff) / sizeof(Elf64_Phdr)) {
    LOG_ERR("[ELF] Overflow en e_phnum * sizeof(Phdr)");
    return -1;
  }
  uint64_t ph_end = ehdr.e_phoff + (uint64_t)ehdr.e_phnum * sizeof(Elf64_Phdr);
  if (ph_end > file_size) {
    LOG_ERR("[ELF] Tabla de program headers fuera del fichero");
    return -1;
  }

  /* --- 3. Leer program headers --- */
  size_t ph_bytes = (size_t)ehdr.e_phnum * sizeof(Elf64_Phdr);
  Elf64_Phdr local_phdrs[ELF_PHDR_STACK];
  Elf64_Phdr *phdrs = local_phdrs;
  int phdrs_on_heap = 0;
  if (ehdr.e_phnum > ELF_PHDR_STACK) {
    phdrs = (Elf64_Phdr *)kmalloc(ph_bytes);
    if (!phdrs) {
      LOG_ERR("[ELF] Sin memoria para %u program headers", ehdr.e_phnum);
      return -ENOMEM;
    }
    phdrs_on_heap = 1;
  }
  if (read(ctx, ehdr.e_phoff, ph_bytes, phdrs) != (int64_t)ph_bytes) {
    if (phdrs_on_heap)
      kfree(phdrs);
    LOG_ERR("[ELF] No se pudieron leer los program headers");
    return -1;
  }

  int rc = -1;
  uint8_t *tmp = NULL;

  /* --- 3b. Leer PT_INTERP si existe --- */
  if (interp_path && interp_max > 0) {
    for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
      if (phdrs[i].p_type != PT_INTERP)
        continue;
      if (phdrs[i].p_offset > file_size ||
          phdrs[i].p_filesz > file_size - phdrs[i].p_offset) {
        LOG_ERR("[ELF] PT_INTERP fuera del fichero");
        goto out;
      }
      size_t n = (size_t)phdrs[i].p_filesz;
      if (n >= interp_max)
        n = interp_max - 1;
      if (read(ctx, phdrs[i].p_offset, n, interp_path) != (int64_t)n) {
        LOG_ERR("[ELF] No se pudo leer PT_INTERP");
        goto out;
      }
      interp_path[n] = '\0';
      if (interp_len_out)
        *interp_len_out = n;
      LOG_INFO("[ELF] PT_INTERP = '%s'", interp_path);
      break;
    }
  }

  /* --- 4. Preflight PT_LOAD --- */
  const uint64_t user_canon_max = 0x00007FFFFFFFFFFFULL;
  const uint64_t user_canon_limit = 0x0000800000000000ULL;

  for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
    const Elf64_Phdr *ph = &phdrs[i];
    if (ph->p_type != PT_LOAD)
      continue;

    if (ph->p_offset > file_size || ph->p_filesz > file_size - ph->p_offset) {
      LOG_ERR("[ELF] Segmento %u fuera del fichero (off=%llu filesz=%llu)", i,
              (unsigned long long)ph->p_offset,
              (unsigned long long)ph->p_filesz);
      goto out;
    }
    if (ph->p_filesz > ph->p_memsz) {
      LOG_ERR("[ELF] Segmento %u: p_filesz > p_memsz", i);
      goto out;
    }
    if (ph->p_memsz == 0)
      continue;

    if (ph->p_memsz > UINT64_MAX - ph->p_vaddr) {
      LOG_ERR("[ELF] Segmento %u: overflow en p_vaddr+p_memsz", i);
      goto out;
    }

    uint64_t vaddr = ph->p_vaddr;
    if (ehdr.e_type == ET_DYN) {
      if (vaddr > UINT64_MAX - load_base) {
        LOG_ERR("[ELF] Segmento %u: overflow en relocación", i);
        goto out;
      }
      vaddr += load_base;
    }
    if (vaddr > user_canon_max || ph->p_memsz > user_canon_limit - vaddr) {
      LOG_ERR("[ELF] Segmento %u fuera del espacio de usuario", i);
      goto out;
    }
  }

  /* --- 5. Entry point --- */
  {
    uint64_t entry = ehdr.e_entry;
    if (ehdr.e_type == ET_DYN) {
      if (entry > UINT64_MAX - load_base) {
        LOG_ERR("[ELF] Overflow en entry point");
        goto out;
      }
      entry += load_base;
    }
    if (entry > user_canon_max) {
      LOG_ERR("[ELF] Entry point fuera del espacio de usuario");
      goto out;
    }
    *entry_out = entry;
  }

  /* --- 5b. AT_PHDR --- */
  {
    uint64_t load_bias = (ehdr.e_type == ET_DYN) ? load_base : 0;
    uint64_t phdr_vaddr = 0;
    for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
      const Elf64_Phdr *ph = &phdrs[i];
      if (ph->p_type != PT_LOAD)
        continue;
      if (ehdr.e_phoff < ph->p_offset)
        continue;
      uint64_t seg_end_off = ph->p_offset + ph->p_filesz;
      if (seg_end_off < ph->p_offset)
        continue;
      if (ph_end > seg_end_off)
        continue;
      phdr_vaddr = ph->p_vaddr + load_bias + (ehdr.e_phoff - ph->p_offset);
      break;
    }
    if (phdr_vaddr_out)
      *phdr_vaddr_out = phdr_vaddr;
    if (phnum_out)
      *phnum_out = ehdr.e_phnum;
    if (phent_out)
      *phent_out = ehdr.e_phentsize;
  }

  /* --- 6. Mapear y copiar cada PT_LOAD --- */
  // Buffer de 64 KiB: los segmentos con datos (.data.rel.ro de Electron: 6 MB)
  // se leian de 4 en 4 KiB con el cerrojo global de execve tomado.
  size_t tmp_sz = 16 * PAGE_SIZE;

  uint64_t vma_start = ~0ULL;
  uint64_t vma_end = 0;

  for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
    const Elf64_Phdr *ph = &phdrs[i];
    if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
      continue;

    uint64_t vaddr = ph->p_vaddr;
    if (ehdr.e_type == ET_DYN)
      vaddr += load_base;

    uint64_t memsz = ph->p_memsz;
    uint64_t filesz = ph->p_filesz;
    uint64_t offset = ph->p_offset;

    uint64_t start_page = vaddr & ~0xFFFULL;
    uint64_t end_page = (vaddr + memsz + 0xFFFULL) & ~0xFFFULL;
    size_t num_pages = (end_page - start_page) / PAGE_SIZE;

    if (start_page < vma_start)
      vma_start = start_page;
    if (end_page > vma_end)
      vma_end = end_page;

    // [2.4] Publicar el segmento como VMA independiente. Un PT_LOAD
    // (r--, r-x, rw-) → un VMA. Con esto /proc/<pid>/maps refleja los
    // permisos reales por segmento, como Linux.
    if (segs_out && n_segs_out && *n_segs_out < max_segs &&
        end_page > start_page) {
      segs_out[*n_segs_out].vaddr_start = start_page;
      segs_out[*n_segs_out].vaddr_end = end_page;
      segs_out[*n_segs_out].flags = ph->p_flags & (PF_R | PF_W | PF_X);
      segs_out[*n_segs_out].lazy = 0;
      segs_out[*n_segs_out].file_off = 0;
      segs_out[*n_segs_out].file_pages = 0;
      // Alineado con el fichero y sin compartir pagina con otro PT_LOAD: no se
      // copia, se comparte por demanda.
      int lazy = allow_lazy && ((vaddr ^ offset) & 0xFFFULL) == 0;
      for (uint16_t k = 0; lazy && k < ehdr.e_phnum; k++) {
        const Elf64_Phdr *o = &phdrs[k];
        if (k == i || o->p_type != PT_LOAD || o->p_memsz == 0)
          continue;
        uint64_t ov = o->p_vaddr + (ehdr.e_type == ET_DYN ? load_base : 0);
        uint64_t os = ov & ~0xFFFULL;
        uint64_t oe = (ov + o->p_memsz + 0xFFFULL) & ~0xFFFULL;
        if (os < end_page && start_page < oe)
          lazy = 0;
      }
      if (lazy) {
        uint64_t data_end = vaddr + filesz;
        uint64_t file_end =
            filesz ? (data_end + 0xFFFULL) & ~0xFFFULL : start_page;
        uint64_t last = data_end & ~0xFFFULL;
        if (filesz && memsz > filesz && last != data_end) {
          uint64_t from = last > vaddr ? last : vaddr;
          uint64_t pf = PTE_USER | PTE_PRESENT |
                        ((ph->p_flags & PF_W) ? PTE_WRITABLE : 0) |
                        ((ph->p_flags & PF_X) ? 0 : PTE_NX);
          if (map_page_in_pml4(pml4, last, pf) != 0) {
            rc = -ENOMEM;
            goto out;
          }
          uint64_t phys = paging_get_phys_in(pml4, last);
          size_t n = (size_t)(data_end - from);
          if (!phys ||
              read(ctx, offset + (from - vaddr), n,
                   (uint8_t *)phys_to_virt(phys) + (from - last)) !=
                  (int64_t)n) {
            LOG_ERR("[ELF] Short read copiando segmento");
            rc = -EIO;
            goto out;
          }
        }
        segs_out[*n_segs_out].lazy = 1;
        segs_out[*n_segs_out].file_off = offset & ~0xFFFULL;
        segs_out[*n_segs_out].file_pages =
            (uint32_t)((file_end - segs_out[*n_segs_out].vaddr_start) >> 12);
        (*n_segs_out)++;
        continue; // ni mapear ni copiar
      }
      (*n_segs_out)++;
    }

    uint64_t page_flags = PTE_USER | PTE_PRESENT;
    if (ph->p_flags & PF_W)
      page_flags |= PTE_WRITABLE;
    if (!(ph->p_flags & PF_X))
      page_flags |= PTE_NX;

    for (size_t j = 0; j < num_pages; j++) {
      uint64_t page_vaddr = start_page + j * PAGE_SIZE;
      uint64_t existing_pte = 0;
      int pte_path_exists = paging_get_pte_in(pml4, page_vaddr, &existing_pte);
      if (!pte_path_exists || !(existing_pte & PTE_PRESENT)) {
        if (map_page_in_pml4(pml4, page_vaddr, page_flags) != 0) {
          LOG_ERR("[ELF] Error mapeando página");
          goto out;
        }
      } else {
        // Multiple PT_LOAD segments may share their boundary page. Preserve
        // the physical frame while merging permissions.
        uint64_t merged_flags = existing_pte & PTE_FRAME;
        merged_flags |= page_flags & (PTE_USER | PTE_WRITABLE | PTE_NX);
        merged_flags |= PTE_PRESENT;
        if (paging_set_pte_in(pml4, page_vaddr, merged_flags) != 0) {
          LOG_ERR("[ELF] Error actualizando permisos de página compartida");
          goto out;
        }
      }
    }

    if (filesz && !tmp && !(tmp = (uint8_t *)kmalloc_dirty(tmp_sz))) {
      tmp_sz = PAGE_SIZE;
      if (!(tmp = (uint8_t *)kmalloc_dirty(tmp_sz))) {
        rc = -ENOMEM;
        goto out;
      }
    }
    for (uint64_t off = 0; off < filesz;) {
      uint64_t first_po = (vaddr + off) & 0xFFFULL;
      uint64_t span = tmp_sz - first_po; // el primer trozo acaba en limite de pagina
      if (span > filesz - off)
        span = filesz - off;
      if (read(ctx, offset + off, span, tmp) != (int64_t)span) {
        LOG_ERR("[ELF] Short read copiando segmento");
        rc = -EIO;
        goto out;
      }
      for (uint64_t done = 0; done < span;) {
        uint64_t page_vaddr = (vaddr + off + done) & ~0xFFFULL;
        uint64_t page_offset = (vaddr + off + done) & 0xFFFULL;
        uint64_t chunk = PAGE_SIZE - page_offset;
        if (chunk > span - done)
          chunk = span - done;
        uint64_t phys = paging_get_phys_in(pml4, page_vaddr);
        if (!phys) {
          LOG_ERR("[ELF] Física no encontrada: va=%p", (void *)page_vaddr);
          goto out;
        }
        memcpy((uint8_t *)phys_to_virt(phys) + page_offset, tmp + done, chunk);
        done += chunk;
      }
      off += span;
    }

    if (memsz > filesz) {
      uint64_t bss_start = vaddr + filesz;
      uint64_t bss_end = vaddr + memsz;
      for (uint64_t off = 0; off < bss_end - bss_start;) {
        uint64_t page_vaddr = (bss_start + off) & ~0xFFFULL;
        uint64_t page_offset = (bss_start + off) & 0xFFFULL;
        uint64_t chunk = PAGE_SIZE - page_offset;
        if (chunk > (bss_end - bss_start - off))
          chunk = bss_end - bss_start - off;

        uint64_t phys = paging_get_phys_in(pml4, page_vaddr);
        if (!phys) {
          LOG_ERR("[ELF] Física no encontrada (BSS): va=%p",
                  (void *)page_vaddr);
          goto out;
        }
        uint8_t *dest = (uint8_t *)phys_to_virt(phys) + page_offset;
        memset(dest, 0, chunk);
        off += chunk;
      }
    }
  }

  *vma_start_out = vma_start;
  *vma_end_out = vma_end;
  LOG_INFO("[ELF] Entry point: %p (VMA %p - %p)", (void *)*entry_out,
           (void *)vma_start, (void *)vma_end);
  if (phdr_vaddr_out)
    LOG_INFO("[ELF] AT_PHDR = %p, phnum=%u phent=%u", (void *)*phdr_vaddr_out,
             phnum_out ? *phnum_out : 0, phent_out ? *phent_out : 0);
  if (n_segs_out)
    LOG_INFO("[ELF] Segmentos PT_LOAD: %d", *n_segs_out);
  rc = 0;

out:
  kfree(tmp);
  if (phdrs_on_heap)
    kfree(phdrs);
  return rc;
}

int elf_load_streaming(elf_read_fn read, void *ctx, uint64_t file_size,
                       uint64_t *pml4, uint64_t load_base, uint64_t *entry_out,
                       uint64_t *vma_start_out, uint64_t *vma_end_out,
                       uint64_t *phdr_vaddr_out, uint16_t *phnum_out,
                       uint16_t *phent_out, char *interp_path,
                       size_t interp_max, size_t *interp_len_out,
                       elf_segment_t *segs_out, int *n_segs_out, int max_segs) {
  return elf_load_impl(read, ctx, file_size, pml4, load_base, entry_out,
                       vma_start_out, vma_end_out, phdr_vaddr_out, phnum_out,
                       phent_out, interp_path, interp_max, interp_len_out,
                       segs_out, n_segs_out, max_segs, 0);
}

int elf_load_streaming_lazy(elf_read_fn read, void *ctx, uint64_t file_size,
                            uint64_t *pml4, uint64_t load_base,
                            uint64_t *entry_out, uint64_t *vma_start_out,
                            uint64_t *vma_end_out, uint64_t *phdr_vaddr_out,
                            uint16_t *phnum_out, uint16_t *phent_out,
                            char *interp_path, size_t interp_max,
                            size_t *interp_len_out, elf_segment_t *segs_out,
                            int *n_segs_out, int max_segs) {
  return elf_load_impl(read, ctx, file_size, pml4, load_base, entry_out,
                       vma_start_out, vma_end_out, phdr_vaddr_out, phnum_out,
                       phent_out, interp_path, interp_max, interp_len_out,
                       segs_out, n_segs_out, max_segs, 1);
}

// ---- wrapper de compatibilidad: buffer contiguo → streaming --------------
int elf_load(const void *data, size_t size, uint64_t *pml4, uint64_t load_base,
             uint64_t *entry_out) {
  struct elf_buf_ctx ctx = {.data = (const uint8_t *)data, .size = size};
  uint64_t vma_s, vma_e;
  return elf_load_streaming(elf_buf_read, &ctx, size, pml4, load_base,
                            entry_out, &vma_s, &vma_e, NULL, NULL, NULL, NULL,
                            0, NULL, NULL, NULL, 0);
}