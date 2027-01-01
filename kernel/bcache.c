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
#define BC_HOME_BATCH 64u // bloques a su sitio por cada toma de d->sync
#define BC_HOME_NS 4000000000ull
#define BC_HOME_MAX 8192u // pendientes de su sitio antes de escribirlos ya

// Listas de sucios de un dispositivo:
//   DL_META     metadatos
//   DL_ORD      datos que un metadato sin confirmar hace visibles (bloques recien
//               asignados, el fichero que crece): salen ANTES que esa transaccion
//   DL_OVER + h datos que reescriben lo que ya habia, segun el inodo. Ninguna
//               transaccion los necesita: los espera solo el fsync de su fichero.
enum { DL_META, DL_ORD, DL_OVER, DL_NOVER = 64, DL_N = DL_OVER + DL_NOVER };
#define DL_ALL DL_N // en bc_sync_data_locked: todos los datos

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
  uint8_t datablk; // en que lista de sucios va (DL_*)
  uint8_t loading; // la lectura del disco sigue en curso
  uint8_t err;     // la lectura fallo: el buffer ya no esta en la cache
  uint8_t home;    // confirmado en el log y pendiente de ir a su sitio
  uint8_t acc;     // usado desde la ultima mirada: no es candidato a salir
  uint8_t *data;
  bc_dev_t *d;
  struct bc_buf *hnext;
  struct bc_buf *prev, *next;   // orden de expulsion: head = más reciente
  struct bc_buf *dprev, *dnext; // lista de sucios
  struct bc_buf *homep, *homen; // lista de pendientes de su sitio
};

struct bc_dev {
  block_device_t *bdev; // NULL = libre
  mutex_t sync;
  spinlock_t dl;
  bc_buf_t *dirty[DL_N], *dtail[DL_N]; // el mas antiguo delante
  uint32_t ndirty[DL_N];
  uint32_t ndata; // suma de las listas de datos
  uint32_t over_cur; // por que lista DL_OVER va el volcado (con `dl`)
  uint64_t wrote; // bloques de datos escritos (con `sync`)
  volatile int urgent; // alguien espera `sync` para un fsync: los volcados ceden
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
  bc_old_fn old;
  // Confirmados en el log que aun no se han escrito en su sitio (con `dl`). No
  // salen de la cache. Lo que hay en memoria es lo confirmado solo si no estan
  // sucios y se tiene fslock.
  bc_buf_t *home;
  uint32_t nhome;
  uint64_t home_cur; // por que bloque va bc_home_writeback
  uint64_t home_t; // cuando dejo de estar vacia (ns)
  int log_full;    // al log le queda poco sitio
  void *jpriv;
  int fsidle; // quien tiene fslock esta entre dos operaciones (bc_fs_idle)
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

static int bc_home_checkpoint(bc_dev_t *d);
static int bc_home_old(bc_dev_t *d);

void bc_set_journal(block_device_t *bdev, bc_commit_fn commit, bc_ckpt_fn ckpt,
                    bc_old_fn old, void *priv) {
  bc_dev_t *d = dev_get(bdev);
  if (!d)
    return;
  // Quien llama tiene fs->lock: que un volcado en curso no lo espere.
  __atomic_fetch_add(&d->fswait, 1, __ATOMIC_SEQ_CST);
  if (d->fslock)
    wake_up_all(&d->fslock->waiters);
  mutex_lock(&d->sync);
  __atomic_fetch_sub(&d->fswait, 1, __ATOMIC_SEQ_CST);
  if (d->nhome && bc_home_checkpoint(d) != 0)
    LOG_ERR("[BCACHE] %s: se cierra el journal con bloques sin escribir",
            bdev->name);
  d->log_full = 0;
  d->commit = commit;
  d->ckpt = ckpt;
  d->old = old;
  d->jpriv = priv;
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
               __atomic_load_n(&b->home, __ATOMIC_ACQUIRE) ||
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
    if (b->acc || b->refs || b->dirty || b->home || b->loading) {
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

static int bc_sync_dev_ex(bc_dev_t *d, int data, int meta, int bg);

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
  int full = d->sync.owner != (struct task *)this_cpu_current_task() && g_bytes > g_limit && d->ndirty[DL_META] + d->ndata >= g_stats.bufs / 2;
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
    bc_sync_dev_ex(d, DL_ALL, d->commit == NULL, 0);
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
  d->ndata -= k != DL_META;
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
  d->ndata += k != DL_META;
}

// Se llama tras cambiar el contenido. El volcado pone dirty = 0 ANTES de copiar:
// si aqui aun se ve sucio, la copia es posterior al cambio.
static void bc_dirty(bc_buf_t *b, int k) {
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  int cur = __atomic_load_n(&b->datablk, __ATOMIC_RELAXED);
  if (__atomic_load_n(&b->dirty, __ATOMIC_RELAXED) && (cur == k || cur == DL_ORD))
    return;
  bc_dev_t *d = b->d;
  unsigned long fl = spin_lock_irqsave(&d->dl);
  if (!b->dirty) {
    dl_add(d, b, k);
    __atomic_store_n(&b->dirty, 1, __ATOMIC_SEQ_CST);
  } else if (b->datablk != k && b->datablk != DL_ORD) {
    // Un bloque nuevo se marca primero como metadato, al ponerlo a cero, y luego
    // como datos; uno de datos liberado puede volver como metadato. Con dos usos
    // a la vez va a la lista que sale antes de cualquier transaccion.
    dl_del(d, b);
    dl_add(d, b, DL_ORD);
  }
  spin_unlock_irqrestore(&d->dl, fl);
}

void bc_mark_dirty(bc_buf_t *b) {
  if (b)
    bc_dirty(b, DL_META);
}

// Datos de ficheros (data=ordered): en cada volcado salen antes que los
// metadatos (inodos, bitmaps, directorios), para que un corte no deje un inodo
// apuntando a bloques viejos.
void bc_mark_dirty_data(bc_buf_t *b) {
  if (b)
    bc_dirty(b, DL_ORD);
}

void bc_mark_dirty_over(bc_buf_t *b, uint32_t ino) {
  if (b)
    bc_dirty(b, DL_OVER + (int)(ino % DL_NOVER));
}

void bc_put(bc_buf_t *b) {
  if (b)
    __atomic_fetch_sub(&b->refs, 1, __ATOMIC_RELEASE);
}

uint32_t bc_dirty_meta(block_device_t *bdev) {
  bc_dev_t *d = dev_find(bdev);
  return d ? __atomic_load_n(&d->ndirty[DL_META], __ATOMIC_RELAXED) : 0;
}
uint32_t bc_dirty_ordered(block_device_t *bdev) {
  bc_dev_t *d = dev_find(bdev);
  return d ? __atomic_load_n(&d->ndirty[DL_ORD], __ATOMIC_RELAXED) : 0;
}

// Quien escribe mucho paga su parte: con mas de 1/4 de la cache en datos sucios
// de este disco (o 64 MiB) los vuelca el mismo. Sin fs->lock.
void bc_balance(block_device_t *bdev, uint32_t bs) {
  bc_dev_t *d = dev_find(bdev);
  if (!d)
    return;
  size_t lim = g_limit / 4 < (64u << 20) ? g_limit / 4 : (64u << 20);
  if ((size_t)__atomic_load_n(&d->ndata, __ATOMIC_RELAXED) * bs > lim)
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

// Saca de la lista `k` (DL_ALL: de todas las de datos) hasta `max` sucios, fijados y
// ya marcados como limpios.
static uint32_t dirty_take(bc_dev_t *d, int k, bc_buf_t **out, uint32_t max) {
  uint32_t n = 0;
  int i = k == DL_ALL ? DL_ORD : k, tries = k == DL_ALL ? DL_NOVER : 0;
  unsigned long fl = spin_lock_irqsave(&d->dl);
  while (n < max) {
    bc_buf_t *b = d->dirty[i];
    if (!b) {
      if (!tries--)
        break;
      // Por turnos: si el volcado cede a medias, la proxima vez sigue por otra lista.
      i = DL_OVER + d->over_cur++ % DL_NOVER;
      continue;
    }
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
// Los que fallan vuelven a quedar sucios. 0 o -EIO. Con `done`, para en cuanto un
// fsync espera el turno (tras escribir algo) y dice por donde iba.
static int bc_write_run(bc_dev_t *d, bc_buf_t **a, bc_buf_t **src, uint32_t n,
                        int data, uint32_t *done) {
  int rc = 0;
  uint8_t *tmp = NULL;
  uint32_t cap = 0, ss = d->bdev->sector_size;
  // Los metadatos con journal ya estan firmes en el log: no piden barrera.
  if (n && (data || !d->commit))
    d->unflushed = 1;
  uint32_t i = 0;
  while (i < n) {
    if (done && i && __atomic_load_n(&d->urgent, __ATOMIC_RELAXED))
      break;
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
        bc_dirty(a[i + j], data ? a[i + j]->datablk : DL_META);
      rc = -EIO;
    }
    i += run;
  }
  if (done)
    *done = i;
  kfree(tmp);
  return rc;
}

// Lista de pendientes de su sitio (con d->dl).
static void home_add(bc_dev_t *d, bc_buf_t *b) {
  if (b->home)
    return;
  b->homep = NULL;
  b->homen = d->home;
  if (d->home)
    d->home->homep = b;
  else
    d->home_t = ktime_ns();
  d->home = b;
  d->nhome++;
  __atomic_store_n(&b->home, 1, __ATOMIC_SEQ_CST);
}
static void home_del(bc_dev_t *d, bc_buf_t *b) {
  if (!b->home)
    return;
  if (b->homep)
    b->homep->homen = b->homen;
  else
    d->home = b->homen;
  if (b->homen)
    b->homen->homep = b->homep;
  b->homep = b->homen = NULL;
  d->nhome--;
  __atomic_store_n(&b->home, 0, __ATOMIC_SEQ_CST);
}
static void home_mark(bc_dev_t *d, bc_buf_t **a, uint32_t n, int on) {
  unsigned long fl = spin_lock_irqsave(&d->dl);
  for (uint32_t i = 0; i < n; i++)
    if (on)
      home_add(d, a[i]);
    else
      home_del(d, a[i]);
  spin_unlock_irqrestore(&d->dl, fl);
}

static int dev_flush(bc_dev_t *d) {
  if (!d->unflushed)
    return 0;
  if (bdev_flush(d->bdev) != 0)
    return -EIO;
  d->unflushed = 0;
  return 0;
}

// Escribe los datos de la lista `k` (o DL_ALL). `bg`: cede ante un fsync; devuelve 1
// si queda algo por eso.
static int bc_sync_data_locked(bc_dev_t *d, bc_buf_t **arr, int k, int bg) {
  int rc = 0;
  // Una pasada sobre lo que hay ahora: quien escribe sin parar no la alarga.
  for (uint32_t left = k == DL_ALL ? d->ndata : d->ndirty[k]; left && rc == 0;) {
    uint32_t n = dirty_take(d, k, arr, left < BC_BATCH ? left : BC_BATCH);
    if (!n)
      break;
    uint32_t done = n;
    bc_sort(arr, n);
    rc = bc_write_run(d, arr, arr, n, 1, bg ? &done : NULL);
    d->wrote += done;
    for (uint32_t i = done; i < n; i++)
      bc_dirty(arr[i], arr[i]->datablk);
    for (uint32_t i = 0; i < n; i++)
      bc_put(arr[i]);
    if (done < n && rc == 0)
      return 1;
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

// Metadatos con journal: se retratan TODOS a la vez (con el FS quieto entre dos
// operaciones) y se confirman en UNA transaccion. Repartirlos en varias dejaria
// reproducir un estado a medias tras un corte (un directorio sin su descriptor de
// grupo, p. ej.); quien los ensucia cuida de que quepan (ext2_begin_write). A su
// sitio van mas tarde y juntos (lista `home`): hacerlo en cada volcado eran cientos de
// escrituras sueltas cada 5 s, y en un disco duro cada una cuesta ~5 ms. Con poco
// sitio en el log van en el momento. Con ellos salen antes los datos que hayan
// entrado desde el último volcado. Sin journal van por tandas.
static int bc_sync_meta_locked(bc_dev_t *d) {
  bc_buf_t **arr = NULL, **snap = NULL, *sh = NULL;
  bc_buf_t **darr = kmalloc(sizeof(*darr) * BC_BATCH);
  int rc = darr ? 0 : -ENOMEM;
  uint32_t left = UINT32_MAX, cap = 0;
  while (rc == 0) {
    // Con el log casi lleno, lo confirmado va a su sitio y el log se vacia ANTES de
    // retratar (despues, lo retratado ya no figura sucio y saldria sin confirmar).
    if (d->commit && d->log_full > 1 && d->nhome &&
        (rc = bc_home_checkpoint(d)) != 0)
      break;
    int took = fslock_take(d);
    // Con quien escribe sin parar puede haber otra vez muchos datos: fuera antes.
    for (int i = 0; i < 4 && took > 0 && d->ndirty[DL_ORD] > BC_BATCH && rc == 0; i++) {
      mutex_unlock(d->fslock);
      rc = bc_sync_data_locked(d, darr, DL_ORD, 0);
      took = fslock_take(d);
    }
    if (took < 0)
      rc = -EBUSY;
    if (d->ndirty[DL_ORD] > BC_BATCH && rc == 0)
      rc = bc_sync_data_locked(d, darr, DL_ORD, 0);
    if (rc == 0 && d->fspre)
      d->fspre(d->fsarg);
    uint32_t want = d->ndirty[DL_META];
    if (left == UINT32_MAX)
      left = want;
    if (!d->commit)
      want = left < BC_BATCH ? left : BC_BATCH;
    if (rc == 0 && want > cap) {
      kfree(arr);
      kfree(snap);
      kfree(sh);
      cap = want < 256 ? 256 : want;
      arr = kmalloc(sizeof(*arr) * cap);
      snap = kmalloc(sizeof(*snap) * cap);
      sh = kmalloc(sizeof(*sh) * cap);
      if (!arr || !snap || !sh)
        rc = -ENOMEM;
    }
    if (rc != 0) {
      if (took > 0)
        mutex_unlock(d->fslock);
      break;
    }
    uint32_t nd = dirty_take(d, DL_ORD, darr, BC_BATCH);
    uint32_t n = want ? dirty_take(d, DL_META, arr, want) : 0;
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
    // Sin memoria para retratar el resto no se parte: se escribe lo de verdad, sin
    // soltar el cerrojo del FS hasta acabar.
    int live = ns < n;
    for (uint32_t i = ns; i < n; i++)
      snap[i] = arr[i];
    if (took > 0 && !live)
      mutex_unlock(d->fslock);
    if (nd) {
      bc_sort(darr, nd);
      if (bc_write_run(d, darr, darr, nd, 1, NULL) != 0)
        rc = -EIO;
      for (uint32_t i = 0; i < nd; i++)
        bc_put(darr[i]);
    }
    if (n) {
      if (rc == 0 && d->commit) {
        rc = d->commit(d->jpriv, snap, n); // hace sus barreras
        if (rc == -ENOSPC) {
          // La unica copia firme de lo que este en `home` es la del log, tambien la
          // de los bloques de esta tanda: a su sitio antes de vaciarlo.
          if ((rc = bc_home_old(d)) == 0 && (rc = d->ckpt(d->jpriv)) == 0)
            rc = d->commit(d->jpriv, snap, n);
        }
        if (rc >= 0) {
          d->log_full = rc;
          rc = 0;
          d->unflushed = 0;
        }
      } else if (rc == 0) {
        rc = dev_flush(d); // los datos antes que quien los apunta
      }
      if (rc == 0 && d->commit && d->log_full < 2) {
        home_mark(d, arr, n, 1);
      } else if (rc == 0) {
        home_mark(d, arr, n, 0);
        rc = bc_write_run(d, arr, snap, n, 0, NULL);
        if (rc != 0 && d->commit)
          home_mark(d, arr, n, 1);
      } else
        for (uint32_t i = 0; i < n; i++)
          bc_dirty(arr[i], DL_META);
      for (uint32_t i = 0; i < n; i++) {
        if (i < ns)
          kfree(sh[i].data);
        bc_put(arr[i]);
      }
    }
    if (took > 0 && live)
      mutex_unlock(d->fslock);
    left -= n < left ? n : left;
    if (!left || !n || d->commit)
      break;
  }
  kfree(arr);
  kfree(snap);
  kfree(sh);
  kfree(darr);
  return rc;
}

// Quien tiene el cerrojo del FS avisa de que esta entre dos operaciones: entonces (y
// solo entonces) puede volcar los metadatos. Devuelve lo que habia.
int bc_fs_idle(block_device_t *bdev, int on) {
  bc_dev_t *d = dev_find(bdev);
  if (!d)
    return 0;
  int old = d->fsidle;
  d->fsidle = on;
  return old;
}

// -EBUSY: tenemos el cerrojo del FS a mitad de una operacion (una reserva de memoria,
// un fallo de pagina): ni se retrata ni se espera, que podria ser a quien nos espera.
static int sync_lock(bc_dev_t *d) {
  int mine = fslock_mine(d);
  if (mine && d->commit && !d->fsidle)
    return -EBUSY;
  if (mine) {
    __atomic_fetch_add(&d->fswait, 1, __ATOMIC_SEQ_CST);
    wake_up_all(&d->fslock->waiters);
  }
  mutex_lock(&d->sync);
  if (mine)
    __atomic_fetch_sub(&d->fswait, 1, __ATOMIC_SEQ_CST);
  return 0;
}

// `data`: que datos se escriben (DL_ALL, o la lista de un inodo). `meta`: tambien se
// confirman los metadatos, con los datos ordenados que necesiten, y se pone la barrera.
// `bg`: nadie espera por esto en particular; suelta el turno cuando llega un fsync.
static int bc_sync_dev_ex(bc_dev_t *d, int data, int meta, int bg) {
  bc_buf_t **arr = NULL;
  int rc;
  if (data) {
    arr = kmalloc(sizeof(*arr) * BC_BATCH);
    if (!arr)
      return -ENOMEM;
  }
  // Cediendo el turno se vuelve a empezar, pero no mas bloques de los que habia.
  uint32_t left = data == DL_ALL ? d->ndata : d->ndirty[data];
  if (!bg)
    __atomic_fetch_add(&d->urgent, 1, __ATOMIC_SEQ_CST);
  for (;;) {
    rc = sync_lock(d);
    if (!bg)
      __atomic_fetch_sub(&d->urgent, 1, __ATOMIC_SEQ_CST);
    if (rc != 0) {
      kfree(arr);
      return rc;
    }
    if (!d->bdev || !data)
      break;
    uint64_t w0 = d->wrote;
    rc = bc_sync_data_locked(d, arr, data, bg);
    if (rc != 1)
      break;
    uint64_t w = d->wrote - w0;
    rc = 0;
    if (w >= left)
      break;
    left -= (uint32_t)w;
    mutex_unlock(&d->sync);
  }
  if (d->bdev && meta && rc == 0) {
    if (d->ndirty[DL_META] || d->ndirty[DL_ORD])
      rc = bc_sync_meta_locked(d);
    if (rc == 0)
      rc = dev_flush(d);
    if (rc == 0 && d->nhome && d->log_full > 1)
      bc_home_checkpoint(d); // si falla se reintenta; lo confirmado ya esta a salvo
  }
  mutex_unlock(&d->sync);
  kfree(arr);
  return rc;
}

// Escribe en su sitio lo de `home` que no tenga cambios sin confirmar (d->sync).
// Al volver con 0, lo que quede en la lista estaba sucio en ese momento.
// `max` != 0: solo una tanda de `max` bloques, siguiendo por donde iba el disco
// (d->home_cur); devuelve cuantos.
static int bc_home_write(bc_dev_t *d, uint32_t max) {
  uint32_t cap = max && d->nhome > BC_BATCH ? d->nhome : BC_BATCH;
  bc_buf_t **a = kmalloc(sizeof(*a) * cap);
  bc_buf_t **snap = kmalloc(sizeof(*snap) * BC_BATCH);
  bc_buf_t *sh = kzalloc(sizeof(*sh) * BC_BATCH);
  int rc = a && snap && sh ? 0 : -ENOMEM;
  while (rc == 0) {
    int took = fslock_take(d);
    if (took < 0) {
      rc = -EBUSY;
      break;
    }
    uint32_t n = 0, ns = 0;
    unsigned long fl = spin_lock_irqsave(&d->dl);
    for (bc_buf_t *b = d->home, *nx; b && n < cap; b = nx) {
      nx = b->homen;
      if (b->dirty)
        continue;
      __atomic_fetch_add(&b->refs, 1, __ATOMIC_ACQUIRE);
      if (!max)
        home_del(d, b);
      a[n++] = b;
    }
    spin_unlock_irqrestore(&d->dl, fl);
    bc_sort(a, n);
    if (max) { // los `max` siguientes al ultimo escrito; los demas se quedan
      uint32_t from = 0, keep = 0;
      while (from < n && a[from]->blk < d->home_cur)
        from++;
      if (from == n)
        from = 0;
      for (uint32_t i = 0; i < n; i++)
        if (i >= from && i - from < max)
          a[keep++] = a[i];
        else
          bc_put(a[i]);
      n = keep;
      home_mark(d, a, n, 0);
      if (n)
        d->home_cur = a[n - 1]->blk + 1;
    }
    for (; ns < n; ns++) {
      uint8_t *c = kmalloc_dirty(a[ns]->bs);
      if (!c)
        break;
      memcpy(c, a[ns]->data, a[ns]->bs);
      sh[ns] = *a[ns];
      sh[ns].data = c;
      snap[ns] = &sh[ns];
    }
    if (took > 0)
      mutex_unlock(d->fslock);
    if (ns < n) {
      home_mark(d, a + ns, n - ns, 1);
      if (!ns)
        rc = -ENOMEM;
    }
    uint32_t done = ns;
    if (ns && (rc = bc_write_run(d, a, snap, ns, 0, max ? &done : NULL)) != 0) {
      home_mark(d, a, ns, 1);
    } else if (done < ns) { // espera un fsync: el resto, en la siguiente
      home_mark(d, a + done, ns - done, 1);
      d->home_cur = a[done]->blk;
    }
    for (uint32_t i = 0; i < ns; i++)
      kfree(sh[i].data);
    for (uint32_t i = 0; i < n; i++)
      bc_put(a[i]);
    if (max && rc == 0) {
      rc = (int)done;
      break;
    }
    if (!n)
      break;
  }
  kfree(a);
  kfree(snap);
  kfree(sh);
  return rc;
}

// Lleva a su sitio lo que quede en `home` tal como se confirmo, leyendolo del log: lo
// que hay en memoria puede tener cambios sin confirmar (d->sync).
static int bc_home_old(bc_dev_t *d) {
  uint8_t *p = d->nhome ? kmalloc_dirty(BC_MAX_BS) : NULL;
  if (d->nhome && !p)
    return -ENOMEM;
  int rc = 0;
  while (rc == 0) {
    unsigned long fl = spin_lock_irqsave(&d->dl);
    bc_buf_t *b = d->home;
    if (b)
      __atomic_fetch_add(&b->refs, 1, __ATOMIC_ACQUIRE);
    spin_unlock_irqrestore(&d->dl, fl);
    if (!b)
      break;
    uint32_t n = b->bs / d->bdev->sector_size;
    if (d->old(d->jpriv, (uint32_t)b->blk, p) != 0 ||
        bdev_write(d->bdev, b->blk * (uint64_t)n, n, p) != 0)
      rc = -EIO;
    else
      home_mark(d, &b, 1, 0);
    bc_put(b);
  }
  kfree(p);
  if (rc != 0)
    LOG_ERR("[BCACHE] %s: %u bloques siguen solo en el log: no se vacia",
            d->bdev->name, d->nhome);
  return rc;
}

// Todo a su sitio y log vacio (d->sync). Lo que tenga cambios sin confirmar va como
// estaba al confirmarlo.
static int bc_home_checkpoint(bc_dev_t *d) {
  int rc = 0;
  if (d->nhome) {
    rc = bc_home_write(d, 0);
    if (rc == 0)
      rc = bc_home_old(d);
  }
  if (rc == 0)
    rc = !d->ckpt ? 0 : d->ckpt(d->jpriv);
  if (rc == 0)
    d->log_full = 0;
  return rc;
}

// Del hilo de volcado: a su sitio lo que lleve `age_ns` esperando, o ya si es mucho o
// al log le queda poco sitio (asi no le toca vaciarlo a un fsync).
void bc_home_writeback(block_device_t *bdev, uint64_t age_ns) {
  bc_dev_t *d = dev_find(bdev);
  if (!d || !d->nhome)
    return;
  int tight = d->log_full;
  if (!tight && ktime_ns() - d->home_t < age_ns && d->nhome < BC_HOME_MAX &&
      (size_t)d->nhome * BC_MAX_BS < g_limit / 8)
    return;
  // Por tandas, sin cerrojos entre medias: un fsync o quien lea pasan antes.
  // Como mucho BC_HOME_NS seguidos; el resto, en la siguiente llamada.
  uint64_t t0 = ktime_ns();
  for (uint32_t left = d->nhome; left && d->nhome;) {
    if (ktime_ns() - t0 > BC_HOME_NS)
      return;
    bdev_bg_gate(bdev);
    if (sync_lock(d) != 0)
      break;
    int n = d->commit ? bc_home_write(d, BC_HOME_BATCH) : 0;
    mutex_unlock(&d->sync);
    if (n <= 0)
      break;
    left -= (uint32_t)n < left ? (uint32_t)n : left;
  }
  d->home_t = ktime_ns(); // lo que quede se ensucio entretanto: a la siguiente
  d->home_cur = 0;
  // Casi todo en su sitio: vaciar el log cuesta poco ahora, y asi no se llena.
  if (tight || d->nhome <= BC_HOME_BATCH)
    bc_checkpoint(bdev);
}

// Solo bloques de datos de ficheros. Lo usan sync(2) y el volcado periódico para
// adelantar el grueso.
int bc_sync_data_dev(block_device_t *bdev) {
  if (!g_bc_inited || !bdev)
    return -EINVAL;
  bc_dev_t *d = dev_find(bdev);
  return d ? bc_sync_dev_ex(d, DL_ALL, 0, 1) : 0;
}

// Solo los datos que tendria que esperar el siguiente fsync, sea de quien sea.
int bc_sync_ordered_dev(block_device_t *bdev) {
  bc_dev_t *d = g_bc_inited && bdev ? dev_find(bdev) : NULL;
  return d ? bc_sync_dev_ex(d, DL_ORD, 0, 1) : 0;
}

// Confirma los metadatos de ahora mismo (y los datos que hacen visibles).
int bc_commit_dev(block_device_t *bdev) {
  bc_dev_t *d = g_bc_inited && bdev ? dev_find(bdev) : NULL;
  return d ? bc_sync_dev_ex(d, 0, 1, 0) : bc_sync_dev(bdev);
}

int bc_sync_ino(block_device_t *bdev, uint32_t ino) {
  bc_dev_t *d = g_bc_inited && bdev ? dev_find(bdev) : NULL;
  return d ? bc_sync_dev_ex(d, DL_OVER + (int)(ino % DL_NOVER), 1, 0)
           : bc_sync_dev(bdev);
}

int bc_sync_dev(block_device_t *bdev) {
  if (!g_bc_inited || !bdev)
    return -EINVAL;
  bc_dev_t *d = dev_find(bdev);
  if (!d)
    return bdev_flush(bdev) == 0 ? 0 : -EIO;
  return bc_sync_dev_ex(d, DL_ALL, 1, 0);
}

int bc_checkpoint(block_device_t *bdev) {
  bc_dev_t *d = dev_find(bdev);
  if (!d)
    return 0;
  int rc = sync_lock(d);
  if (rc != 0)
    return rc;
  rc = bc_home_checkpoint(d);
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
        (d->ndirty[DL_META] || d->ndata || d->unflushed) &&
        bc_sync_dev_ex(d, DL_ALL, 1, 1) != 0)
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
  if (rc == 0 && d->nhome)
    rc = bc_checkpoint(bdev);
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
    // Los pendientes de su sitio no salen: escribirlos, salvo a mitad de una
    // operacion de este mismo FS (lo que hay en memoria puede estar a medias).
    for (int i = 0; i < BC_MAX_DEV; i++) {
      bc_dev_t *d = &g_dev[i];
      if (!d->nhome || fslock_mine(d) ||
          d->sync.owner == (struct task *)this_cpu_current_task())
        continue;
      if (sync_lock(d) != 0)
        continue;
      bc_home_write(d, 0);
      mutex_unlock(&d->sync);
    }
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
    out->dirty += g_dev[i].ndirty[DL_META] + g_dev[i].ndata;
}
