// bootloader/efi_main.c
// UEFI Bootloader para Aurora OS — versión sin gnu-efi.
//
// Layout del medio (mismo que Windows/Linux):
//   efi.img (FAT16) contiene:
//     /EFI/BOOT/BOOTX64.EFI   → este binario
//     /aurora/kernel.elf      → el kernel (ELF64, ~2-3 MB)
//     /aurora/initrd.tar      → initramfs (~200+ MB)
//     /aurora/aurora.conf     → config
//   La ISO9660 solo contiene efi.img. NO dependemos de que el firmware
//   sepa leer ISO9660: solo FAT, garantizado por UEFI.

#include "../include/kernel_boot_info.h"
#include "../include/persist_log.h"
#include "efi_min.h"
#include "splash.h"
#include "../common/aurora_bootmenu.h"
#include <stdarg.h>

/* ---- Globals ---- */
EFI_SYSTEM_TABLE *gST = NULL;
EFI_BOOT_SERVICES *gBS = NULL;
EFI_HANDLE gImageHandle = NULL;

/* ---- GUIDs ---- */
const EFI_GUID gEfiLoadedImageProtocolGuid = {
    0x5B1B31A1,
    0x9562,
    0x11D2,
    {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
const EFI_GUID gEfiSimpleFileSystemProtocolGuid = {
    0x964E5B22,
    0x6459,
    0x11D2,
    {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};
const EFI_GUID gEfiGraphicsOutputProtocolGuid = {
    0x9042A9DE,
    0x23DC,
    0x4A38,
    {0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A}};
static const EFI_GUID gEfiDevicePathProtocolGuid = {
    0x09576e91, 0x6d3f, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const EFI_GUID gEfiBlockIoProtocolGuid = {
    0x964e5b21, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
/* Volumen (SimpleFileSystem) del que salio el kernel: su device path dice de
 * que disco/particion se arranco (kernel_boot_info.boot_dev_*). */
static EFI_HANDLE g_kernel_volume_handle;
/* EFI_EDID_ACTIVE_PROTOCOL / EFI_EDID_DISCOVERED_PROTOCOL */
static const EFI_GUID gEfiEdidActiveGuid = {
    0xBD8C1056, 0x9F36, 0x44EC, {0x92, 0xA8, 0xA6, 0x33, 0x7F, 0x81, 0x79, 0x86}};
static const EFI_GUID gEfiEdidDiscoveredGuid = {
    0x1C0C34F6, 0xD380, 0x41FA, {0xA0, 0x49, 0x8A, 0xD0, 0x6C, 0x1A, 0x66, 0xAA}};
typedef struct {
  UINT32 SizeOfEdid;
  UINT8 *Edid;
} EFI_EDID_PROTOCOL_MIN;
static UINT8 g_edid[256];
static UINT32 g_edid_len;
const EFI_GUID gEfiFileInfoGuid = {
    0x09576e92,
    0x6d3f,
    0x11d2,
    {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};

/* ---- Helpers de memoria/strings ---- */
void zero_mem(VOID *dst, UINTN n) {
  UINT8 *p = (UINT8 *)dst;
  while (n--)
    *p++ = 0;
}
void copy_mem(VOID *dst, const VOID *src, UINTN n) {
  UINT8 *d = (UINT8 *)dst;
  const UINT8 *s = (const UINT8 *)src;
  while (n--)
    *d++ = *s++;
}
int compare_mem(const VOID *a, const VOID *b, UINTN n) {
  const UINT8 *pa = (const UINT8 *)a, *pb = (const UINT8 *)b;
  while (n--) {
    if (*pa != *pb)
      return (int)*pa - (int)*pb;
    pa++;
    pb++;
  }
  return 0;
}
int str_cmp_16(const CHAR16 *a, const CHAR16 *b) {
  while (*a && *a == *b) {
    a++;
    b++;
  }
  return (int)(*a - *b);
}

/* ---- efi_print: subset de gnu-efi Print ----
 * Soporta: %s (CHAR16*), %d (int/INT64), %lx (UINT64 hex),
 *          %x (UINT32 hex), %u (UINT32 decimal), %c (char),
 *          %r (EFI_STATUS como 0x...), %% */
static CHAR16 *p_u64_dec(CHAR16 *out, UINT64 v) {
  CHAR16 tmp[24];
  int n = 0;
  if (v == 0)
    tmp[n++] = L'0';
  while (v) {
    tmp[n++] = (CHAR16)(L'0' + (v % 10));
    v /= 10;
  }
  while (n > 0)
    *out++ = tmp[--n];
  return out;
}
static CHAR16 *p_u64_hex(CHAR16 *out, UINT64 v) {
  CHAR16 tmp[24];
  int n = 0;
  if (v == 0)
    tmp[n++] = L'0';
  while (v) {
    int d = (int)(v & 0xF);
    tmp[n++] = (d < 10) ? (CHAR16)(L'0' + d) : (CHAR16)(L'a' + d - 10);
    v >>= 4;
  }
  while (n > 0)
    *out++ = tmp[--n];
  return out;
}

static CHAR16 *emit_ch(CHAR16 *out, CHAR16 *end, CHAR16 c) {
  if (c == L'\n') {
    if (out + 2 < end) {
      *out++ = L'\r';
      *out++ = L'\n';
    }
  } else {
    if (out + 1 < end) {
      *out++ = c;
    }
  }
  return out;
}

void efi_print(const CHAR16 *fmt, ...) {
  static CHAR16 buf[1024];
  CHAR16 *out = buf;
  CHAR16 *end = buf + 1022;

  va_list ap;
  va_start(ap, fmt);

  while (*fmt && out < end) {
    if (*fmt != L'%') {
      out = emit_ch(out, end, *fmt++);
      continue;
    }
    fmt++;
    if (out + 32 >= end)
      break;

    switch (*fmt) {
    case L's': {
      const CHAR16 *s = va_arg(ap, const CHAR16 *);
      if (!s)
        s = L"(null)";
      while (*s && out < end)
        out = emit_ch(out, end, *s++);
      break;
    }
    case L'd':
    case L'i': {
      INT64 v = va_arg(ap, INT64);
      if (v < 0) {
        out = emit_ch(out, end, L'-');
        v = -v;
      }
      CHAR16 tmp[24];
      int n = 0;
      if (v == 0)
        tmp[n++] = L'0';
      while (v) {
        tmp[n++] = (CHAR16)(L'0' + (v % 10));
        v /= 10;
      }
      while (n > 0)
        out = emit_ch(out, end, tmp[--n]);
      break;
    }
    case L'l': {
      CHAR16 c = *(fmt + 1);
      if (c == L'x' || c == L'X') {
        fmt++;
        UINT64 v = va_arg(ap, UINT64);
        out = p_u64_hex(out, v);
      } else if (c == L'u') {
        fmt++;
        UINT64 v = va_arg(ap, UINT64);
        out = p_u64_dec(out, v);
      } else {
        out = emit_ch(out, end, L'?');
      }
      break;
    }
    case L'u': {
      UINT32 v = va_arg(ap, UINT32);
      out = p_u64_dec(out, (UINT64)v);
      break;
    }
    case L'c': {
      int c = va_arg(ap, int);
      if (c == 0)
        c = L'.';
      out = emit_ch(out, end, (CHAR16)c);
      break;
    }
    case L'x':
    case L'X': {
      UINT32 v = va_arg(ap, UINT32);
      out = p_u64_hex(out, (UINT64)v);
      break;
    }
    case L'r': {
      UINT64 v = va_arg(ap, UINT64);
      out = emit_ch(out, end, L'0');
      out = emit_ch(out, end, L'x');
      out = p_u64_hex(out, v);
      break;
    }
    case L'%':
      out = emit_ch(out, end, L'%');
      break;
    default:
      out = emit_ch(out, end, L'?');
      break;
    }
    fmt++;
  }
  *out = 0;
  va_end(ap);

  if (gST && gST->ConOut) {
    gST->ConOut->OutputString(gST->ConOut, buf);
  }
}

/* ---- Constantes del bootloader ---- */
#define KERNEL_PATH_DEFAULT L"\\aurora\\kernel.elf"
#define INITRD_PATH_DEFAULT L"\\aurora\\initrd.tar"
#define CONFIG_MAX_SIZE 4096
#define KERNEL_PATH_MAX 256
#define INITRD_PATH_MAX 256
#define CMDLINE_MAX 256
#define ET_EXEC 2

/* Config parseada de aurora.conf. Los defaults se aplican si el
 * fichero no existe o está vacío. */
typedef struct {
  CHAR16 kernel_path[KERNEL_PATH_MAX];
  CHAR16 initrd_path[INITRD_PATH_MAX];
  CHAR8 cmdline[CMDLINE_MAX];
  BOOLEAN have_kernel;
  BOOLEAN have_initrd;
  BOOLEAN have_cmdline;
  UINT32 timeout;
  /* Otros sistemas: entry=Nombre|efi:\ruta\cargador.efi (se busca en todos los
   * volumenes). Las entradas mbr:/pbr: son del cargador BIOS y se ignoran. */
  UINTN nentries;
  struct {
    CHAR16 name[40];
    CHAR16 path[160];
  } entries[8];
} boot_config_t;

/* ---- ELF64 ---- */
typedef uint64_t Elf64_Addr;
typedef uint64_t Elf64_Off;
typedef uint16_t Elf64_Half;
typedef uint32_t Elf64_Word;
typedef int32_t Elf64_Sword;
typedef uint64_t Elf64_Xword;

#define EI_NIDENT 16
#define ELFMAG0 0x7F
#define ELFMAG1 'E'
#define ELFMAG2 'L'
#define ELFMAG3 'F'
#define EM_X86_64 62
#define PT_LOAD 1

struct Elf64_Ehdr {
  unsigned char e_ident[EI_NIDENT];
  Elf64_Half e_type;
  Elf64_Half e_machine;
  Elf64_Word e_version;
  Elf64_Addr e_entry;
  Elf64_Off e_phoff;
  Elf64_Off e_shoff;
  Elf64_Word e_flags;
  Elf64_Half e_ehsize;
  Elf64_Half e_phentsize;
  Elf64_Half e_phnum;
  Elf64_Half e_shentsize;
  Elf64_Half e_shnum;
  Elf64_Half e_shstrndx;
};

struct Elf64_Phdr {
  Elf64_Word p_type;
  Elf64_Word p_flags;
  Elf64_Off p_offset;
  Elf64_Addr p_vaddr;
  Elf64_Addr p_paddr;
  Elf64_Xword p_filesz;
  Elf64_Xword p_memsz;
  Elf64_Xword p_align;
};

typedef struct {
  UINTN map_size;
  UINTN map_key;
  UINTN desc_size;
  UINT32 desc_version;
  EFI_MEMORY_DESCRIPTOR *map;
} mem_map_t;

static mem_map_t mem_map = {0};
static EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;

/* ---- Memory map ---- */
static EFI_STATUS get_memory_map(EFI_HANDLE image_handle) {
  (void)image_handle;
  EFI_STATUS status;

  mem_map.map_size = 0;
  status = gBS->GetMemoryMap(&mem_map.map_size, NULL, &mem_map.map_key,
                             &mem_map.desc_size, &mem_map.desc_version);
  if (status != EFI_BUFFER_TOO_SMALL)
    return status;

  mem_map.map_size += 4 * mem_map.desc_size;
  status =
      gBS->AllocatePool(EfiLoaderData, mem_map.map_size, (VOID **)&mem_map.map);
  if (EFI_ERROR(status))
    return status;

  status = gBS->GetMemoryMap(&mem_map.map_size, mem_map.map, &mem_map.map_key,
                             &mem_map.desc_size, &mem_map.desc_version);
  return status;
}

/* ---- Mapeo 4K ---- */
static EFI_STATUS map_page_4k(UINT64 *pml4, EFI_PHYSICAL_ADDRESS virt,
                              EFI_PHYSICAL_ADDRESS phys) {
  UINTN pml4_idx = (virt >> 39) & 0x1FF;
  UINTN pdpt_idx = (virt >> 30) & 0x1FF;
  UINTN pd_idx = (virt >> 21) & 0x1FF;
  UINTN pt_idx = (virt >> 12) & 0x1FF;

  if (!(pml4[pml4_idx] & 1)) {
    EFI_PHYSICAL_ADDRESS new_pdpt = 0;
    gBS->AllocatePages(AllocateAnyPages, EfiLoaderData, 1, &new_pdpt);
    zero_mem((VOID *)new_pdpt, 4096);
    pml4[pml4_idx] = new_pdpt | 0x03;
  }
  UINT64 *pdpt = (UINT64 *)(pml4[pml4_idx] & ~0xFFFULL);

  if (!(pdpt[pdpt_idx] & 1)) {
    EFI_PHYSICAL_ADDRESS new_pd = 0;
    gBS->AllocatePages(AllocateAnyPages, EfiLoaderData, 1, &new_pd);
    zero_mem((VOID *)new_pd, 4096);
    pdpt[pdpt_idx] = new_pd | 0x03;
  }
  UINT64 *pd = (UINT64 *)(pdpt[pdpt_idx] & ~0xFFFULL);

  if (!(pd[pd_idx] & 1)) {
    EFI_PHYSICAL_ADDRESS new_pt = 0;
    gBS->AllocatePages(AllocateAnyPages, EfiLoaderData, 1, &new_pt);
    zero_mem((VOID *)new_pt, 4096);
    pd[pd_idx] = new_pt | 0x03;
  }
  UINT64 *pt = (UINT64 *)(pd[pd_idx] & ~0xFFFULL);

  pt[pt_idx] = phys | 0x03;
  return EFI_SUCCESS;
}

/* ===========================================================================
 * Búsqueda de ficheros en volúmenes SimpleFileSystem
 * ===========================================================================
 */
static EFI_STATUS find_file_in_any_volume(EFI_HANDLE image_handle,
                                          const CHAR16 *path,
                                          EFI_FILE **out_file,
                                          EFI_FILE **out_root) {
  EFI_HANDLE *handles = NULL;
  UINTN handle_count = 0;

  EFI_STATUS status = gBS->LocateHandleBuffer(
      ByProtocol, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, NULL,
      &handle_count, &handles);
  if (EFI_ERROR(status) || !handles || handle_count == 0) {
    return EFI_NOT_FOUND;
  }

  for (UINTN i = 0; i < handle_count; i++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs_proto = NULL;
    status = gBS->OpenProtocol(
        handles[i], (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
        (VOID **)&fs_proto, image_handle, NULL, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR(status) || !fs_proto)
      continue;

    EFI_FILE *root = NULL;
    status = fs_proto->OpenVolume(fs_proto, &root);
    if (EFI_ERROR(status) || !root)
      continue;

    EFI_FILE *file = NULL;
    status = root->Open(root, &file, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR(status) && file) {
      if (out_file)
        *out_file = file;
      if (out_root)
        *out_root = root;
      else
        root->Close(root);
      g_kernel_volume_handle = handles[i];
      gBS->FreePool(handles);
      return EFI_SUCCESS;
    }

    root->Close(root);
  }

  gBS->FreePool(handles);
  return EFI_NOT_FOUND;
}

/* ===========================================================================
 * Parser del .conf
 * ===========================================================================
 */

/* Copia un CHAR16* a un buffer fijo con truncado seguro. */
static VOID cfg_copy_path(CHAR16 *dst, UINTN dst_max, const CHAR16 *src) {
  UINTN i = 0;
  while (src[i] && i + 1 < dst_max) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = 0;
}

static VOID boot_config_defaults(boot_config_t *cfg) {
  zero_mem(cfg, sizeof(*cfg));
  cfg_copy_path(cfg->kernel_path, KERNEL_PATH_MAX, KERNEL_PATH_DEFAULT);
  cfg_copy_path(cfg->initrd_path, INITRD_PATH_MAX, INITRD_PATH_DEFAULT);
  cfg->timeout = 3;
}

/* Devuelve TRUE si la línea (ya sin comentarios ni espacios líderes)
 * empieza por "<want>=" (o "<want> ="). NO consume el '='. */
static BOOLEAN cfg_key_match(const CHAR8 *line, UINTN line_len,
                             const CHAR8 *want) {
  UINTN want_len = 0;
  while (want[want_len])
    want_len++;

  UINTN eq = 0;
  while (eq < line_len && line[eq] != '=')
    eq++;
  if (eq >= line_len)
    return FALSE;

  UINTN ke = eq;
  while (ke > 0 && (line[ke - 1] == ' ' || line[ke - 1] == '\t'))
    ke--;
  if (ke != want_len)
    return FALSE;
  for (UINTN i = 0; i < want_len; i++) {
    if (line[i] != want[i])
      return FALSE;
  }
  return TRUE;
}

/* Extrae el valor tras '=', recorta whitespace, normaliza '/'->'\' y
 * prefija con '\' si falta. Copia a out como CHAR16. */
static VOID cfg_extract_path_value(const CHAR8 *line, UINTN line_len,
                                   CHAR16 *out, UINTN out_max) {
  UINTN eq = 0;
  while (eq < line_len && line[eq] != '=')
    eq++;
  if (eq >= line_len) {
    out[0] = 0;
    return;
  }

  UINTN vs = eq + 1;
  while (vs < line_len && (line[vs] == ' ' || line[vs] == '\t'))
    vs++;
  UINTN ve = line_len;
  while (ve > vs &&
         (line[ve - 1] == ' ' || line[ve - 1] == '\t' || line[ve - 1] == '\r'))
    ve--;
  if (vs >= ve) {
    out[0] = 0;
    return;
  }

  UINTN oi = 0;
  CHAR8 first = line[vs];
  if (first != '\\' && first != '/') {
    if (oi + 1 < out_max)
      out[oi++] = L'\\';
  }
  while (vs < ve && oi + 1 < out_max) {
    CHAR8 c = line[vs++];
    if (c == '/')
      c = '\\';
    out[oi++] = (CHAR16)c;
  }
  out[oi] = 0;
}

/* Igual que cfg_extract_path_value pero deja el valor como CHAR8 (para
 * cmdline, que es texto libre). */
static VOID cfg_extract_raw_value(const CHAR8 *line, UINTN line_len, CHAR8 *out,
                                  UINTN out_max) {
  UINTN eq = 0;
  while (eq < line_len && line[eq] != '=')
    eq++;
  if (eq >= line_len) {
    out[0] = 0;
    return;
  }
  UINTN vs = eq + 1;
  while (vs < line_len && (line[vs] == ' ' || line[vs] == '\t'))
    vs++;
  UINTN ve = line_len;
  while (ve > vs &&
         (line[ve - 1] == ' ' || line[ve - 1] == '\t' || line[ve - 1] == '\r'))
    ve--;
  UINTN oi = 0;
  while (vs < ve && oi + 1 < out_max)
    out[oi++] = line[vs++];
  out[oi] = 0;
}

/* Lee aurora.conf y rellena cfg. Si no se encuentra o falla, deja los
 * defaults. NUNCA falla. */
static VOID load_boot_config(EFI_FILE *root, boot_config_t *cfg) {
  boot_config_defaults(cfg);
  if (!root)
    return;

  static const CHAR16 *conf_candidates[] = {
      L"\\aurora\\aurora.conf",
      L"\\AURORA\\AURORA.CONF",
      L"\\etc\\aurora.conf",
      L"\\ETC\\AURORA.CONF",
  };

  EFI_FILE *file = NULL;
  for (int c = 0; c < 4 && !file; c++) {
    EFI_STATUS st = root->Open(root, &file, (CHAR16 *)conf_candidates[c],
                               EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st) || !file)
      file = NULL;
  }
  if (!file) {
    efi_print(L"[BOOT] Config no encontrado, usando defaults\n");
    return;
  }

  static CHAR8 buf[CONFIG_MAX_SIZE];
  UINTN size = sizeof(buf) - 1;
  EFI_STATUS status = file->Read(file, &size, buf);
  file->Close(file);
  if (EFI_ERROR(status) || size == 0) {
    efi_print(L"[BOOT] WARN: config vacío o ilegible\n");
    return;
  }
  buf[size] = 0;

  UINTN i = 0;
  while (i < size) {
    UINTN line_start = i;
    while (i < size && buf[i] != '\n')
      i++;
    UINTN line_end = i;
    if (i < size)
      i++;

    while (line_end > line_start && buf[line_end - 1] == '\r')
      line_end--;
    UINTN ls = line_start;
    while (ls < line_end && (buf[ls] == ' ' || buf[ls] == '\t'))
      ls++;
    if (ls >= line_end || buf[ls] == '#')
      continue;

    UINTN len = line_end - ls;
    const CHAR8 *line = buf + ls;

    if (cfg_key_match(line, len, "kernel")) {
      cfg_extract_path_value(line, len, cfg->kernel_path, KERNEL_PATH_MAX);
      cfg->have_kernel = TRUE;
      efi_print(L"[BOOT] Config: kernel=%s\n", cfg->kernel_path);
    } else if (cfg_key_match(line, len, "initrd")) {
      cfg_extract_path_value(line, len, cfg->initrd_path, INITRD_PATH_MAX);
      cfg->have_initrd = TRUE;
      efi_print(L"[BOOT] Config: initrd=%s\n", cfg->initrd_path);
    } else if (cfg_key_match(line, len, "cmdline")) {
      cfg_extract_raw_value(line, len, cfg->cmdline, CMDLINE_MAX);
      cfg->have_cmdline = TRUE;
    } else if (cfg_key_match(line, len, "timeout")) {
      UINTN eq = 0;
      while (eq < len && line[eq] != '=')
        eq++;
      UINTN vs = eq + 1;
      UINT32 t = 0;
      while (vs < len && line[vs] >= '0' && line[vs] <= '9') {
        t = t * 10 + (UINT32)(line[vs] - '0');
        vs++;
      }
      cfg->timeout = t;
    } else if (cfg_key_match(line, len, "entry") && cfg->nentries < 8) {
      CHAR8 raw[256];
      cfg_extract_raw_value(line, len, raw, sizeof(raw));
      UINTN bar = 0;
      while (raw[bar] && raw[bar] != '|')
        bar++;
      if (raw[bar] == '|' && raw[bar + 1] == 'e' && raw[bar + 2] == 'f' &&
          raw[bar + 3] == 'i' && raw[bar + 4] == ':') {
        UINTN n = cfg->nentries;
        UINTN i;
        for (i = 0; i < bar && i + 1 < 40; i++)
          cfg->entries[n].name[i] = (CHAR16)raw[i];
        cfg->entries[n].name[i] = 0;
        UINTN o = 0;
        for (i = bar + 5; raw[i] && o + 1 < 160; i++)
          cfg->entries[n].path[o++] = (CHAR16)(raw[i] == '/' ? '\\' : raw[i]);
        cfg->entries[n].path[o] = 0;
        if (o > 0)
          cfg->nentries++;
      }
    }
  }
}

/* ===========================================================================
 * Menu de arranque y arranque en cadena de otros cargadores EFI
 * ===========================================================================
 */
static VOID menu_put(UINTN row, UINTN col, const CHAR16 *s) {
  gST->ConOut->SetCursorPosition(gST->ConOut, col, row);
  gST->ConOut->OutputString(gST->ConOut, (CHAR16 *)s);
}

/* 0 = AuroraOS, n = entrada n-1. */
static UINTN boot_menu(const boot_config_t *cfg) {
  UINTN total = 1 + cfg->nentries, sel = 0;
  UINT32 secs = cfg->timeout, ticks = secs * 20;
  BOOLEAN auto_on = secs > 0;
  gST->ConOut->EnableCursor(gST->ConOut, 0);
  for (;;) {
    gST->ConOut->SetAttribute(gST->ConOut, 0x07);
    gST->ConOut->ClearScreen(gST->ConOut);
    gST->ConOut->SetAttribute(gST->ConOut, 0x2F);
    menu_put(1, 2, L" AuroraOS - Gestor de arranque                      ");
    gST->ConOut->SetAttribute(gST->ConOut, 0x07);
    menu_put(3, 2, L"Elige el sistema que quieres iniciar:");
    for (UINTN i = 0; i < total; i++) {
      gST->ConOut->SetAttribute(gST->ConOut, i == sel ? 0x70 : 0x07);
      menu_put(5 + i, 4, L"                                        ");
      menu_put(5 + i, 6, i == 0 ? L"AuroraOS" : cfg->entries[i - 1].name);
    }
    gST->ConOut->SetAttribute(gST->ConOut, 0x08);
    menu_put(22, 2, L"Flechas: elegir    Intro: iniciar");
    if (auto_on) {
      CHAR16 b[80];
      UINT32 s = (ticks + 19) / 20;
      const CHAR16 *pre = L"Arranque automatico de AuroraOS en ";
      UINTN o = 0;
      for (UINTN i = 0; pre[i]; i++)
        b[o++] = pre[i];
      if (s >= 10)
        b[o++] = (CHAR16)(L'0' + (s / 10) % 10);
      b[o++] = (CHAR16)(L'0' + s % 10);
      b[o++] = L' ';
      b[o++] = L's';
      b[o] = 0;
      menu_put(23, 2, b);
    }
    BOOLEAN redraw = FALSE;
    while (!redraw) {
      EFI_INPUT_KEY k;
      if (!EFI_ERROR(gST->ConIn->ReadKeyStroke(gST->ConIn, &k))) {
        auto_on = FALSE;
        if (k.ScanCode == 1 && sel > 0) { sel--; redraw = TRUE; }
        else if (k.ScanCode == 2 && sel + 1 < total) { sel++; redraw = TRUE; }
        else if (k.UnicodeChar == 0x0D) goto done;
        else redraw = TRUE;
      } else if (auto_on) {
        gBS->Stall(50000);
        if (ticks == 0 || --ticks == 0) { sel = 0; goto done; }
        if (ticks % 20 == 0) redraw = TRUE;
      } else {
        gBS->Stall(20000);
      }
    }
  }
done:
  gST->ConOut->SetAttribute(gST->ConOut, 0x07);
  gST->ConOut->ClearScreen(gST->ConOut);
  return sel;
}

static EFI_STATUS find_file_in_any_volume(EFI_HANDLE image_handle,
                                          const CHAR16 *path,
                                          EFI_FILE **out_file,
                                          EFI_FILE **out_root);

/* Carga y ejecuta otro cargador EFI (Windows, GRUB...). Vuelve solo si falla
 * o si ese cargador termina. */
static EFI_STATUS chain_efi(EFI_HANDLE image_handle, const CHAR16 *path) {
  EFI_FILE *f = NULL, *root = NULL;
  if (EFI_ERROR(find_file_in_any_volume(image_handle, path, &f, &root)) || !f)
    return EFI_NOT_FOUND;
  EFI_HANDLE vol = g_kernel_volume_handle;
  f->Close(f);
  if (root)
    root->Close(root);
  UINT8 *dp = NULL;
  EFI_STATUS s = gBS->OpenProtocol(vol, (EFI_GUID *)&gEfiDevicePathProtocolGuid,
                                   (VOID **)&dp, image_handle, NULL,
                                   EFI_OPEN_PROTOCOL_GET_PROTOCOL);
  if (EFI_ERROR(s) || !dp)
    return s;
  /* Ruta del volumen (sin el nodo final) + nodo de fichero + nodo final. */
  UINTN dlen = 0;
  for (;;) {
    UINT8 type = dp[dlen], sub = dp[dlen + 1];
    UINTN nl = dp[dlen + 2] | ((UINTN)dp[dlen + 3] << 8);
    if (type == 0x7F && sub == 0xFF)
      break;
    if (nl < 4)
      return EFI_LOAD_ERROR;
    dlen += nl;
  }
  UINTN plen = 0;
  while (path[plen])
    plen++;
  UINTN fnode = 4 + (plen + 1) * 2;
  UINT8 *np = NULL;
  s = gBS->AllocatePool(EfiLoaderData, dlen + fnode + 4, (VOID **)&np);
  if (EFI_ERROR(s))
    return s;
  copy_mem(np, dp, dlen);
  np[dlen] = 4;     /* MEDIA_DEVICE_PATH */
  np[dlen + 1] = 4; /* MEDIA_FILEPATH */
  np[dlen + 2] = (UINT8)(fnode & 0xFF);
  np[dlen + 3] = (UINT8)(fnode >> 8);
  for (UINTN i = 0; i <= plen; i++) {
    np[dlen + 4 + 2 * i] = (UINT8)(path[i] & 0xFF);
    np[dlen + 5 + 2 * i] = (UINT8)(path[i] >> 8);
  }
  np[dlen + fnode] = 0x7F;
  np[dlen + fnode + 1] = 0xFF;
  np[dlen + fnode + 2] = 4;
  np[dlen + fnode + 3] = 0;
  EFI_HANDLE img = NULL;
  s = gBS->LoadImage(FALSE, image_handle, np, NULL, 0, &img);
  gBS->FreePool(np);
  if (EFI_ERROR(s))
    return s;
  return gBS->StartImage(img, NULL, NULL);
}

/* ===========================================================================
 * Carga del kernel (ELF64 ET_EXEC)
 * ===========================================================================
 */
static EFI_STATUS load_kernel(EFI_FILE *file, VOID **entry_point,
                              UINT64 *pml4) {
  if (!file)
    return EFI_INVALID_PARAMETER;

  struct Elf64_Ehdr ehdr;
  UINTN size = sizeof(ehdr);
  EFI_STATUS status = file->Read(file, &size, &ehdr);
  if (EFI_ERROR(status) || size != sizeof(ehdr)) {
    efi_print(L"[BOOT] No se pudo leer cabecera ELF\n");
    return EFI_LOAD_ERROR;
  }

  if (ehdr.e_ident[0] != ELFMAG0 || ehdr.e_ident[1] != ELFMAG1 ||
      ehdr.e_ident[2] != ELFMAG2 || ehdr.e_ident[3] != ELFMAG3) {
    efi_print(L"[BOOT] No es un ELF válido\n");
    return EFI_INVALID_PARAMETER;
  }
  if (ehdr.e_machine != EM_X86_64) {
    efi_print(L"[BOOT] ELF no es x86_64 (machine=%d)\n", ehdr.e_machine);
    return EFI_UNSUPPORTED;
  }
  if (ehdr.e_type != ET_EXEC) {
    efi_print(L"[BOOT] ELF no es ET_EXEC (type=%d)\n", ehdr.e_type);
    return EFI_UNSUPPORTED;
  }

  for (UINTN i = 0; i < ehdr.e_phnum; i++) {
    struct Elf64_Phdr phdr;
    UINTN phdr_size = sizeof(phdr);
    status = file->SetPosition(file, ehdr.e_phoff + i * ehdr.e_phentsize);
    if (EFI_ERROR(status))
      return status;
    status = file->Read(file, &phdr_size, &phdr);
    if (EFI_ERROR(status))
      return status;

    if (phdr.p_type != PT_LOAD)
      continue;

    EFI_PHYSICAL_ADDRESS paddr = phdr.p_paddr;
    if (paddr == 0) {
      status = gBS->AllocatePages(AllocateAnyPages, EfiLoaderData,
                                  (phdr.p_memsz + 0xFFF) / 0x1000, &paddr);
    } else {
      UINTN num_pages = (phdr.p_memsz + 0xFFF) / 0x1000;
      if (num_pages == 0)
        num_pages = 1;
      status =
          gBS->AllocatePages(AllocateAddress, EfiLoaderData, num_pages, &paddr);
      if (EFI_ERROR(status)) {
        status = gBS->AllocatePages(AllocateAnyPages, EfiLoaderData, num_pages,
                                    &paddr);
      }
    }
    if (EFI_ERROR(status)) {
      efi_print(L"[BOOT] Fallo alocando segmento %d\n", i);
      return status;
    }

    status = file->SetPosition(file, phdr.p_offset);
    if (EFI_ERROR(status))
      return status;
    UINTN read_size = phdr.p_filesz;
    status = file->Read(file, &read_size, (VOID *)paddr);
    if (EFI_ERROR(status))
      return status;

    if (phdr.p_memsz > phdr.p_filesz) {
      zero_mem((VOID *)(paddr + phdr.p_filesz), phdr.p_memsz - phdr.p_filesz);
    }

    UINTN num_pages = (phdr.p_memsz + 0xFFF) / 0x1000;
    for (UINTN p = 0; p < num_pages; p++) {
      map_page_4k(pml4, phdr.p_vaddr + p * 0x1000, paddr + p * 0x1000);
    }

    efi_print(L"[BOOT] Segmento %d: vaddr=0x%lx paddr=0x%lx pages=%d\n", i,
              phdr.p_vaddr, paddr, num_pages);
  }

  *entry_point = (VOID *)ehdr.e_entry;
  efi_print(L"[BOOT] Entry point: 0x%lx\n", ehdr.e_entry);
  return EFI_SUCCESS;
}

/* Nombre legible de un EFI_STATUS (el %r de efi_print solo da el hex). */
static const CHAR16 *efi_status_name(EFI_STATUS st) {
  switch (st) {
  case EFI_SUCCESS:
    return L"SUCCESS";
  case EFI_LOAD_ERROR:
    return L"LOAD_ERROR";
  case EFI_INVALID_PARAMETER:
    return L"INVALID_PARAMETER";
  case EFI_UNSUPPORTED:
    return L"UNSUPPORTED";
  case EFI_BAD_BUFFER_SIZE:
    return L"BAD_BUFFER_SIZE";
  case EFI_BUFFER_TOO_SMALL:
    return L"BUFFER_TOO_SMALL";
  case EFI_NOT_READY:
    return L"NOT_READY";
  case EFI_DEVICE_ERROR:
    return L"DEVICE_ERROR";
  case EFI_WRITE_PROTECTED:
    return L"WRITE_PROTECTED";
  case EFI_OUT_OF_RESOURCES:
    return L"OUT_OF_RESOURCES";
  case EFI_VOLUME_CORRUPTED:
    return L"VOLUME_CORRUPTED";
  case EFI_NOT_FOUND:
    return L"NOT_FOUND";
  case EFI_ACCESS_DENIED:
    return L"ACCESS_DENIED";
  case EFI_NO_MEDIA:
    return L"NO_MEDIA";
  case EFI_MEDIA_CHANGED:
    return L"MEDIA_CHANGED";
  case EFI_TIMEOUT:
    return L"TIMEOUT";
  case EFI_ABORTED:
    return L"ABORTED";
  default:
    return L"(otro)";
  }
}

/* Carga un initrd ya abierto. Cierra el fichero siempre (éxito o
 * fallo). Devuelve el EFI_STATUS REAL del paso que falló (GetInfo,
 * AllocatePages o Read) y deja en el log la causa con tamaño y
 * direcciones, para que "initrd no cargado" nunca vuelva a ser mudo.
 *
 * Memoria: primero por debajo de 4 GiB (AllocateMaxAddress); si el
 * firmware no tiene un hueco contiguo de ese tamaño ahí (en PCs reales el
 * 1.er GiB-4 GiB está lleno de MMIO/PCI y de reservas del firmware), se
 * reintenta en cualquier dirección: la ventana física del kernel
 * (PHYS_MAP_BASE, hasta 512 GiB) cubre toda la RAM, no hace falta <4 GiB. */
static UINTN g_initrd_rereads;
static UINTN g_initrd_posfix; // trozos cuya posicion no cuadraba
/* Recorre las cabeceras ustar del initrd. Devuelve el offset de la primera
 * cabecera rota (ni ustar ni bloque de ceros) o (UINTN)-1 si llega bien al
 * final. En el Portege el final del initrd llego danado una vez y el kernel
 * no veia el ultimo modulo (lkpi_ttm -> sin i915). */
static UINTN initrd_tar_bad_offset(const UINT8 *p, UINTN size) {
  UINTN off = 0;
  while (off + 512 <= size) {
    const UINT8 *h = p + off;
    int zero = 1;
    for (int i = 0; i < 512 && zero; i++)
      zero = h[i] == 0;
    if (zero)
      return (UINTN)-1;
    if (h[257] != 'u' || h[258] != 's' || h[259] != 't' || h[260] != 'a' || h[261] != 'r')
      return off;
    UINT64 fsz = 0;
    for (int i = 124; i < 136 && h[i] >= '0' && h[i] <= '7'; i++)
      fsz = fsz * 8 + (UINT64)(h[i] - '0');
    off += 512 + (UINTN)((fsz + 511) / 512) * 512;
  }
  return (UINTN)-1;
}

static EFI_STATUS load_initrd_from_file(EFI_FILE *file,
                                        EFI_PHYSICAL_ADDRESS *out_addr,
                                        UINTN *out_size) {
  if (!file || !out_addr || !out_size)
    return EFI_INVALID_PARAMETER;

  UINT8 info_buf[512];
  UINTN info_size = sizeof(info_buf);
  EFI_STATUS st =
      file->GetInfo(file, (EFI_GUID *)&gEfiFileInfoGuid, &info_size, info_buf);
  if (EFI_ERROR(st) || info_size < sizeof(EFI_FILE_INFO)) {
    efi_print(L"[BOOT] initrd: GetInfo fallo (%s, %r) info_size=%lu\n",
              efi_status_name(st), (UINT64)st, (UINT64)info_size);
    file->Close(file);
    return EFI_ERROR(st) ? st : EFI_LOAD_ERROR;
  }

  EFI_FILE_INFO *info = (EFI_FILE_INFO *)info_buf;
  UINTN fsize = (UINTN)info->FileSize;
  if (fsize == 0) {
    efi_print(L"[BOOT] initrd: el fichero mide 0 bytes\n");
    file->Close(file);
    return EFI_LOAD_ERROR;
  }

  UINTN npages = (fsize + 0xFFF) / 0x1000;
  EFI_PHYSICAL_ADDRESS addr = 0xFFFFFFFF;
  st = gBS->AllocatePages(AllocateMaxAddress, EfiLoaderData, npages, &addr);
  if (EFI_ERROR(st)) {
    efi_print(L"[BOOT] initrd: sin hueco <4GiB para %lu bytes (%s, %r); "
              L"reintento en cualquier direccion\n",
              (UINT64)fsize, efi_status_name(st), (UINT64)st);
    addr = 0;
    st = gBS->AllocatePages(AllocateAnyPages, EfiLoaderData, npages, &addr);
  }
  if (EFI_ERROR(st)) {
    efi_print(L"[BOOT] initrd: AllocatePages fallo (%s, %r) para %lu bytes "
              L"(%lu paginas): falta RAM contigua\n",
              efi_status_name(st), (UINT64)st, (UINT64)fsize, (UINT64)npages);
    file->Close(file);
    return st;
  }
  if (addr + (UINT64)npages * 0x1000 > (512ULL << 30)) {
    efi_print(L"[BOOT] initrd: @0x%lx queda fuera de la ventana de 512 GiB "
              L"del kernel\n",
              (UINT64)addr);
    gBS->FreePages(addr, npages);
    file->Close(file);
    return EFI_UNSUPPORTED;
  }

  /* Lectura troceada (la animacion no se congela). Si el firmware/driver
   * USB falla con trozos grandes, se reintenta desde el mismo offset con
   * trozos cada vez menores: 1 MiB -> 256 KiB -> 64 KiB -> 16 KiB. */
  UINTN chunk_size = 1024 * 1024;
  UINTN total_read = 0;
  int retries = 0;

  while (total_read < fsize) {
    UINTN to_read = fsize - total_read;
    if (to_read > chunk_size)
      to_read = chunk_size;
    UINTN read_size = to_read;

    /* Posicion explicita en cada trozo y comprobacion despues: el firmware
     * del Portege R30-A devolvio un trozo como leido entero sin avanzar la
     * posicion lo mismo (76 KiB repetidos; todo lo de detras quedo
     * desplazado y el kernel no veia el ultimo modulo, lkpi_ttm). */
    file->SetPosition(file, total_read);
    st = file->Read(file, &read_size, (VOID *)(addr + total_read));
    if (!EFI_ERROR(st) && read_size > 0 && file->GetPosition) {
      UINT64 pos = 0;
      if (!EFI_ERROR(((EFI_STATUS(*)(EFI_FILE *, UINT64 *))file->GetPosition)(file, &pos)) &&
          pos != (UINT64)(total_read + read_size)) {
        g_initrd_posfix++;
        efi_print(L"[BOOT] initrd: posicion %lu tras leer %lu en %lu (trozo %lu KiB)\n", pos,
                  (UINT64)read_size, (UINT64)total_read, (UINT64)(chunk_size / 1024));
        if (chunk_size > 4 * 1024) {
          chunk_size /= 4;
          continue; // se repite este trozo, mas pequeno, desde total_read
        }
      }
    }
    if (EFI_ERROR(st) || read_size == 0) {
      efi_print(L"[BOOT] initrd: Read fallo (%s, %r) en offset %lu/%lu "
                L"(trozo %lu, leido %lu)\n",
                efi_status_name(st), (UINT64)st, (UINT64)total_read,
                (UINT64)fsize, (UINT64)to_read, (UINT64)read_size);
      if (chunk_size > 16 * 1024 && retries < 8) {
        chunk_size /= 4;
        retries++;
        EFI_STATUS ps = file->SetPosition(file, total_read);
        if (!EFI_ERROR(ps)) {
          efi_print(L"[BOOT] initrd: reintento con trozos de %lu KiB\n",
                    (UINT64)(chunk_size / 1024));
          continue;
        }
        efi_print(L"[BOOT] initrd: SetPosition fallo (%s, %r)\n",
                  efi_status_name(ps), (UINT64)ps);
      }
      file->Close(file);
      gBS->FreePages(addr, npages);
      return EFI_ERROR(st) ? st : EFI_LOAD_ERROR;
    }
    total_read += read_size;

    // Animar mientras carga
    efi_splash_tick();

    /* Leido entero: comprobar que el tar llega bien al final. Si no, se
     * vuelve a leer todo con trozos menores (hasta 2 veces): una lectura
     * fallida del firmware no debe dejar el sistema sin modulos. */
    if (total_read == fsize) {
      UINTN bad = initrd_tar_bad_offset((const UINT8 *)addr, fsize);
      if (bad != (UINTN)-1) {
        efi_print(L"[BOOT] initrd: DANADO en offset %lu de %lu (trozos de %lu KiB)\n",
                  (UINT64)bad, (UINT64)fsize, (UINT64)(chunk_size / 1024));
        if (g_initrd_rereads < 1 && !EFI_ERROR(file->SetPosition(file, 0))) {
          g_initrd_rereads++;
          /* Trozos de un cluster (4 KiB) y luego de un sector: el firmware del
           * Portege devolvia datos de OTRO sitio del disco (codigo del kernel,
           * otra parte del initrd) en el trozo que cruzaba un salto de la
           * cadena de clusters del fichero. Leyendo de cluster en cluster no
           * hay salto dentro de una lectura. */
          chunk_size = chunk_size > 4 * 1024 ? 4 * 1024 : 512;
          total_read = 0;
          efi_print(L"[BOOT] initrd: lo leo otra vez (trozos de %lu KiB)\n",
                    (UINT64)(chunk_size / 1024));
        }
      } else if (g_initrd_rereads || g_initrd_posfix) {
        efi_print(L"[BOOT] initrd: correcto tras %lu relecturas y %lu trozos corregidos\n",
                  (UINT64)g_initrd_rereads, (UINT64)g_initrd_posfix);
      }
    }
  }

  file->Close(file);
  efi_print(L"[BOOT] initrd: %lu bytes @ phys=0x%lx\n", (UINT64)fsize,
            (UINT64)addr);
  *out_addr = addr;
  *out_size = fsize;
  return EFI_SUCCESS;
}

/* ===========================================================================
 * Debug: listado de volúmenes y paths conocidos
 * ===========================================================================
 */
static EFI_STATUS list_root_files(EFI_FILE *root, const CHAR16 *label) {
  efi_print(L"[DUMP] === %s ===\n", label);

  static const CHAR16 *probes[] = {
      L"\\EFI",
      L"\\EFI\\BOOT",
      L"\\EFI\\BOOT\\BOOTX64.EFI",
      L"\\aurora",
      L"\\aurora\\kernel.elf",
      L"\\aurora\\initrd.tar",
      L"\\aurora\\aurora.conf",
      L"\\AURORA",
      L"\\AURORA\\KERNEL.ELF",
      L"\\AURORA\\INITRD.TAR",
      L"\\kernel.elf",
      L"\\KERNEL.ELF",
  };

  for (int i = 0; i < 12; i++) {
    EFI_FILE *f = NULL;
    EFI_STATUS st =
        root->Open(root, &f, (CHAR16 *)probes[i], EFI_FILE_MODE_READ, 0);
    efi_print(L"[DUMP]   %s : %r\n", probes[i], st);
    if (!EFI_ERROR(st) && f)
      f->Close(f);
  }
  return EFI_SUCCESS;
}

static void dump_all_volumes(EFI_HANDLE image_handle) {
  EFI_HANDLE *handles = NULL;
  UINTN count = 0;
  EFI_STATUS status = gBS->LocateHandleBuffer(
      ByProtocol, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, NULL, &count,
      &handles);
  if (EFI_ERROR(status) || !handles) {
    efi_print(L"[DUMP] No hay volúmenes SimpleFileSystem\n");
    return;
  }
  efi_print(L"[DUMP] Volúmenes encontrados: %lu\n", (UINT64)count);
  for (UINTN i = 0; i < count; i++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs_proto = NULL;
    status = gBS->OpenProtocol(
        handles[i], (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
        (VOID **)&fs_proto, image_handle, NULL, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR(status) || !fs_proto)
      continue;
    EFI_FILE *root = NULL;
    if (EFI_ERROR(fs_proto->OpenVolume(fs_proto, &root)) || !root)
      continue;

    CHAR16 label[8];
    label[0] = L'V';
    label[1] = (CHAR16)(L'0' + (i / 10));
    label[2] = (CHAR16)(L'0' + (i % 10));
    label[3] = 0;
    list_root_files(root, label);
    root->Close(root);
  }
  gBS->FreePool(handles);
}

/* ===========================================================================
 * Framebuffer
 * ===========================================================================
 */
/* Lee el EDID del monitor (activo; si no, el descubierto). Solo copia un EDID
 * con cabecera valida y checksum correcto en cada bloque de 128 bytes. */
static void read_edid(void) {
  const EFI_GUID *guids[2] = {&gEfiEdidActiveGuid, &gEfiEdidDiscoveredGuid};
  g_edid_len = 0;
  for (int g = 0; g < 2 && !g_edid_len; g++) {
    EFI_EDID_PROTOCOL_MIN *p = NULL;
    if (EFI_ERROR(gBS->LocateProtocol((EFI_GUID *)guids[g], NULL, (VOID **)&p)) ||
        !p || !p->Edid || p->SizeOfEdid < 128)
      continue;
    UINT32 n = p->SizeOfEdid > 256 ? 256 : p->SizeOfEdid;
    n &= ~127u;
    static const UINT8 hdr[8] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
    if (compare_mem(p->Edid, hdr, 8) != 0)
      continue;
    int ok = 1;
    for (UINT32 b = 0; b < n; b += 128) {
      UINT8 sum = 0;
      for (UINT32 i = 0; i < 128; i++)
        sum += p->Edid[b + i];
      if (sum != 0)
        ok = 0;
    }
    if (!ok)
      continue;
    copy_mem(g_edid, p->Edid, n);
    g_edid_len = n;
  }
  if (g_edid_len)
    efi_print(L"[BOOT] EDID: %u bytes\n", g_edid_len);
  else
    efi_print(L"[BOOT] EDID no disponible\n");
}

/* Resolucion nativa (primer descriptor de 18 bytes = modo preferido). */
static int edid_preferred(UINT32 *w, UINT32 *h) {
  if (!g_edid_len)
    return 0;
  const UINT8 *d = &g_edid[54];
  if (d[0] == 0 && d[1] == 0)
    return 0; /* no es un descriptor de temporizacion */
  *w = d[2] | ((UINT32)(d[4] & 0xF0) << 4);
  *h = d[5] | ((UINT32)(d[7] & 0xF0) << 4);
  return *w && *h;
}

static EFI_STATUS setup_framebuffer(void) {
  static int done;
  if (done)
    return gop ? EFI_SUCCESS : EFI_NOT_FOUND;
  done = 1;
  read_edid();
  EFI_STATUS status = gBS->LocateProtocol(
      (EFI_GUID *)&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&gop);
  if (EFI_ERROR(status) || !gop) {
    efi_print(L"[BOOT] GOP no disponible\n");
    return status;
  }

  // Definir tipos de función para QueryMode y SetMode
  typedef EFI_STATUS (*EFI_GOP_QUERY_MODE)(
      VOID *, UINT32, UINTN *, EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **);
  typedef EFI_STATUS (*EFI_GOP_SET_MODE)(VOID *, UINT32);

  EFI_GOP_QUERY_MODE query_mode = (EFI_GOP_QUERY_MODE)gop->QueryMode;
  EFI_GOP_SET_MODE set_mode = (EFI_GOP_SET_MODE)gop->SetMode;

  if (query_mode && set_mode && gop->Mode) {
    UINT32 best_mode = gop->Mode->Mode;
    UINT32 best_area = 0;
    UINTN best_width = gop->Mode->Info->HorizontalResolution;
    UINTN best_height = gop->Mode->Info->VerticalResolution;

    // Limitar el modo actual si ya es menor a 1080p
    if (best_width <= 1920 && best_height <= 1080) {
      best_area = best_width * best_height;
    } else {
      best_area = 0; // Forzar búsqueda si el actual es muy grande
    }

    // Modo nativo del monitor (EDID) si la GOP lo ofrece y no pasa de
    // 1920x1200 (el compositor trabaja por software).
    UINT32 nat_w = 0, nat_h = 0, nat_mode = 0xFFFFFFFFu;
    if (edid_preferred(&nat_w, &nat_h) && nat_w <= 1920 && nat_h <= 1200) {
      for (UINT32 i = 0; i < gop->Mode->MaxMode; i++) {
        UINTN size;
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
        if (query_mode(gop, i, &size, &info) == EFI_SUCCESS && info &&
            info->HorizontalResolution == nat_w &&
            info->VerticalResolution == nat_h && info->PixelFormat != 3) {
          nat_mode = i;
          break;
        }
      }
      if (nat_mode != 0xFFFFFFFFu)
        efi_print(L"[BOOT] Modo nativo del monitor: %ux%u (modo %u)\n", nat_w,
                  nat_h, nat_mode);
    }

    // Iterar por todos los modos disponibles
    for (UINT32 i = 0; nat_mode == 0xFFFFFFFFu && i < gop->Mode->MaxMode; i++) {
      UINTN size;
      EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
      if (query_mode(gop, i, &size, &info) == EFI_SUCCESS && info) {
        // Comprobar si es <= 1080p y formato de 32 bits
        if (info->HorizontalResolution <= 1920 &&
            info->VerticalResolution <= 1080 &&
            info->PixelFormat != 3 /* PixelBltOnly */) {

          UINT32 area = info->HorizontalResolution * info->VerticalResolution;
          if (area > best_area) {
            best_area = area;
            best_mode = i;
          }
        }
      }
    }

    if (nat_mode != 0xFFFFFFFFu) {
      best_mode = nat_mode;
      best_area = nat_w * nat_h;
    }
    // Si encontramos un modo mejor que el actual, lo aplicamos
    if (best_area > 0 && best_mode != gop->Mode->Mode) {
      efi_print(L"[BOOT] Cambiando a modo %u (%ux%u)\n", best_mode,
                gop->Mode->Info->HorizontalResolution,
                gop->Mode->Info->VerticalResolution);
      set_mode(gop, best_mode);
    }
  }

  efi_print(L"[BOOT] FB: %dx%d @ 0x%lx size=0x%lx pitch=%d\n",
            gop->Mode->Info->HorizontalResolution,
            gop->Mode->Info->VerticalResolution, gop->Mode->FrameBufferBase,
            gop->Mode->FrameBufferSize, gop->Mode->Info->PixelsPerScanLine * 4);
  return EFI_SUCCESS;
}


/* ===========================================================================
 * Menu de arranque grafico (bootloader/common/aurora_bootmenu.h)
 * ===========================================================================
 */
static UINT8 *g_menu_fb;
static UINT32 g_menu_pitch;
static BOOLEAN g_menu_swap; /* formato RGBX en vez de BGRX */

static UINT32 menu_gfx_key(void) {
  EFI_INPUT_KEY k;
  if (EFI_ERROR(gST->ConIn->ReadKeyStroke(gST->ConIn, &k)))
    return 0;
  switch (k.ScanCode) {
  case 0x01: return ABM_K_UP;
  case 0x02: return ABM_K_DOWN;
  case 0x05: return ABM_K_HOME;
  case 0x06: return ABM_K_END;
  case 0x09: return ABM_K_PGUP;
  case 0x0A: return ABM_K_PGDN;
  case 0x17: return ABM_K_ESC;
  default: break;
  }
  if (k.UnicodeChar == 0x0D)
    return ABM_K_ENTER;
  if (k.UnicodeChar >= 0x20 && k.UnicodeChar < 0x7F)
    return k.UnicodeChar;
  return ABM_K_OTHER;
}

static void menu_gfx_sleep(UINT32 ms) { gBS->Stall(ms * 1000); }

static void menu_gfx_present(int y0, int y1) {
  const UINT32 *src = g_abm_p.buf;
  int w = g_abm_p.w;
  for (int y = y0; y < y1; y++) {
    UINT32 *d = (UINT32 *)(g_menu_fb + (UINT64)y * g_menu_pitch);
    const UINT32 *s = src + (UINT64)y * w;
    if (!g_menu_swap) {
      for (int x = 0; x < w; x++)
        d[x] = s[x];
    } else {
      for (int x = 0; x < w; x++) {
        UINT32 c = s[x];
        d[x] = (c & 0xFF00FF00u) | ((c & 0xFF) << 16) | ((c >> 16) & 0xFF);
      }
    }
  }
}

static void menu_ascii(char *out, UINTN max, const CHAR16 *in) {
  UINTN i = 0;
  for (; in[i] && i + 1 < max; i++)
    out[i] = (in[i] >= 0x20 && in[i] < 0x7F) ? (char)in[i] : '?';
  out[i] = 0;
}

static void menu_hex(char *out, UINT64 v) {
  static const char hx[] = "0123456789ABCDEF";
  int n = 0;
  char t[17];
  do {
    t[n++] = hx[v & 15];
    v >>= 4;
  } while (v && n < 16);
  int o = 0;
  out[o++] = '0';
  out[o++] = 'x';
  while (n)
    out[o++] = t[--n];
  out[o] = 0;
}

/* Muestra el menu grafico. Devuelve 0 = AuroraOS, n = entrada n-1.
 * *gfx = 0 si no se pudo usar el modo grafico (el llamador usa el de texto). */
static UINTN boot_menu_gfx(const boot_config_t *cfg, const char *notice,
                           int *gfx, UINTN start) {
  static abm_model_t model;
  static UINT32 *buf;
  static UINTN buf_bytes;
  *gfx = 0;
  setup_framebuffer();
  if (!gop || !gop->Mode || !gop->Mode->Info)
    return 0;
  UINT32 w = gop->Mode->Info->HorizontalResolution;
  UINT32 h = gop->Mode->Info->VerticalResolution;
  if (gop->Mode->Info->PixelFormat > 1 || !gop->Mode->FrameBufferBase ||
      w < 480 || h < 360)
    return 0;
  if (!buf) {
    buf_bytes = (UINTN)w * h * 4;
    VOID *mem = NULL;
    if (EFI_ERROR(gBS->AllocatePool(EfiLoaderData, buf_bytes, &mem)) || !mem)
      return 0;
    buf = (UINT32 *)mem;
  }
  g_menu_fb = (UINT8 *)(UINTN)gop->Mode->FrameBufferBase;
  g_menu_pitch = gop->Mode->Info->PixelsPerScanLine * 4;
  g_menu_swap = gop->Mode->Info->PixelFormat == 0;

  UINTN n = 1 + cfg->nentries;
  if (n > ABM_MAX)
    n = ABM_MAX;
  model.count = (int)n;
  model.def = 0;
  model.timeout = (int)cfg->timeout;
  model.mode = "UEFI";
  model.kind[0] = ABM_KIND_AURORA;
  abm_cpy(model.name[0], "AuroraOS", ABM_NAME_MAX);
  abm_cpy(model.detail[0], "Sistema operativo Aurora", ABM_DETAIL_MAX);
  for (UINTN i = 1; i < n; i++) {
    menu_ascii(model.name[i], ABM_NAME_MAX, cfg->entries[i - 1].name);
    menu_ascii(model.detail[i], ABM_DETAIL_MAX, cfg->entries[i - 1].path);
    model.kind[i] = abm_kind_of(model.name[i]);
  }
  abm_plat_t plat = {menu_gfx_key, menu_gfx_sleep, menu_gfx_present, buf,
                     (int)w, (int)h};
  gST->ConOut->EnableCursor(gST->ConOut, 0);
  *gfx = 1;
  UINTN pick = (UINTN)abm_run(&plat, &model, notice, (int)start);
  /* deja la pantalla limpia para el siguiente cargador / el splash */
  gST->ConOut->SetAttribute(gST->ConOut, 0x07);
  gST->ConOut->ClearScreen(gST->ConOut);
  return pick;
}

/* ===========================================================================
 * Page tables
 * ===========================================================================
 */
static EFI_STATUS build_page_tables(EFI_PHYSICAL_ADDRESS *pml4_out) {
  EFI_STATUS status;
  EFI_PHYSICAL_ADDRESS pml4_addr = 0xFFFFFFFF;
  EFI_PHYSICAL_ADDRESS pdpt_addr = 0xFFFFFFFF;
  EFI_PHYSICAL_ADDRESS pd_addrs[4] = {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF,
                                      0xFFFFFFFF};

  status = gBS->AllocatePages(AllocateMaxAddress, EfiLoaderData, 1, &pml4_addr);
  if (EFI_ERROR(status))
    return status;
  status = gBS->AllocatePages(AllocateMaxAddress, EfiLoaderData, 1, &pdpt_addr);
  if (EFI_ERROR(status))
    return status;
  for (int i = 0; i < 4; i++) {
    status =
        gBS->AllocatePages(AllocateMaxAddress, EfiLoaderData, 1, &pd_addrs[i]);
    if (EFI_ERROR(status))
      return status;
  }

  UINT64 *pml4 = (UINT64 *)pml4_addr;
  UINT64 *pdpt = (UINT64 *)pdpt_addr;

  zero_mem(pml4, 4096);
  zero_mem(pdpt, 4096);
  for (int i = 0; i < 4; i++)
    zero_mem((VOID *)pd_addrs[i], 4096);

  pml4[0] = pdpt_addr | 0x03;
  for (int pd_idx = 0; pd_idx < 4; pd_idx++) {
    pdpt[pd_idx] = pd_addrs[pd_idx] | 0x03;
    UINT64 *pd = (UINT64 *)pd_addrs[pd_idx];
    for (int pt_idx = 0; pt_idx < 512; pt_idx++) {
      uint64_t phys = (uint64_t)pd_idx * 0x40000000 + pt_idx * 0x200000;
      pd[pt_idx] = phys | 0x83;
    }
  }

  *pml4_out = pml4_addr;
  return EFI_SUCCESS;
}

/* ===========================================================================
 * ACPI RSDP
 * ===========================================================================
 */
static BOOLEAN guid_equals(const EFI_GUID *a, const EFI_GUID *b) {
  return (BOOLEAN)(compare_mem(a, b, sizeof(EFI_GUID)) == 0);
}

/* Punto de entrada SMBIOS (el de 64 bits si esta), 0 si no hay. */
static UINT64 find_smbios(EFI_SYSTEM_TABLE *st) {
  static const EFI_GUID guids[2] = {
      {0xf2fd1544, 0x9794, 0x4a2c,
       {0x99, 0x2e, 0xe5, 0xbb, 0xcf, 0x20, 0xe3, 0x94}},
      {0xeb9d2d31, 0x2d88, 0x11d3,
       {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}}};
  for (int g = 0; g < 2; g++)
    for (UINTN i = 0; i < st->NumberOfTableEntries; i++) {
      EFI_CONFIGURATION_TABLE *ct = &st->ConfigurationTable[i];
      if (guid_equals(&ct->VendorGuid, &guids[g]) && ct->VendorTable)
        return (UINT64)(UINTN)ct->VendorTable;
    }
  return 0;
}

static void find_acpi_rsdp(EFI_SYSTEM_TABLE *st, uint8_t *out_rsdp) {
  EFI_GUID acpi20_guid = {0x8868e871,
                          0xe4f1,
                          0x11d3,
                          {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}};
  EFI_GUID acpi10_guid = {0xeb9d2d30,
                          0x2d88,
                          0x11d3,
                          {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}};

  for (int j = 0; j < 64; j++)
    out_rsdp[j] = 0;

  const EFI_GUID *guids_to_try[2] = {&acpi20_guid, &acpi10_guid};

  for (int g = 0; g < 2; g++) {
    for (UINTN i = 0; i < st->NumberOfTableEntries; i++) {
      EFI_CONFIGURATION_TABLE *ct = &st->ConfigurationTable[i];
      if (!guid_equals(&ct->VendorGuid, guids_to_try[g]))
        continue;

      uint8_t *rsdp = (uint8_t *)ct->VendorTable;
      if (!rsdp)
        continue;

      if (rsdp[0] != 'R' || rsdp[1] != 'S' || rsdp[2] != 'D' ||
          rsdp[3] != ' ' || rsdp[4] != 'P' || rsdp[5] != 'T' ||
          rsdp[6] != 'R' || rsdp[7] != ' ') {
        efi_print(L"[BOOT] ACPI RSDP firma inválida\n");
        continue;
      }

      for (int j = 0; j < 64; j++)
        out_rsdp[j] = rsdp[j];

      efi_print(L"[BOOT] ACPI RSDP encontrado (%s), revision=%d\n",
                g == 0 ? L"ACPI 2.0+" : L"ACPI 1.0", rsdp[15]);
      return;
    }
  }
  efi_print(L"[BOOT] ACPI RSDP no encontrado\n");
}


/* ===========================================================================
 * Medio de arranque: del device path del volumen que contiene el kernel se
 * saca la particion (HD: numero, inicio, tamano, firma MBR o GUID GPT) o la
 * unidad optica (CD). El kernel lo casa con sus block devices.
 * ===========================================================================
 */
static void fill_boot_dev(struct kernel_boot_info *k) {
  if (!g_kernel_volume_handle)
    return;
  VOID *dp = NULL;
  EFI_STATUS st = gBS->OpenProtocol(
      g_kernel_volume_handle, (EFI_GUID *)&gEfiDevicePathProtocolGuid, &dp,
      gImageHandle, NULL, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
  if (EFI_ERROR(st) || !dp)
    return;

  /* Tamano de bloque del medio (las posiciones del device path van en
   * bloques logicos). */
  UINT64 bs = 512;
  VOID *bio = NULL;
  st = gBS->OpenProtocol(g_kernel_volume_handle,
                         (EFI_GUID *)&gEfiBlockIoProtocolGuid, &bio,
                         gImageHandle, NULL, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
  if (!EFI_ERROR(st) && bio) {
    struct bio_media {
      UINT32 MediaId;
      UINT8 Removable, Present, Logical, ReadOnly, WriteCaching;
      UINT32 BlockSize;
    };
    struct { UINT64 Revision; struct bio_media *Media; } *b = bio;
    if (b->Media && b->Media->BlockSize >= 512 && b->Media->BlockSize <= 65536)
      bs = b->Media->BlockSize;
  }

  const UINT8 *n = (const UINT8 *)dp;
  for (int guard = 0; guard < 64; guard++) {
    UINT8 type = n[0], sub = n[1];
    UINT16 len = (UINT16)(n[2] | (n[3] << 8));
    if (type == 0x7F || len < 4)
      break;
    if (type == 4 && sub == 1 && len >= 42) { /* Media / HardDrive */
      UINT32 pn = 0;
      UINT64 start = 0, size = 0;
      copy_mem(&pn, n + 4, 4);
      copy_mem(&start, n + 8, 8);
      copy_mem(&size, n + 16, 8);
      k->boot_dev_type = BOOTDEV_HD;
      k->boot_dev_part = (uint16_t)pn;
      k->boot_dev_start = start * bs;
      k->boot_dev_size = size * bs;
      k->boot_dev_sigtype = n[41];
      if (n[41] == 1) /* MBR: 4 bytes de firma */
        copy_mem(&k->boot_dev_mbr_sig, n + 24, 4);
      else if (n[41] == 2) /* GPT: GUID de la particion */
        copy_mem(k->boot_dev_guid, n + 24, 16);
    } else if (type == 4 && sub == 2) { /* Media / CD-ROM (El Torito) */
      /* BootEntry u32 @4, PartitionStart u64 @8, PartitionSize u64 @16, en
       * bloques de 2048 B: es la posicion de efi.img dentro de la ISO. Si la
       * ISO esta volcada a un USB el kernel solo ve un disco normal y casa
       * por esta posicion (la ISO hibrida anuncia efi.img como particion 1). */
      UINT64 start = 0, size = 0;
      copy_mem(&start, n + 8, 8);
      copy_mem(&size, n + 16, 8);
      k->boot_dev_type = BOOTDEV_CD;
      k->boot_dev_start = start * bs; /* bloques del medio (512 en un USB, 2048 en un CD) */
      k->boot_dev_size = size * bs;
    }
    n += len;
  }
  efi_print(L"[BOOT] medio de arranque: tipo=%lu part=%lu inicio=%lu tam=%lu\n",
            (UINT64)k->boot_dev_type, (UINT64)k->boot_dev_part,
            (UINT64)k->boot_dev_start, (UINT64)k->boot_dev_size);
}

/* ===========================================================================
 * Salto al kernel
 * ===========================================================================
 */
static void jump_to_kernel(VOID *kernel_entry, EFI_HANDLE image_handle,
                           struct kernel_boot_info *kinfo,
                           EFI_PHYSICAL_ADDRESS pml4_addr) {
  EFI_STATUS status;

  EFI_PHYSICAL_ADDRESS tramp_addr = 0xFFFFFFFF;
  status =
      gBS->AllocatePages(AllocateMaxAddress, EfiLoaderCode, 1, &tramp_addr);
  if (EFI_ERROR(status)) {
    efi_print(L"[BOOT] trampoline alloc FAIL %r\n", status);
    return;
  }
  static const UINT8 tramp_code[] = {
      0x0F, 0x22, 0xD9, /* mov cr3, rcx */
      0x48, 0x89, 0xD7, /* mov rdi, rdx */
      0x41, 0xFF, 0xE0  /* jmp r8 */
  };
  copy_mem((VOID *)tramp_addr, tramp_code, sizeof(tramp_code));

  EFI_PHYSICAL_ADDRESS kinfo_addr = 0xFFFFFFFF;
  status =
      gBS->AllocatePages(AllocateMaxAddress, EfiLoaderData, 1, &kinfo_addr);
  if (EFI_ERROR(status)) {
    efi_print(L"[BOOT] kinfo alloc FAIL %r\n", status);
    return;
  }
  copy_mem((VOID *)kinfo_addr, kinfo, sizeof(*kinfo));
  kinfo = (struct kernel_boot_info *)kinfo_addr;

  EFI_PHYSICAL_ADDRESS safe_memmap_addr = 0;
  UINTN safe_pages = (mem_map.map_size + 0xFFF + 65536) / 0x1000;
  if (safe_pages < 16)
    safe_pages = 16;
  status = gBS->AllocatePages(AllocateAnyPages, EfiLoaderData, safe_pages,
                              &safe_memmap_addr);
  if (EFI_ERROR(status)) {
    efi_print(L"[BOOT] safe_memmap alloc FAIL %r\n", status);
    return;
  }
  efi_print(L"[BOOT] safe_memmap @ %lx (%lu pages)\n", (UINT64)safe_memmap_addr,
            (UINT64)safe_pages);

  __asm__ volatile("cli");

  EFI_MEMORY_DESCRIPTOR *map_buf = NULL;
  UINTN map_buf_size = 0;
  UINTN map_key = 0;
  UINTN desc_size = 0;
  UINT32 desc_ver = 0;
  status = EFI_INVALID_PARAMETER;

  for (int attempt = 0; attempt < 32; attempt++) {
    if (attempt > 0)
      gBS->Stall(1000);

    if (map_buf) {
      gBS->FreePool(map_buf);
      map_buf = NULL;
      map_buf_size = 0;
    }

    UINTN ms = 0;
    EFI_STATUS s =
        gBS->GetMemoryMap(&ms, NULL, &map_key, &desc_size, &desc_ver);
    if (s != EFI_BUFFER_TOO_SMALL) {
      efi_print(L"[BOOT] t%d GM(size) FAIL %r\n", (INT64)attempt, s);
      continue;
    }
    ms += 8 * desc_size;

    s = gBS->AllocatePool(EfiLoaderData, ms, (VOID **)&map_buf);
    if (EFI_ERROR(s) || !map_buf) {
      efi_print(L"[BOOT] t%d AllocPool FAIL %r\n", (INT64)attempt, s);
      map_buf = NULL;
      continue;
    }
    map_buf_size = ms;

    s = gBS->GetMemoryMap(&map_buf_size, map_buf, &map_key, &desc_size,
                          &desc_ver);
    if (EFI_ERROR(s)) {
      efi_print(L"[BOOT] t%d GM(buf) FAIL %r\n", (INT64)attempt, s);
      continue;
    }

    copy_mem((VOID *)safe_memmap_addr, map_buf, map_buf_size);
    kinfo->memmap = safe_memmap_addr;
    kinfo->memmap_size = map_buf_size;
    kinfo->memmap_desc_size = desc_size;
    kinfo->memmap_desc_ver = desc_ver;

    status = gBS->ExitBootServices(image_handle, map_key);
    if (!EFI_ERROR(status))
      break;

    efi_print(L"[BOOT] t%d ExitBootServices FAIL %r\n", (INT64)attempt, status);
  }

  if (EFI_ERROR(status)) {
    efi_print(L"[BOOT] ExitBootServices fallo tras 32 intentos. Halt.\n");
    while (1)
      __asm__ volatile("hlt");
  }

  typedef void (*__attribute__((ms_abi)) tramp_fn_t)(
      UINT64 pml4, struct kernel_boot_info *kinfo, VOID *entry);
  ((tramp_fn_t)tramp_addr)((UINT64)pml4_addr, kinfo, kernel_entry);

  while (1)
    __asm__ volatile("hlt");
}

/* ===========================================================================
 * Entry point
 * ===========================================================================
 */

/* ---------------------------------------------------------------------------
 * Log persistente (persist_log.h)
 *
 * Reserva la region ANTES de cargar kernel/initrd para que AllocateMaxAddress
 * devuelva la misma direccion en cada arranque (mismo firmware y misma
 * configuracion). Si la ranura actual trae un log valido del arranque
 * anterior, lo pasa a la ranura 1 y lo guarda en \aurora\prev.log del ESP
 * (mejor esfuerzo: puede fallar si el volumen es de solo lectura).
 * --------------------------------------------------------------------------- */
typedef EFI_STATUS (*EFI_FILE_WRITE_FN)(EFI_FILE_PROTOCOL *This,
                                        UINTN *BufferSize, VOID *Buffer);
typedef EFI_STATUS (*EFI_FILE_DELETE_FN)(EFI_FILE_PROTOCOL *This);

static UINT64 g_plog_base;

static void plog_save_prev_file(EFI_FILE *root, struct plog_header *prev) {
  static const CHAR16 path[] = L"\\aurora\\prev.log";
  EFI_FILE *f = NULL;
  UINT32 len = plog_len(prev);
  EFI_PHYSICAL_ADDRESS tmp = 0xFFFFFFFF;
  UINTN pages = (len + 0xFFF) / 0x1000;

  if (!root || len == 0)
    return;
  if (EFI_ERROR(gBS->AllocatePages(AllocateMaxAddress, EfiLoaderData, pages,
                                   &tmp)))
    return;
  UINT32 n = plog_linear(prev, (UINT8 *)tmp, len);

  /* Borrar el fichero anterior (si existe) para no dejar cola vieja. */
  if (!EFI_ERROR(root->Open(root, &f, (CHAR16 *)path,
                            EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) &&
      f)
    ((EFI_FILE_DELETE_FN)f->Delete)(f);
  f = NULL;
  EFI_STATUS st = root->Open(
      root, &f, (CHAR16 *)path,
      EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
  if (EFI_ERROR(st) || !f) {
    efi_print(L"[BOOT] plog: no puedo crear prev.log (%r)\n", st);
  } else {
    UINTN wsz = n;
    st = ((EFI_FILE_WRITE_FN)f->Write)(f, &wsz, (VOID *)tmp);
    f->Close(f);
    if (EFI_ERROR(st))
      efi_print(L"[BOOT] plog: error escribiendo prev.log (%r)\n", st);
    else
      efi_print(L"[BOOT] plog: log anterior (%d bytes) -> \\aurora\\prev.log\n",
                (INT64)n);
  }
  gBS->FreePages(tmp, pages);
}

static void persist_log_setup(EFI_FILE *root) {
  EFI_PHYSICAL_ADDRESS addr = 0xFFFFFFFF;
  if (EFI_ERROR(gBS->AllocatePages(AllocateMaxAddress, EfiReservedMemoryType,
                                   PLOG_PAGES, &addr)))
    return;
  struct plog_header *cur = (struct plog_header *)addr;
  struct plog_header *prev = (struct plog_header *)(addr + PLOG_SLOT_SIZE);
  UINT64 seq = 1;

  if (plog_valid(cur)) {
    seq = cur->boot_seq + 1;
    if (cur->total > 0) {
      copy_mem(prev, cur, PLOG_SLOT_SIZE);
      efi_print(L"[BOOT] plog: log del arranque anterior en RAM (%d bytes)\n",
                (INT64)plog_len(prev));
      plog_save_prev_file(root, prev);
    }
  } else if (!plog_valid(prev)) {
    zero_mem(prev, PLOG_HDR_SIZE);
  }
  zero_mem(cur, PLOG_HDR_SIZE);
  plog_init(cur, seq);
  g_plog_base = addr;
}


/* ===========================================================================
 * Slots A/B de kernel+initrd con contador de arranque (aurora-update, U1).
 *
 * \aurora\boot.state (256 bytes de texto, lo escribe aurora-update en el SO):
 *   default=<slot>   slot confirmado (si falta, vale kernel=/initrd= de aurora.conf)
 *   trial=<slot>     slot nuevo en prueba
 *   tries=<n>        arranques ya intentados del slot en prueba
 *   failed=<slot>    ultimo slot en prueba que no llego a confirmarse
 * Un slot es \aurora\slots\<slot>\kernel.elf + initrd.tar. Con trial=, el
 * cargador incrementa tries ANTES de saltar al kernel; si tries ya vale
 * SLOT_TRIES_MAX, o los ficheros no estan, vuelve al slot por defecto y deja
 * failed=. El SO confirma (default=<slot>, sin trial) cuando llega al escritorio.
 * Al kernel se le pasa aur.slot=<slot|base> (y aur.trial=1 si es una prueba).
 * =========================================================================== */
#define STATE_PATH L"\\aurora\\boot.state"
#define STATE_SIZE 256
#define SLOT_TRIES_MAX 3
#define SLOT_NAME_MAX 48
__attribute__((used)) static const char g_slots_marker[] = "AURORA-SLOTS-1";
typedef EFI_STATUS (*EFI_FILE_WRITE_FN)(EFI_FILE_PROTOCOL *This,
                                        UINTN *BufferSize, VOID *Buffer);

typedef struct {
  CHAR8 def[SLOT_NAME_MAX], trial[SLOT_NAME_MAX], failed[SLOT_NAME_MAX];
  UINT32 tries;
} slot_state_t;

static BOOLEAN slot_name_ok(const CHAR8 *n) {
  if (!n[0]) return FALSE;
  for (UINTN i = 0; n[i]; i++) {
    CHAR8 c = n[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
          (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.'))
      return FALSE;
  }
  return TRUE;
}

static VOID state_set(CHAR8 *dst, const CHAR8 *v, UINTN n) {
  UINTN i = 0;
  while (i < n && i + 1 < SLOT_NAME_MAX && v[i] && v[i] != '\r' && v[i] != ' ')
    { dst[i] = v[i]; i++; }
  dst[i] = 0;
  if (!slot_name_ok(dst)) dst[0] = 0;
}

static VOID state_read(EFI_FILE *root, slot_state_t *st) {
  zero_mem(st, sizeof(*st));
  EFI_FILE *f = NULL;
  if (!root || EFI_ERROR(root->Open(root, &f, (CHAR16 *)STATE_PATH, EFI_FILE_MODE_READ, 0)) || !f)
    return;
  static CHAR8 b[STATE_SIZE + 1];
  UINTN n = STATE_SIZE;
  if (EFI_ERROR(f->Read(f, &n, b))) n = 0;
  f->Close(f);
  b[n] = 0;
  UINTN i = 0;
  while (i < n) {
    UINTN e = i;
    while (e < n && b[e] != '\n') e++;
    const CHAR8 *l = b + i; UINTN len = e - i;
    if (cfg_key_match(l, len, (const CHAR8 *)"default")) state_set(st->def, l + 8, len > 8 ? len - 8 : 0);
    else if (cfg_key_match(l, len, (const CHAR8 *)"trial")) state_set(st->trial, l + 6, len > 6 ? len - 6 : 0);
    else if (cfg_key_match(l, len, (const CHAR8 *)"failed")) state_set(st->failed, l + 7, len > 7 ? len - 7 : 0);
    else if (cfg_key_match(l, len, (const CHAR8 *)"tries")) {
      UINT32 v = 0;
      for (UINTN k = 6; k < len && l[k] >= '0' && l[k] <= '9'; k++) v = v * 10 + (l[k] - '0');
      st->tries = v;
    }
    i = e + 1;
  }
}

static UINTN state_put(CHAR8 *o, UINTN p, const char *k, const CHAR8 *v) {
  while (*k) o[p++] = (CHAR8)*k++;
  while (*v) o[p++] = *v++;
  o[p++] = '\n';
  return p;
}

static VOID state_write(EFI_FILE *root, const slot_state_t *st) {
  EFI_FILE *f = NULL;
  if (!root || EFI_ERROR(root->Open(root, &f, (CHAR16 *)STATE_PATH,
        EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0)) || !f) {
    efi_print(L"[BOOT] slots: no se pudo abrir boot.state para escribir\n");
    return;
  }
  static CHAR8 o[STATE_SIZE];
  for (UINTN i = 0; i < STATE_SIZE; i++) o[i] = '\n';
  UINTN p = 0;
  if (st->def[0]) p = state_put(o, p, "default=", st->def);
  if (st->trial[0]) {
    p = state_put(o, p, "trial=", st->trial);
    CHAR8 num[12]; UINTN d = 0; UINT32 v = st->tries; CHAR8 t[12];
    do { t[d++] = (CHAR8)('0' + v % 10); v /= 10; } while (v && d < 11);
    for (UINTN k = 0; k < d; k++) num[k] = t[d - 1 - k];
    num[d] = 0;
    p = state_put(o, p, "tries=", num);
  }
  if (st->failed[0]) p = state_put(o, p, "failed=", st->failed);
  UINTN n = STATE_SIZE;
  f->SetPosition(f, 0);
  ((EFI_FILE_WRITE_FN)f->Write)(f, &n, o);
  ((EFI_STATUS (*)(EFI_FILE_PROTOCOL *))f->Flush)(f);
  f->Close(f);
}

static BOOLEAN slot_files_exist(EFI_FILE *root, const CHAR8 *name) {
  CHAR16 path[KERNEL_PATH_MAX];
  static const CHAR16 *tail[2] = {L"\\kernel.elf", L"\\initrd.tar"};
  for (int t = 0; t < 2; t++) {
    UINTN i = 0;
    const CHAR16 *pre = L"\\aurora\\slots\\";
    while (pre[i]) { path[i] = pre[i]; i++; }
    for (UINTN k = 0; name[k]; k++) path[i++] = name[k];
    for (UINTN k = 0; tail[t][k]; k++) path[i++] = tail[t][k];
    path[i] = 0;
    EFI_FILE *f = NULL;
    if (EFI_ERROR(root->Open(root, &f, path, EFI_FILE_MODE_READ, 0)) || !f) return FALSE;
    f->Close(f);
  }
  return TRUE;
}

static const CHAR16 *slot_w(const CHAR8 *n, CHAR16 *b) {
  UINTN i = 0;
  while (n[i] && i + 1 < SLOT_NAME_MAX) { b[i] = n[i]; i++; }
  b[i] = 0;
  return b;
}

static VOID slot_select(EFI_FILE *root, boot_config_t *cfg) {
  CHAR16 wb[SLOT_NAME_MAX];
  slot_state_t st;
  state_read(root, &st);
  const CHAR8 *use = NULL; BOOLEAN is_trial = FALSE;
  if (st.def[0] && slot_files_exist(root, st.def)) use = st.def;
  if (st.trial[0]) {
    if (st.tries < SLOT_TRIES_MAX && slot_files_exist(root, st.trial)) {
      st.tries++;
      state_write(root, &st);           /* contador ANTES de saltar al kernel */
      use = st.trial; is_trial = TRUE;
      efi_print(L"[BOOT] slots: prueba del slot %s (intento %u/%u)\n", slot_w(st.trial, wb),
                (UINT64)st.tries, (UINT64)SLOT_TRIES_MAX);
    } else {
      efi_print(L"[BOOT] slots: el slot %s NO arranco bien (intentos=%u); vuelvo al anterior\n",
                slot_w(st.trial, wb), (UINT64)st.tries);
      for (UINTN i = 0; i < SLOT_NAME_MAX; i++) st.failed[i] = st.trial[i];
      st.trial[0] = 0; st.tries = 0;
      state_write(root, &st);
    }
  }
  if (use) {
    UINTN i = 0, j = 0;
    const CHAR16 *pre = L"\\aurora\\slots\\";
    while (pre[i]) { cfg->kernel_path[i] = pre[i]; cfg->initrd_path[i] = pre[i]; i++; }
    j = i;
    for (UINTN k = 0; use[k]; k++) { cfg->kernel_path[j] = use[k]; cfg->initrd_path[i + k] = use[k]; j++; }
    UINTN ki = j, ii = i + (j - i);
    const CHAR16 *kt = L"\\kernel.elf", *it = L"\\initrd.tar";
    for (UINTN k = 0; kt[k]; k++) cfg->kernel_path[ki++] = kt[k];
    cfg->kernel_path[ki] = 0;
    for (UINTN k = 0; it[k]; k++) cfg->initrd_path[ii++] = it[k];
    cfg->initrd_path[ii] = 0;
    cfg->have_kernel = TRUE; cfg->have_initrd = TRUE;
  }
  /* aur.slot=... al final de la cmdline */
  UINTN c = 0;
  while (c < CMDLINE_MAX && cfg->cmdline[c]) c++;
  const char *a = " aur.slot=";
  CHAR8 *o = cfg->cmdline;
  if (c + 1 < CMDLINE_MAX) {
    for (UINTN k = 0; a[k] && c + 1 < CMDLINE_MAX; k++) o[c++] = (CHAR8)a[k];
    const CHAR8 *nm = use ? use : (const CHAR8 *)"base";
    for (UINTN k = 0; nm[k] && c + 1 < CMDLINE_MAX; k++) o[c++] = nm[k];
    if (is_trial) { const char *t = " aur.trial=1"; for (UINTN k = 0; t[k] && c + 1 < CMDLINE_MAX; k++) o[c++] = (CHAR8)t[k]; }
    if (st.failed[0]) { const char *t = " aur.slotfailed=1"; for (UINTN k = 0; t[k] && c + 1 < CMDLINE_MAX; k++) o[c++] = (CHAR8)t[k]; }
    o[c] = 0;
    cfg->have_cmdline = TRUE;
  }
}

EFI_STATUS efi_main(EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *system_table) {
  gImageHandle = image_handle;
  gST = system_table;
  gBS = system_table->BootServices;

  efi_print(L"\n=== AURORA OS BOOTLOADER ===\n");
  efi_print(L"[BOOT] Cargando kernel...\n");

  /* ---------------------------------------------------------------------
   * 1. Abrir el root de CUALQUIER volumen SimpleFileSystem para poder
   *    leer aurora.conf antes de saber dónde está el kernel.
   * --------------------------------------------------------------------- */
  EFI_FILE *cfg_root = NULL;
  {
    EFI_HANDLE *handles = NULL;
    UINTN n = 0;
    EFI_STATUS s = gBS->LocateHandleBuffer(
        ByProtocol, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, NULL, &n,
        &handles);
    if (!EFI_ERROR(s) && handles && n > 0) {
      EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fsp = NULL;
      s = gBS->OpenProtocol(
          handles[0], (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
          (VOID **)&fsp, image_handle, NULL, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
      if (!EFI_ERROR(s) && fsp)
        fsp->OpenVolume(fsp, &cfg_root);
      gBS->FreePool(handles);
    }
  }

  /* ---------------------------------------------------------------------
   * 2. Cargar config (kernel, initrd, cmdline, timeout).
   * --------------------------------------------------------------------- */
  static boot_config_t cfg;
  load_boot_config(cfg_root, &cfg);
  slot_select(cfg_root, &cfg);

  /* Menu de arranque solo si hay otros sistemas registrados en aurora.conf.
   * Grafico si hay GOP; si no, el de texto. Si la entrada elegida no arranca,
   * vuelve al menu con un aviso en vez de caer en AuroraOS sin preguntar. */
  if (cfg.nentries > 0) {
    static char notice[ABM_DETAIL_MAX];
    const char *nt = NULL;
    UINTN start = 0;
    for (;;) {
      int gfx = 0;
      UINTN pick = boot_menu_gfx(&cfg, nt, &gfx, start);
      if (!gfx)
        pick = boot_menu(&cfg);
      if (pick == 0)
        break;
      efi_print(L"[BOOT] Arrancando %s (%s)\n", cfg.entries[pick - 1].name,
                cfg.entries[pick - 1].path);
      EFI_STATUS cs = chain_efi(image_handle, cfg.entries[pick - 1].path);
      efi_print(L"[BOOT] La entrada no arranco (estado %lx)\n", (UINT64)cs);
      if (!gfx)
        break; /* texto: sigue con AuroraOS como antes */
      char nm[ABM_NAME_MAX], hx[20];
      menu_ascii(nm, sizeof(nm), cfg.entries[pick - 1].name);
      menu_hex(hx, (UINT64)cs);
      int o = 0;
      const char *a = "No se pudo iniciar ", *b = " (estado ";
      for (int i = 0; a[i]; i++) notice[o++] = a[i];
      for (int i = 0; nm[i] && o < 60; i++) notice[o++] = nm[i];
      for (int i = 0; b[i]; i++) notice[o++] = b[i];
      for (int i = 0; hx[i]; i++) notice[o++] = hx[i];
      notice[o++] = ')';
      if (cs == EFI_NOT_FOUND) { /* causa mas habitual: el cargador ya no esta */
        const char *c = ": no se encuentra el cargador";
        for (int i = 0; c[i] && o < ABM_DETAIL_MAX - 1; i++) notice[o++] = c[i];
      }
      notice[o] = 0;
      nt = notice;
      start = pick;
    }
  }

  /* ---------------------------------------------------------------------
   * 3. Localizar el kernel: primero el path del .conf, después la lista
   *    de candidatos hardcodeados como fallback.
   * --------------------------------------------------------------------- */
  EFI_FILE *kernel_file = NULL;
  EFI_FILE *kernel_root = NULL;
  const CHAR16 *kernel_path_used = NULL;
  EFI_STATUS status = EFI_NOT_FOUND;

  if (cfg.have_kernel) {
    status = find_file_in_any_volume(image_handle, cfg.kernel_path,
                                     &kernel_file, &kernel_root);
    if (!EFI_ERROR(status))
      kernel_path_used = cfg.kernel_path;
  }

  if (EFI_ERROR(status) || !kernel_file) {
    static const CHAR16 *kernel_candidates[] = {
        L"\\aurora\\kernel.elf", L"\\AURORA\\KERNEL.ELF",    L"\\kernel.elf",
        L"\\KERNEL.ELF",         L"\\EFI\\BOOT\\kernel.elf",
    };
    for (int i = 0; i < 5; i++) {
      status = find_file_in_any_volume(image_handle, kernel_candidates[i],
                                       &kernel_file, &kernel_root);
      if (!EFI_ERROR(status)) {
        kernel_path_used = kernel_candidates[i];
        break;
      }
    }
  }

  if (EFI_ERROR(status) || !kernel_file) {
    efi_print(L"[BOOT] Kernel no encontrado. Dump de volúmenes:\n");
    dump_all_volumes(image_handle);
    efi_print(L"[BOOT] Halt.\n");
    return EFI_NOT_FOUND;
  }
  efi_print(L"[BOOT] Kernel: %s\n", kernel_path_used);

  persist_log_setup(kernel_root);

  /* ---------------------------------------------------------------------
   * 4. Framebuffer + page tables.
   * --------------------------------------------------------------------- */
  setup_framebuffer();

  /* Splash simple mientras se carga el initrd (que es lo lento). */
  int splash_on = 0;
  if (gop && gop->Mode && gop->Mode->Info) {
    EFI_PHYSICAL_ADDRESS lfb = gop->Mode->FrameBufferBase;
    UINT32 pitch = gop->Mode->Info->PixelsPerScanLine * 4;
    splash_on =
        (efi_splash_init(lfb, gop->Mode->Info->HorizontalResolution,
                         gop->Mode->Info->VerticalResolution, pitch, 32) == 0);
    if (splash_on)
      efi_print(L"[SPLASH] activa %ux%u\n",
                gop->Mode->Info->HorizontalResolution,
                gop->Mode->Info->VerticalResolution);
  }

  EFI_PHYSICAL_ADDRESS pml4_addr = 0;
  status = build_page_tables(&pml4_addr);
  if (EFI_ERROR(status)) {
    efi_print(L"[BOOT] Fallo construyendo page tables\n");
    return status;
  }

  /* ---------------------------------------------------------------------
   * 5. Cargar los PT_LOAD del kernel.
   * --------------------------------------------------------------------- */
  VOID *kernel_entry = NULL;
  status = load_kernel(kernel_file, &kernel_entry, (UINT64 *)pml4_addr);
  if (EFI_ERROR(status)) {
    efi_print(L"[BOOT] Fallo al cargar kernel: %r\n", status);
    return status;
  }

  /* ---------------------------------------------------------------------
   * 6. Cargar el initrd desde el MISMO volumen que el kernel:
   *    - primero el path del .conf (si lo hay)
   *    - si no, los candidatos hardcodeados
   * --------------------------------------------------------------------- */
  EFI_PHYSICAL_ADDRESS initrd_phys = 0;
  UINTN initrd_size = 0;
  int initrd_failed = 0;

  if (kernel_root) {
    EFI_FILE *initrd_file = NULL;

    if (cfg.have_initrd) {
      status = kernel_root->Open(kernel_root, &initrd_file, cfg.initrd_path,
                                 EFI_FILE_MODE_READ, 0);
      if (EFI_ERROR(status) || !initrd_file) {
        efi_print(L"[BOOT] initrd: Open(%s) fallo (%s, %r)\n", cfg.initrd_path,
                  efi_status_name(status), (UINT64)status);
        initrd_file = NULL;
      } else {
        efi_print(L"[BOOT] initrd: abierto %s\n", cfg.initrd_path);
      }
    }

    if (!initrd_file) {
      static const CHAR16 *initrd_candidates[] = {
          L"\\aurora\\initrd.tar",
          L"\\AURORA\\INITRD.TAR",
          L"\\initrd.tar",
          L"\\INITRD.TAR",
      };
      for (int i = 0; i < 4 && !initrd_file; i++) {
        EFI_STATUS s = kernel_root->Open(kernel_root, &initrd_file,
                                         (CHAR16 *)initrd_candidates[i],
                                         EFI_FILE_MODE_READ, 0);
        if (EFI_ERROR(s) || !initrd_file) {
          efi_print(L"[BOOT] initrd: Open(%s) fallo (%s, %r)\n",
                    initrd_candidates[i], efi_status_name(s), (UINT64)s);
          initrd_file = NULL;
        } else {
          efi_print(L"[BOOT] initrd: abierto %s\n", initrd_candidates[i]);
        }
      }
    }

    if (initrd_file) {
      status = load_initrd_from_file(initrd_file, &initrd_phys, &initrd_size);
      if (EFI_ERROR(status)) {
        efi_print(L"[BOOT] ERROR: initrd NO cargado (%s, %r). El sistema "
                  L"arrancara sin init.\n",
                  efi_status_name(status), (UINT64)status);
        initrd_phys = 0;
        initrd_size = 0;
        initrd_failed = 1;
      }
    } else {
      efi_print(L"[BOOT] ERROR: initrd.tar no encontrado en el volumen del "
                L"kernel\n");
      initrd_failed = 1;
    }
  }

  /* Si el initrd fallo, dejar el motivo en pantalla unos segundos (sin
   * serie ni pendrive de log no hay otra forma de leerlo). */
  if (initrd_failed) {
    if (splash_on) {
      efi_splash_done();
      splash_on = 0;
    }
    efi_print(L"[BOOT] Continuando en 10 s (motivo arriba y en prev.log)...\n");
    gBS->Stall(10 * 1000000);
  }

  /* Si la splash está activa, darla un mínimo de vida visual. */
  if (splash_on) {
    for (int k = 0; k < 30; k++) {
      efi_splash_tick();
      gBS->Stall(16000);
    }
    efi_splash_done();
  }

  /* ---------------------------------------------------------------------
   * 7. Memmap para pasar al kernel.
   * --------------------------------------------------------------------- */
  status = get_memory_map(image_handle);
  if (EFI_ERROR(status)) {
    efi_print(L"[BOOT] Fallo obteniendo memmap\n");
    return status;
  }

  /* ---------------------------------------------------------------------
   * 8. Rellenar kernel_boot_info.
   * --------------------------------------------------------------------- */
  struct kernel_boot_info kinfo;
  zero_mem(&kinfo, sizeof(kinfo));
  if (gop) {
    kinfo.fb_base = gop->Mode->FrameBufferBase;
    kinfo.fb_size = gop->Mode->FrameBufferSize;
    kinfo.fb_width = gop->Mode->Info->HorizontalResolution;
    kinfo.fb_height = gop->Mode->Info->VerticalResolution;
    kinfo.fb_pitch = gop->Mode->Info->PixelsPerScanLine * 4;
    kinfo.fb_bpp = 32;
  }
  kinfo.edid_len = g_edid_len;
  copy_mem(kinfo.edid, g_edid, sizeof(g_edid));
  kinfo.memmap_size = mem_map.map_size;
  kinfo.memmap_desc_size = mem_map.desc_size;
  kinfo.memmap_desc_ver = mem_map.desc_version;
  kinfo.initrd_base = (uint64_t)initrd_phys;
  kinfo.initrd_size = (uint64_t)initrd_size;
  kinfo.plog_base = g_plog_base;
  kinfo.plog_size = g_plog_base ? PLOG_PAGES * 4096ULL : 0;
  kinfo.efi_runtime_services = (UINT64)(UINTN)system_table->RuntimeServices;
  fill_boot_dev(&kinfo);

  find_acpi_rsdp(system_table, kinfo.acpi_rsdp);
  if (cfg.have_cmdline)
    copy_mem(kinfo.cmdline, cfg.cmdline,
             CMDLINE_MAX < sizeof(kinfo.cmdline) ? CMDLINE_MAX
                                                 : sizeof(kinfo.cmdline));
  kinfo.cmdline[sizeof(kinfo.cmdline) - 1] = 0;
  {
    /* El instalador elige UEFI o BIOS segun como se arranco. */
    UINTN n = 0;
    while (kinfo.cmdline[n])
      n++;
    const char *fw = " aur.fw=uefi";
    if (n + 13 < sizeof(kinfo.cmdline))
      for (UINTN i = 0; fw[i]; i++)
        kinfo.cmdline[n++] = fw[i];
    /* Tabla SMBIOS (kernel/dmi.c). Va por la linea de comandos y no en
     * kernel_boot_info para que kernels y cargadores de distinta version
     * sigan entendiendose. */
    UINT64 sm = find_smbios(system_table);
    const char *k = " aur.smbios=0x";
    if (sm && n + 14 + 16 + 1 < sizeof(kinfo.cmdline)) {
      for (UINTN i = 0; k[i]; i++)
        kinfo.cmdline[n++] = k[i];
      for (int sh = 60; sh >= 0; sh -= 4)
        kinfo.cmdline[n++] = "0123456789abcdef"[(sm >> sh) & 15];
    }
    kinfo.cmdline[n] = 0;
  }

  /* ---------------------------------------------------------------------
   * 9. Saltar al kernel. No retorna.
   * --------------------------------------------------------------------- */
  jump_to_kernel(kernel_entry, image_handle, &kinfo, pml4_addr);

  while (1)
    __asm__ volatile("hlt");
}