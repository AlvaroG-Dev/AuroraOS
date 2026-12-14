// kernel/bootdev.c -- ver bootdev.h
#include "bootdev.h"
#include "heap.h"
#include "klog.h"
#include "string.h"

static struct kernel_boot_info g_bi;
static int g_have_bi;
static block_device_t *g_disk;
static block_device_t *g_part;
static int g_resolved;
static int g_warned_ambiguous;

void bootdev_init(const struct kernel_boot_info *k) {
  if (!k)
    return;
  g_bi = *k;
  g_have_bi = 1;
  if (k->boot_dev_type == BOOTDEV_HD)
    LOG_INFO("[BOOTDEV] cargador: disco part=%u inicio=%llu B tam=%llu B "
             "sig=%u firma=0x%x drive=0x%x",
             (unsigned)k->boot_dev_part, (unsigned long long)k->boot_dev_start,
             (unsigned long long)k->boot_dev_size, (unsigned)k->boot_dev_sigtype,
             (unsigned)k->boot_dev_mbr_sig, (unsigned)k->boot_bios_drive);
  else if (k->boot_dev_type == BOOTDEV_CD)
    LOG_INFO("[BOOTDEV] cargador: unidad optica (drive=0x%x)",
             (unsigned)k->boot_bios_drive);
  else
    LOG_INFO("[BOOTDEV] el cargador no informo del medio de arranque");
}

int bootdev_reported(void) {
  return g_have_bi && g_bi.boot_dev_type != BOOTDEV_UNKNOWN;
}

block_device_t *bootdev_disk(void) { return g_resolved ? g_disk : NULL; }
block_device_t *bootdev_part(void) { return g_resolved ? g_part : NULL; }

// Firma de disco MBR (bytes 440..443 del LBA 0). 0 si no se puede leer.
static uint32_t disk_mbr_sig(block_device_t *disk) {
  uint32_t ss = disk->sector_size ? disk->sector_size : 512;
  if (ss < 512)
    ss = 512;
  uint8_t *buf = kmalloc(ss);
  if (!buf)
    return 0;
  uint32_t sig = 0;
  if (bdev_read(disk, 0, 1, buf) == 0)
    memcpy(&sig, buf + 440, 4);
  kfree(buf);
  return sig;
}

int bootdev_resolve(void) {
  if (g_resolved)
    return 1;
  if (!bootdev_reported())
    return 0;
  int n = blk_count();

  if (g_bi.boot_dev_type == BOOTDEV_CD) {
    block_device_t *cd = NULL;
    int count = 0;
    for (int i = 0; i < n; i++) {
      block_device_t *b = blk_get_by_index(i);
      if (b && !b->is_partition && b->sector_size == 2048) {
        if (!cd)
          cd = b;
        count++;
      }
    }
    if (!cd)
      goto by_position; // ISO volcada a un USB/disco: casar por posicion
    if (count > 1)
      LOG_WARN("[BOOTDEV] %d unidades opticas: se toma %s como medio de "
               "arranque", count, cd->name);
    g_disk = cd;
    g_part = NULL;
    g_resolved = 1;
    LOG_INFO("[BOOTDEV] arranque desde la unidad optica %s", cd->name);
    return 1;
  }

by_position:;
  // Disco: casar por posicion y tamano de la particion (en bytes).
  block_device_t *cand[4];
  int nc = 0;
  for (int i = 0; i < n; i++) {
    block_device_t *b = blk_get_by_index(i);
    if (!b || !b->is_partition || !b->parent)
      continue;
    uint64_t start = b->start_lba * (uint64_t)b->sector_size;
    uint64_t size = b->num_sectors * (uint64_t)b->sector_size;
    if (start == g_bi.boot_dev_start &&
        (g_bi.boot_dev_type == BOOTDEV_CD || size == g_bi.boot_dev_size) && nc < 4)
      cand[nc++] = b;
  }
  if (nc == 0)
    return 0;
  block_device_t *pick = NULL;
  if (g_bi.boot_dev_sigtype == 1 && g_bi.boot_dev_mbr_sig) {
    int matches = 0;
    for (int i = 0; i < nc; i++)
      if (disk_mbr_sig(cand[i]->parent) == g_bi.boot_dev_mbr_sig) {
        if (!pick)
          pick = cand[i];
        matches++;
      }
    if (!pick)
      return 0; // misma geometria pero otra firma: no es este disco
    if (matches > 1 && !g_warned_ambiguous) {
      g_warned_ambiguous = 1;
      LOG_WARN("[BOOTDEV] %d discos con la misma firma MBR y geometria: se "
               "toma %s", matches, pick->name);
    }
  } else {
    pick = cand[0];
    if (nc > 1 && !g_warned_ambiguous) {
      g_warned_ambiguous = 1;
      LOG_WARN("[BOOTDEV] %d particiones con la misma posicion y tamano y sin "
               "firma: se toma %s", nc, pick->name);
    }
  }
  g_part = pick;
  g_disk = pick->parent;
  g_resolved = 1;
  LOG_INFO("[BOOTDEV] arranque desde %s (disco %s%s)", g_part->name,
           g_disk->name, g_disk->is_usb ? ", USB" : "");
  return 1;
}

int bootdev_on_boot_disk(block_device_t *b) {
  if (!b || !g_resolved)
    return 0;
  block_device_t *d = b->is_partition && b->parent ? b->parent : b;
  return d == g_disk;
}

char *bootdev_proc_text(size_t *len) {
  const size_t CAP = 512;
  char *buf = kmalloc(CAP);
  if (!buf)
    return NULL;
  const char *type = !g_have_bi ? "unknown"
                     : g_bi.boot_dev_type == BOOTDEV_HD ? "disk"
                     : g_bi.boot_dev_type == BOOTDEV_CD ? "cdrom"
                                                        : "unknown";
  size_t o = 0;
  o += (size_t)snprintf(buf + o, CAP - o, "type=%s\n", type);
  o += (size_t)snprintf(buf + o, CAP - o, "resolved=%d\n", g_resolved);
  if (g_resolved && g_disk)
    o += (size_t)snprintf(buf + o, CAP - o, "disk=%s\n", g_disk->name);
  if (g_resolved && g_part)
    o += (size_t)snprintf(buf + o, CAP - o, "part=%s\n", g_part->name);
  if (g_have_bi && g_bi.boot_dev_part)
    o += (size_t)snprintf(buf + o, CAP - o, "partno=%u\n",
                           (unsigned)g_bi.boot_dev_part);
  if (g_have_bi && g_bi.boot_dev_mbr_sig)
    o += (size_t)snprintf(buf + o, CAP - o, "mbr_sig=%x\n",
                           (unsigned)g_bi.boot_dev_mbr_sig);
  *len = o;
  return buf;
}
