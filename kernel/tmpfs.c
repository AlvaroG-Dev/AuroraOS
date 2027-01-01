// kernel/tmpfs.c
//
// tmpfs: sistema de ficheros en RAM, escribible, con cota de bytes.
// Pensado para /tmp, /var, /run. VFS puro: no toca block layer, ni
// AHCI, ni FAT32. Vive enteramente en kmalloc.
//
// Modelo de datos:
//   - Los datos de un fichero son paginas sueltas que se piden al escribirlas;
//     los huecos no ocupan. Cota global de paginas por FS.
//   - Los hijos de cada directorio van en una lista doble (los mas nuevos
//     delante) y en una tabla hash por instancia con clave (padre, nombre):
//     buscar, crear y borrar no dependen de cuantos haya.
//   - fs->lock protege el arbol; n->dlock, los datos y tamano de un fichero.
//     Orden: fs->lock y despues dlock.
//
// Refcounts:
//   nlink:     1 mientras el nodo esta enlazado en un directorio.
//              0 tras unlink. El nodo se libera cuando nlink == 0 Y
//              vfs_refs == 0.
//   vfs_refs:  numero de vfs_node_t vivos que envuelven este nodo.
//              Se incrementa en tmpfs_wrap, se decrementa en close.

#include "tmpfs.h"

#include "heap.h"
#include "klog.h"
#include "mutex.h"
#include "paging.h"
#include "pmm.h"
#include "process.h"
#include "rtc.h"
#include "string.h"
#include "uaccess.h"
#include "vfs.h"

#include <stddef.h>

// ---------------------------------------------------------------------------
// Estructuras
// ---------------------------------------------------------------------------
typedef struct tmpfs_node {
  char name[VFS_NAME_MAX];
  uint32_t mode; // S_IF* | perms
  uint32_t uid;
  uint32_t gid;
  uint64_t size; // solo files/symlinks
  int64_t mtime;
  uint32_t inode;
  uint32_t hash; // de (parent, name)
  uint16_t name_len;

  int nlink; // nombres que tiene
  int vfs_refs;
  mutex_t dlock;

  // symlinks: data = target sin NUL (kmalloc contiguo), capacity = su longitud.
  // ficheros: data = tabla de punteros a paginas de 4 KB (uint8_t **) tomadas
  //           del PMM (NULL = hueco, se lee a cero), tab_cap = entradas,
  //           npages = paginas reales. Lo que hay en una pagina mas alla de
  //           size esta siempre a cero.
  uint8_t *data;
  size_t capacity;
  size_t tab_cap;
  size_t npages;
  int mapped; // alguna pagina se ha entregado a un mmap(MAP_SHARED): no liberarlas al truncar

  struct tmpfs_fs *fs;
  struct tmpfs_node *parent;
  struct tmpfs_node *children_head;
  // readdir por indice: ultimo hijo devuelto, para no recorrer la lista
  // desde el principio en cada entrada.
  struct tmpfs_node *rd_node;
  uint64_t rd_index;
  // getdents: `cookie` es la posicion de cada hijo (la lista va de mayor a
  // menor); en it_pos se quedo la ultima lectura y le toca a it_node.
  uint64_t cookie, next_cookie;
  struct tmpfs_node *it_node;
  uint64_t it_pos;
  struct tmpfs_node *sibling_next, *sibling_prev;
  struct tmpfs_node *hnext;
  // Enlace duro: este nodo es solo otro nombre de `real`, que es quien tiene
  // los datos. El primer nombre de un fichero y el fichero son el mismo nodo.
  struct tmpfs_node *real;
} tmpfs_node_t;
static inline tmpfs_node_t *node_of(tmpfs_node_t *c) {
  return c->real ? c->real : c;
}

typedef struct tmpfs_fs {
  mutex_t lock;
  tmpfs_node_t *root;
  size_t max_bytes;
  size_t used_bytes; // atomico
  uint32_t next_inode;
  tmpfs_node_t **ht;
  size_t ht_size; // potencia de 2
  size_t ht_count;
} tmpfs_fs_t;

// Forward declarations: wrap_locked() (mas arriba) referencia estas
// tablas que se definen al final del fichero.
static vfs_ops_t tmpfs_file_ops;
static vfs_ops_t tmpfs_dir_ops;

// ---------------------------------------------------------------------------
// Helpers (requieren fs->lock cogido)
// ---------------------------------------------------------------------------
static uint32_t name_hash(const tmpfs_node_t *dir, const char *s, size_t n) {
  uint64_t h = (uint64_t)(uintptr_t)dir * 0x9E3779B97F4A7C15ULL;
  while (n >= 8) {
    h = (h ^ *(const uint64_t *)(const void *)s) * 0x9E3779B97F4A7C15ULL;
    h ^= h >> 29;
    s += 8;
    n -= 8;
  }
  while (n--)
    h = (h ^ (uint8_t)*s++) * 0x100000001B3ULL;
  return (uint32_t)(h ^ (h >> 32));
}

static tmpfs_node_t *lookup_child_n(tmpfs_node_t *dir, const char *name,
                                    size_t n) {
  tmpfs_fs_t *fs = dir->fs;
  if (!dir->children_head)
    return NULL;
  uint32_t h = name_hash(dir, name, n);
  for (tmpfs_node_t *c = fs->ht[h & (fs->ht_size - 1)]; c; c = c->hnext)
    if (c->hash == h && c->parent == dir && c->name_len == n &&
        memcmp(c->name, name, n) == 0)
      return c;
  return NULL;
}
static tmpfs_node_t *lookup_child_locked(tmpfs_node_t *dir, const char *name) {
  return lookup_child_n(dir, name, strlen(name));
}

// Con mas nodos que cubos, el doble de cubos (si no hay memoria, se queda).
static void ht_grow(tmpfs_fs_t *fs) {
  size_t ns = fs->ht_size * 2;
  tmpfs_node_t **nt = (tmpfs_node_t **)kzalloc(ns * sizeof(*nt));
  if (!nt)
    return;
  for (size_t i = 0; i < fs->ht_size; i++)
    for (tmpfs_node_t *c = fs->ht[i], *nx; c; c = nx) {
      nx = c->hnext;
      c->hnext = nt[c->hash & (ns - 1)];
      nt[c->hash & (ns - 1)] = c;
    }
  kfree(fs->ht);
  fs->ht = nt;
  fs->ht_size = ns;
}

static void link_child_locked(tmpfs_node_t *dir, tmpfs_node_t *child) {
  tmpfs_fs_t *fs = dir->fs;
  child->sibling_prev = NULL;
  child->sibling_next = dir->children_head;
  if (dir->children_head)
    dir->children_head->sibling_prev = child;
  dir->children_head = child;
  dir->rd_node = NULL;
  child->cookie = ++dir->next_cookie;
  child->parent = dir;
  child->name_len = (uint16_t)strlen(child->name);
  child->hash = name_hash(dir, child->name, child->name_len);
  if (++fs->ht_count > fs->ht_size)
    ht_grow(fs);
  tmpfs_node_t **b = &fs->ht[child->hash & (fs->ht_size - 1)];
  child->hnext = *b;
  *b = child;
}

static void unlink_child_locked(tmpfs_node_t *dir, tmpfs_node_t *child) {
  tmpfs_fs_t *fs = dir->fs;
  dir->rd_node = NULL;
  if (dir->it_node == child)
    dir->it_node = child->sibling_next;
  if (child->sibling_prev)
    child->sibling_prev->sibling_next = child->sibling_next;
  else
    dir->children_head = child->sibling_next;
  if (child->sibling_next)
    child->sibling_next->sibling_prev = child->sibling_prev;
  child->sibling_next = child->sibling_prev = NULL;
  child->parent = NULL;
  tmpfs_node_t **pp = &fs->ht[child->hash & (fs->ht_size - 1)];
  while (*pp && *pp != child)
    pp = &(*pp)->hnext;
  if (*pp) {
    *pp = child->hnext;
    fs->ht_count--;
  }
  child->hnext = NULL;
}

// ---------------------------------------------------------------------------
// Almacenamiento paginado de ficheros (con n->dlock, o nadie mas lo ve).
// ---------------------------------------------------------------------------
#define TMPFS_PG 4096UL
#define ALIGN_PG(x) (((size_t)(x) + TMPFS_PG - 1) & ~(TMPFS_PG - 1))

static inline int node_paged(const tmpfs_node_t *n) {
  return (n->mode & S_IFMT) != S_IFLNK;
}
static inline void fs_uncharge(tmpfs_fs_t *fs, size_t b) {
  __atomic_fetch_sub(&fs->used_bytes, b, __ATOMIC_RELAXED);
}
static inline int fs_charge(tmpfs_fs_t *fs, size_t b) {
  if (__atomic_add_fetch(&fs->used_bytes, b, __ATOMIC_RELAXED) <= fs->max_bytes)
    return 0;
  fs_uncharge(fs, b);
  return -ENOSPC;
}

// Suelta las paginas desde la `from`.
static void file_drop_pages(tmpfs_node_t *n, size_t from) {
  uint8_t **tab = (uint8_t **)n->data;
  size_t k = 0;
  for (size_t i = from; n->npages && i < n->tab_cap; i++)
    if (tab[i]) {
      pmm_free_page(virt_to_phys(tab[i]));
      tab[i] = NULL;
      n->npages--;
      k++;
    }
  if (k)
    fs_uncharge(n->fs, k * TMPFS_PG);
}

static void file_free_pages(tmpfs_node_t *n) {
  if (!n->data)
    return;
  file_drop_pages(n, 0);
  kfree(n->data);
  n->data = NULL;
  n->tab_cap = 0;
}

// La pagina `idx`, pidiendola si es un hueco. `dirty`: se va a escribir entera y
// no hace falta ponerla a cero.
static int file_page(tmpfs_node_t *n, size_t idx, int dirty, uint8_t **out) {
  if (idx >= n->tab_cap) {
    size_t nc = n->tab_cap ? n->tab_cap : 16;
    while (nc <= idx)
      nc *= 2;
    uint8_t **nt = (uint8_t **)krealloc(n->data, nc * sizeof(uint8_t *));
    if (!nt)
      return -ENOMEM;
    memset(nt + n->tab_cap, 0, (nc - n->tab_cap) * sizeof(uint8_t *));
    n->data = (uint8_t *)nt;
    n->tab_cap = nc;
  }
  uint8_t **e = (uint8_t **)n->data + idx;
  if (!*e) {
    int rc = fs_charge(n->fs, TMPFS_PG);
    if (rc)
      return rc;
    uint64_t ph = pmm_alloc_page();
    if (!ph) {
      fs_uncharge(n->fs, TMPFS_PG);
      return -ENOMEM;
    }
    uint8_t *v = (uint8_t *)phys_to_virt(ph);
    if (!dirty)
      memset(v, 0, TMPFS_PG);
    *e = v;
    n->npages++;
  }
  *out = *e;
  return 0;
}

static void file_copy_out(const tmpfs_node_t *n, size_t off, void *buf,
                          size_t len) {
  uint8_t **tab = (uint8_t **)n->data;
  uint8_t *d = (uint8_t *)buf;
  while (len) {
    size_t i = off / TMPFS_PG, po = off % TMPFS_PG, c = TMPFS_PG - po;
    if (c > len)
      c = len;
    if (i < n->tab_cap && tab[i])
      memcpy(d, tab[i] + po, c);
    else
      memset(d, 0, c);
    d += c; off += c; len -= c;
  }
}

// Bytes escritos, o error si no ha cabido ninguno.
static int64_t file_copy_in(tmpfs_node_t *n, size_t off, const void *buf,
                            size_t len) {
  const uint8_t *sp = (const uint8_t *)buf;
  size_t done = 0;
  while (done < len) {
    size_t po = off % TMPFS_PG, c = TMPFS_PG - po;
    if (c > len - done)
      c = len - done;
    uint8_t *pg;
    int rc = file_page(n, off / TMPFS_PG, c == TMPFS_PG, &pg);
    if (rc)
      return done ? (int64_t)done : rc;
    memcpy(pg + po, sp + done, c);
    off += c; done += c;
  }
  return (int64_t)done;
}

// Pone a cero lo que haya en [from, to) sin llenar huecos.
static void file_zero(tmpfs_node_t *n, size_t from, size_t to) {
  uint8_t **tab = (uint8_t **)n->data;
  if (to > n->tab_cap * TMPFS_PG)
    to = n->tab_cap * TMPFS_PG;
  while (from < to) {
    size_t po = from % TMPFS_PG, c = TMPFS_PG - po;
    if (c > to - from)
      c = to - from;
    if (tab[from / TMPFS_PG])
      memset(tab[from / TMPFS_PG] + po, 0, c);
    from += c;
  }
}

static void free_node_data(tmpfs_node_t *n) {
  if (!n->data)
    return;
  if (node_paged(n)) {
    file_free_pages(n);
  } else {
    fs_uncharge(n->fs, n->capacity);
    kfree(n->data);
    n->data = NULL;
  }
}

static void free_node_locked(tmpfs_fs_t *fs, tmpfs_node_t *n) {
  (void)fs;
  if (!n)
    return;
  free_node_data(n);
  kfree(n);
}

static tmpfs_node_t *node_new(tmpfs_fs_t *fs) {
  tmpfs_node_t *n = (tmpfs_node_t *)kzalloc(sizeof(*n));
  if (n) {
    mutex_init(&n->dlock);
    n->fs = fs;
  }
  return n;
}

// [U1] Propietario de lo que crea el proceso actual: fsuid/fsgid (Linux).
static inline uint32_t creator_uid(void) {
  process_t *p = process_current();
  return p ? p->fsuid : 0;
}
static inline uint32_t creator_gid(void) {
  process_t *p = process_current();
  return p ? p->fsgid : 0;
}

static vfs_node_t *wrap_locked(tmpfs_node_t *n) {
  vfs_node_t *vn = vfs_node_new();
  if (!vn)
    return NULL;

  int is_dir = ((n->mode & S_IFMT) == S_IFDIR);
  vn->flags = is_dir ? VFS_DIRECTORY : VFS_FILE;
  vn->size = n->size;
  vn->inode = n->inode;
  vn->mode = n->mode;
  vn->uid = n->uid;
  vn->gid = n->gid;
  vn->mtime_sec = n->mtime;
  vn->priv = n;
  vn->ref_count = 1;
  vn->ops = is_dir ? &tmpfs_dir_ops : &tmpfs_file_ops;

  if ((n->mode & S_IFMT) == S_IFLNK && n->data && n->size > 0) {
    vn->is_symlink = 1;
    size_t tl = (size_t)n->size;
    if (tl >= sizeof(vn->link_target))
      tl = sizeof(vn->link_target) - 1;
    memcpy(vn->link_target, n->data, tl);
    vn->link_target[tl] = '\0';
  }

  vn->nlink = is_dir ? 0 : n->nlink > 0 ? (uint32_t)n->nlink : VFS_NLINK_NONE;
  vn->blocks = n->npages ? n->npages * 8 : VFS_BLOCKS_NONE;
  n->vfs_refs++;
  return vn;
}

int tmpfs_is_file_node(const vfs_node_t *vn) {
  return vn->ops == &tmpfs_file_ops && vn->priv;
}

// Otro vfs_node_t para el mismo inodo, tenga o no nombre ya.
vfs_node_t *tmpfs_rewrap(vfs_node_t *vn) {
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  tmpfs_fs_t *fs = n->fs;
  mutex_lock(&fs->lock);
  vfs_node_t *copy = wrap_locked(n);
  mutex_unlock(&fs->lock);
  return copy;
}

// ---------------------------------------------------------------------------
// Node ops — ficheros
// ---------------------------------------------------------------------------
static int64_t tmpfs_read_op(vfs_node_t *vn, uint64_t off, size_t sz,
                             void *buf) {
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  if (!n || !n->fs || !buf)
    return -EINVAL;
  if ((n->mode & S_IFMT) == S_IFDIR)
    return -EISDIR;
  if (sz == 0)
    return 0;

  mutex_lock(&n->dlock);
  if (off >= n->size) {
    mutex_unlock(&n->dlock);
    return 0;
  }
  size_t avail = (size_t)(n->size - off);
  size_t n_copy = (sz < avail) ? sz : avail;
  if (node_paged(n))
    file_copy_out(n, (size_t)off, buf, n_copy);
  else
    memcpy(buf, n->data + off, n_copy);
  mutex_unlock(&n->dlock);
  return (int64_t)n_copy;
}

static int64_t tmpfs_write_op(vfs_node_t *vn, uint64_t off, size_t sz,
                              const void *buf) {
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  if (!n || !n->fs || !buf)
    return -EINVAL;
  int type = n->mode & S_IFMT;
  if (type == S_IFDIR)
    return -EISDIR;
  if (type == S_IFLNK)
    return -EPERM;
  if (sz == 0)
    return 0;

  mutex_lock(&n->dlock);

  // O_APPEND (el VFS pasa -1, como a ext2): al final real, que puede haber
  // crecido por otro fd (cada fd tiene su vfs_node con su copia de size).
  if (off == (uint64_t)-1)
    off = n->size;
  if (off > SIZE_MAX - sz) {
    mutex_unlock(&n->dlock);
    return -EINVAL;
  }
  if (off > n->size) // restos escritos por un mmap mas alla del final
    file_zero(n, (size_t)n->size, ALIGN_PG(n->size));

  int64_t done = file_copy_in(n, (size_t)off, buf, sz);
  if (done > 0) {
    if (off + (uint64_t)done > n->size)
      n->size = off + (uint64_t)done;
    n->mtime = rtc_get_epoch();
    vn->size = n->size;
    vn->mtime_sec = n->mtime;
  }
  mutex_unlock(&n->dlock);
  return done;
}

// mmap(MAP_SHARED) por demanda (glibc sem_open/shm_open sobre /dev/shm, Python
// multiprocessing): entrega la pagina fisica del fichero. Los PTE van marcados
// PTE_SPECIAL|PTE_SHARED_OBJ: el fichero es el dueño de la pagina.
static int tmpfs_get_page_op(vfs_node_t *vn, uint64_t pgoff,
                             uint64_t *phys_out) {
  tmpfs_node_t *n = vn ? (tmpfs_node_t *)vn->priv : NULL;
  if (!n || !n->fs || !phys_out)
    return -EINVAL;
  if ((n->mode & S_IFMT) != S_IFREG)
    return -ENODEV;
  mutex_lock(&n->dlock);
  int rc = -EFAULT;
  if (pgoff < SIZE_MAX / TMPFS_PG && pgoff * TMPFS_PG < n->size) {
    uint8_t *pg;
    rc = file_page(n, (size_t)pgoff, 0, &pg);
    if (rc == 0) {
      *phys_out = virt_to_phys(pg);
      n->mapped = 1;
    }
  }
  mutex_unlock(&n->dlock);
  return rc;
}

static int tmpfs_open_op(vfs_node_t *vn, int flags) {
  // Un fichero socket (bind de AF_UNIX) no se puede abrir (ENXIO), salvo O_PATH.
  if ((vn->mode & S_IFMT) == S_IFSOCK && !(flags & 010000000))
    return -ENXIO;
  return 0;
}

static int tmpfs_close_op(vfs_node_t *vn) {
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  if (!n || !n->fs)
    return 0;
  tmpfs_fs_t *fs = n->fs;
  mutex_lock(&fs->lock);
  if (n->vfs_refs > 0)
    n->vfs_refs--;
  if (n->nlink <= 0 && n->vfs_refs == 0 && n != fs->root)
    free_node_locked(fs, n);
  mutex_unlock(&fs->lock);
  return 0;
}

static int tmpfs_truncate_op(vfs_node_t *vn, uint64_t new_size) {
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  if (!n || !n->fs)
    return -EINVAL;
  if ((n->mode & S_IFMT) == S_IFDIR)
    return -EISDIR;
  if (new_size > SIZE_MAX)
    return -EINVAL;

  if (new_size > n->fs->max_bytes) // como antes: ENOSPC ya, no al escribir
    return -ENOSPC;

  mutex_lock(&n->dlock);
  if (new_size < n->size) {
    if (n->mapped) // hay mapeos compartidos: se conservan las paginas, a cero
      file_zero(n, (size_t)new_size, ALIGN_PG(n->size));
    else {
      file_zero(n, (size_t)new_size, ALIGN_PG(new_size));
      if (new_size)
        file_drop_pages(n, ALIGN_PG(new_size) / TMPFS_PG);
      else
        file_free_pages(n);
    }
  } else if (new_size > n->size) {
    file_zero(n, (size_t)n->size, ALIGN_PG(n->size));
  }

  n->size = new_size;
  n->mtime = rtc_get_epoch();
  vn->size = n->size;
  vn->mtime_sec = n->mtime;
  mutex_unlock(&n->dlock);
  return 0;
}

// ---------------------------------------------------------------------------
// Node ops — namespace
// ---------------------------------------------------------------------------
static int tmpfs_create_op(vfs_node_t *dir_vn, const char *name,
                           uint32_t mode) {
  tmpfs_node_t *dir = (tmpfs_node_t *)dir_vn->priv;
  if (!dir || !dir->fs)
    return -EINVAL;
  if ((dir->mode & S_IFMT) != S_IFDIR)
    return -ENOTDIR;
  if (!name || !name[0])
    return -EINVAL;
  if (strlen(name) >= VFS_NAME_MAX)
    return -ENAMETOOLONG;

  tmpfs_fs_t *fs = dir->fs;
  mutex_lock(&fs->lock);

  if (lookup_child_locked(dir, name)) {
    mutex_unlock(&fs->lock);
    return -EEXIST;
  }

  tmpfs_node_t *n = node_new(fs);
  if (!n) {
    mutex_unlock(&fs->lock);
    return -ENOMEM;
  }
  size_t nl = strlen(name);
  memcpy(n->name, name, nl);
  n->name[nl] = '\0';
  n->mode = S_IFREG | (mode & 07777);
  n->uid = creator_uid();
  n->gid = creator_gid();
  n->mtime = rtc_get_epoch();
  n->inode = fs->next_inode++;
  n->nlink = 1;
  n->fs = fs;

  link_child_locked(dir, n);
  dir->mtime = n->mtime;

  mutex_unlock(&fs->lock);
  return 0;
}

// mknod de sockets/FIFOs (nodos sin datos): `mode` lleva el tipo.
static int tmpfs_mknod_op(vfs_node_t *dir_vn, const char *name, uint32_t mode,
                          uint32_t rdev) {
  (void)rdev;
  uint32_t type = mode & S_IFMT;
  if (type != S_IFSOCK && type != S_IFIFO)
    return -EPERM;
  int rc = tmpfs_create_op(dir_vn, name, mode & 07777);
  if (rc)
    return rc;
  tmpfs_node_t *dir = (tmpfs_node_t *)dir_vn->priv;
  mutex_lock(&dir->fs->lock);
  tmpfs_node_t *n = lookup_child_locked(dir, name);
  if (n)
    n->mode = type | (mode & 07777);
  mutex_unlock(&dir->fs->lock);
  return 0;
}

static int tmpfs_mkdir_op(vfs_node_t *dir_vn, const char *name, uint32_t mode) {
  tmpfs_node_t *dir = (tmpfs_node_t *)dir_vn->priv;
  if (!dir || !dir->fs)
    return -EINVAL;
  if ((dir->mode & S_IFMT) != S_IFDIR)
    return -ENOTDIR;
  if (!name || !name[0])
    return -EINVAL;
  if (strlen(name) >= VFS_NAME_MAX)
    return -ENAMETOOLONG;

  tmpfs_fs_t *fs = dir->fs;
  mutex_lock(&fs->lock);

  if (lookup_child_locked(dir, name)) {
    mutex_unlock(&fs->lock);
    return -EEXIST;
  }

  tmpfs_node_t *n = node_new(fs);
  if (!n) {
    mutex_unlock(&fs->lock);
    return -ENOMEM;
  }
  size_t nl = strlen(name);
  memcpy(n->name, name, nl);
  n->name[nl] = '\0';
  n->mode = S_IFDIR | (mode & 07777);
  n->uid = creator_uid();
  n->gid = creator_gid();
  n->mtime = rtc_get_epoch();
  n->inode = fs->next_inode++;
  n->nlink = 1;
  n->vfs_refs = 0;
  n->fs = fs;

  link_child_locked(dir, n);
  dir->mtime = n->mtime;

  mutex_unlock(&fs->lock);
  return 0;
}

// link(2): un nodo mas en el directorio que apunta al del fichero.
static int tmpfs_link_op(vfs_node_t *dir_vn, const char *name,
                         vfs_node_t *target) {
  tmpfs_node_t *dir = (tmpfs_node_t *)dir_vn->priv;
  if (!dir || !dir->fs || !target || target->fs != dir_vn->fs)
    return -EXDEV;
  tmpfs_node_t *src = (tmpfs_node_t *)target->priv;
  if (!src || src->fs != dir->fs)
    return -EXDEV;
  if ((dir->mode & S_IFMT) != S_IFDIR)
    return -ENOTDIR;
  if ((src->mode & S_IFMT) == S_IFDIR)
    return -EPERM;
  if (!name || !name[0])
    return -EINVAL;
  if (strlen(name) >= VFS_NAME_MAX)
    return -ENAMETOOLONG;
  tmpfs_fs_t *fs = dir->fs;
  mutex_lock(&fs->lock);
  int rc = 0;
  tmpfs_node_t *n = NULL;
  if (lookup_child_locked(dir, name))
    rc = -EEXIST;
  else if (src->nlink <= 0)
    rc = -ENOENT; // borrado mientras tanto
  else if (!(n = node_new(fs)))
    rc = -ENOMEM;
  if (rc == 0) {
    memcpy(n->name, name, strlen(name) + 1);
    n->mode = src->mode & S_IFMT;
    n->real = src;
    src->nlink++;
    link_child_locked(dir, n);
    dir->mtime = rtc_get_epoch();
  }
  mutex_unlock(&fs->lock);
  return rc;
}

// Quita del directorio el nombre `c`; el fichero se libera con el ultimo.
static void drop_name_locked(tmpfs_node_t *dir, tmpfs_node_t *c) {
  tmpfs_node_t *r = node_of(c);
  unlink_child_locked(dir, c);
  if (r != c)
    kfree(c);
  if (--r->nlink <= 0 && r->vfs_refs == 0)
    free_node_locked(r->fs, r);
}

static int tmpfs_unlink_op(vfs_node_t *dir_vn, const char *name) {
  tmpfs_node_t *dir = (tmpfs_node_t *)dir_vn->priv;
  if (!dir || !dir->fs)
    return -EINVAL;
  if ((dir->mode & S_IFMT) != S_IFDIR)
    return -ENOTDIR;
  if (!name || !name[0])
    return -EINVAL;

  tmpfs_fs_t *fs = dir->fs;
  mutex_lock(&fs->lock);

  tmpfs_node_t *child = lookup_child_locked(dir, name);
  if (!child) {
    mutex_unlock(&fs->lock);
    return -ENOENT;
  }

  int is_dir = ((child->mode & S_IFMT) == S_IFDIR);
  if (is_dir && child->children_head) {
    mutex_unlock(&fs->lock);
    return -ENOTEMPTY;
  }

  drop_name_locked(dir, child);
  dir->mtime = rtc_get_epoch();

  mutex_unlock(&fs->lock);
  return 0;
}

static int tmpfs_rename_op(vfs_node_t *src_vn, const char *src_name,
                           vfs_node_t *dst_vn, const char *dst_name) {
  tmpfs_node_t *sp = (tmpfs_node_t *)src_vn->priv;
  tmpfs_node_t *dp = (tmpfs_node_t *)dst_vn->priv;
  if (!sp || !dp || !sp->fs || sp->fs != dp->fs)
    return -EXDEV;
  if (!src_name || !dst_name)
    return -EINVAL;
  if (strlen(dst_name) >= VFS_NAME_MAX)
    return -ENAMETOOLONG;

  tmpfs_fs_t *fs = sp->fs;
  mutex_lock(&fs->lock);

  if ((sp->mode & S_IFMT) != S_IFDIR || (dp->mode & S_IFMT) != S_IFDIR) {
    mutex_unlock(&fs->lock);
    return -ENOTDIR;
  }

  tmpfs_node_t *src = lookup_child_locked(sp, src_name);
  if (!src) {
    mutex_unlock(&fs->lock);
    return -ENOENT;
  }

  // Mismo directorio + mismo nombre: nada que hacer.
  if (sp == dp && strcmp(src_name, dst_name) == 0) {
    mutex_unlock(&fs->lock);
    return 0;
  }

  // Un directorio no puede acabar dentro de si mismo.
  for (tmpfs_node_t *a = dp; a; a = a->parent)
    if (a == src) {
      mutex_unlock(&fs->lock);
      return -EINVAL;
    }

  tmpfs_node_t *dst = lookup_child_locked(dp, dst_name);
  if (dst) {
    if (node_of(dst) == node_of(src)) { // dos nombres del mismo fichero: nada
      mutex_unlock(&fs->lock);
      return 0;
    }
    int src_is_dir = ((src->mode & S_IFMT) == S_IFDIR);
    int dst_is_dir = ((dst->mode & S_IFMT) == S_IFDIR);
    if (src_is_dir && !dst_is_dir) {
      mutex_unlock(&fs->lock);
      return -ENOTDIR;
    }
    if (!src_is_dir && dst_is_dir) {
      mutex_unlock(&fs->lock);
      return -EISDIR;
    }
    if (dst_is_dir && dst->children_head) {
      mutex_unlock(&fs->lock);
      return -ENOTEMPTY;
    }
    drop_name_locked(dp, dst);
  }

  unlink_child_locked(sp, src);
  size_t nl = strlen(dst_name);
  if (nl >= sizeof(src->name))
    nl = sizeof(src->name) - 1;
  memcpy(src->name, dst_name, nl);
  src->name[nl] = '\0';
  link_child_locked(dp, src);

  int64_t now = rtc_get_epoch(); // el mtime del fichero no cambia
  sp->mtime = now;
  dp->mtime = now;

  mutex_unlock(&fs->lock);
  return 0;
}

static int tmpfs_symlink_op(vfs_node_t *dir_vn, const char *name,
                            const char *target) {
  tmpfs_node_t *dir = (tmpfs_node_t *)dir_vn->priv;
  if (!dir || !dir->fs || !name || !name[0] || !target)
    return -EINVAL;
  if ((dir->mode & S_IFMT) != S_IFDIR)
    return -ENOTDIR;
  size_t tlen = strlen(target);
  if (tlen == 0 || tlen >= VFS_PATH_MAX || strlen(name) >= VFS_NAME_MAX)
    return -EINVAL;

  tmpfs_fs_t *fs = dir->fs;
  mutex_lock(&fs->lock);

  if (lookup_child_locked(dir, name)) {
    mutex_unlock(&fs->lock);
    return -EEXIST;
  }

  tmpfs_node_t *n = node_new(fs);
  if (!n) {
    mutex_unlock(&fs->lock);
    return -ENOMEM;
  }
  size_t nl = strlen(name);
  memcpy(n->name, name, nl);
  n->name[nl] = '\0';
  n->mode = S_IFLNK | 0777;
  n->uid = creator_uid();
  n->gid = creator_gid();
  n->mtime = rtc_get_epoch();
  n->inode = fs->next_inode++;
  n->nlink = 1;
  n->fs = fs;

  n->data = (uint8_t *)kmalloc(tlen);
  if (!n->data) {
    kfree(n);
    mutex_unlock(&fs->lock);
    return -ENOMEM;
  }
  memcpy(n->data, target, tlen);
  n->size = tlen;
  n->capacity = tlen;
  __atomic_fetch_add(&fs->used_bytes, tlen, __ATOMIC_RELAXED);

  link_child_locked(dir, n);
  dir->mtime = n->mtime;

  mutex_unlock(&fs->lock);
  return 0;
}

static uint32_t ent_type(uint32_t mode) {
  switch (mode & S_IFMT) {
  case S_IFDIR: return VFS_DIRECTORY;
  case S_IFLNK: return VFS_SYMLINK_ENT;
  case S_IFIFO: return VFS_FIFO_ENT;
  case S_IFSOCK: return VFS_SOCK_ENT;
  default: return VFS_FILE;
  }
}

static int tmpfs_iterate(vfs_node_t *dir_vn, vfs_dirctx_t *x) {
  tmpfs_node_t *dir = (tmpfs_node_t *)dir_vn->priv;
  if (!dir || !dir->fs)
    return -EINVAL;
  tmpfs_fs_t *fs = dir->fs;
  mutex_lock(&fs->lock);
  tmpfs_node_t *c = dir->children_head;
  if (x->pos) {
    if (dir->it_pos == x->pos)
      c = dir->it_node;
    else
      while (c && c->cookie >= x->pos)
        c = c->sibling_next;
  }
  for (; c; c = c->sibling_next) {
    if (x->emit(x, c->name, c->name_len, node_of(c)->inode, ent_type(c->mode),
                c->cookie))
      break;
    x->pos = c->cookie;
  }
  dir->it_node = c;
  dir->it_pos = x->pos;
  mutex_unlock(&fs->lock);
  return 0;
}

static int tmpfs_readdir_op(vfs_node_t *dir_vn, uint64_t index,
                            vfs_dirent_t *out) {
  tmpfs_node_t *dir = (tmpfs_node_t *)dir_vn->priv;
  if (!dir || !dir->fs || !out)
    return -EINVAL;
  if ((dir->mode & S_IFMT) != S_IFDIR)
    return -ENOTDIR;

  tmpfs_fs_t *fs = dir->fs;
  mutex_lock(&fs->lock);

  tmpfs_node_t *c = dir->children_head;
  uint64_t i = 0;
  if (dir->rd_node && dir->rd_index <= index) {
    c = dir->rd_node;
    i = dir->rd_index;
  }
  for (; c && i < index; i++)
    c = c->sibling_next;
  dir->rd_node = c;
  dir->rd_index = index;

  if (!c) {
    mutex_unlock(&fs->lock);
    out->name[0] = '\0';
    out->type = 0;
    out->size = 0;
    return 0;
  }

  size_t nl = strlen(c->name);
  if (nl >= sizeof(out->name))
    nl = sizeof(out->name) - 1;
  memcpy(out->name, c->name, nl);
  out->name[nl] = '\0';
  out->type = ent_type(c->mode);
  out->size = (out->type == VFS_FILE) ? node_of(c)->size : 0;

  mutex_unlock(&fs->lock);
  return 0;
}

static int tmpfs_utimes_op(vfs_node_t *vn, int64_t mtime_sec) {
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  if (!n || !n->fs)
    return -EINVAL;
  tmpfs_fs_t *fs = n->fs;
  mutex_lock(&fs->lock);
  n->mtime = mtime_sec;
  vn->mtime_sec = mtime_sec;
  mutex_unlock(&fs->lock);
  return 0;
}

static int tmpfs_chmod_op(vfs_node_t *vn, uint32_t mode) {
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  if (!n || !n->fs)
    return -EINVAL;
  tmpfs_fs_t *fs = n->fs;
  mutex_lock(&fs->lock);
  n->mode = (n->mode & S_IFMT) | (mode & 07777);
  vn->mode = n->mode;
  mutex_unlock(&fs->lock);
  return 0;
}

static int tmpfs_chown_op(vfs_node_t *vn, uint32_t uid, uint32_t gid) {
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  if (!n || !n->fs)
    return -EINVAL;
  tmpfs_fs_t *fs = n->fs;
  mutex_lock(&fs->lock);
  if (uid != (uint32_t)-1)
    n->uid = uid;
  if (gid != (uint32_t)-1)
    n->gid = gid;
  vn->uid = n->uid;
  vn->gid = n->gid;
  mutex_unlock(&fs->lock);
  return 0;
}

// ---------------------------------------------------------------------------
// Tablas de ops
// ---------------------------------------------------------------------------
static vfs_ops_t tmpfs_file_ops = {
    .read = tmpfs_read_op,
    .write = tmpfs_write_op,
    .open = tmpfs_open_op,
    .close = tmpfs_close_op,
    .truncate = tmpfs_truncate_op,
    .get_page = tmpfs_get_page_op,
    .utimes = tmpfs_utimes_op,
    .chmod = tmpfs_chmod_op,
    .chown = tmpfs_chown_op,
};

static vfs_ops_t tmpfs_dir_ops = {
    .read = tmpfs_read_op,
    .open = tmpfs_open_op,
    .close = tmpfs_close_op,
    .create = tmpfs_create_op,
    .mknod = tmpfs_mknod_op,
    .mkdir = tmpfs_mkdir_op,
    .unlink = tmpfs_unlink_op,
    .link = tmpfs_link_op,
    .rename = tmpfs_rename_op,
    .symlink = tmpfs_symlink_op,
    .readdir = tmpfs_readdir_op,
    .utimes = tmpfs_utimes_op,
    .chmod = tmpfs_chmod_op,
    .chown = tmpfs_chown_op,
};

// ---------------------------------------------------------------------------
// fs lookup
// ---------------------------------------------------------------------------
static vfs_node_t *tmpfs_lookup_ex(void *fs_priv, const char *path, char *link,
                                   size_t *pos) {
  tmpfs_fs_t *fs = (tmpfs_fs_t *)fs_priv;
  *pos = 0;
  if (!fs || !path)
    return NULL;

  mutex_lock(&fs->lock);
  tmpfs_node_t *cur = fs->root;
  vfs_node_t *vn = NULL;
  const char *p = path;
  for (;;) {
    while (*p == '/')
      p++;
    if (!*p) {
      vn = wrap_locked(cur);
      break;
    }
    if ((cur->mode & S_IFMT) != S_IFDIR) {
      if ((cur->mode & S_IFMT) == S_IFLNK && link && cur->size < VFS_PATH_MAX) {
        size_t e = (size_t)(p - path);
        while (e && path[e - 1] == '/')
          e--;
        memcpy(link, cur->data, (size_t)cur->size);
        link[cur->size] = '\0';
        *pos = e;
      } else if ((cur->mode & S_IFMT) != S_IFLNK) {
        *pos = VFS_LK_ERR(ENOTDIR);
      }
      break;
    }
    const char *seg = p;
    while (*p && *p != '/')
      p++;
    if ((size_t)(p - seg) >= VFS_NAME_MAX) {
      *pos = VFS_LK_ERR(ENAMETOOLONG);
      break;
    }
    cur = lookup_child_n(cur, seg, (size_t)(p - seg));
    if (!cur)
      break;
    cur = node_of(cur);
  }
  mutex_unlock(&fs->lock);
  return vn;
}

static vfs_node_t *tmpfs_lookup_impl(void *fs_priv, const char *path) {
  size_t pos;
  return tmpfs_lookup_ex(fs_priv, path, NULL, &pos);
}

static int tmpfs_statfs_impl(void *fs_priv, struct vfs_statfs *out) {
  tmpfs_fs_t *fs = (tmpfs_fs_t *)fs_priv;
  if (!fs || !out)
    return -EINVAL;
  memset(out, 0, sizeof(*out));
  mutex_lock(&fs->lock);
  out->f_type = 0x01021994; // TMPFS_MAGIC
  out->f_bsize = 4096;
  out->f_frsize = 4096;
  out->f_blocks = fs->max_bytes / 4096;
  out->f_bfree = (fs->max_bytes - fs->used_bytes) / 4096;
  out->f_bavail = out->f_bfree;
  out->f_files = 0;
  out->f_ffree = 0;
  out->f_namelen = VFS_NAME_MAX - 1;
  mutex_unlock(&fs->lock);
  return 0;
}

static vfs_fs_ops_t tmpfs_fs_ops = {
    .lookup = tmpfs_lookup_impl,
    .statfs = tmpfs_statfs_impl,
    .name = "tmpfs",
};

struct vfs_fs_ops *tmpfs_get_vfs_ops(void) {
  return (struct vfs_fs_ops *)&tmpfs_fs_ops;
}

// ---------------------------------------------------------------------------
// API publica
// ---------------------------------------------------------------------------
void tmpfs_set_root_mode(void *fsp, uint32_t mode) {
  tmpfs_fs_t *fs = (tmpfs_fs_t *)fsp;
  if (fs && fs->root)
    fs->root->mode = S_IFDIR | (mode & 07777);
}

void tmpfs_set_root_owner(void *fsp, uint32_t uid, uint32_t gid) {
  tmpfs_fs_t *fs = (tmpfs_fs_t *)fsp;
  if (fs && fs->root) {
    fs->root->uid = uid;
    fs->root->gid = gid;
  }
}

void *tmpfs_new(size_t max_bytes) {
  tmpfs_fs_t *fs = (tmpfs_fs_t *)kzalloc(sizeof(*fs));
  if (!fs)
    return NULL;
  mutex_init(&fs->lock);
  fs->ht_size = 64;
  fs->ht = (tmpfs_node_t **)kzalloc(fs->ht_size * sizeof(*fs->ht));
  if (!fs->ht) {
    kfree(fs);
    return NULL;
  }
  vfs_register_iterate(&tmpfs_dir_ops, tmpfs_iterate);
  vfs_register_lookup_ex(&tmpfs_fs_ops, tmpfs_lookup_ex);
  fs->max_bytes = max_bytes;
  fs->used_bytes = 0;
  fs->next_inode = 2;

  tmpfs_node_t *root = node_new(fs);
  if (!root) {
    kfree(fs->ht);
    kfree(fs);
    return NULL;
  }
  root->name[0] = '\0';
  root->mode = S_IFDIR | 0755;
  root->uid = 0;
  root->gid = 0;
  root->mtime = rtc_get_epoch();
  root->inode = 1;
  root->nlink = 1;
  root->fs = fs;
  fs->root = root;

  return fs;
}

static void free_tree_recursive(tmpfs_fs_t *fs, tmpfs_node_t *n) {
  if (!n)
    return;
  if ((n->mode & S_IFMT) == S_IFDIR) {
    tmpfs_node_t *c = n->children_head;
    while (c) {
      tmpfs_node_t *next = c->sibling_next;
      free_tree_recursive(fs, c);
      c = next;
    }
  }
  tmpfs_node_t *r = node_of(n);
  if (r != n)
    kfree(n);
  if (--r->nlink > 0)
    return; // le quedan otros nombres
  n = r;
  free_node_locked(fs, n);
}

void tmpfs_destroy(void *priv) {
  tmpfs_fs_t *fs = (tmpfs_fs_t *)priv;
  if (!fs)
    return;
  free_tree_recursive(fs, fs->root);
  kfree(fs->ht);
  kfree(fs);
}

size_t tmpfs_bytes_used(void *priv) {
  tmpfs_fs_t *fs = (tmpfs_fs_t *)priv;
  if (!fs)
    return 0;
  mutex_lock(&fs->lock);
  size_t u = fs->used_bytes;
  mutex_unlock(&fs->lock);
  return u;
}

// ---------------------------------------------------------------------------
// Helpers de pre-poblacion
// ---------------------------------------------------------------------------

// Lee un fichero completo de cualquier FS via VFS. Devuelve un buffer
// kmalloc'd con NUL terminal, y escribe la longitud SIN el NUL en
// *out_len. El llamante debe kfree() el buffer.
static char *tmpfs_read_file(const char *path, size_t *out_len) {
  vfs_node_t *n = vfs_lookup(path);
  if (!n)
    return NULL;
  if (n->flags & VFS_DIRECTORY) {
    vfs_node_free(n);
    return NULL;
  }
  if (!n->ops || !n->ops->read) {
    vfs_node_free(n);
    return NULL;
  }
  size_t sz = n->size;
  if (sz > 4 * 1024 * 1024) {
    vfs_node_free(n);
    return NULL;
  }
  char *buf = (char *)kmalloc(sz + 1);
  if (!buf) {
    vfs_node_free(n);
    return NULL;
  }
  int64_t r = (sz == 0) ? 0 : n->ops->read(n, 0, sz, buf);
  vfs_node_free(n);
  if (r < 0 || (size_t)r != sz) {
    kfree(buf);
    return NULL;
  }
  buf[sz] = '\0';
  *out_len = sz;
  return buf;
}

// Escribe data (len bytes) en `path` dentro de un FS ya montado.
// Crea el fichero si no existe. Sin proceso actual: bypassa
// comprobaciones de permisos.
static int tmpfs_put(const char *path, const void *data, size_t len) {
  int rc = vfs_create(path, 0644);
  if (rc != 0 && rc != -EEXIST)
    return rc;
  vfs_node_t *n = vfs_lookup(path);
  if (!n)
    return -ENOENT;
  if (!n->ops || !n->ops->write) {
    vfs_node_free(n);
    return -EINVAL;
  }
  int64_t w = n->ops->write(n, 0, len, data);
  vfs_node_free(n);
  return (w < 0) ? (int)w : 0;
}

static int tmpfs_put_str(const char *path, const char *s) {
  return tmpfs_put(path, s, strlen(s));
}

// ---------------------------------------------------------------------------
// Lista declarativa de seeds para /etc.
//
// Los ficheros se leen de tarfs (o del FS que cubra /etc en ese
// momento) ANTES de montar el tmpfs encima. Eso es critico: si
// leyermos despues, vfs_lookup("/etc/X") ya iria al tmpfs vacio y no
// encontraria nada.
//
// `fallback` se usa cuando el fichero no existe en tarfs (por ejemplo
// porque el Makefile no lo copio del host).
// ---------------------------------------------------------------------------
typedef struct {
  const char *path;     // path completo en el VFS (/etc/...)
  const char *fallback; // si no esta en tarfs, se usa este texto
  char *cached_data;    // llenado en la 1a pasada
  size_t cached_len;
} tmpfs_seed_t;

static tmpfs_seed_t g_etc_seeds[] = {
    {"/etc/passwd", "root:x:0:0:root:/root:/bin/sh\n", NULL, 0},
    {"/etc/group", "root:x:0:\n", NULL, 0},
    {"/etc/shadow", "root:*:19000:0:99999:7:::\n", NULL, 0},
    {"/etc/shells", "/bin/sh\n/bin/bash\n", NULL, 0},
    {"/etc/sudo-nopasswd", "# sudo sin contrasena para wheel (LiveUSB)\n", NULL, 0},
    {"/etc/skel/.profile", "export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin\n", NULL, 0},
    {"/etc/hosts", "127.0.0.1\tlocalhost\n::1\tlocalhost\n", NULL, 0},
    {"/etc/resolv.conf", "", NULL, 0},
    {"/etc/profile", "# /etc/profile\n", NULL, 0},
    {"/etc/inputrc", NULL, NULL, 0},
    {"/etc/nsswitch.conf",
     "passwd:     files\ngroup:      files\nshadow:     files\nhosts:      "
     "files dns\n",
     NULL, 0},
    {"/etc/bash.bashrc", NULL, NULL, 0},
    {"/etc/ld.so.cache", NULL, NULL, 0},
    {"/etc/localtime", NULL, NULL, 0},
    {"/etc/fstab", NULL, NULL, 0},
    {"/etc/mke2fs.conf", NULL, NULL, 0},
    {"/etc/ssl/certs/ca-certificates.crt", NULL, NULL, 0},
    // Identidad del sistema (Qt, GTK, Electron, Python platform, neofetch...).
    // AuroraOS no es una distro Linux: la compatibilidad es una capa del kernel.
    {"/etc/os-release", "NAME=\"AuroraOS\"\nPRETTY_NAME=\"AuroraOS 0.1\"\nID=aurora\nVERSION=\"0.1.0\"\nVERSION_ID=\"0.1\"\nHOME_URL=\"https://github.com/AlvaroG-Dev/AuroraOS\"\nLOGO=aurora\nANSI_COLOR=\"38;2;62;232;155\"\n", NULL, 0},
    {"/etc/lsb-release", "DISTRIB_ID=AuroraOS\nDISTRIB_RELEASE=0.1\nDISTRIB_DESCRIPTION=\"AuroraOS 0.1\"\n", NULL, 0},
};
#define N_ETC_SEEDS (sizeof(g_etc_seeds) / sizeof(g_etc_seeds[0]))

// ---------------------------------------------------------------------------
// [U2.3] /etc persistente: passwd, group y shadow viven en /data/etc cuando
// /data está montado. /etc es un tmpfs sembrado en cada arranque, así que:
//   - al montarse /data: si existen en /data/etc se copian a /etc; si no,
//     se crean allí a partir de lo que haya en /etc (primera vez);
//   - en sync(2)/apagado (etc_persist_flush): si /etc/X difiere de
//     /data/etc/X se reescribe en /data/etc.
// ---------------------------------------------------------------------------
static const char *const k_etc_acct[] = {"passwd", "group", "shadow"};
#define N_ETC_ACCT 3

static int etc_write_file(const char *path, const char *data, size_t len,
                          uint32_t mode) {
  int rc = vfs_create(path, mode);
  if (rc != 0 && rc != -EEXIST)
    return rc;
  vfs_node_t *n = vfs_lookup(path);
  if (!n)
    return -ENOENT;
  if (!n->ops || !n->ops->write) {
    vfs_node_free(n);
    return -EINVAL;
  }
  rc = 0;
  if (n->ops->truncate)
    rc = n->ops->truncate(n, 0);
  if (rc == 0 && len && n->ops->write(n, 0, len, data) != (int64_t)len)
    rc = -EIO;
  if (rc == 0 && n->ops->chmod && (n->mode & 07777) != mode) {
    if (n->ops->chmod(n, mode) == 0)
      n->mode = (n->mode & S_IFMT) | mode;
  }
  vfs_node_free(n);
  return rc;
}

static uint32_t etc_acct_mode(int i) { return i == 2 ? 0600 : 0644; }

// Los sistemas instalados antes de tener sonido guardaron un /data/etc/group sin
// el grupo "audio", y sin el libasound no abre el dispositivo "default" (dmix).
// Se anade con los mismos miembros que "video"; el proximo sync lo guarda.
static void etc_add_audio_group(const char *path, const char *d, size_t n) {
  const char *mem = NULL;
  size_t ml = 0;
  for (size_t i = 0; i < n;) {
    size_t e = i;
    while (e < n && d[e] != '\n')
      e++;
    if (e - i >= 6 && !memcmp(d + i, "audio:", 6))
      return;
    if (e - i >= 6 && !memcmp(d + i, "video:", 6)) {
      size_t c = e;
      while (c > i && d[c - 1] != ':')
        c--;
      mem = d + c;
      ml = e - c;
    }
    i = e + 1;
  }
  char *b = kmalloc(n + ml + 16);
  if (!b)
    return;
  size_t k = n;
  memcpy(b, d, n);
  if (k && b[k - 1] != '\n')
    b[k++] = '\n';
  memcpy(b + k, "audio:x:29:", 11);
  k += 11;
  if (ml)
    memcpy(b + k, mem, ml);
  k += ml;
  b[k++] = '\n';
  etc_write_file(path, b, k, 0644);
  kfree(b);
}

// Ejecuta con fsuid/fsgid = 0 (el que llama a sync() puede no ser root).
static void etc_persist_run(int on_mount) {
  vfs_node_t *dd = vfs_lookup("/data");
  if (!dd)
    return;
  vfs_node_free(dd);

  process_t *p = process_current();
  uint32_t su = 0, sg = 0;
  if (p) {
    su = p->fsuid;
    sg = p->fsgid;
    p->fsuid = 0;
    p->fsgid = 0;
  }
  int rc = vfs_mkdir("/data/etc", 0755);
  if (rc == 0 || rc == -EEXIST) {
    for (int i = 0; i < N_ETC_ACCT; i++) {
      char pe[48], pd[48];
      size_t ne = 0, nd = 0;
      pe[0] = pd[0] = '\0';
      strcpy(pe, "/etc/");
      strcpy(pe + 5, k_etc_acct[i]);
      strcpy(pd, "/data/etc/");
      strcpy(pd + 10, k_etc_acct[i]);
      char *be = tmpfs_read_file(pe, &ne);
      char *bd = tmpfs_read_file(pd, &nd);
      if (on_mount && bd) {
        // /data manda: cargar en /etc.
        etc_write_file(pe, bd, nd, etc_acct_mode(i));
        if (i == 1)
          etc_add_audio_group(pe, bd, nd);
      } else if (be && (!bd || nd != ne || memcmp(bd, be, ne) != 0)) {
        // /etc cambió (o primera vez): guardar en /data.
        int wr = etc_write_file(pd, be, ne, etc_acct_mode(i));
        if (wr != 0)
          LOG_WARN("[ETC] no se pudo guardar %s (rc=%d)", pd, wr);
      }
      if (be)
        kfree(be);
      if (bd)
        kfree(bd);
    }
  }
  if (p) {
    p->fsuid = su;
    p->fsgid = sg;
  }
}

void etc_persist_on_data_mount(void) {
  etc_persist_run(1);
  LOG_INFO("[ETC] passwd/group/shadow sincronizados con /data/etc");
}

void etc_persist_flush(void) { etc_persist_run(0); }

// ---------------------------------------------------------------------------
// tmpfs_init: monta /etc, /tmp, /var, /run, /dev/shm y pre-popula /etc.
// ---------------------------------------------------------------------------
void tmpfs_init(void) {
  // ---------------------------------------------------------------------
  // [0] Pre-cache: leer TODOS los seeds desde el FS que cubra /etc
  //     AHORA (tarfs). Despues de montar el tmpfs encima, /etc sera
  //     otro FS y no podremos leerlos.
  // ---------------------------------------------------------------------
  int cache_hits = 0;
  for (size_t i = 0; i < N_ETC_SEEDS; i++) {
    size_t len = 0;
    char *buf = tmpfs_read_file(g_etc_seeds[i].path, &len);
    if (buf) {
      g_etc_seeds[i].cached_data = buf;
      g_etc_seeds[i].cached_len = len;
      cache_hits++;
      LOG_TRACE("[TMPFS] precache %s (%lu B)", g_etc_seeds[i].path,
                (unsigned long)len);
    }
  }
  LOG_INFO("[TMPFS] /etc precache: %d/%lu ficheros leidos de tarfs", cache_hits,
           (unsigned long)N_ETC_SEEDS);

  // ---------------------------------------------------------------------
  // [1] /etc
  // ---------------------------------------------------------------------
  void *etc = tmpfs_new(4 * 1024 * 1024);
  if (!etc) {
    LOG_ERR("[TMPFS] sin memoria para /etc");
  } else {
    int rc = vfs_mount("/etc", tmpfs_get_vfs_ops(), etc);
    if (rc != 0) {
      LOG_ERR("[TMPFS] mount /etc: %d", rc);
      tmpfs_destroy(etc);
    } else {
      // tmpfs_create no crea directorios padre. Los seeds anidados
      // (hoy solo /etc/ssl/certs/ca-certificates.crt) necesitan que
      // su cadena de padres exista antes del loop.
      vfs_mkdir("/etc/skel", 0755);
      vfs_mkdir("/etc/ssl", 0755);
      vfs_mkdir("/etc/ssl/certs", 0755);
      int seeded = 0, from_tar = 0;
      for (size_t i = 0; i < N_ETC_SEEDS; i++) {
        int put_rc = -1;
        if (g_etc_seeds[i].cached_data) {
          put_rc = tmpfs_put(g_etc_seeds[i].path, g_etc_seeds[i].cached_data,
                             g_etc_seeds[i].cached_len);
          if (put_rc == 0)
            from_tar++;
        } else if (g_etc_seeds[i].fallback) {
          put_rc = tmpfs_put_str(g_etc_seeds[i].path, g_etc_seeds[i].fallback);
        }
        if (put_rc == 0)
          seeded++;
        else if (put_rc != -1)
          LOG_WARN("[TMPFS] seed %s fallo rc=%d", g_etc_seeds[i].path, put_rc);
      }
      // fusermount (y mount/df) leen /etc/mtab.
      (void)vfs_symlink("/proc/self/mounts", "/etc/mtab");
      LOG_INFO("[TMPFS] /etc montado (%d seeds, %d de tarfs)", seeded,
               from_tar);
    }
  }

  // Liberar los buffers temporales.
  for (size_t i = 0; i < N_ETC_SEEDS; i++) {
    if (g_etc_seeds[i].cached_data) {
      kfree(g_etc_seeds[i].cached_data);
      g_etc_seeds[i].cached_data = NULL;
      g_etc_seeds[i].cached_len = 0;
    }
  }

  // ---------------------------------------------------------------------
  // [2] /tmp
  // ---------------------------------------------------------------------
  // [Plan_GCC K4] /tmp = 1/2 de la RAM (las paginas se piden al usarlas), entre 64 MB y 2 GB (antes fijo a
  // 64 MB: cc1, ld, ar y tar de un build real no cabian).
  uint64_t tmp_mb = (pmm_total_usable_pages() * 4096ULL / 2) >> 20;
  if (tmp_mb < 64)
    tmp_mb = 64;
  if (tmp_mb > 2048)
    tmp_mb = 2048;
  void *tmp = tmpfs_new((size_t)tmp_mb * 1024 * 1024);
  if (!tmp) {
    LOG_ERR("[TMPFS] sin memoria para /tmp");
  } else {
    tmpfs_set_root_mode(tmp, 01777); // [U1.2] /tmp: sticky + rwx para todos
    int rc = vfs_mount("/tmp", tmpfs_get_vfs_ops(), tmp);
    if (rc != 0) {
      LOG_ERR("[TMPFS] mount /tmp: %d", rc);
      tmpfs_destroy(tmp);
    } else {
      vfs_set_mount_flags("/tmp", VFS_MS_NOSUID | VFS_MS_NODEV); // [SEC]
      LOG_INFO("[TMPFS] /tmp montado (%llu MB)", (unsigned long long)tmp_mb);
    }
  }

  // ---------------------------------------------------------------------
  // [3] /var + subdirs
  // ---------------------------------------------------------------------
  // [apt] /var = 1/4 de la RAM (las paginas se piden al usarlas), entre 64 MB y
  // 1 GB. Con 16 MB fijos `apt-get update` fallaba con ENOSPC (write 28):
  // /var/lib/apt/lists y /var/cache/apt/*.bin de Ubuntu suman cientos de MB.
  uint64_t var_mb = (pmm_total_usable_pages() * 4096ULL / 4) >> 20;
  if (var_mb < 64)
    var_mb = 64;
  if (var_mb > 1024)
    var_mb = 1024;
  void *var = tmpfs_new((size_t)var_mb * 1024 * 1024);
  if (!var) {
    LOG_ERR("[TMPFS] sin memoria para /var");
  } else {
    int rc = vfs_mount("/var", tmpfs_get_vfs_ops(), var);
    if (rc != 0) {
      LOG_ERR("[TMPFS] mount /var: %d", rc);
      tmpfs_destroy(var);
    } else {
      vfs_mkdir("/var/tmp", 01777);
      vfs_mkdir("/var/log", 0755);
      vfs_mkdir("/var/run", 0755);
      vfs_set_mount_flags("/var", VFS_MS_NOSUID | VFS_MS_NODEV); // [SEC]
      LOG_INFO("[TMPFS] /var montado (%llu MB)", (unsigned long long)var_mb);
    }
  }

  // ---------------------------------------------------------------------
  // [4] /run
  // ---------------------------------------------------------------------
  void *run = tmpfs_new(64 * 1024 * 1024); // paginas bajo demanda
  if (!run) {
    LOG_ERR("[TMPFS] sin memoria para /run");
  } else {
    int rc = vfs_mount("/run", tmpfs_get_vfs_ops(), run);
    if (rc != 0) {
      LOG_ERR("[TMPFS] mount /run: %d", rc);
      tmpfs_destroy(run);
    } else {
      // XDG_RUNTIME_DIR=/run/user/<uid> (Wayland: socket y locks).
      vfs_mkdir("/run/user", 0755);
      vfs_mkdir("/run/user/0", 0711); // [U5] traversable: los sockets llevan su propio modo
      vfs_set_mount_flags("/run", VFS_MS_NOSUID | VFS_MS_NODEV); // [SEC]
      LOG_INFO("[TMPFS] /run montado (64 MB)");
    }
  }

  // ---------------------------------------------------------------------
  // [5] /dev/shm
  // ---------------------------------------------------------------------
  // Como Linux: 50 % de la RAM (las paginas se piden al usarlas). Con 16 MB
  // fijos Chromium/Electron recibia ENOSPC en ftruncate de sus ficheros de
  // memoria compartida (fuentes, GPU) y abortaba con un CHECK.
  uint64_t shm_mb = (pmm_total_usable_pages() * 4096ULL / 2) >> 20;
  if (shm_mb < 64)
    shm_mb = 64;
  void *shm = tmpfs_new((size_t)shm_mb * 1024 * 1024);
  if (!shm) {
    LOG_ERR("[TMPFS] sin memoria para /dev/shm");
  } else {
    tmpfs_set_root_mode(shm, 01777);
    int rc = vfs_mount("/dev/shm", tmpfs_get_vfs_ops(), shm);
    if (rc != 0) {
      LOG_ERR("[TMPFS] mount /dev/shm: %d", rc);
      tmpfs_destroy(shm);
    } else {
      vfs_set_mount_flags("/dev/shm", VFS_MS_NOSUID | VFS_MS_NODEV); // [SEC]
      LOG_INFO("[TMPFS] /dev/shm montado (%llu MB)", (unsigned long long)shm_mb);
    }
  }
}
void tmpfs_refresh_node(vfs_node_t *vn) {
  if (!vn || vn->ops != &tmpfs_file_ops)
    return;
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  if (!n || !n->fs)
    return;
  mutex_lock(&n->dlock);
  vn->size = n->size;
  vn->mtime_sec = n->mtime;
  vn->mode = n->mode;
  vn->uid = n->uid;
  vn->gid = n->gid;
  vn->nlink = n->nlink > 0 ? (uint32_t)n->nlink : VFS_NLINK_NONE;
  vn->blocks = n->npages ? n->npages * 8 : VFS_BLOCKS_NONE;
  mutex_unlock(&n->dlock);
}

int tmpfs_get_pages(vfs_node_t *vn, uint64_t pgoff, uint32_t cnt,
                    uint64_t *phys) {
  if (!vn || !vn->ops || vn->ops->get_page != tmpfs_get_page_op)
    return -ENODEV;
  tmpfs_node_t *n = (tmpfs_node_t *)vn->priv;
  if (!n || !n->fs || (n->mode & S_IFMT) != S_IFREG)
    return -ENODEV;
  mutex_lock(&n->dlock);
  uint8_t **tab = (uint8_t **)n->data;
  for (uint32_t i = 0; i < cnt; i++) {
    uint64_t po = pgoff + i;
    phys[i] = tab && po * TMPFS_PG < n->size && po < n->tab_cap && tab[po]
                  ? virt_to_phys(tab[po])
                  : 0;
  }
  n->mapped = 1;
  mutex_unlock(&n->dlock);
  return 0;
}
