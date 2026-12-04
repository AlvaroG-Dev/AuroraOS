// kernel/blkcow.c — disco virtual con escrituras desviadas a RAM.
//
// Permite montar la raiz ext2 del live (ISO/USB) en lectura-escritura sin tocar
// el medio: CD, USB y discos reales se comportan igual y lo escrito (apt install,
// etc.) se pierde al apagar. Granularidad: trozos de 4 KiB, en una tabla de dos
// niveles (512 punteros por pagina de indice).
#include "blkcow.h"

#include "heap.h"
#include "klog.h"
#include "mutex.h"
#include "pmm.h"
#include "string.h"

#define COW_CHUNK 4096
#define COW_RESERVE_PAGES 49152  // 192 MiB que el COW nunca toma
#define COW_L2 512u

typedef struct {
  block_device_t bdev;
  block_ops_t ops;
  block_device_t *src;
  mutex_t lock;
  uint32_t spc;        // sectores por trozo
  uint64_t nchunks;
  uint8_t ***l1;       // l1[i][j] -> trozo de 4 KiB
  uint64_t used, max;  // trozos en RAM / tope
  int warned;
} cow_t;

static uint8_t **cow_l2(cow_t *c, uint64_t ci, int create) {
  uint64_t i = ci / COW_L2;
  if (!c->l1[i] && create)
    c->l1[i] = (uint8_t **)kzalloc(COW_L2 * sizeof(uint8_t *));
  return c->l1[i];
}

static uint8_t *cow_get(cow_t *c, uint64_t ci) {
  uint8_t **l2 = cow_l2(c, ci, 0);
  return l2 ? l2[ci % COW_L2] : NULL;
}

// Lee `n` trozos consecutivos a partir de ci en buf (sin lock de la tabla: se llama con lock).
static int cow_read(cow_t *c, uint64_t sector, uint32_t count, uint8_t *buf) {
  uint32_t ss = c->src->sector_size;
  while (count) {
    uint64_t ci = sector / c->spc;
    uint32_t in = (uint32_t)(sector % c->spc);
    uint32_t n = c->spc - in;
    if (n > count)
      n = count;
    uint8_t *ch = cow_get(c, ci);
    if (ch) {
      memcpy(buf, ch + (uint64_t)in * ss, (size_t)n * ss);
    } else {
      // Agrupa los trozos siguientes que tampoco estan en RAM en una sola lectura.
      uint32_t tot = n;
      uint64_t nx = ci + 1;
      while (tot < count && nx < c->nchunks && !cow_get(c, nx)) {
        uint32_t add = c->spc;
        if (add > count - tot)
          add = count - tot;
        tot += add;
        nx++;
      }
      int rc = bdev_read(c->src, sector, tot, buf);
      if (rc != 0)
        return rc;
      n = tot;
    }
    sector += n;
    buf += (size_t)n * ss;
    count -= n;
  }
  return 0;
}

static int cow_write(cow_t *c, uint64_t sector, uint32_t count,
                     const uint8_t *buf) {
  uint32_t ss = c->src->sector_size;
  while (count) {
    uint64_t ci = sector / c->spc;
    uint32_t in = (uint32_t)(sector % c->spc);
    uint32_t n = c->spc - in;
    if (n > count)
      n = count;
    uint8_t *ch = cow_get(c, ci);
    if (!ch) {
      // Sin tope fijo: se escribe en RAM mientras quede reserva libre para el resto
      // del sistema (la cache de bloques se recorta sola con kswapd).
      if (pmm_free_pages_count() < COW_RESERVE_PAGES) {
        if (!c->warned) {
          c->warned = 1;
          LOG_ERR("[COW] %s: RAM agotada (%llu MiB de cambios)", c->bdev.name,
                  (unsigned long long)(c->used * COW_CHUNK >> 20));
        }
        return -ENOSPC;
      }
      uint8_t **l2 = cow_l2(c, ci, 1);
      ch = (uint8_t *)kmalloc(COW_CHUNK);
      if (!l2 || !ch) {
        if (ch)
          kfree(ch);
        return -ENOMEM;
      }
      // Trozo nuevo: se parte del contenido del disco (escritura parcial).
      uint64_t first = ci * c->spc;
      uint32_t len = c->spc;
      if (first + len > c->src->num_sectors)
        len = (uint32_t)(c->src->num_sectors - first);
      memset(ch, 0, COW_CHUNK);
      if (bdev_read(c->src, first, len, ch) != 0) {
        kfree(ch);
        return -EIO;
      }
      l2[ci % COW_L2] = ch;
      c->used++;
    }
    memcpy(ch + (uint64_t)in * ss, buf, (size_t)n * ss);
    sector += n;
    buf += (size_t)n * ss;
    count -= n;
  }
  return 0;
}

static int cow_submit(block_device_t *bd, bio_t *bio) {
  cow_t *c = (cow_t *)bd->private_data;
  if (bio->op == BIO_FLUSH) {
    bio->error = 0;
    return 0;
  }
  if (bio->lba + bio->count > bd->num_sectors) {
    bio->error = -ERANGE;
    return -ERANGE;
  }
  mutex_lock(&c->lock);
  int rc = (bio->op == BIO_WRITE)
               ? cow_write(c, bio->lba, bio->count, (const uint8_t *)bio->buf)
               : cow_read(c, bio->lba, bio->count, (uint8_t *)bio->buf);
  mutex_unlock(&c->lock);
  bio->error = rc;
  return rc;
}

static void cow_flush(block_device_t *bd) { (void)bd; }
static void cow_dump(block_device_t *bd) { (void)bd; }

block_device_t *blkcow_create(block_device_t *src) {
  if (!src || src->sector_size == 0 || src->sector_size > COW_CHUNK ||
      COW_CHUNK % src->sector_size)
    return NULL;
  char name[16];
  size_t n = strlen(src->name);
  if (n > 9)
    return NULL;
  memcpy(name, src->name, n);
  memcpy(name + n, "cow", 4);
  block_device_t *old = blk_lookup(name);
  if (old)
    return old;

  cow_t *c = (cow_t *)kzalloc(sizeof(*c));
  if (!c)
    return NULL;
  c->src = src;
  c->spc = COW_CHUNK / src->sector_size;
  c->nchunks = (src->num_sectors + c->spc - 1) / c->spc;
  c->l1 = (uint8_t ***)kzalloc(((c->nchunks + COW_L2 - 1) / COW_L2) *
                               sizeof(uint8_t **));
  if (!c->l1) {
    kfree(c);
    return NULL;
  }
  c->max = 0;  // sin tope fijo: ver COW_RESERVE_PAGES
  mutex_init(&c->lock);
  c->ops.submit = cow_submit;
  c->ops.flush = cow_flush;
  c->ops.dump = cow_dump;
  memcpy(c->bdev.name, name, n + 4);
  c->bdev.num_sectors = src->num_sectors;
  c->bdev.sector_size = src->sector_size;
  c->bdev.is_read_only = 0;
  c->bdev.is_usb = src->is_usb;
  c->bdev.ops = &c->ops;
  c->bdev.private_data = c;
  if (blk_register(&c->bdev) != 0) {
    kfree(c->l1);
    kfree(c);
    return NULL;
  }
  LOG_INFO("[COW] %s sobre %s: escrituras en RAM (reserva libre %u MiB)", name,
           src->name, (unsigned)(COW_RESERVE_PAGES * 4096ULL >> 20));
  return &c->bdev;
}
