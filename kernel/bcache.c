// kernel/bcache.c — caché de bloques genérica (ver bcache.h).

#include "bcache.h"

#include "heap.h"
#include "klog.h"
#include "mutex.h"
#include "pmm.h"
#include "string.h"

#define BC_HASH_BUCKETS 65536u
#define BC_DEFAULT_LIMIT (16u * 1024u * 1024u)
#define BC_MAX_BS 4096u
#define BC_RA_MAX 128u // bloques por lectura anticipada
#define BC_HEAP_CAP (512ULL << 20)

struct bc_buf {
  block_device_t *bdev;
  uint64_t blk;
  uint32_t bs;
  int refs;
  uint8_t dirty;
  uint8_t datablk; // contenido de fichero: se escribe antes que los metadatos
  uint8_t loading; // la lectura del disco sigue en curso (sin g_bc_lock)
  uint8_t err;     // la lectura fallo: el buffer ya no esta en la cache
  uint8_t *data;
  struct bc_buf *hnext;
  struct bc_buf *prev, *next; // LRU: head = más reciente
};

static mutex_t g_bc_lock;
static wait_queue_t g_bc_loadq;
static int g_bc_inited;
static bc_buf_t *g_hash[BC_HASH_BUCKETS];
static bc_buf_t *g_lru_head, *g_lru_tail;
static size_t g_bytes, g_limit = BC_DEFAULT_LIMIT;
static struct bc_stats g_stats;

#define BC_MAX_JNL 4
static struct {
  block_device_t *bdev;
  bc_commit_fn commit;
  bc_done_fn done;
  void *priv;
  uint32_t max_blocks;
} g_jnl[BC_MAX_JNL];

static int bc_jnl_slot(block_device_t *bdev) {
  for (int i = 0; i < BC_MAX_JNL; i++)
    if (g_jnl[i].bdev == bdev && g_jnl[i].commit)
      return i;
  return -1;
}

void bc_set_journal(block_device_t *bdev, bc_commit_fn commit, bc_done_fn done,
                    void *priv, uint32_t max_blocks) {
  mutex_lock(&g_bc_lock);
  int s = -1;
  for (int i = 0; i < BC_MAX_JNL; i++)
    if (g_jnl[i].bdev == bdev) {
      s = i;
      break;
    }
  if (s < 0)
    for (int i = 0; i < BC_MAX_JNL; i++)
      if (!g_jnl[i].bdev) {
        s = i;
        break;
      }
  if (s >= 0) {
    g_jnl[s].bdev = commit ? bdev : NULL;
    g_jnl[s].commit = commit;
    g_jnl[s].done = done;
    g_jnl[s].priv = priv;
    g_jnl[s].max_blocks = max_blocks;
  }
  mutex_unlock(&g_bc_lock);
}

static inline uint32_t bc_hash(block_device_t *bdev, uint64_t blk) {
  uint64_t h = (uint64_t)(uintptr_t)bdev * 11400714819323198485ULL;
  h ^= blk * 2654435761ULL;
  return (uint32_t)(h >> 16) & (BC_HASH_BUCKETS - 1);
}

void bc_init(void) {
  if (g_bc_inited)
    return;
  mutex_init(&g_bc_lock);
  wait_queue_init(&g_bc_loadq);
  g_bc_inited = 1;
}

static void lru_unlink(bc_buf_t *b) {
  if (b->prev)
    b->prev->next = b->next;
  else
    g_lru_head = b->next;
  if (b->next)
    b->next->prev = b->prev;
  else
    g_lru_tail = b->prev;
  b->prev = b->next = NULL;
}

static void lru_push_front(bc_buf_t *b) {
  b->prev = NULL;
  b->next = g_lru_head;
  if (g_lru_head)
    g_lru_head->prev = b;
  g_lru_head = b;
  if (!g_lru_tail)
    g_lru_tail = b;
}

// Cuenta de bloques sacados de la cache: ext2 la usa para saber que un tramo de
// fichero comprobado "todo en cache" sigue valiendo (ver ext2_node_read).
uint64_t g_bc_evict_gen;
static void hash_remove(bc_buf_t *b) {
  __atomic_fetch_add(&g_bc_evict_gen, 1, __ATOMIC_RELAXED);
  bc_buf_t **pp = &g_hash[bc_hash(b->bdev, b->blk)];
  while (*pp) {
    if (*pp == b) {
      *pp = b->hnext;
      return;
    }
    pp = &(*pp)->hnext;
  }
}

static bc_buf_t *hash_find(block_device_t *bdev, uint64_t blk) {
  for (bc_buf_t *b = g_hash[bc_hash(bdev, blk)]; b; b = b->hnext)
    if (b->bdev == bdev && b->blk == blk)
      return b;
  return NULL;
}

// Escribe un búfer sucio (lock tomado). 0 o -EIO.
static int bc_write_locked(bc_buf_t *b) {
  uint32_t ss = b->bdev->sector_size;
  uint64_t lba = b->blk * (uint64_t)(b->bs / ss);
  if (bdev_write(b->bdev, lba, b->bs / ss, b->data) != 0) {
    LOG_ERR("[BCACHE] error escribiendo %s bloque %llu", b->bdev->name,
            (unsigned long long)b->blk);
    return -EIO;
  }
  b->dirty = 0;
  b->datablk = 0;
  g_stats.writes++;
  if (g_stats.dirty)
    g_stats.dirty--;
  return 0;
}

// Escribe un bufer sucio SIN g_bc_lock durante la E/S (lo toma y suelta aqui;
// el bufer debe estar fijado con refs>0). La raiz con capa COW puede acabar
// escribiendo en el fichero de paso de /data, cuyo cerrojo ext2 tiene quien
// espera g_bc_lock (ext2_flushd): con el cerrojo tomado era un ABBA.
static int bc_write_unlocked(bc_buf_t *b) {
  uint32_t bs = b->bs, ss = b->bdev->sector_size;
  uint8_t was_data = b->datablk;
  uint8_t *copy = kmalloc(bs);
  if (!copy)
    return bc_write_locked(b);
  memcpy(copy, b->data, bs);
  b->dirty = 0;
  b->datablk = 0;
  if (g_stats.dirty)
    g_stats.dirty--;
  block_device_t *bd = b->bdev;
  uint64_t lba = b->blk * (uint64_t)(bs / ss);
  mutex_unlock(&g_bc_lock);
  int r = bdev_write(bd, lba, bs / ss, copy);
  mutex_lock(&g_bc_lock);
  kfree(copy);
  if (r != 0) {
    LOG_ERR("[BCACHE] error escribiendo %s bloque %llu", bd->name,
            (unsigned long long)b->blk);
    if (!b->dirty) {
      b->dirty = 1;
      g_stats.dirty++;
    }
    if (was_data)
      b->datablk = 1;
    return -EIO;
  }
  g_stats.writes++;
  return 0;
}

static void bc_free_locked(bc_buf_t *b) {
  hash_remove(b);
  lru_unlink(b);
  g_bytes -= b->bs;
  if (g_stats.bufs)
    g_stats.bufs--;
  kfree(b->data);
  kfree(b);
}

// Expulsa búfers sin referencias, del más antiguo al más nuevo, hasta
// que `g_bytes + extra <= g_limit`. Un sucio que no se puede escribir se
// deja (la caché puede pasarse de la cota antes que perder datos).
// Antes de expulsar un sucio, escribe junto con él a sus vecinos contiguos que
// también están sucios y libres (hasta 64 bloques, 256 KiB): una petición en
// vez de una por bloque. Con el cerrojo tomado, como bc_write_locked.
#define BC_CLUSTER_MAX 64u
static int bc_evictable_dirty(bc_buf_t *b) {
  return b && b->dirty && b->refs == 0 && !b->loading &&
         !(!b->datablk && bc_jnl_slot(b->bdev) >= 0);
}
static int bc_write_cluster_locked(bc_buf_t *b) {
  uint32_t bs = b->bs, ss = b->bdev->sector_size;
  uint64_t first = b->blk, last = b->blk;
  while (last - first + 1 < BC_CLUSTER_MAX) {
    bc_buf_t *n = hash_find(b->bdev, last + 1);
    if (!n || n->bs != bs || !bc_evictable_dirty(n))
      break;
    last++;
  }
  while (last - first + 1 < BC_CLUSTER_MAX && first > 0) {
    bc_buf_t *n = hash_find(b->bdev, first - 1);
    if (!n || n->bs != bs || !bc_evictable_dirty(n))
      break;
    first--;
  }
  uint32_t run = (uint32_t)(last - first + 1);
  if (run == 1)
    return bc_write_locked(b);
  uint8_t *tmp = kmalloc((size_t)run * bs);
  if (!tmp)
    return bc_write_locked(b);
  for (uint32_t k = 0; k < run; k++)
    memcpy(tmp + (size_t)k * bs, hash_find(b->bdev, first + k)->data, bs);
  if (bdev_write(b->bdev, first * (uint64_t)(bs / ss), run * (bs / ss), tmp) != 0) {
    kfree(tmp);
    return bc_write_locked(b); // lo reintenta y registra el error
  }
  kfree(tmp);
  for (uint32_t k = 0; k < run; k++) {
    bc_buf_t *n = hash_find(b->bdev, first + k);
    n->dirty = 0;
    n->datablk = 0;
    if (g_stats.dirty)
      g_stats.dirty--;
  }
  g_stats.writes += run;
  return 0;
}

static void bc_shrink_locked(size_t extra) {
  bc_buf_t *b = g_lru_tail;
  while (b && g_bytes + extra > g_limit) {
    bc_buf_t *prev = b->prev;
    if (b->refs == 0 && !(b->dirty && !b->datablk && bc_jnl_slot(b->bdev) >= 0)) {
      if (!b->dirty || bc_write_cluster_locked(b) == 0) {
        bc_free_locked(b);
        g_stats.evictions++;
      }
    }
    b = prev;
  }
}

// Sin memoria en el heap del kernel: libera un cuarto de lo que tiene la caché
// y baja la cota para que no vuelva a crecer hasta el mismo punto.
static void bc_heap_pressure_locked(void) {
  size_t target = g_bytes - g_bytes / 4;
  if (g_limit > target && target >= (16u << 20))
    g_limit = target;
  else if (g_limit > (16u << 20))
    g_limit = 16u << 20;
  bc_shrink_locked(0);
}

static int bc_args_ok(block_device_t *bdev, uint32_t bs) {
  if (!g_bc_inited || !bdev || bdev->sector_size == 0)
    return 0;
  if (bs < 512 || bs > BC_MAX_BS || (bs & (bs - 1)))
    return 0;
  return bs >= bdev->sector_size && (bs % bdev->sector_size) == 0;
}

static bool bc_not_loading(void *arg) {
  return !((volatile bc_buf_t *)arg)->loading;
}

// Suelta una referencia de un buffer cuya lectura fallo (ya fuera de la cache).
static void bc_release_orphan_locked(bc_buf_t *b) {
  if (--b->refs <= 0) {
    kfree(b->data);
    kfree(b);
  }
}

static bc_buf_t *bc_get_impl(block_device_t *bdev, uint64_t blk, uint32_t bs,
                             int read) {
  if (!bc_args_ok(bdev, bs))
    return NULL;
  uint64_t nblocks = bdev->num_sectors * bdev->sector_size / bs;
  if (blk >= nblocks)
    return NULL;

  mutex_lock(&g_bc_lock);
  bc_buf_t *b = hash_find(bdev, blk);
  if (b) {
    if (b->bs != bs) { // mezcla de tamaños en un mismo bdev: bug del llamante
      mutex_unlock(&g_bc_lock);
      LOG_ERR("[BCACHE] %s: bs %u != %u", bdev->name, bs, b->bs);
      return NULL;
    }
    g_stats.hits++;
    b->refs++;
    lru_unlink(b);
    lru_push_front(b);
    if (b->loading) {
      // Otro hilo lee este bloque: esperar SIN g_bc_lock (la E/S puede
      // necesitar cerrojos que quien los tenga pida despues g_bc_lock).
      mutex_unlock(&g_bc_lock);
      wait_event(&g_bc_loadq, bc_not_loading, b);
      mutex_lock(&g_bc_lock);
      if (b->err) {
        bc_release_orphan_locked(b);
        mutex_unlock(&g_bc_lock);
        return NULL;
      }
    }
    mutex_unlock(&g_bc_lock);
    return b;
  }
  g_stats.misses++;

  bc_shrink_locked(bs);
  b = kzalloc(sizeof(*b));
  uint8_t *data = b ? kzalloc(bs) : NULL;
  if (!b || !data) {
    // Heap agotado: la caché cede un cuarto (y baja su cota) y se reintenta.
    kfree(b);
    kfree(data);
    bc_heap_pressure_locked();
    b = kzalloc(sizeof(*b));
    data = b ? kzalloc(bs) : NULL;
    if (!b || !data) {
      kfree(b);
      kfree(data);
      mutex_unlock(&g_bc_lock);
      return NULL;
    }
  }
  b->bdev = bdev;
  b->blk = blk;
  b->bs = bs;
  b->data = data;
  b->refs = 1;
  b->loading = read ? 1 : 0;
  uint32_t h = bc_hash(bdev, blk);
  b->hnext = g_hash[h];
  g_hash[h] = b;
  lru_push_front(b);
  g_bytes += bs;
  g_stats.bufs++;
  if (read) {
    // La lectura va SIN g_bc_lock: en la raiz con capa COW puede acabar en el
    // fichero de paso (otro ext2) y su cerrojo lo tiene quien espera g_bc_lock.
    uint32_t ss = bdev->sector_size;
    mutex_unlock(&g_bc_lock);
    int rc = bdev_read(bdev, blk * (uint64_t)(bs / ss), bs / ss, data);
    mutex_lock(&g_bc_lock);
    b->loading = 0;
    if (rc != 0) {
      LOG_ERR("[BCACHE] error leyendo %s bloque %llu", bdev->name,
              (unsigned long long)blk);
      b->err = 1;
      // Fuera de la cache ya: quien aun lo espere lo soltara y se libera.
      hash_remove(b);
      lru_unlink(b);
      g_bytes -= b->bs;
      if (g_stats.bufs)
        g_stats.bufs--;
      wake_up_all(&g_bc_loadq);
      bc_release_orphan_locked(b);
      mutex_unlock(&g_bc_lock);
      return NULL;
    }
    wake_up_all(&g_bc_loadq);
  }
  mutex_unlock(&g_bc_lock);
  return b;
}

bc_buf_t *bc_get(block_device_t *bdev, uint64_t blk, uint32_t bs) {
  return bc_get_impl(bdev, blk, bs, 1);
}

bc_buf_t *bc_get_new(block_device_t *bdev, uint64_t blk, uint32_t bs) {
  bc_buf_t *b = bc_get_impl(bdev, blk, bs, 0);
  if (b) { // si ya estaba en caché, el llamante pide contenido nuevo (a cero)
    mutex_lock(&g_bc_lock);
    memset(b->data, 0, b->bs);
    mutex_unlock(&g_bc_lock);
  }
  return b;
}

// Como bc_get pero solo si ya está en caché (NULL si no): una sola toma del
// cerrojo en el camino caliente de lecturas.
bc_buf_t *bc_get_cached(block_device_t *bdev, uint64_t blk, uint32_t bs) {
  if (!g_bc_inited || !bdev)
    return NULL;
  mutex_lock(&g_bc_lock);
  bc_buf_t *b = hash_find(bdev, blk);
  if (b && b->bs == bs && !b->loading) {
    g_stats.hits++;
    b->refs++;
    lru_unlink(b);
    lru_push_front(b);
  } else {
    b = NULL;
  }
  mutex_unlock(&g_bc_lock);
  return b;
}

int bc_present(block_device_t *bdev, uint64_t blk) {
  if (!g_bc_inited || !bdev)
    return 0;
  mutex_lock(&g_bc_lock);
  int r = hash_find(bdev, blk) != NULL;
  mutex_unlock(&g_bc_lock);
  return r;
}

// Lectura anticipada: trae de una sola petición los bloques consecutivos
// blk..blk+count-1 que aún no estén en caché (se detiene en el primero que ya
// esté). Los deja sin referencias. Devuelve cuántos cargó (0 si no hizo nada;
// el llamante sigue con bc_get normal, que informa de los errores).
int bc_readahead(block_device_t *bdev, uint64_t blk, uint32_t count,
                 uint32_t bs) {
  if (!bc_args_ok(bdev, bs) || count == 0)
    return 0;
  if (count > BC_RA_MAX)
    count = BC_RA_MAX;
  uint64_t nblocks = bdev->num_sectors * bdev->sector_size / bs;
  mutex_lock(&g_bc_lock);
  uint32_t n = 0;
  while (n < count && blk + n < nblocks && !hash_find(bdev, blk + n))
    n++;
  if (n == 0) {
    mutex_unlock(&g_bc_lock);
    return 0;
  }
  bc_shrink_locked((size_t)n * bs);
  uint8_t *tmp = kmalloc((size_t)n * bs);
  if (!tmp) {
    bc_heap_pressure_locked();
    tmp = kmalloc((size_t)n * bs);
  }
  if (!tmp) {
    mutex_unlock(&g_bc_lock);
    return 0;
  }
  uint32_t ss = bdev->sector_size;
  // Lectura sin g_bc_lock (ver bc_get_impl); luego se insertan los bloques que
  // nadie haya cargado entre tanto.
  mutex_unlock(&g_bc_lock);
  int rrc = bdev_read(bdev, blk * (uint64_t)(bs / ss), n * (bs / ss), tmp);
  mutex_lock(&g_bc_lock);
  if (rrc != 0) {
    kfree(tmp);
    mutex_unlock(&g_bc_lock);
    return 0;
  }
  uint32_t loaded = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (hash_find(bdev, blk + i))
      continue;
    bc_buf_t *b = kzalloc(sizeof(*b));
    uint8_t *data = b ? kmalloc(bs) : NULL;
    if (!b || !data) {
      kfree(b);
      kfree(data);
      break;
    }
    memcpy(data, tmp + (size_t)i * bs, bs);
    b->bdev = bdev;
    b->blk = blk + i;
    b->bs = bs;
    b->data = data;
    uint32_t h = bc_hash(bdev, b->blk);
    b->hnext = g_hash[h];
    g_hash[h] = b;
    lru_push_front(b);
    g_bytes += bs;
    g_stats.bufs++;
    g_stats.misses++;
    loaded++;
  }
  kfree(tmp);
  mutex_unlock(&g_bc_lock);
  return (int)loaded;
}

void *bc_data(bc_buf_t *b) { return b ? b->data : NULL; }
uint32_t bc_size(const bc_buf_t *b) { return b ? b->bs : 0; }
uint64_t bc_block_no(const bc_buf_t *b) { return b ? b->blk : 0; }

void bc_mark_dirty(bc_buf_t *b) {
  if (!b)
    return;
  mutex_lock(&g_bc_lock);
  if (!b->dirty) {
    b->dirty = 1;
    g_stats.dirty++;
  }
  mutex_unlock(&g_bc_lock);
}

// Como bc_mark_dirty para datos de ficheros (data=ordered): en cada volcado
// salen antes que los metadatos (inodos, bitmaps, directorios), con una barrera
// entre medias, para que un corte no deje un inodo apuntando a bloques viejos.
void bc_mark_dirty_data(bc_buf_t *b) {
  if (!b)
    return;
  mutex_lock(&g_bc_lock);
  if (!b->dirty) {
    b->dirty = 1;
    g_stats.dirty++;
  }
  b->datablk = 1;
  mutex_unlock(&g_bc_lock);
}

void bc_put(bc_buf_t *b) {
  if (!b)
    return;
  mutex_lock(&g_bc_lock);
  if (b->refs > 0)
    b->refs--;
  mutex_unlock(&g_bc_lock);
}

// Escritura agrupada: los sucios se ordenan por (dispositivo, bloque) y los
// bloques contiguos salen en una sola petición (hasta BC_RA_MAX). Con el disco
// real esto convierte miles de escrituras de 4 KiB en pocas de 256 KiB.
#define BC_SYNC_BATCH 2048u

static void bc_sort_dirty(bc_buf_t **a, uint32_t n) {
  // Shell sort: sin recursión ni memoria extra.
  for (uint32_t gap = n / 2; gap > 0; gap /= 2)
    for (uint32_t i = gap; i < n; i++) {
      bc_buf_t *t = a[i];
      uint32_t j = i;
      while (j >= gap &&
             ((uintptr_t)a[j - gap]->bdev > (uintptr_t)t->bdev ||
              ((a[j - gap]->bdev == t->bdev) && a[j - gap]->blk > t->blk))) {
        a[j] = a[j - gap];
        j -= gap;
      }
      a[j] = t;
    }
}

static int bc_sync_locked_ex(block_device_t *bdev, int data_only);
static int bc_sync_locked(block_device_t *bdev) {
  return bc_sync_locked_ex(bdev, 0);
}
static int bc_sync_locked_ex(block_device_t *bdev, int data_only) {
  int rc = 0;
  if (!g_stats.dirty)
    return 0;
  bc_buf_t **arr = kmalloc(sizeof(*arr) * BC_SYNC_BATCH);
  uint8_t *tmp = kmalloc((size_t)BC_RA_MAX * BC_MAX_BS);
  if (!arr || !tmp) { // sin memoria para agrupar: de uno en uno
    kfree(arr);
    kfree(tmp);
    for (bc_buf_t *b = g_lru_tail; b; b = b->prev)
      if (b->dirty && (!bdev || b->bdev == bdev) &&
          !(!b->datablk && bc_jnl_slot(b->bdev) >= 0))
        if (bc_write_locked(b) != 0)
          rc = -EIO;
    return rc;
  }
  for (int phase = 0; phase < (data_only ? 1 : 2); phase++) {
   int wrote_data = 0;
   if (phase == 1)
     for (int ji = 0; ji < BC_MAX_JNL; ji++) {
       if (!g_jnl[ji].commit || (bdev && g_jnl[ji].bdev != bdev))
         continue;
       block_device_t *jd = g_jnl[ji].bdev;
       for (;;) {
         uint32_t n = 0, cap = g_jnl[ji].max_blocks;
         if (cap > BC_SYNC_BATCH)
           cap = BC_SYNC_BATCH;
         for (bc_buf_t *b = g_lru_tail; b && n < cap; b = b->prev)
           if (b->dirty && !b->datablk && b->bdev == jd)
             arr[n++] = b;
         if (n == 0)
           break;
         bc_sort_dirty(arr, n);
         if (g_jnl[ji].commit(g_jnl[ji].priv, arr, n) != 0) {
           rc = -EIO;
           break;
         }
         int werr = 0;
         for (uint32_t k = 0; k < n; k++)
           if (bc_write_locked(arr[k]) != 0)
             werr = 1;
         if (werr) {
           rc = -EIO;
           break;
         }
         if (bdev_flush(jd) != 0) {
           rc = -EIO;
           break;
         }
         if (g_jnl[ji].done)
           g_jnl[ji].done(g_jnl[ji].priv);
       }
     }
   block_device_t *flush_dev[4] = {0};
   for (;;) {
    uint32_t n = 0;
    for (bc_buf_t *b = g_lru_tail; b && n < BC_SYNC_BATCH; b = b->prev)
      if (b->dirty && (!bdev || b->bdev == bdev) && (phase == 0) == (b->datablk != 0) &&
          !(phase == 1 && bc_jnl_slot(b->bdev) >= 0))
        arr[n++] = b;
    if (n == 0)
      break;
    for (uint32_t k = 0; k < n; k++)
      arr[k]->refs++; // fijados: g_bc_lock se suelta durante la E/S
    if (phase == 0) {
      wrote_data = 1;
      for (uint32_t k = 0; k < n; k++) {
        int seen = 0, slot = -1;
        for (int d = 0; d < 4; d++) {
          if (flush_dev[d] == arr[k]->bdev) seen = 1;
          if (!flush_dev[d] && slot < 0) slot = d;
        }
        if (!seen && slot >= 0) flush_dev[slot] = arr[k]->bdev;
      }
    }
    bc_sort_dirty(arr, n);
    uint32_t progress = 0;
    for (uint32_t i = 0; i < n;) {
      uint32_t run = 1;
      while (i + run < n && run < BC_RA_MAX && arr[i + run]->bdev == arr[i]->bdev &&
             arr[i + run]->bs == arr[i]->bs &&
             arr[i + run]->blk == arr[i]->blk + run)
        run++;
      if (run == 1) {
        if (bc_write_unlocked(arr[i]) == 0)
          progress++;
        else
          rc = -EIO;
      } else {
        uint32_t bs = arr[i]->bs, ss = arr[i]->bdev->sector_size;
        for (uint32_t k = 0; k < run; k++)
          memcpy(tmp + (size_t)k * bs, arr[i + k]->data, bs);
        uint8_t wasd[BC_RA_MAX];
        for (uint32_t k = 0; k < run; k++) {
          wasd[k] = arr[i + k]->datablk;
          arr[i + k]->dirty = 0;
          arr[i + k]->datablk = 0;
          if (g_stats.dirty)
            g_stats.dirty--;
        }
        block_device_t *rbd = arr[i]->bdev;
        uint64_t rblk = arr[i]->blk;
        mutex_unlock(&g_bc_lock);
        int wr = bdev_write(rbd, rblk * (uint64_t)(bs / ss), run * (bs / ss), tmp);
        mutex_lock(&g_bc_lock);
        if (wr == 0) {
          g_stats.writes += run;
          progress += run;
        } else {
          LOG_ERR("[BCACHE] error escribiendo %s bloques %llu..+%u",
                  rbd->name, (unsigned long long)rblk, run);
          for (uint32_t k = 0; k < run; k++) {
            if (!arr[i + k]->dirty) {
              arr[i + k]->dirty = 1;
              g_stats.dirty++;
            }
            if (wasd[k])
              arr[i + k]->datablk = 1;
          }
          rc = -EIO;
        }
      }
      i += run;
    }
    for (uint32_t k = 0; k < n; k++)
      arr[k]->refs--;
    if (progress == 0 || n < BC_SYNC_BATCH)
      break; // sin avance (error persistente) o ya no quedan más
   }
   if (phase == 0 && wrote_data)
     for (int d = 0; d < 4; d++)
       if (flush_dev[d] && bdev_flush(flush_dev[d]) != 0)
         rc = -EIO; // barrera: los datos antes que los metadatos
  }
  kfree(arr);
  kfree(tmp);
  return rc;
}

// Solo bloques de datos de ficheros (E/S sin g_bc_lock). Lo usa sync(2) antes
// de tomar fs->lock para que el volcado grande no bloquee el sistema de ficheros.
int bc_sync_data_dev(block_device_t *bdev) {
  if (!g_bc_inited || !bdev)
    return -EINVAL;
  mutex_lock(&g_bc_lock);
  int rc = bc_sync_locked_ex(bdev, 1);
  mutex_unlock(&g_bc_lock);
  return rc;
}

int bc_sync_dev(block_device_t *bdev) {
  if (!g_bc_inited || !bdev)
    return -EINVAL;
  mutex_lock(&g_bc_lock);
  int rc = bc_sync_locked(bdev);
  mutex_unlock(&g_bc_lock);
  if (bdev_flush(bdev) != 0)
    rc = -EIO;
  return rc;
}

int bc_sync_all(void) {
  if (!g_bc_inited)
    return 0;
  mutex_lock(&g_bc_lock);
  // Dispositivos con sucios: el driver ya no vacía su caché tras cada escritura,
  // así que se les manda un FLUSH al terminar.
  block_device_t *wd[4] = {0};
  for (bc_buf_t *b = g_stats.dirty ? g_lru_tail : NULL; b; b = b->prev) {
    if (!b->dirty)
      continue;
    int d = 0;
    while (d < 4 && wd[d] && wd[d] != b->bdev)
      d++;
    if (d < 4 && !wd[d])
      wd[d] = b->bdev;
  }
  int rc = bc_sync_locked(NULL);
  mutex_unlock(&g_bc_lock);
  for (int d = 0; d < 4; d++)
    if (wd[d] && bdev_flush(wd[d]) != 0)
      rc = -EIO;
  return rc;
}

int bc_invalidate_dev(block_device_t *bdev) {
  if (!g_bc_inited || !bdev)
    return -EINVAL;
  int rc = bc_sync_dev(bdev);
  mutex_lock(&g_bc_lock);
  for (bc_buf_t *b = g_lru_head; b; b = b->next)
    if (b->bdev == bdev && b->refs > 0) {
      mutex_unlock(&g_bc_lock);
      return -EBUSY;
    }
  if (rc == 0) {
    bc_buf_t *b = g_lru_head;
    while (b) {
      bc_buf_t *next = b->next;
      if (b->bdev == bdev)
        bc_free_locked(b);
      b = next;
    }
  }
  mutex_unlock(&g_bc_lock);
  return rc;
}

size_t bc_get_limit(void) { return g_limit; }

void bc_set_limit(size_t bytes) {
  if (!g_bc_inited)
    return;
  mutex_lock(&g_bc_lock);
  g_limit = bytes;
  bc_shrink_locked(0);
  mutex_unlock(&g_bc_lock);
}

// Cota de la caché según la RAM: un cuarto, entre 16 y 512 MiB. Así los
// binarios grandes (cc1, ld, ...) se quedan en memoria entre ejecuciones.
// Los búfers de 4 KiB salen del asignador de páginas (heap.c), así que la cota
// ya no choca con el límite del heap clásico; si la RAM se agota, la caché cede.
void bc_autosize(void) {
  uint64_t ram = pmm_total_usable_pages() * 4096ULL;
  uint64_t lim = ram / 4;
  if (lim < (16ULL << 20))
    lim = 16ULL << 20;
  if (lim > BC_HEAP_CAP)
    lim = BC_HEAP_CAP;
  bc_set_limit((size_t)lim);
  LOG_INFO("[BCACHE] cota de la caché de bloques: %lu MiB (RAM %lu MiB)",
           (unsigned long)(lim >> 20), (unsigned long)(ram >> 20));
}

// Devuelve memoria al sistema: expulsa hasta `bytes` de búfers sin uso (los
// más antiguos). Lo llama kswapd cuando queda poca memoria libre.
size_t bc_reclaim(size_t bytes) {
  if (!g_bc_inited)
    return 0;
  size_t freed = 0;
  mutex_lock(&g_bc_lock);
  bc_buf_t *b = g_lru_tail;
  while (b && freed < bytes) {
    bc_buf_t *prev = b->prev;
    if (b->refs == 0 && !b->dirty) {
      freed += b->bs;
      bc_free_locked(b);
      g_stats.evictions++;
    }
    b = prev;
  }
  mutex_unlock(&g_bc_lock);
  // Con la cache llena de buferes sucios no se libera nada: se escriben (sin
  // g_bc_lock durante la E/S) y se reintenta una vez.
  if (freed < bytes / 2) {
    bc_sync_all();
    mutex_lock(&g_bc_lock);
    b = g_lru_tail;
    while (b && freed < bytes) {
      bc_buf_t *prev = b->prev;
      if (b->refs == 0 && !b->dirty) {
        freed += b->bs;
        bc_free_locked(b);
        g_stats.evictions++;
      }
      b = prev;
    }
    mutex_unlock(&g_bc_lock);
  }
  return freed;
}

size_t bc_cache_bytes(void) { return g_bytes; }

void bc_get_stats(struct bc_stats *out) {
  if (!out)
    return;
  mutex_lock(&g_bc_lock);
  *out = g_stats;
  mutex_unlock(&g_bc_lock);
}
