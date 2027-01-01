// kernel/block.c
#include "block.h"
#include "completion.h"
#include "klog.h"
#include "ktime.h"
#include "process.h"
#include "sched.h"
#include "string.h"
#include "uaccess.h"
#include "wait.h"

// ---------------------------------------------------------------------------
// Estado global
// ---------------------------------------------------------------------------
static block_device_t *g_devices = NULL;
static int g_device_count = 0;

static void bdev_completion_cb(bio_t *bio) {
  completion_t *comp = (completion_t *)bio->end_io_data;
  if (comp)
    complete(comp);
}

// ---------------------------------------------------------------------------
// Init / registro / búsqueda
// ---------------------------------------------------------------------------
void blk_init(void) {
  g_devices = NULL;
  g_device_count = 0;
  LOG_INFO("[BLK] Block layer inicializado");
}

static int validate_device(block_device_t *bdev) {
  if (!bdev)
    return -EINVAL;
  if (bdev->name[0] == '\0')
    return -EINVAL;
  if (bdev->sector_size == 0)
    return -EINVAL;
  if (bdev->num_sectors == 0)
    return -EINVAL;
  if (!bdev->ops || !bdev->ops->submit)
    return -EINVAL;
  return 0;
}

static int name_exists(const char *name) {
  for (block_device_t *p = g_devices; p; p = p->next) {
    if (strcmp(p->name, name) == 0)
      return 1;
  }
  return 0;
}

int blk_register(block_device_t *bdev) {
  int rc = validate_device(bdev);
  if (rc < 0) {
    LOG_ERR("[BLK] register: dispositivo inválido (rc=%d)", rc);
    return rc;
  }
  if (name_exists(bdev->name)) {
    LOG_ERR("[BLK] register: nombre duplicado '%s'", bdev->name);
    return -EINVAL;
  }
  if (g_device_count >= 16) {
    LOG_ERR("[BLK] register(%s): tabla llena", bdev->name);
    return -ENOMEM;
  }

  bdev->next = NULL;
  if (!g_devices) {
    g_devices = bdev;
  } else {
    block_device_t *tail = g_devices;
    while (tail->next)
      tail = tail->next;
    tail->next = bdev;
  }
  g_device_count++;

  uint64_t size_mb = bdev_size_mb(bdev);
  LOG_INFO("[BLK] Registrado %s: %lu sectores de %u bytes (%lu MB)%s%s",
           bdev->name, (unsigned long)bdev->num_sectors, bdev->sector_size,
           (unsigned long)size_mb, bdev->is_read_only ? " [RO]" : "",
           bdev->is_partition ? " [partición]" : "");
  return 0;
}

int blk_unregister(block_device_t *bdev) {
  if (!bdev)
    return -EINVAL;
  block_device_t **pp = &g_devices;
  while (*pp) {
    if (*pp == bdev) {
      *pp = bdev->next;
      bdev->next = NULL;
      g_device_count--;
      LOG_INFO("[BLK] Desregistrado %s", bdev->name);
      return 0;
    }
    pp = &(*pp)->next;
  }
  return -ENOENT;
}

block_device_t *blk_lookup(const char *name) {
  if (!name)
    return NULL;
  for (block_device_t *p = g_devices; p; p = p->next) {
    if (strcmp(p->name, name) == 0)
      return p;
  }
  return NULL;
}

block_device_t *blk_get_by_index(int index) {
  if (index < 0)
    return NULL;
  int i = 0;
  for (block_device_t *p = g_devices; p; p = p->next) {
    if (i == index)
      return p;
    i++;
  }
  return NULL;
}

int blk_count(void) { return g_device_count; }

// ---------------------------------------------------------------------------
// Dispatch
// ---------------------------------------------------------------------------
int blk_submit(bio_t *bio) {
  if (!bio || !bio->bdev) {
    LOG_ERR("[BLK] submit: bio inválido");
    return -EINVAL;
  }
  block_device_t *bdev = bio->bdev;
  if (!bdev->ops || !bdev->ops->submit) {
    LOG_ERR("[BLK] submit: %s sin ops->submit", bdev->name);
    return -EINVAL;
  }
  if (bio->op != BIO_FLUSH) {
    int w = bio->op == BIO_WRITE;
    uint64_t bytes = (uint64_t)bio->count * bdev->sector_size;
    // part_submit va directo al driver del disco: el disco se cuenta aqui.
    for (block_device_t *d = bdev; d; d = d->is_partition ? d->parent : NULL) {
      __atomic_fetch_add(&d->st_ios[w], 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&d->st_bytes[w], bytes, __ATOMIC_RELAXED);
    }
  }
  return bdev->ops->submit(bdev, bio);
}

// Tiempo de una operacion con espera, para el "% activo" del disco.
static void blk_account_time(block_device_t *bdev, int op, uint64_t ns) {
  int w = op == BIO_WRITE;
  for (block_device_t *d = bdev; d; d = d->is_partition ? d->parent : NULL)
    __atomic_fetch_add(&d->st_ns[w], ns, __ATOMIC_RELAXED);
}

void bio_endio(bio_t *bio, int error) {
  if (!bio)
    return;
  bio->error = error;
  if (bio->end_io) {
    bio->end_io(bio);
  }
}

// ---------------------------------------------------------------------------
// [FASE 1.4] Helpers async
// ---------------------------------------------------------------------------
int blk_submit_async(bio_t *bio, bio_end_io_fn cb, void *ctx) {
  if (!bio)
    return -EINVAL;
  bio->end_io = cb;
  bio->end_io_data = ctx;
  bio->error = 0;
  return blk_submit(bio);
}

int blk_submit_wait(bio_t *bio) {
  if (!bio)
    return -EINVAL;

  completion_t comp;
  completion_init(&comp);

  bio->end_io = bdev_completion_cb;
  bio->end_io_data = &comp;
  bio->error = 0;

  // part_submit cambia bio->bdev mientras dura la operacion.
  block_device_t *bdev = bio->bdev;
  int op = bio->op;
  uint64_t t0 = ktime_ns();
  int rc = blk_submit(bio);

  if (rc == -EINPROGRESS) {
    wait_for_completion_uninterruptible(&comp);
    blk_account_time(bdev, op, ktime_ns() - t0);
    bio->end_io = NULL;
    bio->end_io_data = NULL;
    return bio->error;
  }

  // Síncrono: el driver ya puso bio->error.
  if (rc >= 0)
    blk_account_time(bdev, op, ktime_ns() - t0);
  bio->end_io = NULL;
  bio->end_io_data = NULL;
  return (rc < 0) ? rc : bio->error;
}

// ---------------------------------------------------------------------------
// Wrappers síncronos
// ---------------------------------------------------------------------------
static int validate_io(block_device_t *bdev, uint64_t lba, uint32_t count) {
  if (count == 0)
    return -EINVAL;
  if (lba > bdev->num_sectors)
    return -ERANGE;
  if (count > bdev->num_sectors - lba)
    return -ERANGE;
  return 0;
}

// Lecturas en marcha de quien no es "idle", y cuando acabo la ultima, por disco
// entero. Tabla aparte: block_device_t es parte de la ABI de los .kur. Si dos discos
// caen en la misma entrada solo se ceden el paso de mas.
static struct fg_reads {
  int n;
  uint64_t last;
} g_fg[32];
static struct fg_reads *fg_of(block_device_t *bdev) {
  while (bdev->is_partition && bdev->parent)
    bdev = bdev->parent;
  return &g_fg[((uint64_t)(uintptr_t)bdev * 0x9E3779B97F4A7C15ull) >> 59];
}

bio_t *bio_queue_take(bio_t **head, bio_t **tail, int *ahead) {
  bio_t *h = *head, *got = h, *prev = NULL;
  if (!h)
    return NULL;
  if (h->op != BIO_READ && *ahead < BIO_RD_AHEAD) {
    int n = 0;
    for (bio_t *p = h, *b = h->next; b && n < BIO_RD_SCAN; p = b, b = b->next, n++) {
      if (b->op != BIO_READ)
        continue;
      int clash = 0;
      for (bio_t *w = h; w != b && !clash; w = w->next)
        clash = w->op == BIO_WRITE && w->lba < b->lba + b->count &&
                b->lba < w->lba + w->count;
      if (!clash) {
        got = b;
        prev = p;
        break;
      }
    }
  }
  *ahead = prev ? *ahead + 1 : 0;
  if (prev)
    prev->next = got->next;
  else
    *head = got->next;
  if (*tail == got)
    *tail = prev;
  got->next = NULL;
  return got;
}

int bdev_read(block_device_t *bdev, uint64_t lba, uint32_t count, void *buf) {
  if (!bdev || !buf)
    return -EINVAL;
  int rc = validate_io(bdev, lba, count);
  if (rc < 0)
    return rc;

  bio_t bio = {
      .bdev = bdev,
      .lba = lba,
      .count = count,
      .buf = buf,
      .op = BIO_READ,
      .error = 0,
      .end_io = NULL,
      .end_io_data = NULL,
      .next = NULL,
  };
  // Una particion o el disco "cow" leen a su vez de otro: solo cuenta el de fuera.
  task_t *t = sched_current();
  if (!t || t->io_depth)
    return blk_submit_wait(&bio);
  struct fg_reads *fg = fg_of(bdev);
  uint64_t t0 = ktime_ns();
  if (!t->io_idle)
    __atomic_fetch_add(&fg->n, 1, __ATOMIC_RELAXED);
  if (t->proc)
    __atomic_fetch_add(&t->proc->io_rbytes, (uint64_t)count * bdev->sector_size,
                       __ATOMIC_RELAXED);
  t->io_depth = 1;
  rc = blk_submit_wait(&bio);
  t->io_depth = 0;
  uint64_t t1 = ktime_ns();
  t->io_ns += t1 - t0;
  if (!t->io_idle) {
    __atomic_store_n(&fg->last, t1, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&fg->n, 1, __ATOMIC_RELAXED);
  }
  return rc;
}

#define BG_MAX_NS 50000000ull
void bdev_bg_gate(block_device_t *bdev) {
  struct fg_reads *fg = fg_of(bdev);
  uint64_t t0 = ktime_ns(), now = t0;
  while (__atomic_load_n(&fg->n, __ATOMIC_RELAXED) > 0 && now - t0 < BG_MAX_NS) {
    if (sleep_until_interruptible(now + 2000000ull) != 0)
      return;
    now = ktime_ns();
  }
}

// Quien pidio la clase de E/S "idle" (la precarga del arranque) espera a que nadie
// mas haya leido del disco en los ultimos IDLE_GAP_NS. Como mucho IDLE_MAX_NS, para
// que siempre avance. Llamar SIN cerrojos y antes de pedir nada.
#define IDLE_GAP_NS 30000000ull
#define IDLE_MAX_NS 1000000000ull
void bdev_idle_gate(block_device_t *bdev) {
  task_t *t = sched_current();
  if (!t || !t->io_idle || !bdev)
    return;
  struct fg_reads *fg = fg_of(bdev);
  uint64_t t0 = ktime_ns(), now = t0;
  while (now - t0 < IDLE_MAX_NS &&
         (__atomic_load_n(&fg->n, __ATOMIC_RELAXED) > 0 ||
          now - __atomic_load_n(&fg->last, __ATOMIC_RELAXED) < IDLE_GAP_NS)) {
    if (sleep_until_interruptible(now + 10000000ull) != 0)
      return; // hay una señal
    now = ktime_ns();
  }
}

int bdev_write(block_device_t *bdev, uint64_t lba, uint32_t count,
               const void *buf) {
  if (!bdev || !buf)
    return -EINVAL;
  if (bdev->is_read_only)
    return -EROFS;
  int rc = validate_io(bdev, lba, count);
  if (rc < 0)
    return rc;

  bio_t bio = {
      .bdev = bdev,
      .lba = lba,
      .count = count,
      .buf = (void *)buf,
      .op = BIO_WRITE,
      .error = 0,
      .end_io = NULL,
      .end_io_data = NULL,
      .next = NULL,
  };
  process_t *p = process_current();
  if (p)
    __atomic_fetch_add(&p->io_wbytes, (uint64_t)count * bdev->sector_size,
                       __ATOMIC_RELAXED);
  return blk_submit_wait(&bio);
}

int bdev_flush(block_device_t *bdev) {
  if (!bdev)
    return -EINVAL;
  // La cache que se vacia es la del disco entero.
  while (bdev->is_partition && bdev->parent)
    bdev = bdev->parent;
  if (bdev->is_read_only)
    return 0;
  if (!bdev->ops || !bdev->ops->flush)
    return 0;

  bio_t bio = {
      .bdev = bdev,
      .lba = 0,
      .count = 0,
      .buf = NULL,
      .op = BIO_FLUSH,
      .error = 0,
      .end_io = NULL,
      .end_io_data = NULL,
      .next = NULL,
  };
  return blk_submit_wait(&bio);
}

// ---------------------------------------------------------------------------
// Debug
// ---------------------------------------------------------------------------
void blk_dump(void) {
  LOG_INFO("[BLK] Discos registrados (%d):", g_device_count);
  for (block_device_t *p = g_devices; p; p = p->next) {
    LOG_INFO("  %s: %lu sectores, %u bytes/sector, %lu MB%s%s", p->name,
             (unsigned long)p->num_sectors, p->sector_size,
             (unsigned long)bdev_size_mb(p), p->is_read_only ? " [RO]" : "",
             p->is_partition ? " [partición]" : "");
    if (p->ops && p->ops->dump)
      p->ops->dump(p);
  }
}