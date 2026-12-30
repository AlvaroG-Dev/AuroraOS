// kernel/bcache.c — caché de bloques genérica (ver bcache.h).

#include "bcache.h"

#include "completion.h"

#include "heap.h"
#include "klog.h"
#include "ktime.h"
#include "mutex.h"
#include "pmm.h"
#include "sched.h"
#include "string.h"

#define BC_HASH_BUCKETS 65536u
#define BC_HLOCKS 1024u // cerrojos de la tabla: uno cada 64 cubetas
#define BC_DEFAULT_LIMIT (16u * 1024u * 1024u)
#define BC_MAX_BS 4096u
#define BC_RA_MAX 128u // bloques por lectura anticipada
#define BC_HEAP_CAP (512ULL << 20)
#define BC_BATCH 2048u // bloques por tanda de volcado

// Cerrojos, de fuera a dentro:
//   d->sync    (por dispositivo) un volcado cada vez; se tiene durante la E/S.
//   fs->lock   el del sistema de ficheros de ese dispositivo, solo mientras se
//              retratan los metadatos sucios.
//   g_bc_lock  altas, bajas y orden de expulsion. NUNCA con E/S: en la raiz con
//              capa COW esa E/S acaba en otro ext2, cuyo cerrojo puede tener
//              quien espera a g_bc_lock.
//   g_hlk[]    una parte de la tabla hash. Buscar y fijar un bufer solo toma este.
//   d->dl      listas de sucios del dispositivo.
// Soltar un bufer y volver a marcarlo sucio no toman ninguno.
typedef struct bc_dev bc_dev_t;

struct bc_buf {
  block_device_t *bdev;
  uint64_t blk;
  uint32_t bs;
  int refs;        // atomico
  uint8_t dirty;   // atomico; 1 = en una lista de sucios de `d`
  uint8_t datablk; // contenido de fichero: se escribe antes que los metadatos
  uint8_t loading; // la lectura del disco sigue en curso
  uint8_t err;     // la lectura fallo: el buffer ya no esta en la cache
  uint8_t acc;     // usado desde la ultima mirada: no es candidato a salir
  uint8_t *data;
  bc_dev_t *d;
  struct bc_buf *hnext;
  struct bc_buf *prev, *next;   // orden de expulsion: head = más reciente
  struct bc_buf *dprev, *dnext; // lista de sucios
};

struct bc_dev {
  block_device_t *bdev; // NULL = libre
  mutex_t sync;
  spinlock_t dl;
  bc_buf_t *dirty[2], *dtail[2]; // [0] metadatos, [1] datos; el mas antiguo delante
  uint32_t ndirty[2];
  uint32_t nbufs;
  int unflushed; // hay escrituras desde el ultimo bdev_flush
  // Sistema de ficheros montado encima (bc_set_fs).
  mutex_t *fslock;
  void (*fspre)(void *);
  void *fsarg;
  volatile int fswait; // alguien espera `sync` teniendo fslock
  // Journal (bc_set_journal).
  bc_commit_fn commit;
  bc_ckpt_fn ckpt;
  int bad; // algo confirmado en el log no pudo escribirse en su sitio
  void *jpriv;
  uint32_t jmax;
};

#define BC_MAX_DEV 32
static bc_dev_t g_dev[BC_MAX_DEV];

static mutex_t g_bc_lock;
static spinlock_t g_ra_lock;
static wait_queue_t g_ra_wq;
static wait_queue_t g_bc_loadq;
static int g_bc_inited;
static bc_buf_t *g_hash[BC_HASH_BUCKETS];
static struct {
  spinlock_t l;
} __attribute__((aligned(64))) g_hlk[BC_HLOCKS];
static bc_buf_t *g_lru_head, *g_lru_tail;
static size_t g_bytes, g_limit = BC_DEFAULT_LIMIT;
static struct bc_stats g_stats; // con g_bc_lock, salvo writes (atomico)
static struct {
  uint64_t hits;
} __attribute__((aligned(64))) g_pcpu[MAX_CPUS];

// Cuenta de bloques sacados de la cache: ext2 la usa para saber que un tramo de
// fichero comprobado "todo en cache" sigue valiendo.
uint64_t g_bc_evict_gen;

static inline void stat_hit(void) { g_pcpu[smp_processor_id()].hits++; }

// Busca (o crea) el registro de un dispositivo. NULL si no quedan huecos.
static bc_dev_t *dev_find(block_device_t *bdev) {
  for (int i = 0; i < BC_MAX_DEV; i++)
    if (__atomic_load_n(&g_dev[i].bdev, __ATOMIC_ACQUIRE) == bdev)
      return &g_dev[i];
  return NULL;
}
static bc_dev_t *dev_get_locked(block_device_t *bdev) {
  bc_dev_t *d = dev_find(bdev);
  for (int i = 0; !d && i < BC_MAX_DEV; i++)
    if (!g_dev[i].bdev) {
      d = &g_dev[i];
      __atomic_store_n(&d->bdev, bdev, __ATOMIC_RELEASE);
    }
  return d;
}
static bc_dev_t *dev_get(block_device_t *bdev) {
  bc_dev_t *d = dev_find(bdev);
  if (d)
    return d;
  mutex_lock(&g_bc_lock);
  d = dev_get_locked(bdev);
  mutex_unlock(&g_bc_lock);
  if (!d)
    LOG_ERR("[BCACHE] demasiados dispositivos (%d)", BC_MAX_DEV);
  return d;
}

void bc_set_journal(block_device_t *bdev, bc_commit_fn commit, bc_ckpt_fn ckpt,
                    void *priv, uint32_t max_blocks) {
  bc_dev_t *d = dev_get(bdev);
  if (!d)
    return;
  // Quien llama tiene fs->lock: que un volcado en curso no lo espere.
  __atomic_fetch_add(&d->fswait, 1, __ATOMIC_SEQ_CST);
  if (d->fslock)
    wake_up_all(&d->fslock->waiters);
  mutex_lock(&d->sync);
  __atomic_fetch_sub(&d->fswait, 1, __ATOMIC_SEQ_CST);
  d->commit = commit;
  d->ckpt = ckpt;
  d->bad = 0;
  d->jpriv = priv;
  d->jmax = max_blocks;
  mutex_unlock(&d->sync);
}

void bc_set_fs(block_device_t *bdev, mutex_t *fslock, void (*pre)(void *),
               void *arg) {
  bc_dev_t *d = dev_get(bdev);
  if (!d)
    return;
  mutex_lock(&d->sync);
  d->fspre = pre;
  d->fsarg = arg;
  d->fslock = fslock;
  mutex_unlock(&d->sync);
}

static inline uint32_t bc_hash(block_device_t *bdev, uint64_t blk) {
  // Bloques seguidos caen en la misma parte: menos cerrojos distintos.
  uint64_t h = (uint64_t)(uintptr_t)bdev * 11400714819323198485ULL;
  h ^= blk * 2654435761ULL;
  return (uint32_t)(h >> 16) & (BC_HASH_BUCKETS - 1);
}
static inline spinlock_t *hlk(uint32_t h) {
  return &g_hlk[h & (BC_HLOCKS - 1)].l;
}

void bc_init(void) {
  if (g_bc_inited)
    return;
  mutex_init(&g_bc_lock);
  wait_queue_init(&g_bc_loadq);
  spin_init(&g_ra_lock);
  wait_queue_init(&g_ra_wq);
  for (uint32_t i = 0; i < BC_HLOCKS; i++)
    spin_init(&g_hlk[i].l);
  for (int i = 0; i < BC_MAX_DEV; i++) {
    mutex_init(&g_dev[i].sync);
    spin_init(&g_dev[i].dl);
  }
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

static inline bc_buf_t *hash_find_in(uint32_t h, block_device_t *bdev,
                                     uint64_t blk) {
  for (bc_buf_t *b = g_hash[h]; b; b = b->hnext)
    if (b->blk == blk && b->bdev == bdev)
      return b;
  return NULL;
}

// Con una referencia, o NULL.
static bc_buf_t *hash_get(block_device_t *bdev, uint64_t blk) {
  uint32_t h = bc_hash(bdev, blk);
  unsigned long fl = spin_lock_irqsave(hlk(h));
  bc_buf_t *b = hash_find_in(h, bdev, blk);
  if (b)
    __atomic_fetch_add(&b->refs, 1, __ATOMIC_ACQUIRE);
  spin_unlock_irqrestore(hlk(h), fl);
  if (b && !b->acc)
    b->acc = 1;
  return b;
}

static void hash_unlink(uint32_t h, bc_buf_t *b) {
  for (bc_buf_t **pp = &g_hash[h]; *pp; pp = &(*pp)->hnext)
    if (*pp == b) {
      *pp = b->hnext;
      break;
    }
  __atomic_fetch_add(&g_bc_evict_gen, 1, __ATOMIC_RELAXED);
}

// Saca `b` de la cache (g_bc_lock). `idle`: solo si nadie lo usa ni esta sucio.
// 1 si salio: ya es solo nuestro si no tenia referencias.
static int bc_unhash_locked(bc_buf_t *b, int idle) {
  uint32_t h = bc_hash(b->bdev, b->blk);
  unsigned long fl = spin_lock_irqsave(hlk(h));
  // refs dos veces: el volcado fija ANTES de limpiar `dirty`, y quien ensucia
  // lo hace ANTES de soltar.
  if (idle && (__atomic_load_n(&b->refs, __ATOMIC_ACQUIRE) != 0 ||
               __atomic_load_n(&b->dirty, __ATOMIC_ACQUIRE) || b->loading ||
               __atomic_load_n(&b->refs, __ATOMIC_ACQUIRE) != 0)) {
    spin_unlock_irqrestore(hlk(h), fl);
    return 0;
  }
  hash_unlink(h, b);
  spin_unlock_irqrestore(hlk(h), fl);
  lru_unlink(b);
  b->d->nbufs--;
  g_bytes -= b->bs;
  g_stats.bufs--;
  return 1;
}

static void bc_buf_free(bc_buf_t *b) {
  kfree(b->data);
  kfree(b);
}

// Mete `b` (nuevo) en la cache. Si otro lo hizo antes, devuelve el suyo, fijado.
static bc_buf_t *bc_insert_locked(bc_buf_t *b) {
  uint32_t h = bc_hash(b->bdev, b->blk);
  unsigned long fl = spin_lock_irqsave(hlk(h));
  bc_buf_t *o = hash_find_in(h, b->bdev, b->blk);
  if (o) {
    __atomic_fetch_add(&o->refs, 1, __ATOMIC_ACQUIRE);
    spin_unlock_irqrestore(hlk(h), fl);
    return o;
  }
  b->hnext = g_hash[h];
  g_hash[h] = b;
  spin_unlock_irqrestore(hlk(h), fl);
  lru_push_front(b);
  b->d->nbufs++;
  g_bytes += b->bs;
  g_stats.bufs++;
  return NULL;
}

// ---------------------------------------------------------------------------
// Expulsión
// ---------------------------------------------------------------------------
// Libera búfers limpios y sin uso, empezando por los más antiguos, hasta juntar
// `want` bytes. Los usados hace poco tienen una segunda vuelta. Los sucios se
// quedan: los escribe quien los ensucia (bc_balance) o el volcado periódico.
static size_t bc_evict_locked(size_t want) {
  size_t freed = 0;
  uint64_t left = g_stats.bufs * 2; // como mucho, dos vueltas
  while (freed < want && left-- && g_lru_tail) {
    bc_buf_t *b = g_lru_tail;
    if (b->acc || b->refs || b->dirty || b->loading) {
      b->acc = 0;
      lru_unlink(b);
      lru_push_front(b);
      continue;
    }
    size_t bs = b->bs;
    if (!bc_unhash_locked(b, 1)) {
      b->acc = 1;
      continue;
    }
    bc_buf_free(b);
    freed += bs;
    g_stats.evictions++;
  }
  return freed;
}

static void bc_shrink_locked(size_t extra) {
  if (g_bytes + extra > g_limit)
    bc_evict_locked(g_bytes + extra - g_limit);
}

// Sin memoria en el kernel: libera un cuarto de lo que tiene la caché y baja la
// cota para que no vuelva a crecer hasta el mismo punto.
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

// Esperar a que otro acabe de leer cuenta como espera al disco (task_t.io_ns).
static void io_wait(wait_queue_t *q, bool (*cond)(void *), void *arg) {
  task_t *t = sched_current();
  uint64_t t0 = ktime_ns();
  wait_event(q, cond, arg);
  if (t && !t->io_depth)
    t->io_ns += ktime_ns() - t0;
}

static bool bc_not_loading(void *arg) {
  return !__atomic_load_n(&((bc_buf_t *)arg)->loading, __ATOMIC_ACQUIRE);
}

// Suelta un buffer cuya lectura fallo (ya fuera de la cache): lo libera el último.
static void bc_release_orphan(bc_buf_t *b) {
  if (__atomic_sub_fetch(&b->refs, 1, __ATOMIC_ACQ_REL) == 0)
    bc_buf_free(b);
}

// Un acierto ya fijado: comprueba el tamaño y espera si aún se está leyendo.
static bc_buf_t *bc_hit(bc_buf_t *b, uint32_t bs) {
  if (b->bs != bs) { // mezcla de tamaños en un mismo bdev: bug del llamante
    LOG_ERR("[BCACHE] %s: bs %u != %u", b->bdev->name, bs, b->bs);
    bc_put(b);
    return NULL;
  }
  stat_hit();
  if (!bc_not_loading(b)) {
    io_wait(&g_bc_loadq, bc_not_loading, b);
    if (b->err) {
      bc_release_orphan(b);
      return NULL;
    }
  }
  return b;
}

static bc_buf_t *buf_alloc(uint32_t bs) {
  bc_buf_t *b = kzalloc(sizeof(*b));
  uint8_t *data = b ? kmalloc_dirty(bs) : NULL;
  if (!data) {
    kfree(b);
    return NULL;
  }
  b->data = data;
  b->bs = bs;
  return b;
}

static int bc_sync_dev_ex(bc_dev_t *d, int data_only);

enum { BC_READ, BC_ZERO, BC_OVER };

static bc_buf_t *bc_get_impl(block_device_t *bdev, uint64_t blk, uint32_t bs,
                             int how) {
  if (!bc_args_ok(bdev, bs))
    return NULL;
  uint64_t nblocks = bdev->num_sectors * bdev->sector_size / bs;
  if (blk >= nblocks)
    return NULL;

  bc_buf_t *b = hash_get(bdev, blk);
  if (b) {
    b = bc_hit(b, bs);
    if (b && how == BC_ZERO)
      memset(b->data, 0, bs);
    return b;
  }

  bc_dev_t *d = dev_get(bdev);
  if (!d)
    return NULL;
  b = buf_alloc(bs);
  if (!b) {
    // Memoria agotada: la caché cede un cuarto (y baja su cota) y se reintenta.
    mutex_lock(&g_bc_lock);
    bc_heap_pressure_locked();
    mutex_unlock(&g_bc_lock);
    b = buf_alloc(bs);
    if (!b)
      return NULL;
  }
  if (how == BC_ZERO)
    memset(b->data, 0, bs);
  b->bdev = bdev;
  b->blk = blk;
  b->d = d;
  b->refs = 1;
  b->loading = how == BC_READ;

  mutex_lock(&g_bc_lock);
  bc_shrink_locked(bs);
  b->d = d = dev_get_locked(bdev);
  bc_buf_t *o = bc_insert_locked(b);
  if (!o)
    g_stats.misses++;
  int full = d->sync.owner != (struct task *)this_cpu_current_task() && g_bytes > g_limit && d->ndirty[0] + d->ndirty[1] >= g_stats.bufs / 2;
  mutex_unlock(&g_bc_lock);
  if (o) {
    bc_buf_free(b);
    o = bc_hit(o, bs);
    if (o && how == BC_ZERO)
      memset(o->data, 0, bs);
    return o;
  }
  if (how == BC_READ) {
    uint32_t ss = bdev->sector_size;
    int rc = bdev_read(bdev, blk * (uint64_t)(bs / ss), bs / ss, b->data);
    if (rc != 0) {
      LOG_ERR("[BCACHE] error leyendo %s bloque %llu", bdev->name,
              (unsigned long long)blk);
      // Fuera de la cache ya: quien aun lo espere lo soltara y se libera.
      mutex_lock(&g_bc_lock);
      bc_unhash_locked(b, 0);
      mutex_unlock(&g_bc_lock);
      b->err = 1;
    }
    __atomic_store_n(&b->loading, 0, __ATOMIC_SEQ_CST);
    wake_up_all(&g_bc_loadq);
    if (rc != 0) {
      bc_release_orphan(b);
      return NULL;
    }
  }
  // Cota superada porque casi todo lo que hay esta sucio: se escribe.
  if (full) {
    bc_sync_dev_ex(d, d->commit != NULL);
    mutex_lock(&g_bc_lock);
    bc_shrink_locked(0);
    mutex_unlock(&g_bc_lock);
  }
  return b;
}

bc_buf_t *bc_get(block_device_t *bdev, uint64_t blk, uint32_t bs) {
  return bc_get_impl(bdev, blk, bs, BC_READ);
}

bc_buf_t *bc_get_new(block_device_t *bdev, uint64_t blk, uint32_t bs) {
  return bc_get_impl(bdev, blk, bs, BC_ZERO);
}

bc_buf_t *bc_get_over(block_device_t *bdev, uint64_t blk, uint32_t bs) {
  return bc_get_impl(bdev, blk, bs, BC_OVER);
}

// Como bc_get pero solo si ya está en caché (NULL si no).
bc_buf_t *bc_get_cached(block_device_t *bdev, uint64_t blk, uint32_t bs) {
  if (!g_bc_inited || !bdev)
    return NULL;
  bc_buf_t *b = hash_get(bdev, blk);
  if (!b)
    return NULL;
  if (b->bs != bs || !bc_not_loading(b)) {
    // Si su lectura falla mientras tanto, lo libera quien quede el último.
    io_wait(&g_bc_loadq, bc_not_loading, b);
    if (b->err)
      bc_release_orphan(b);
    else if (b->bs == bs)
      return b;
    else
      bc_put(b);
    return NULL;
  }
  stat_hit();
  return b;
}

int bc_present(block_device_t *bdev, uint64_t blk) {
  if (!g_bc_inited || !bdev)
    return 0;
  uint32_t h = bc_hash(bdev, blk);
  unsigned long fl = spin_lock_irqsave(hlk(h));
  int r = hash_find_in(h, bdev, blk) != NULL;
  spin_unlock_irqrestore(hlk(h), fl);
  return r;
}

// Lecturas anticipadas en marcha.
#define RA_SLOTS 32
typedef struct {
  block_device_t *bdev; // NULL = libre
  uint64_t blk;
  uint32_t n;
} ra_slot_t;
static ra_slot_t g_ra[RA_SLOTS];
typedef struct {
  block_device_t *bdev;
  uint64_t blk;
  uint32_t n;
  ra_slot_t *got;
} ra_want_t;

// Se apunta si nadie esta leyendo nada de [blk, blk+n) (sin hueco, sigue sin apuntar).
static bool ra_try(void *arg) {
  ra_want_t *w = arg;
  ra_slot_t *hole = NULL;
  bool ok = true;
  if (w->got)
    return true;
  unsigned long fl = spin_lock_irqsave(&g_ra_lock);
  for (int i = 0; i < RA_SLOTS && ok; i++) {
    ra_slot_t *s = &g_ra[i];
    if (!s->bdev)
      hole = s;
    else if (s->bdev == w->bdev && s->blk < w->blk + w->n && w->blk < s->blk + s->n)
      ok = false;
  }
  if (ok && hole) {
    *hole = (ra_slot_t){w->bdev, w->blk, w->n};
    w->got = hole;
  }
  spin_unlock_irqrestore(&g_ra_lock, fl);
  return ok;
}

static ra_slot_t *ra_claim(block_device_t *bdev, uint64_t blk, uint32_t n) {
  ra_want_t w = {bdev, blk, n, NULL};
  if (!ra_try(&w)) {
    io_wait(&g_ra_wq, ra_try, &w);
  }
  return w.got;
}

static void ra_release(ra_slot_t *s) {
  if (!s)
    return;
  unsigned long fl = spin_lock_irqsave(&g_ra_lock);
  s->bdev = NULL;
  spin_unlock_irqrestore(&g_ra_lock, fl);
  wake_up_all(&g_ra_wq);
}

static int bc_readahead_do(block_device_t *bdev, bc_dev_t *d, uint64_t blk,
                           uint32_t n, uint32_t bs);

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
  bc_dev_t *d = dev_get(bdev);
  if (!d)
    return 0;
  uint64_t nblocks = bdev->num_sectors * bdev->sector_size / bs;
  // Varios procesos que arrancan a la vez piden los mismos trozos de las mismas
  // bibliotecas: el primero los lee y los demas esperan a ese viaje.
  ra_slot_t *slot = ra_claim(bdev, blk, count);
  uint32_t n = 0;
  while (n < count && blk + n < nblocks && !bc_present(bdev, blk + n))
    n++;
  int loaded = n ? bc_readahead_do(bdev, d, blk, n, bs) : 0;
  ra_release(slot);
  return loaded;
}

static int bc_readahead_do(block_device_t *bdev, bc_dev_t *d, uint64_t blk,
                           uint32_t n, uint32_t bs) {
  uint8_t *tmp = kmalloc_dirty((size_t)n * bs);
  if (!tmp) {
    mutex_lock(&g_bc_lock);
    bc_heap_pressure_locked();
    mutex_unlock(&g_bc_lock);
    tmp = kmalloc_dirty((size_t)n * bs);
    if (!tmp)
      return 0;
  }
  uint32_t ss = bdev->sector_size;
  if (bdev_read(bdev, blk * (uint64_t)(bs / ss), n * (bs / ss), tmp) != 0) {
    kfree(tmp);
    return 0;
  }
  uint32_t loaded = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (bc_present(bdev, blk + i))
      continue; // lo cargó otro entre tanto (y puede haberlo cambiado)
    bc_buf_t *b = buf_alloc(bs);
    if (!b)
      break;
    memcpy(b->data, tmp + (size_t)i * bs, bs);
    b->bdev = bdev;
    b->blk = blk + i;
    b->d = d;
    mutex_lock(&g_bc_lock);
    bc_shrink_locked(bs);
    b->d = dev_get_locked(bdev);
    bc_buf_t *o = bc_insert_locked(b);
    if (!o)
      g_stats.misses++;
    mutex_unlock(&g_bc_lock);
    if (o) {
      bc_put(o);
      bc_buf_free(b);
    } else {
      loaded++;
    }
  }
  kfree(tmp);
  return (int)loaded;
}

void *bc_data(bc_buf_t *b) { return b ? b->data : NULL; }
uint32_t bc_size(const bc_buf_t *b) { return b ? b->bs : 0; }
uint64_t bc_block_no(const bc_buf_t *b) { return b ? b->blk : 0; }

// ---------------------------------------------------------------------------
// Sucios
// ---------------------------------------------------------------------------
static void dl_del(bc_dev_t *d, bc_buf_t *b) {
  int k = b->datablk;
  if (b->dprev)
    b->dprev->dnext = b->dnext;
  else
    d->dirty[k] = b->dnext;
  if (b->dnext)
    b->dnext->dprev = b->dprev;
  else
    d->dtail[k] = b->dprev;
  b->dprev = b->dnext = NULL;
  d->ndirty[k]--;
}
static void dl_add(bc_dev_t *d, bc_buf_t *b, int k) {
  b->datablk = (uint8_t)k;
  b->dnext = NULL;
  b->dprev = d->dtail[k];
  if (b->dprev)
    b->dprev->dnext = b;
  else
    d->dirty[k] = b;
  d->dtail[k] = b;
  d->ndirty[k]++;
}

// Se llama tras cambiar el contenido. El volcado pone dirty = 0 ANTES de copiar:
// si aqui aun se ve sucio, la copia es posterior al cambio.
static void bc_dirty(bc_buf_t *b, int data) {
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (__atomic_load_n(&b->dirty, __ATOMIC_RELAXED) && b->datablk >= data)
    return;
  bc_dev_t *d = b->d;
  unsigned long fl = spin_lock_irqsave(&d->dl);
  // Lo que ya esta como datos sigue asi (un bloque nuevo se marca primero como
  // metadato, al ponerlo a cero, y luego como datos).
  if (!b->dirty) {
    dl_add(d, b, data);
    __atomic_store_n(&b->dirty, 1, __ATOMIC_SEQ_CST);
  } else if (data && !b->datablk) {
    dl_del(d, b);
    dl_add(d, b, 1);
  }
  spin_unlock_irqrestore(&d->dl, fl);
}

void bc_mark_dirty(bc_buf_t *b) {
  if (b)
    bc_dirty(b, 0);
}

// Datos de ficheros (data=ordered): en cada volcado salen antes que los
// metadatos (inodos, bitmaps, directorios), para que un corte no deje un inodo
// apuntando a bloques viejos.
void bc_mark_dirty_data(bc_buf_t *b) {
  if (b)
    bc_dirty(b, 1);
}

void bc_put(bc_buf_t *b) {
  if (b)
    __atomic_fetch_sub(&b->refs, 1, __ATOMIC_RELEASE);
}

uint32_t bc_dirty_meta(block_device_t *bdev) {
  bc_dev_t *d = dev_find(bdev);
  return d ? __atomic_load_n(&d->ndirty[0], __ATOMIC_RELAXED) : 0;
}

// Quien escribe mucho paga su parte: con mas de 1/4 de la cache en datos sucios
// de este disco (o 64 MiB) los vuelca el mismo. Sin fs->lock.
void bc_balance(block_device_t *bdev, uint32_t bs) {
  bc_dev_t *d = dev_find(bdev);
  if (!d)
    return;
  size_t lim = g_limit / 4 < (64u << 20) ? g_limit / 4 : (64u << 20);
  if ((size_t)__atomic_load_n(&d->ndirty[1], __ATOMIC_RELAXED) * bs > lim)
    bc_sync_data_dev(bdev);
}

// ---------------------------------------------------------------------------
// Volcado
// ---------------------------------------------------------------------------
static void bc_sort(bc_buf_t **a, uint32_t n) {
  // Shell sort por bloque: sin recursión ni memoria extra.
  for (uint32_t gap = n / 2; gap > 0; gap /= 2)
    for (uint32_t i = gap; i < n; i++) {
      bc_buf_t *t = a[i];
      uint32_t j = i;
      while (j >= gap && a[j - gap]->blk > t->blk) {
        a[j] = a[j - gap];
        j -= gap;
      }
      a[j] = t;
    }
}

// Saca de la lista `k` hasta `max` sucios, fijados y ya marcados como limpios.
static uint32_t dirty_take(bc_dev_t *d, int k, bc_buf_t **out, uint32_t max) {
  uint32_t n = 0;
  unsigned long fl = spin_lock_irqsave(&d->dl);
  while (n < max && d->dirty[k]) {
    bc_buf_t *b = d->dirty[k];
    __atomic_fetch_add(&b->refs, 1, __ATOMIC_ACQUIRE);
    dl_del(d, b);
    __atomic_store_n(&b->dirty, 0, __ATOMIC_SEQ_CST);
    out[n++] = b;
  }
  spin_unlock_irqrestore(&d->dl, fl);
  return n;
}

// Escribe los `n` búfers (ordenados por bloque), juntando los contiguos.
// `src`: de donde sale el contenido (los propios búfers o un retrato).
// Los que fallan vuelven a quedar sucios. 0 o -EIO.
static int bc_write_run(bc_dev_t *d, bc_buf_t **a, bc_buf_t **src, uint32_t n,
                        int k) {
  int rc = 0;
  uint8_t *tmp = NULL;
  uint32_t cap = 0, ss = d->bdev->sector_size;
  // Los metadatos con journal ya estan firmes en el log: no piden barrera.
  if (n && (k == 1 || !d->commit))
    d->unflushed = 1;
  for (uint32_t i = 0; i < n;) {
    uint32_t bs = a[i]->bs, run = 1;
    while (i + run < n && run < BC_RA_MAX && a[i + run]->bs == bs &&
           a[i + run]->blk == a[i]->blk + run)
      run++;
    // Siempre por una copia: el disco no debe ver un bloque a medio cambiar.
    if (run > cap || !tmp) {
      kfree(tmp);
      cap = run;
      tmp = kmalloc_dirty((size_t)run * BC_MAX_BS);
      if (!tmp && run > 1) {
        run = cap = 1;
        tmp = kmalloc_dirty(BC_MAX_BS);
      }
    }
    int w;
    if (tmp) {
      for (uint32_t j = 0; j < run; j++)
        memcpy(tmp + (size_t)j * bs, src[i + j]->data, bs);
      w = bdev_write(d->bdev, a[i]->blk * (uint64_t)(bs / ss), run * (bs / ss),
                     tmp);
    } else {
      run = 1;
      w = bdev_write(d->bdev, a[i]->blk * (uint64_t)(bs / ss), bs / ss,
                     src[i]->data);
    }
    if (w == 0) {
      __atomic_fetch_add(&g_stats.writes, run, __ATOMIC_RELAXED);
    } else {
      LOG_ERR("[BCACHE] error escribiendo %s bloques %llu..+%u", d->bdev->name,
              (unsigned long long)a[i]->blk, run);
      for (uint32_t j = 0; j < run; j++)
        bc_dirty(a[i + j], k);
      rc = -EIO;
    }
    i += run;
  }
  kfree(tmp);
  return rc;
}

static int dev_flush(bc_dev_t *d) {
  if (!d->unflushed)
    return 0;
  if (bdev_flush(d->bdev) != 0)
    return -EIO;
  d->unflushed = 0;
  return 0;
}

static int bc_sync_data_locked(bc_dev_t *d, bc_buf_t **arr) {
  int rc = 0;
  // Una pasada sobre lo que hay ahora: quien escribe sin parar no la alarga.
  for (uint32_t left = d->ndirty[1]; left && rc == 0;) {
    uint32_t n = dirty_take(d, 1, arr, left < BC_BATCH ? left : BC_BATCH);
    if (!n)
      break;
    bc_sort(arr, n);
    rc = bc_write_run(d, arr, arr, n, 1);
    for (uint32_t i = 0; i < n; i++)
      bc_put(arr[i]);
    left -= n;
  }
  return rc;
}

static bool fslock_mine(bc_dev_t *d) {
  return d->fslock && d->fslock->owner == (struct task *)this_cpu_current_task();
}

// Toma el cerrojo del FS para retratar sus metadatos entre dos operaciones.
// 1 = tomado aqui. 0 = ya era nuestro, o lo tiene quien nos espera a nosotros.
// -1 = no hay manera de cogerlo: no se retrata (saldria una operacion a medias).
static int fslock_take(bc_dev_t *d) {
  if (!d->fslock || fslock_mine(d))
    return 0;
  int rc = mutex_lock_unless(d->fslock, &d->fswait, 60000);
  if (rc < 0)
    LOG_ERR("[BCACHE] el cerrojo del FS no se suelta: volcado aplazado");
  return rc;
}

// Metadatos con journal: se retratan (con el FS quieto), se confirman como una
// transacción y se escriben en su sitio. Con ellos salen antes los datos que
// hayan entrado desde el último volcado.
static int bc_sync_meta_locked(bc_dev_t *d, bc_buf_t **arr) {
  uint32_t cap = d->commit && d->jmax < BC_BATCH ? d->jmax : BC_BATCH;
  bc_buf_t **snap = kmalloc(sizeof(*snap) * cap);
  bc_buf_t *sh = kzalloc(sizeof(*sh) * cap);
  bc_buf_t **darr = kmalloc(sizeof(*darr) * BC_BATCH);
  int rc = (snap && sh && darr) ? 0 : -ENOMEM;
  uint32_t left = UINT32_MAX;
  while (rc == 0) {
    int took = fslock_take(d);
    // Con quien escribe sin parar puede haber otra vez muchos datos: fuera antes.
    for (int i = 0; i < 4 && took > 0 && d->ndirty[1] > BC_BATCH && rc == 0; i++) {
      mutex_unlock(d->fslock);
      rc = bc_sync_data_locked(d, darr);
      took = fslock_take(d);
    }
    if (took < 0)
      rc = -EBUSY;
    if (d->ndirty[1] > BC_BATCH && rc == 0)
      rc = bc_sync_data_locked(d, darr);
    if (rc != 0) {
      if (took > 0)
        mutex_unlock(d->fslock);
      break;
    }
    if (d->fspre)
      d->fspre(d->fsarg);
    if (left == UINT32_MAX)
      left = d->ndirty[0];
    uint32_t nd = dirty_take(d, 1, darr, BC_BATCH);
    uint32_t n = dirty_take(d, 0, arr, left < cap ? left : cap);
    bc_sort(arr, n);
    uint32_t ns = 0;
    for (; ns < n; ns++) {
      uint8_t *c = kmalloc_dirty(arr[ns]->bs);
      if (!c)
        break;
      memcpy(c, arr[ns]->data, arr[ns]->bs);
      sh[ns] = *arr[ns];
      sh[ns].data = c;
      snap[ns] = &sh[ns];
    }
    if (took > 0)
      mutex_unlock(d->fslock);
    for (uint32_t i = ns; i < n; i++) { // sin memoria: para otra vuelta
      bc_dirty(arr[i], 0);
      bc_put(arr[i]);
    }
    if (ns < n && ns == 0)
      rc = -ENOMEM;
    if (nd) {
      bc_sort(darr, nd);
      if (bc_write_run(d, darr, darr, nd, 1) != 0)
        rc = -EIO;
      for (uint32_t i = 0; i < nd; i++)
        bc_put(darr[i]);
    }
    if (ns) {
      if (rc == 0 && d->commit) {
        rc = d->commit(d->jpriv, snap, ns); // hace sus barreras
        if (rc == -ENOSPC && !d->bad && (rc = d->ckpt(d->jpriv)) == 0)
          rc = d->commit(d->jpriv, snap, ns);
        if (rc == 0)
          d->unflushed = 0;
      } else if (rc == 0) {
        rc = dev_flush(d); // los datos antes que quien los apunta
      }
      if (rc == 0)
        rc = bc_write_run(d, arr, snap, ns, 0);
      else
        for (uint32_t i = 0; i < ns; i++)
          bc_dirty(arr[i], 0);
      if (rc != 0)
        d->bad = 1;
      for (uint32_t i = 0; i < ns; i++) {
        kfree(sh[i].data);
        bc_put(arr[i]);
      }
    }
    left -= n < left ? n : left;
    if (!left || !n)
      break;
  }
  if (rc == 0)
    d->bad = 0;
  kfree(snap);
  kfree(sh);
  kfree(darr);
  return rc;
}

static void sync_lock(bc_dev_t *d) {
  int mine = fslock_mine(d);
  if (mine) {
    __atomic_fetch_add(&d->fswait, 1, __ATOMIC_SEQ_CST);
    wake_up_all(&d->fslock->waiters);
  }
  mutex_lock(&d->sync);
  if (mine)
    __atomic_fetch_sub(&d->fswait, 1, __ATOMIC_SEQ_CST);
}

static int bc_sync_dev_ex(bc_dev_t *d, int data_only) {
  sync_lock(d);
  int rc = 0;
  if (d->bdev && (d->ndirty[1] || (!data_only && d->ndirty[0]))) {
    bc_buf_t **arr = kmalloc(sizeof(*arr) * BC_BATCH);
    if (!arr) {
      rc = -ENOMEM;
    } else {
      rc = bc_sync_data_locked(d, arr);
      if (!data_only && rc == 0)
        rc = bc_sync_meta_locked(d, arr);
      kfree(arr);
    }
  }
  if (!data_only && rc == 0)
    rc = dev_flush(d);
  mutex_unlock(&d->sync);
  return rc;
}

// Solo bloques de datos de ficheros. Lo usan sync(2) y el volcado periódico para
// adelantar el grueso.
int bc_sync_data_dev(block_device_t *bdev) {
  if (!g_bc_inited || !bdev)
    return -EINVAL;
  bc_dev_t *d = dev_find(bdev);
  return d ? bc_sync_dev_ex(d, 1) : 0;
}

int bc_sync_dev(block_device_t *bdev) {
  if (!g_bc_inited || !bdev)
    return -EINVAL;
  bc_dev_t *d = dev_find(bdev);
  if (!d)
    return bdev_flush(bdev) == 0 ? 0 : -EIO;
  return bc_sync_dev_ex(d, 0);
}

int bc_checkpoint(block_device_t *bdev) {
  bc_dev_t *d = dev_find(bdev);
  if (!d)
    return 0;
  sync_lock(d);
  int rc = !d->ckpt ? 0 : d->bad ? -EIO : d->ckpt(d->jpriv);
  mutex_unlock(&d->sync);
  return rc;
}

int bc_sync_all(void) {
  if (!g_bc_inited)
    return 0;
  int rc = 0;
  for (int i = 0; i < BC_MAX_DEV; i++) {
    bc_dev_t *d = &g_dev[i];
    if (__atomic_load_n(&d->bdev, __ATOMIC_ACQUIRE) &&
        (d->ndirty[0] || d->ndirty[1] || d->unflushed) &&
        bc_sync_dev_ex(d, 0) != 0)
      rc = -EIO;
  }
  return rc;
}

int bc_invalidate_dev(block_device_t *bdev) {
  if (!g_bc_inited || !bdev)
    return -EINVAL;
  int rc = bc_sync_dev(bdev);
  bc_dev_t *d = dev_find(bdev);
  if (!d)
    return rc;
  mutex_lock(&g_bc_lock);
  for (bc_buf_t *b = g_lru_head; b; b = b->next)
    if (b->d == d && __atomic_load_n(&b->refs, __ATOMIC_ACQUIRE) > 0) {
      mutex_unlock(&g_bc_lock);
      return -EBUSY;
    }
  if (rc == 0) {
    for (bc_buf_t *b = g_lru_head, *next; b; b = next) {
      next = b->next;
      if (b->d == d && bc_unhash_locked(b, 1))
        bc_buf_free(b);
    }
    if (d->nbufs == 0 && !d->commit && !d->fslock) {
      d->unflushed = 0;
      __atomic_store_n(&d->bdev, NULL, __ATOMIC_RELEASE);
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
// más antiguos). Lo llaman kswapd y el fallo de página sin memoria libre.
size_t bc_reclaim(size_t bytes) {
  if (!g_bc_inited)
    return 0;
  mutex_lock(&g_bc_lock);
  size_t freed = bc_evict_locked(bytes);
  mutex_unlock(&g_bc_lock);
  // Con la cache llena de buferes sucios no se libera nada: se escriben y se
  // reintenta una vez.
  if (freed < bytes / 2) {
    bc_sync_all();
    mutex_lock(&g_bc_lock);
    freed += bc_evict_locked(bytes - freed);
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
  out->hits = 0;
  for (int i = 0; i < MAX_CPUS; i++)
    out->hits += g_pcpu[i].hits;
  out->dirty = 0;
  for (int i = 0; i < BC_MAX_DEV; i++)
    out->dirty += g_dev[i].ndirty[0] + g_dev[i].ndirty[1];
}
