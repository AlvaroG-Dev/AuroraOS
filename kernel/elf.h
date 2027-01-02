#ifndef ELF_H
#define ELF_H

#include <stddef.h>
#include <stdint.h>

#define EI_MAG0 0
#define EI_MAG1 1
#define EI_MAG2 2
#define EI_MAG3 3
#define EI_CLASS 4
#define EI_DATA 5
#define EI_VERSION 6
#define EI_OSABI 7
#define EI_ABIVERSION 8
#define EI_PAD 9
#define EI_NIDENT 16

#define ELFMAG0 0x7F
#define ELFMAG1 'E'
#define ELFMAG2 'L'
#define ELFMAG3 'F'
#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define EV_CURRENT 1
#define EM_X86_64 62

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP 3

#define PF_X 1
#define PF_W 2
#define PF_R 4

#define ET_EXEC 2
#define ET_DYN 3

typedef struct {
  uint8_t e_ident[EI_NIDENT];
  uint16_t e_type;
  uint16_t e_machine;
  uint32_t e_version;
  uint64_t e_entry;
  uint64_t e_phoff;
  uint64_t e_shoff;
  uint32_t e_flags;
  uint16_t e_ehsize;
  uint16_t e_phentsize;
  uint16_t e_phnum;
  uint16_t e_shentsize;
  uint16_t e_shnum;
  uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
  uint32_t p_type;
  uint32_t p_flags;
  uint64_t p_offset;
  uint64_t p_vaddr;
  uint64_t p_paddr;
  uint64_t p_filesz;
  uint64_t p_memsz;
  uint64_t p_align;
} Elf64_Phdr;

// ---------------------------------------------------------------------------
// [FASE 3.1] Tipos de sección, símbolo y relocación.
// Solo los usa el loader de .kur (ET_REL). elf_load_streaming() no los
// necesita (trabaja con program headers), así que añadirlos aquí no
// afecta a nada existente.
// ---------------------------------------------------------------------------

// Section header (System V gABI). 64 bytes.
typedef struct {
  uint32_t sh_name;
  uint32_t sh_type;
  uint64_t sh_flags;
  uint64_t sh_addr;
  uint64_t sh_offset;
  uint64_t sh_size;
  uint32_t sh_link;
  uint32_t sh_info;
  uint64_t sh_addralign;
  uint64_t sh_entsize;
} Elf64_Shdr;

// Symbol table entry. 24 bytes.
typedef struct {
  uint32_t st_name;
  uint8_t  st_info;
  uint8_t  st_other;
  uint16_t st_shndx;
  uint64_t st_value;
  uint64_t st_size;
} Elf64_Sym;

// Rela relocation (con addend explícito). 24 bytes.
typedef struct {
  uint64_t r_offset;
  uint64_t r_info;
  int64_t  r_addend;
} Elf64_Rela;

// ELF magic como string de 4 bytes: 0x7F 'E' 'L' 'F'.
// Es lo que usa memcmp(x, ELFMAG, SELFMAG).
#define ELFMAG  "\177ELF"
#define SELFMAG 4

// [2.4] Un segmento PT_LOAD, ya relocado y alineado a página.
// `vaddr_start` y `vaddr_end` están alineados a PAGE_SIZE y, si el ELF
// es ET_DYN, ya llevan sumado el load_base. `flags` son los PF_* del
// program header original.
//
// Se usa para crear un VMA por segmento, en vez de un único VMA
// consolidado con permisos uniformes: así /proc/<pid>/maps muestra
// r--p / r-xp / rw-p separados, como Linux.
typedef struct {
  uint64_t vaddr_start;
  uint64_t vaddr_end;
  uint32_t flags : 8;
  // Segmento que NO se copia al cargar: el llamador crea un VMA_SHARED|PRIVRO
  // en [vaddr_start, file_end) que comparte las paginas del fichero (page cache),
  // las trae por demanda y copia las que se escriben; [file_end, vaddr_end) es
  // memoria a cero (.bss). file_off = offset del fichero (alineado a pagina) que
  // corresponde a vaddr_start. Solo la pagina donde acaban los datos y empieza el
  // .bss queda ya puesta, con el resto a cero.
  uint32_t lazy : 1;
  uint32_t file_pages; // paginas de [vaddr_start, file_end)
  uint64_t file_off;
} elf_segment_t;

static inline uint64_t elf_seg_file_end(const elf_segment_t *s) {
  return s->vaddr_start + ((uint64_t)s->file_pages << 12);
}

#define ELF_MAX_SEGMENTS 8

int elf_validate(const void *data, size_t size);

typedef int64_t (*elf_read_fn)(void *ctx, uint64_t offset, size_t size,
                               void *buf);

int elf_load_streaming(elf_read_fn read, void *ctx, uint64_t file_size,
                       uint64_t *pml4, uint64_t load_base, uint64_t *entry_out,
                       uint64_t *vma_start_out, uint64_t *vma_end_out,
                       uint64_t *phdr_vaddr_out, uint16_t *phnum_out,
                       uint16_t *phent_out, char *interp_path,
                       size_t interp_max, size_t *interp_len_out,
                       elf_segment_t *segs_out, int *n_segs_out, int max_segs);

// Igual, pero con allow_lazy los PT_LOAD quedan sin
// copiar (ver elf_segment_t.lazy). Solo para un binario cuyo nodo tenga get_page.
int elf_load_streaming_lazy(elf_read_fn read, void *ctx, uint64_t file_size,
                            uint64_t *pml4, uint64_t load_base,
                            uint64_t *entry_out, uint64_t *vma_start_out,
                            uint64_t *vma_end_out, uint64_t *phdr_vaddr_out,
                            uint16_t *phnum_out, uint16_t *phent_out,
                            char *interp_path, size_t interp_max,
                            size_t *interp_len_out, elf_segment_t *segs_out,
                            int *n_segs_out, int max_segs);

int elf_load(const void *data, size_t size, uint64_t *pml4, uint64_t load_base,
             uint64_t *entry_out);

#endif