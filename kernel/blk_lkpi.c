// kernel/blk_lkpi.c — puente de bloques para drivers de Linux sobre LinuxKPI
// (lector de tarjetas MMC/SD de lkpi_mmc). El modulo no ve block.h: pide un
// disco con un callback de lectura/escritura sincrono, y el kernel lo registra
// como block_device_t. Las llamadas a rw() pueden dormir (se hacen desde el
// contexto del llamante de blk_submit, como un driver sincrono).
#include "block.h"
#include "heap.h"
#include "klog.h"
#include "string.h"

typedef int (*lkpi_blk_rw_fn)(void *priv, int write, uint64_t lba, uint32_t count, void *buf);

typedef struct {
  block_device_t bdev;
  lkpi_blk_rw_fn rw;
  void *priv;
} lblk_t;

static int lblk_submit(block_device_t *b, bio_t *bio) {
  lblk_t *l = (lblk_t *)b->private_data;
  int rc = 0;
  if (bio->op == BIO_FLUSH) {
    bio->error = 0;
    return 0;
  }
  if (bio->op == BIO_WRITE && b->is_read_only)
    rc = -30; // EROFS
  else if (bio->lba + bio->count > b->num_sectors)
    rc = -22;
  else
    rc = l->rw(l->priv, bio->op == BIO_WRITE, bio->lba, bio->count, bio->buf);
  bio->error = rc;
  return rc;
}

static void lblk_flush(block_device_t *b) { (void)b; }

static block_ops_t lblk_ops = {.submit = lblk_submit, .flush = lblk_flush, .dump = NULL};

void *lkpi_blk_register(const char *name, uint64_t sectors, uint32_t sector_size, int read_only,
                        int is_usb, lkpi_blk_rw_fn rw, void *priv) {
  lblk_t *l = (lblk_t *)kzalloc(sizeof(*l));
  if (!l)
    return NULL;
  strncpy(l->bdev.name, name, sizeof(l->bdev.name) - 1);
  l->bdev.num_sectors = sectors;
  l->bdev.sector_size = sector_size;
  l->bdev.is_read_only = read_only;
  l->bdev.is_usb = is_usb;
  l->bdev.ops = &lblk_ops;
  l->bdev.private_data = l;
  l->rw = rw;
  l->priv = priv;
  int rc = blk_register(&l->bdev);
  if (rc < 0) {
    LOG_ERR("[LKPI-BLK] blk_register(%s) fallo: %d", name, rc);
    kfree(l);
    return NULL;
  }
  LOG_INFO("[LKPI-BLK] %s: %u sectores de %u B", name, (uint32_t)sectors, sector_size);
  return l;
}

void lkpi_blk_unregister(void *h) {
  lblk_t *l = (lblk_t *)h;
  if (!l)
    return;
  blk_unregister(&l->bdev);
  kfree(l);
}
