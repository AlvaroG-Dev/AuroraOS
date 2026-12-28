// kernel/dmi.c — lectura de SMBIOS. Ver dmi.h.
//
// El punto de entrada se busca, por orden, en:
//   1. aur.smbios=0x... (lo anade el cargador UEFI desde la tabla de
//      configuracion de EFI);
//   2. el segmento 0xF0000 (BIOS, y UEFI con CSM);
//   3. las regiones RuntimeServicesData/ACPI del mapa UEFI (cargador antiguo).
#include "dmi.h"
#include "cmdline.h"
#include "heap.h"
#include "klog.h"
#include "paging.h"
#include "string.h"
#include "sysfs_dyn.h"

#define DMI_MAX_RANGES 24
#define DMI_MAX_TABLE (256 * 1024)

static struct {
  uint64_t phys, len;
} g_ranges[DMI_MAX_RANGES];
static int g_nranges;
static const char *g_ident[KDMI_FIELD_MAX];
static uint8_t *g_table;
static size_t g_table_len;

const char *kdmi_get(int f) {
  return f > KDMI_NONE && f < KDMI_FIELD_MAX ? g_ident[f] : NULL;
}

const uint8_t *kdmi_table(size_t *len) {
  if (len)
    *len = g_table_len;
  return g_table;
}

void kdmi_collect(const void *memmap, uint64_t size, uint64_t desc) {
  if (!memmap || desc < 40)
    return;
  const uint8_t *p = memmap;
  for (uint64_t i = 0; i + desc <= size && g_nranges < DMI_MAX_RANGES; i += desc) {
    uint32_t type = *(const uint32_t *)(p + i);
    uint64_t phys = *(const uint64_t *)(p + i + 8);
    uint64_t pages = *(const uint64_t *)(p + i + 24);
    // 6 = RuntimeServicesData, 9 = ACPIReclaim, 10 = ACPINVS: RAM de verdad.
    if ((type != 6 && type != 9 && type != 10) || !pages || pages > 8192)
      continue;
    g_ranges[g_nranges].phys = phys;
    g_ranges[g_nranges++].len = pages * PAGE_SIZE;
  }
}

static const uint8_t *map_phys(uint64_t phys, uint64_t len) {
  uint64_t pb = phys & ~(uint64_t)(PAGE_SIZE - 1);
  uint8_t *m = mmio_map(pb, phys - pb + len, PTE_NX);
  return m ? m + (phys - pb) : NULL;
}

static int sum_ok(const uint8_t *p, unsigned n) {
  uint8_t s = 0;
  while (n--)
    s += *p++;
  return s == 0;
}

// Punto de entrada valido en `p` (quedan `avail` bytes): direccion y tamano de
// la tabla.
static int parse_entry(const uint8_t *p, uint64_t avail, uint64_t *addr,
                       uint32_t *len, unsigned *ver) {
  if (avail >= 24 && !memcmp(p, "_SM3_", 5) && p[6] >= 24 && p[6] <= 32 &&
      p[6] <= avail && sum_ok(p, p[6])) {
    memcpy(len, p + 12, 4);
    memcpy(addr, p + 16, 8);
    *ver = p[7] << 8 | p[8];
    return 1;
  }
  if (avail >= 31 && !memcmp(p, "_SM_", 4) && p[5] >= 30 && p[5] <= 32 &&
      p[5] <= avail && sum_ok(p, p[5]) && !memcmp(p + 16, "_DMI_", 5)) {
    uint16_t l;
    uint32_t a;
    memcpy(&l, p + 0x16, 2);
    memcpy(&a, p + 0x18, 4);
    *len = l;
    *addr = a;
    *ver = p[6] << 8 | p[7];
    return 1;
  }
  return 0;
}

static int scan(uint64_t phys, uint64_t len, uint64_t *addr, uint32_t *tlen,
                unsigned *ver) {
  const uint8_t *m = map_phys(phys, len);
  if (!m)
    return 0;
  int ok = 0;
  // La de 64 bits manda si estan las dos.
  for (int v3 = 1; v3 >= 0 && !ok; v3--)
    for (uint64_t o = 0; o + 32 <= len && !ok; o += 16)
      if (m[o] == '_' && (m[o + 3] == '3') == v3)
        ok = parse_entry(m + o, len - o, addr, tlen, ver);
  mmio_unmap(phys, len);
  return ok;
}

static const char *str_of(const uint8_t *h, const uint8_t *end, uint8_t idx) {
  if (!idx)
    return NULL;
  const char *s = (const char *)h + h[1];
  while (--idx) {
    while ((const uint8_t *)s < end && *s)
      s++;
    s++;
    if ((const uint8_t *)s >= end || !*s)
      return NULL;
  }
  const char *e = s;
  while ((const uint8_t *)e < end && *e)
    e++;
  if ((const uint8_t *)e >= end || e == s)
    return NULL;
  return s;
}

static void set(int f, const char *s) {
  if (s && !g_ident[f])
    g_ident[f] = s;
}

static void field(int f, const uint8_t *h, const uint8_t *end, uint8_t off) {
  if (off < h[1])
    set(f, str_of(h, end, h[off]));
}

static void release(int f, const uint8_t *h, uint8_t off) {
  char b[16];
  if (off + 1 >= h[1] || (h[off] == 0xFF && h[off + 1] == 0xFF))
    return;
  snprintf(b, sizeof(b), "%u.%u", h[off], h[off + 1]);
  set(f, kstrdup(b));
}

static void parse(unsigned ver) {
  const uint8_t *p = g_table, *end = g_table + g_table_len;
  while (p + 4 <= end && p[1] >= 4 && p + p[1] <= end) {
    switch (p[0]) {
    case 0:
      field(KDMI_BIOS_VENDOR, p, end, 4);
      field(KDMI_BIOS_VERSION, p, end, 5);
      field(KDMI_BIOS_DATE, p, end, 8);
      release(KDMI_BIOS_RELEASE, p, 0x14);
      release(KDMI_EC_FIRMWARE_RELEASE, p, 0x16);
      break;
    case 1:
      field(KDMI_SYS_VENDOR, p, end, 4);
      field(KDMI_PRODUCT_NAME, p, end, 5);
      field(KDMI_PRODUCT_VERSION, p, end, 6);
      field(KDMI_PRODUCT_SERIAL, p, end, 7);
      field(KDMI_PRODUCT_SKU, p, end, 25);
      field(KDMI_PRODUCT_FAMILY, p, end, 26);
      if (p[1] >= 24 && !g_ident[KDMI_PRODUCT_UUID]) {
        const uint8_t *u = p + 8;
        char b[40];
        int le = ver >= 0x0206; // desde 2.6 los tres primeros campos van en LE
        static const uint8_t ord[2][16] = {
            {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
            {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15}};
        int n = 0;
        for (int i = 0; i < 16; i++) {
          if (i == 4 || i == 6 || i == 8 || i == 10)
            b[n++] = '-';
          n += snprintf(b + n, sizeof(b) - (size_t)n, "%02x", u[ord[le][i]]);
        }
        set(KDMI_PRODUCT_UUID, kstrdup(b));
      }
      break;
    case 2:
      field(KDMI_BOARD_VENDOR, p, end, 4);
      field(KDMI_BOARD_NAME, p, end, 5);
      field(KDMI_BOARD_VERSION, p, end, 6);
      field(KDMI_BOARD_SERIAL, p, end, 7);
      field(KDMI_BOARD_ASSET_TAG, p, end, 8);
      break;
    case 3:
      field(KDMI_CHASSIS_VENDOR, p, end, 4);
      if (p[1] > 5 && !g_ident[KDMI_CHASSIS_TYPE]) {
        char b[8];
        snprintf(b, sizeof(b), "%u", p[5] & 0x7F);
        set(KDMI_CHASSIS_TYPE, kstrdup(b));
      }
      field(KDMI_CHASSIS_VERSION, p, end, 6);
      field(KDMI_CHASSIS_SERIAL, p, end, 7);
      field(KDMI_CHASSIS_ASSET_TAG, p, end, 8);
      break;
    case 127:
      return;
    }
    p += p[1]; // cadenas: hasta el doble NUL
    while (p + 1 < end && (p[0] || p[1]))
      p++;
    p += 2;
  }
}

static long show(void *ctx, char *buf, size_t size) {
  const char *s = kdmi_get((int)(intptr_t)ctx);
  return s ? snprintf(buf, size, "%s\n", s) : -19;
}

static void publish(void) {
  static const struct {
    int f;
    const char *name;
    uint32_t mode;
  } files[] = {{KDMI_BIOS_VENDOR, "bios_vendor", 0444},
               {KDMI_BIOS_VERSION, "bios_version", 0444},
               {KDMI_BIOS_DATE, "bios_date", 0444},
               {KDMI_BIOS_RELEASE, "bios_release", 0444},
               {KDMI_EC_FIRMWARE_RELEASE, "ec_firmware_release", 0444},
               {KDMI_SYS_VENDOR, "sys_vendor", 0444},
               {KDMI_PRODUCT_NAME, "product_name", 0444},
               {KDMI_PRODUCT_VERSION, "product_version", 0444},
               {KDMI_PRODUCT_SERIAL, "product_serial", 0400},
               {KDMI_PRODUCT_UUID, "product_uuid", 0400},
               {KDMI_PRODUCT_SKU, "product_sku", 0444},
               {KDMI_PRODUCT_FAMILY, "product_family", 0444},
               {KDMI_BOARD_VENDOR, "board_vendor", 0444},
               {KDMI_BOARD_NAME, "board_name", 0444},
               {KDMI_BOARD_VERSION, "board_version", 0444},
               {KDMI_BOARD_SERIAL, "board_serial", 0400},
               {KDMI_BOARD_ASSET_TAG, "board_asset_tag", 0444},
               {KDMI_CHASSIS_VENDOR, "chassis_vendor", 0444},
               {KDMI_CHASSIS_TYPE, "chassis_type", 0444},
               {KDMI_CHASSIS_VERSION, "chassis_version", 0444},
               {KDMI_CHASSIS_SERIAL, "chassis_serial", 0400},
               {KDMI_CHASSIS_ASSET_TAG, "chassis_asset_tag", 0444}};
  static const sysfs_dyn_attr_ops_t ops = {show, NULL};
  for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
    char p[80];
    if (!g_ident[files[i].f])
      continue;
    snprintf(p, sizeof(p), "devices/virtual/dmi/id/%s", files[i].name);
    sysfs_dyn_add_attr(p, &ops, (void *)(intptr_t)files[i].f, files[i].mode);
  }
  sysfs_dyn_add_symlink("class/dmi/id", "/sys/devices/virtual/dmi/id");
}

static uint64_t parse_hex(const char *s) {
  uint64_t v = 0;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    s += 2;
  for (;; s++) {
    if (*s >= '0' && *s <= '9')
      v = v << 4 | (uint64_t)(*s - '0');
    else if (*s >= 'a' && *s <= 'f')
      v = v << 4 | (uint64_t)(*s - 'a' + 10);
    else
      return v;
  }
}

void kdmi_init(void) {
  char opt[24];
  if (cmdline_get("dmi", opt, sizeof(opt)) && !strcmp(opt, "off"))
    return;
  uint64_t addr = 0;
  uint32_t len = 0;
  unsigned ver = 0;
  int ok = 0;
  const char *from = "cargador";
  if (cmdline_get("aur.smbios", opt, sizeof(opt))) {
    uint64_t e = parse_hex(opt);
    if (e)
      ok = scan(e, 32, &addr, &len, &ver);
  }
  if (!ok) {
    from = "0xF0000";
    ok = scan(0xF0000, 0x10000, &addr, &len, &ver);
  }
  for (int i = 0; i < g_nranges && !ok; i++) {
    from = "mapa UEFI";
    ok = scan(g_ranges[i].phys, g_ranges[i].len, &addr, &len, &ver);
  }
  if (!ok || !addr || !len) {
    LOG_INFO("[DMI] sin tabla SMBIOS");
    return;
  }
  if (len > DMI_MAX_TABLE)
    len = DMI_MAX_TABLE;
  const uint8_t *m = map_phys(addr, len);
  g_table = m ? kmalloc(len) : NULL;
  if (g_table) {
    memcpy(g_table, m, len);
    g_table_len = len;
  }
  if (m)
    mmio_unmap(addr, len);
  if (!g_table)
    return;
  parse(ver);
  publish();
  LOG_INFO("[DMI] SMBIOS %u.%u (%s): %s / %s, placa %s, BIOS %s", ver >> 8,
           ver & 0xFF, from, g_ident[KDMI_SYS_VENDOR] ?: "?",
           g_ident[KDMI_PRODUCT_NAME] ?: "?", g_ident[KDMI_BOARD_NAME] ?: "?",
           g_ident[KDMI_BIOS_VERSION] ?: "?");
}
