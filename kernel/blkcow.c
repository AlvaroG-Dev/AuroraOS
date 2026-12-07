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
#include "sched.h"
#include "paging.h"
#include "pmm.h"
#include "string.h"
#include "vfs.h"

#define COW_CHUNK 4096
#define COW_RESERVE_PAGES 49152  // 192 MiB que el COW nunca toma
#define COW_L2 512u
// Trozo expulsado al fichero de paso a disco (la RAM ya no lo guarda).
#define COW_SPILLED ((uint8_t *)1)
// Al expulsar se recupera este margen por encima de la reserva (histeresis).
#define COW_SPILL_HEADROOM_PAGES 16384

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
  vfs_node_t *spill;   // fichero de paso a disco (NULL = solo RAM)
  uint64_t spilled;    // trozos que viven solo en el fichero
  uint64_t hand;       // reloj de expulsion (indice de trozo)
  // Expulsion en curso (E/S al fichero de paso SIN el cerrojo, ver cow_evict_one).
  int evicting;
  uint64_t evict_ci;
  int evict_dirty;     // alguien reescribio el trozo mientras se expulsaba
} cow_t;

static cow_t *g_cow;  // la raiz viva (unica instancia en uso)

// Los trozos salen directamente de paginas fisicas (ventana de RAM), no del slab:
// la region SLAB del kernel es de solo 256 MB y se agotaba con instalaciones grandes.
static uint8_t *cow_page_alloc(void) {
  uint64_t ph = pmm_alloc_page();
  return ph ? (uint8_t *)phys_to_virt(ph) : NULL;
}
static void cow_page_free(uint8_t *p) { pmm_free_page(virt_to_phys(p)); }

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
    if (ch == COW_SPILLED) {
      // La E/S al fichero de paso va SIN c->lock: el fichero vive en un ext2 cuyo
      // cerrojo puede tener quien espera c->lock (ABBA: cuelga execve y todo).
      vfs_node_t *sp = c->spill;
      mutex_unlock(&c->lock);
      int64_t got = sp->ops->read(sp, ci * COW_CHUNK + (uint64_t)in * ss,
                                  (size_t)n * ss, buf);
      mutex_lock(&c->lock);
      if (got != (int64_t)((size_t)n * ss))
        return -EIO;
    } else if (ch) {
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

// Expulsa un trozo al fichero de paso. Se llama con c->lock cogido y vuelve con
// el cerrojo cogido, pero la E/S al fichero se hace SIN el cerrojo (el ext2 del
// fichero puede estar cogido por quien espera c->lock: ABBA). Mientras tanto
// el trozo sigue en RAM y legible; si alguien lo reescribe (evict_dirty) se
// conserva en RAM. Devuelve 0 si libero un trozo, 1 si lo conservo (reescrito),
// -EAGAIN si ya hay otra expulsion en curso, <0 en error.
static int cow_evict_one(cow_t *c) {
  if (c->evicting)
    return -EAGAIN;
  uint64_t scanned = 0;
  while (scanned < c->nchunks) {
    uint64_t ci = c->hand;
    uint8_t **l2 = c->l1[ci / COW_L2];
    if (!l2) {  // pagina de indice vacia: saltarla entera
      uint64_t step = COW_L2 - ci % COW_L2;
      c->hand = (ci + step) % c->nchunks;
      scanned += step;
      continue;
    }
    uint8_t *ch = l2[ci % COW_L2];
    c->hand = (ci + 1) % c->nchunks;
    scanned++;
    if (!ch || ch == COW_SPILLED)
      continue;
    vfs_node_t *sp = c->spill;
    c->evicting = 1;
    c->evict_ci = ci;
    c->evict_dirty = 0;
    mutex_unlock(&c->lock);
    int64_t w = sp->ops->write(sp, ci * COW_CHUNK, COW_CHUNK, ch);
    mutex_lock(&c->lock);
    c->evicting = 0;
    if (w != COW_CHUNK)
      return -EIO;
    if (c->evict_dirty)
      return 1;
    l2[ci % COW_L2] = COW_SPILLED;
    cow_page_free(ch);
    c->used--;
    c->spilled++;
    return 0;
  }
  return -ENOENT;
}

// Garantiza memoria libre para un trozo nuevo: sin fichero, falla al llegar a la
// reserva; con fichero, expulsa trozos antiguos hasta recuperar margen.
// Devuelve 0 (hay memoria, el cerrojo no se solto), 1 (se expulso algo: el
// cerrojo se solto y el estado cambio, el llamante debe reevaluar) o <0.
static int cow_room(cow_t *c) {
  if (pmm_free_pages_count() >= COW_RESERVE_PAGES)
    return 0;
  if (!c->spill)
    return -ENOSPC;
  for (int tries = 0; tries < 64; tries++) {
    int r = cow_evict_one(c);
    if (r >= 0)
      return 1;
    if (r != -EAGAIN)
      break;
    mutex_unlock(&c->lock);  // otra expulsion en curso: ceder y reintentar
    sched_yield();
    mutex_lock(&c->lock);
    if (pmm_free_pages_count() >= COW_RESERVE_PAGES)
      return 1;
  }
  return pmm_free_pages_count() >= COW_RESERVE_PAGES ? 1 : -ENOSPC;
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
    if (ch == COW_SPILLED || !ch) {
      // Sin tope fijo: se escribe en RAM mientras quede reserva libre para el resto
      // del sistema; con fichero de paso a disco se expulsan trozos antiguos.
      int rr = cow_room(c);
      if (rr == 1)
        continue;  // el cerrojo se solto: reevaluar el trozo desde cero
      if (rr != 0) {
        if (!c->warned) {
          c->warned = 1;
          LOG_ERR("[COW] %s: RAM agotada (%llu MiB de cambios%s)", c->bdev.name,
                  (unsigned long long)(c->used * COW_CHUNK >> 20),
                  c->spill ? ", disco de paso sin espacio" : ", sin paso a disco");
        }
        return rr;
      }
      uint8_t **l2 = cow_l2(c, ci, 1);
      uint8_t *nch = cow_page_alloc();
      if (!l2 || !nch) {
        if (nch)
          cow_page_free(nch);
        return -ENOMEM;
      }
      if (ch == COW_SPILLED) {
        // Recuperar el trozo del fichero (se escribira encima parcialmente),
        // sin c->lock durante la E/S.
        vfs_node_t *sp = c->spill;
        mutex_unlock(&c->lock);
        int64_t got = sp->ops->read(sp, ci * COW_CHUNK, COW_CHUNK, nch);
        mutex_lock(&c->lock);
        if (got != COW_CHUNK) {
          cow_page_free(nch);
          return -EIO;
        }
        if (cow_get(c, ci) != COW_SPILLED) {  // otro lo trajo a RAM entre tanto
          cow_page_free(nch);
          continue;
        }
        c->spilled--;
      } else {
        // Trozo nuevo: se parte del contenido del disco (escritura parcial).
        uint64_t first = ci * c->spc;
        uint32_t len = c->spc;
        if (first + len > c->src->num_sectors)
          len = (uint32_t)(c->src->num_sectors - first);
        memset(nch, 0, COW_CHUNK);
        if (bdev_read(c->src, first, len, nch) != 0) {
          cow_page_free(nch);
          return -EIO;
        }
      }
      ch = nch;
      l2[ci % COW_L2] = ch;
      c->used++;
    }
    if (c->evicting && c->evict_ci == ci)
      c->evict_dirty = 1;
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
  if (!g_cow)
    g_cow = c;
  LOG_INFO("[COW] %s sobre %s: escrituras en RAM (reserva libre %u MiB)", name,
           src->name, (unsigned)(COW_RESERVE_PAGES * 4096ULL >> 20));
  return &c->bdev;
}

// Activa el paso a disco: los trozos antiguos se expulsan a `path` (fichero en un
// FS escribible, p. ej. /data) cuando la RAM libre baja de la reserva.
int blkcow_set_spill(const char *path) {
  cow_t *c = g_cow;
  if (!c)
    return -ENODEV;
  vfs_node_t *n = vfs_lookup(path);
  if (!n) {
    if (vfs_create(path, 0600) != 0)
      return -EIO;
    n = vfs_lookup(path);
  }
  if (!n)
    return -ENOENT;
  if (!n->ops || !n->ops->read || !n->ops->write) {
    vfs_node_free(n);
    return -EINVAL;
  }
  mutex_lock(&c->lock);
  if (c->spill) {
    mutex_unlock(&c->lock);
    vfs_node_free(n);
    return -EBUSY;
  }
  c->spill = n;
  mutex_unlock(&c->lock);
  LOG_INFO("[COW] %s: paso a disco en %s", c->bdev.name, path);
  return 0;
}


// Libera RAM expulsando trozos de la capa COW al disco de paso: lo llaman kswapd
// (para mantener un margen libre) y el fallo de pagina cuando un proceso se queda
// sin memoria. Sin esto la capa se quedaba con toda la RAM libre (solo cedia al
// escribir) y los procesos (Electron/V8) morian por falta de memoria.
// `min_free_pages`: se expulsa hasta que haya al menos esa RAM libre.
// Devuelve las paginas liberadas.
size_t blkcow_reclaim(uint64_t min_free_pages) {
  cow_t *c = g_cow;
  if (!c || !c->spill)
    return 0;
  size_t freed = 0;
  mutex_lock(&c->lock);
  for (int guard = 0; c->spill && pmm_free_pages_count() < min_free_pages &&
                      guard < 1000000; guard++) {
    int r = cow_evict_one(c);
    if (r < 0)
      break;
    if (r == 0)
      freed += COW_CHUNK / 4096;
  }
  mutex_unlock(&c->lock);
  return freed;
}

// Estado para /proc/sys/vm/cow_spill: 0 sin fichero, 1 activo.
int blkcow_spill_state(uint64_t *ram_mib, uint64_t *disk_mib) {
  cow_t *c = g_cow;
  if (!c)
    return -1;
  if (ram_mib)
    *ram_mib = c->used * COW_CHUNK >> 20;
  if (disk_mib)
    *disk_mib = c->spilled * COW_CHUNK >> 20;
  return c->spill ? 1 : 0;
}
